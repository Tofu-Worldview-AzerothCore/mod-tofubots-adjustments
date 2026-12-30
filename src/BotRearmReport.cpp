/*
 * mod-tofubots-adjustments, re-equip report (Tofu Worldview): the bots of a master that put their weapons back on, in one report.
 *
 * BotFishing.cpp (a fishing pole or another profession tool in the main hand) and BotQuesting.cpp (the lance of a ride) call Begin when a bot is about to swap, then Done or Failed. The world thread posts, in the Playerbots channel, once every bot of the report is decided and GATHER_MS have passed since the last one joined:
 *   Re-equipped: x/y bots: a, b (other weapon, own is gone).
 *   Not re-equipped: c (weapon is gone), d (stunned).
 * The names are always listed, also when every bot did it. A bot that is not decided PENDING_LIMIT_MS after its Begin counts as failed; when it swaps later, that is a report of its own.
 */

#include "BotRearmReport.h"
#include "BotChannel.h"
#include "TofuBotsCommon.h"

#include "Item.h"
#include "Log.h"
#include "ObjectAccessor.h"
#include "ScriptMgr.h"
#include "Timer.h"
#include "TofuBotReport.h"

#include <algorithm>
#include <mutex>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace
{
    constexpr uint32 REARM_CHECK_MS = 250;
    constexpr uint32 GATHER_MS = 1500;          // bots act on a party message on their own ticks: wait this long after the last one joined
    constexpr uint32 PENDING_LIMIT_MS = 10000;  // stunned, disarmed, or casting longer than this counts as failed

    enum class RearmState
    {
        Pending,
        Done,
        Failed
    };

    struct RearmEntry
    {
        ObjectGuid bot;
        std::string name;
        RearmState state = RearmState::Pending;
        std::string detail;
        uint32 startMs = 0;
    };

    struct RearmRound
    {
        uint32 lastJoinMs = 0;
        std::vector<RearmEntry> entries;
    };

    std::mutex lock;
    std::unordered_map<ObjectGuid, RearmRound> rounds; // by master
    std::unordered_set<ObjectGuid> overdue;            // reported as failed for the time it took: no report waits for them until they are decided

    // Under the lock. The bot's entry in any open report, or nullptr.
    RearmEntry* FindEntry(ObjectGuid bot)
    {
        for (auto& [master, round] : rounds)
            for (RearmEntry& entry : round.entries)
                if (entry.bot == bot)
                    return &entry;
        return nullptr;
    }

    // The client player this bot reports to, or nullptr.
    Player* MasterOf(Player* bot)
    {
        PlayerbotAI* botAI = bot ? GET_PLAYERBOT_AI(bot) : nullptr;
        Player* master = botAI ? botAI->GetMaster() : nullptr;
        return master && master != bot && TofuBots::IsClientPlayer(master) && TofuBots::IsOwnBot(bot) ? master : nullptr;
    }

    // Under the lock.
    void Join(Player* master, Player* bot, RearmState state, std::string const& detail)
    {
        uint32 const now = getMSTime();
        RearmRound& round = rounds[master->GetGUID()];
        round.lastJoinMs = now;
        round.entries.push_back({ bot->GetGUID(), bot->GetName(), state, detail, now });
    }

    void Decide(Player* bot, RearmState state, std::string const& detail)
    {
        Player* master = MasterOf(bot);
        std::lock_guard<std::mutex> guard(lock);
        overdue.erase(bot->GetGUID());
        if (RearmEntry* entry = FindEntry(bot->GetGUID()))
        {
            entry->state = state;
            entry->detail = detail;
        }
        else if (master)
            Join(master, bot, state, detail);
    }

    // World thread, under the lock: a bot that took too long, or can no longer do it.
    void Check(RearmEntry& entry, uint32 now)
    {
        auto fail = [&entry](std::string const& reason)
        {
            entry.state = RearmState::Failed;
            entry.detail = reason;
        };
        Player* bot = ObjectAccessor::FindConnectedPlayer(entry.bot);
        if (!bot)
        {
            fail("offline");
            return;
        }
        if (bot->IsInWorld() && !bot->IsAlive())
        {
            fail("dead");
            return;
        }
        if (getMSTimeDiff(entry.startMs, now) < PENDING_LIMIT_MS)
            return;
        overdue.insert(entry.bot);
        fail(bot->HasUnitState(UNIT_STATE_STUNNED) ? "stunned" : bot->HasUnitFlag(UNIT_FLAG_DISARMED) ? "disarmed" : bot->IsNonMeleeSpellCast(false) ? "casting" : "not done in time");
    }

    void Post(Player* master, RearmRound const& round)
    {
        std::vector<std::pair<std::string, std::string>> done;
        std::vector<std::pair<std::string, std::string>> failed;
        for (RearmEntry const& entry : round.entries)
        {
            (entry.state == RearmState::Done ? done : failed).push_back({ entry.name, entry.detail });
            if (entry.state != RearmState::Done)
                LOG_INFO("module", "TofuBotsAdjustments: {} did not put its weapons back on: {}.", entry.name, entry.detail);
        }
        std::string const head = "Re-equipped: " + std::to_string(done.size()) + "/" + std::to_string(round.entries.size()) + (round.entries.size() == 1 ? " bot" : " bots");
        if (done.empty())
            TofuBots::Channel::MasterLine(master, head + ".");
        for (std::string const& line : TofuBotReport::ResultLines(head, done))
            TofuBots::Channel::MasterLine(master, line);
        for (std::string const& line : TofuBotReport::ResultLines("Not re-equipped", failed))
            TofuBots::Channel::MasterLine(master, line);
    }

    // World thread: posts the reports whose bots are all decided.
    void UpdateRounds()
    {
        uint32 const now = getMSTime();
        std::vector<std::pair<ObjectGuid, RearmRound>> ready;
        {
            std::lock_guard<std::mutex> guard(lock);
            for (auto it = rounds.begin(); it != rounds.end();)
            {
                bool open = getMSTimeDiff(it->second.lastJoinMs, now) < GATHER_MS;
                for (RearmEntry& entry : it->second.entries)
                {
                    if (entry.state == RearmState::Pending)
                        Check(entry, now);
                    if (entry.state == RearmState::Pending)
                        open = true;
                }
                if (open)
                {
                    ++it;
                    continue;
                }
                if (!it->second.entries.empty())
                    ready.emplace_back(it->first, std::move(it->second));
                it = rounds.erase(it);
            }
        }
        for (auto const& [masterGuid, round] : ready)
            if (Player* master = ObjectAccessor::FindPlayer(masterGuid))
                Post(master, round);
    }
}

namespace TofuBots::RearmReport
{
    void Begin(Player* bot)
    {
        Player* master = MasterOf(bot);
        if (!master)
            return;
        std::lock_guard<std::mutex> guard(lock);
        if (!overdue.count(bot->GetGUID()) && !FindEntry(bot->GetGUID()))
            Join(master, bot, RearmState::Pending, "");
    }

    void Done(Player* bot, std::string const& detail)
    {
        Decide(bot, RearmState::Done, detail);
    }

    void Failed(Player* bot, std::string const& reason)
    {
        Decide(bot, RearmState::Failed, reason);
    }

    void Drop(Player* bot)
    {
        std::lock_guard<std::mutex> guard(lock);
        overdue.erase(bot->GetGUID());
        for (auto& [master, round] : rounds)
            std::erase_if(round.entries, [bot](RearmEntry const& entry) { return entry.bot == bot->GetGUID() && entry.state == RearmState::Pending; });
    }

    bool MustWait(Player* bot)
    {
        return bot->IsNonMeleeSpellCast(false) || bot->HasUnitState(UNIT_STATE_STUNNED) || bot->HasUnitFlag(UNIT_FLAG_DISARMED);
    }

    std::string Why(Player* bot, Item* item, uint8 slot)
    {
        uint16 dest = 0;
        InventoryResult result = bot->CanEquipItem(slot, dest, item, true);
        if (result == EQUIP_ERR_OK)
            result = bot->CanUnequipItem(static_cast<uint16>((INVENTORY_SLOT_BAG_0 << 8) | slot), true);
        switch (result)
        {
            case EQUIP_ERR_OK:
                return "swap refused";
            case EQUIP_ERR_CANT_EQUIP_LEVEL_I:
                return "level too low";
            case EQUIP_ERR_CANT_EQUIP_SKILL:
            case EQUIP_ERR_NO_REQUIRED_PROFICIENCY:
            case EQUIP_ERR_YOU_CAN_NEVER_USE_THAT_ITEM:
            case EQUIP_ERR_YOU_CAN_NEVER_USE_THAT_ITEM2:
            case EQUIP_ERR_CANT_DUAL_WIELD:
                return "cannot use it";
            case EQUIP_ERR_CANT_EQUIP_WITH_TWOHANDED:
                return "two-hander in the main hand";
            case EQUIP_ERR_INVENTORY_FULL:
            case EQUIP_ERR_ITEMS_CANT_BE_SWAPPED:
                return "no bag room";
            case EQUIP_ERR_YOU_ARE_STUNNED:
                return "stunned";
            case EQUIP_ERR_NOT_WHILE_DISARMED:
                return "disarmed";
            case EQUIP_ERR_YOU_ARE_DEAD:
                return "dead";
            case EQUIP_ERR_CANT_DO_RIGHT_NOW:
            case EQUIP_ERR_NOT_IN_COMBAT:
            case EQUIP_ERR_NOT_DURING_ARENA_MATCH:
                return "not allowed right now";
            default:
                return "equip error " + std::to_string(static_cast<uint32>(result));
        }
    }
}

class TofuBotRearmReport_WorldScript : public WorldScript
{
public:
    TofuBotRearmReport_WorldScript() : WorldScript("TofuBotRearmReport_WorldScript", { WORLDHOOK_ON_STARTUP, WORLDHOOK_ON_UPDATE }) {}

    void OnStartup() override
    {
        LOG_INFO("module", "TofuBotsAdjustments: re-equip report enabled (one report for the bots that put their weapons back on after a pole, tool, or lance, {} ms after the last one; undecided after {} s counts as failed).", GATHER_MS, PENDING_LIMIT_MS / IN_MILLISECONDS);
    }

    void OnUpdate(uint32 diff) override
    {
        timer += diff;
        if (timer < REARM_CHECK_MS)
            return;
        timer = 0;
        UpdateRounds();
    }

private:
    uint32 timer = 0;
};

class TofuBotRearmReport_PlayerScript : public PlayerScript
{
public:
    TofuBotRearmReport_PlayerScript() : PlayerScript("TofuBotRearmReport_PlayerScript", { PLAYERHOOK_ON_LOGOUT }) {}

    void OnPlayerLogout(Player* player) override
    {
        if (!player)
            return;
        std::lock_guard<std::mutex> guard(lock);
        overdue.erase(player->GetGUID());
    }
};

void AddSC_tofubots_rearm_report()
{
    new TofuBotRearmReport_WorldScript();
    new TofuBotRearmReport_PlayerScript();
}
