/*
 * mod-tofubots-adjustments (Tofu Worldview): families.
 *
 * A player who is no GM may bring along characters of his own account and of the accounts in his families, nobody else's. The playerbots fork asks Shares through TofuFamily.h for every login and every order.
 * An account can be in several families, and members of one family share nothing with those of another. Only the founder of a family asks accounts into it, and nobody is in one without having accepted, except when a GM adds an account.
 * A player who tries to add someone else's character asks that account: whoever plays on it gets a chat line and, with TofuBot, a popup, at once or 10 s after the next login. A bot can never answer.
 * GM accounts are in no family: a GM may add anyone, and a GM's characters are nobody's bots.
 * Account names are never shown. A member is named by the character it joined with.
 *
 * Threads: the commands, the login hook, and WorldScript::OnUpdate run on the world thread. Shares is called from map threads, so the member lists have a lock.
 */

#include "BotFamily.h"

#include "AccountMgr.h"
#include "AccountScript.h"
#include "CharacterCache.h"
#include "Chat.h"
#include "CommandScript.h"
#include "DatabaseEnv.h"
#include "GameTime.h"
#include "Group.h"
#include "Log.h"
#include "ObjectAccessor.h"
#include "ObjectMgr.h"
#include "Player.h"
#include "PlayerScript.h"
#include "WorldPacket.h"
#include "WorldScript.h"
#include "WorldSession.h"
#include "WorldSessionMgr.h"

#include "PlayerbotAIConfig.h"
#include "PlayerbotMgr.h"
#include "Playerbots.h"
#include "RandomPlayerbotMgr.h"
#include "TofuAutonomousAlt.h"
#include "TofuFamily.h"

#include "TofuBotsCommon.h"

#include <algorithm>
#include <cctype>
#include <map>
#include <mutex>
#include <set>
#include <shared_mutex>
#include <unordered_map>

using namespace Acore::ChatCommands;

namespace
{
    char const* const ADDON_PREFIX = "TofuInvite";
    constexpr uint32 REQUEST_SECONDS = 7 * DAY;
    constexpr uint32 DECLINED_SECONDS = DAY;
    constexpr uint32 LOGIN_DELAY_MS = 10 * IN_MILLISECONDS; // the client's addons are loaded by then
    constexpr uint32 CHECK_MS = IN_MILLISECONDS;
    constexpr uint32 PURGE_SECONDS = HOUR;
    constexpr std::size_t MAX_OPEN_REQUESTS = 10;
    constexpr std::size_t MAX_FOUNDED = 20;
    constexpr std::size_t MAX_NAME = 32;
    constexpr std::size_t MAX_LISTED = 5;

    struct Member
    {
        uint32 account = 0;
        ObjectGuid face;
    };

    struct Family
    {
        uint32 id = 0;
        std::string name;
        uint32 founder = 0;
        std::vector<Member> members; // in the order they joined
    };

    struct Request
    {
        uint32 from = 0;
        uint32 to = 0;
        ObjectGuid asker;
        ObjectGuid character;
        uint32 family = 0; // 0: a new one
        uint32 created = 0;
        bool declined = false;
    };

    std::map<uint32, Family> families; // written on the world thread under familyLock
    std::shared_mutex familyLock;
    std::map<std::pair<uint32, uint32>, Request> requests; // by asking and asked account
    std::set<std::pair<uint32, uint32>> blocks;            // account, whom it blocked
    std::unordered_map<ObjectGuid, uint32> greetings;      // players who logged in, with the ms left until their requests are shown

    uint32 Now() { return static_cast<uint32>(GameTime::GetGameTime().count()); }

    // A chat handler of its own: the answer to a command the addon sent would be hidden.
    void Tell(Player* player, std::string const& text)
    {
        if (player && player->GetSession())
            ChatHandler(player->GetSession()).SendSysMessage(text);
    }

    void SendAddon(Player* player, std::string const& body)
    {
        WorldPacket data;
        ChatHandler::BuildChatPacket(data, CHAT_MSG_WHISPER, LANG_ADDON, player, player, std::string(ADDON_PREFIX) + "\t" + body);
        player->GetSession()->SendPacket(&data);
    }

    // The person playing on an account now, never a bot.
    Player* PersonOn(uint32 account)
    {
        WorldSession* session = sWorldSessionMgr->FindSession(account);
        Player* player = session ? session->GetPlayer() : nullptr;
        return player && player->IsInWorld() && TofuBots::IsClientPlayer(player) ? player : nullptr;
    }

    bool IsGameMaster(uint32 account)
    {
        return AccountMgr::GetSecurity(account) >= SEC_GAMEMASTER;
    }

    std::string NameOf(ObjectGuid guid)
    {
        std::string name;
        sCharacterCache->GetCharacterNameByGuid(guid, name);
        return name;
    }

    // The character it joined with, or its highest one when that was deleted or moved to another account.
    std::string NameOf(Member const& member)
    {
        if (sCharacterCache->GetCharacterAccountIdByGuid(member.face) == member.account)
            return NameOf(member.face);
        QueryResult const result = CharacterDatabase.Query("SELECT name FROM characters WHERE account = {} AND deleteDate IS NULL ORDER BY level DESC, guid LIMIT 1", member.account);
        return result ? result->Fetch()[0].Get<std::string>() : "an account without characters";
    }

    std::string JoinNames(std::vector<std::string> const& names)
    {
        std::string text;
        for (std::size_t i = 0; i < names.size(); ++i)
        {
            if (i)
                text += names.size() == 2 ? " and " : i + 1 == names.size() ? ", and " : ", ";
            text += names[i];
        }
        return text;
    }

    // At most MAX_LISTED names, then how many more.
    std::string MemberNames(Family const& family, uint32 without = 0)
    {
        std::vector<std::string> names;
        std::size_t more = 0;
        for (Member const& member : family.members)
        {
            if (member.account == without)
                continue;
            if (names.size() < MAX_LISTED)
                names.push_back(NameOf(member));
            else
                ++more;
        }
        if (more)
            names.push_back(std::to_string(more) + " more");
        return JoinNames(names);
    }

    bool IsMember(Family const& family, uint32 account)
    {
        return std::any_of(family.members.begin(), family.members.end(), [&](Member const& member) { return member.account == account; });
    }

    std::string Trim(std::string_view text)
    {
        while (!text.empty() && text.front() == ' ')
            text.remove_prefix(1);
        while (!text.empty() && text.back() == ' ')
            text.remove_suffix(1);
        return std::string(text);
    }

    bool SameText(std::string_view a, std::string_view b)
    {
        return std::equal(a.begin(), a.end(), b.begin(), b.end(), [](unsigned char x, unsigned char y) { return std::tolower(x) == std::tolower(y); });
    }

    Family* FindFamily(std::string_view name)
    {
        std::string const wanted = Trim(name);
        for (auto& [id, family] : families)
            if (SameText(family.name, wanted))
                return &family;
        return nullptr;
    }

    // Only characters that need no care in a query, a message to the addon, or a chat line.
    bool IsValidName(std::string_view name)
    {
        return !name.empty() && name.size() <= MAX_NAME && std::all_of(name.begin(), name.end(), [](unsigned char c) { return c < 128 && (std::isalnum(c) || c == ' '); });
    }

    // ---- Changes, in memory at once and in the database behind it

    void SaveMember(uint32 family, Member const& member)
    {
        CharacterDatabase.Execute("REPLACE INTO tofubots_family_member (family, account, face, joined) VALUES ({}, {}, {}, {})", family, member.account, member.face.GetCounter(), Now());
    }

    Family& Create(std::string name, Member const& founder)
    {
        Family family;
        family.id = families.empty() ? 1 : families.rbegin()->first + 1;
        family.name = std::move(name);
        family.founder = founder.account;
        family.members.push_back(founder);
        CharacterDatabase.Execute("INSERT INTO tofubots_family (id, name, founder) VALUES ({}, '{}', {})", family.id, family.name, family.founder);
        SaveMember(family.id, founder);
        std::unique_lock<std::shared_mutex> const lock(familyLock);
        return families[family.id] = std::move(family);
    }

    void AddMember(Family& family, Member const& member)
    {
        SaveMember(family.id, member);
        std::unique_lock<std::shared_mutex> const lock(familyLock);
        family.members.push_back(member);
    }

    void DropRequest(uint32 from, uint32 to)
    {
        requests.erase({ from, to });
        CharacterDatabase.Execute("DELETE FROM tofubots_family_request WHERE from_account = {} AND to_account = {}", from, to);
    }

    void SaveRequest(Request const& request)
    {
        requests[{ request.from, request.to }] = request;
        CharacterDatabase.Execute("REPLACE INTO tofubots_family_request (from_account, to_account, from_guid, to_guid, family, created, declined) VALUES ({}, {}, {}, {}, {}, {}, {})", request.from, request.to, request.asker.GetCounter(), request.character.GetCounter(), request.family, request.created, request.declined ? 1 : 0);
    }

    void Disband(uint32 id)
    {
        for (auto it = requests.begin(); it != requests.end();)
        {
            auto const [from, to] = it->first;
            bool const gone = it->second.family == id;
            ++it;
            if (gone)
                DropRequest(from, to);
        }
        CharacterDatabase.Execute("DELETE FROM tofubots_family_member WHERE family = {}", id);
        CharacterDatabase.Execute("DELETE FROM tofubots_family WHERE id = {}", id);
        std::unique_lock<std::shared_mutex> const lock(familyLock);
        families.erase(id);
    }

    // Takes an account out. The longest member follows a founder, and a family of one is none. False when the family is gone with it.
    bool RemoveMember(Family& family, uint32 account)
    {
        if (family.members.size() <= 2)
        {
            Disband(family.id);
            return false;
        }
        CharacterDatabase.Execute("DELETE FROM tofubots_family_member WHERE family = {} AND account = {}", family.id, account);
        std::unique_lock<std::shared_mutex> const lock(familyLock);
        std::erase_if(family.members, [&](Member const& member) { return member.account == account; });
        if (family.founder == account)
        {
            family.founder = family.members.front().account;
            CharacterDatabase.Execute("UPDATE tofubots_family SET founder = {} WHERE id = {}", family.founder, family.id);
        }
        return true;
    }

    // Logs out, or takes out of the group, every bot whose player may not have it any longer.
    void TakeBackBots()
    {
        for (auto const& [account, session] : sWorldSessionMgr->GetAllSessions())
        {
            Player* player = session ? session->GetPlayer() : nullptr;
            if (!player || !player->IsInWorld() || !TofuBots::IsClientPlayer(player))
                continue;
            PlayerbotMgr* mgr = GET_PLAYERBOT_MGR(player);
            if (!mgr)
                continue;
            std::vector<ObjectGuid> lost;
            for (auto it = mgr->GetPlayerBotsBegin(); it != mgr->GetPlayerBotsEnd(); ++it)
                if (Player* bot = it->second; bot && !TofuFamily::MayBecomeMaster(bot, player))
                    lost.push_back(it->first);
            // An autonomous alt is in his group without his manager holding it.
            if (Group* group = player->GetGroup())
                for (Group::MemberSlot const& slot : group->GetMemberSlots())
                    if (Player* bot = ObjectAccessor::FindPlayer(slot.guid); bot && TofuAutonomousAlt::IsActive(bot) && GET_PLAYERBOT_AI(bot)->GetMaster() == player && !TofuFamily::MayBecomeMaster(bot, player))
                        lost.push_back(slot.guid);
            for (ObjectGuid guid : lost)
            {
                Player* bot = ObjectAccessor::FindPlayer(guid);
                if (!bot)
                    continue;
                Tell(player, bot->GetName() + " is no longer yours to bring along.");
                if (bot->GetGroup())
                    bot->RemoveFromGroup();
                if (mgr->GetPlayerBot(guid))
                    mgr->LogoutPlayerBot(guid);
            }
        }
    }

    void TellFamily(Family const& family, std::string const& text, uint32 without)
    {
        for (Member const& member : family.members)
            if (member.account != without)
                Tell(PersonOn(member.account), text);
    }

    // ---- Requests

    // The popup of TofuBot and a chat line for anyone without it.
    void Show(Player* player, Request const& request)
    {
        std::string const asker = NameOf(request.asker);
        std::string const character = NameOf(request.character);
        if (asker.empty() || character.empty())
            return;
        auto const family = families.find(request.family);
        std::string text = asker + " wants to bring " + character + " along as a bot";
        std::string wire = "FR" + asker + "^" + character;
        if (family == families.end())
        {
            text += " and start a family with your account.";
            wire += "^^";
        }
        else
        {
            std::string const names = MemberNames(family->second);
            text += " and asks your account into the family " + family->second.name + ", with " + names + ".";
            wire += "^" + family->second.name + "^" + names;
        }
        text += " Everyone in a family can play each other's characters as bots, and use, sell, or destroy what they carry. " + asker + " can ask more accounts into it later. You can leave at any time.";
        Tell(player, text);
        Tell(player, "Type .family accept " + asker + ", .family decline " + asker + ", or .family block " + asker + ".");
        SendAddon(player, wire);
    }

    void ShowOpenRequests(Player* player)
    {
        uint32 const account = player->GetSession()->GetAccountId();
        for (auto const& [key, request] : requests)
            if (request.to == account && !request.declined && !blocks.contains({ account, request.from }))
                Show(player, request);
    }

    // The open request of the account that a character asked from.
    Request* FindRequest(Player* player, std::string const& asker)
    {
        uint32 const account = player->GetSession()->GetAccountId();
        for (auto& [key, request] : requests)
            if (request.to == account && !request.declined && !blocks.contains({ account, request.from }) && SameText(NameOf(request.asker), asker))
                return &request;
        Tell(player, "There is no family request from " + asker + ".");
        return nullptr;
    }

    // "<asker> and <asked>", with a number when another family has that name.
    std::string NewName(Request const& request)
    {
        std::string const base = NameOf(request.asker) + " and " + NameOf(request.character);
        std::string name = base;
        for (uint32 i = 2; FindFamily(name); ++i)
            name = base + " " + std::to_string(i);
        return name;
    }

    void Accept(Player* player, Request const request)
    {
        DropRequest(request.from, request.to);
        std::string const asker = NameOf(request.asker);
        auto it = families.find(request.family);
        bool const lost = request.family && (it == families.end() || it->second.founder != request.from);
        if (asker.empty() || lost || IsGameMaster(request.from) || IsGameMaster(request.to))
            return Tell(player, "That request is no longer good.");
        Member const joining{ request.to, player->GetGUID() };
        Family& family = request.family ? it->second : Create(NewName(request), { request.from, request.asker });
        if (IsMember(family, request.to))
            return Tell(player, "You are already in " + family.name + ".");
        AddMember(family, joining);
        LOG_INFO("module", "TofuBotsAdjustments: account {} joined family {} ({}), asked by account {}.", request.to, family.id, family.name, request.from);
        Tell(player, "You are now in the family " + family.name + ", with " + MemberNames(family, request.to) + ".");
        TellFamily(family, player->GetName() + " joined your family " + family.name + ". You can now bring each other's characters along as bots.", request.to);
    }

    // The family a member names in a command.
    Family* OwnFamily(Player* player, std::string_view name, bool founderOnly)
    {
        uint32 const account = player->GetSession()->GetAccountId();
        bool const gm = player->GetSession()->GetSecurity() >= SEC_GAMEMASTER;
        Family* family = FindFamily(name);
        if (!family || (!gm && !IsMember(*family, account)))
        {
            Tell(player, "You are in no family called " + Trim(name) + ". Type .family to see yours.");
            return nullptr;
        }
        if (founderOnly && !gm && family->founder != account)
        {
            Tell(player, "Only the founder of " + family->name + " can do that.");
            return nullptr;
        }
        return family;
    }

    uint32 AccountOfCharacter(Player* player, std::string& name, ObjectGuid& guid)
    {
        guid = normalizePlayerName(name) ? sCharacterCache->GetCharacterGuidByName(name) : ObjectGuid::Empty;
        uint32 const account = guid ? sCharacterCache->GetCharacterAccountIdByGuid(guid) : 0;
        if (!account)
            Tell(player, "There is no character called " + name + ".");
        return account;
    }

    void Load()
    {
        std::unique_lock<std::shared_mutex> const lock(familyLock);
        if (QueryResult result = CharacterDatabase.Query("SELECT id, name, founder FROM tofubots_family"))
            do
            {
                Field* fields = result->Fetch();
                Family& family = families[fields[0].Get<uint32>()];
                family.id = fields[0].Get<uint32>();
                family.name = fields[1].Get<std::string>();
                family.founder = fields[2].Get<uint32>();
            } while (result->NextRow());
        if (QueryResult result = CharacterDatabase.Query("SELECT family, account, face FROM tofubots_family_member ORDER BY joined, account"))
            do
            {
                Field* fields = result->Fetch();
                if (auto const it = families.find(fields[0].Get<uint32>()); it != families.end())
                    it->second.members.push_back({ fields[1].Get<uint32>(), ObjectGuid::Create<HighGuid::Player>(fields[2].Get<uint32>()) });
            } while (result->NextRow());
        if (QueryResult result = CharacterDatabase.Query("SELECT from_account, to_account, from_guid, to_guid, family, created, declined FROM tofubots_family_request"))
            do
            {
                Field* fields = result->Fetch();
                Request request;
                request.from = fields[0].Get<uint32>();
                request.to = fields[1].Get<uint32>();
                request.asker = ObjectGuid::Create<HighGuid::Player>(fields[2].Get<uint32>());
                request.character = ObjectGuid::Create<HighGuid::Player>(fields[3].Get<uint32>());
                request.family = fields[4].Get<uint32>();
                request.created = fields[5].Get<uint32>();
                request.declined = fields[6].Get<uint8>() != 0;
                requests[{ request.from, request.to }] = request;
            } while (result->NextRow());
        if (QueryResult result = CharacterDatabase.Query("SELECT account, blocked FROM tofubots_family_block"))
            do
                blocks.insert({ result->Fetch()[0].Get<uint32>(), result->Fetch()[1].Get<uint32>() });
            while (result->NextRow());
    }

    void PurgeRequests()
    {
        uint32 const now = Now();
        for (auto it = requests.begin(); it != requests.end();)
        {
            auto const [from, to] = it->first;
            bool const over = it->second.created + (it->second.declined ? DECLINED_SECONDS : REQUEST_SECONDS) <= now;
            ++it;
            if (over)
                DropRequest(from, to);
        }
    }

    Player* Asker(ChatHandler* handler)
    {
        Player* player = handler->GetSession() ? handler->GetSession()->GetPlayer() : nullptr;
        return player && TofuBots::IsClientPlayer(player) ? player : nullptr;
    }
}

namespace TofuBots::Family
{
    bool Shares(uint32 account, uint32 other)
    {
        if (account == other)
            return false;
        std::shared_lock<std::shared_mutex> const lock(familyLock);
        return std::any_of(families.begin(), families.end(), [&](auto const& entry) { return IsMember(entry.second, account) && IsMember(entry.second, other); });
    }

    std::unordered_set<uint32> AccountsWith(uint32 account)
    {
        std::unordered_set<uint32> accounts;
        for (auto const& [id, family] : families)
            if (IsMember(family, account))
                for (Member const& member : family.members)
                    if (member.account != account)
                        accounts.insert(member.account);
        return accounts;
    }

    std::vector<std::string> FoundedBy(uint32 account)
    {
        std::vector<std::string> names;
        for (auto const& [id, family] : families)
            if (family.founder == account)
                names.push_back(family.name);
        return names;
    }

    void Ask(Player* player, ObjectGuid character, std::string_view familyName)
    {
        uint32 const from = player->GetSession()->GetAccountId();
        uint32 const to = sCharacterCache->GetCharacterAccountIdByGuid(character);
        std::string const name = NameOf(character);
        if (player->GetSession()->GetSecurity() >= SEC_GAMEMASTER)
            return Tell(player, "A GM can add anyone and needs no family.");
        if (from == to)
            return Tell(player, name + " is on your own account.");
        // One answer for all of these, so nobody learns which characters belong to a GM or a bot.
        if (!to || name.empty() || sPlayerbotAIConfig.IsInRandomAccountList(to) || sRandomPlayerbotMgr.IsAddClassAccount(to) || IsGameMaster(to))
            return Tell(player, "That character cannot be added.");

        ::Family* family = nullptr;
        if (!Trim(familyName).empty())
        {
            family = OwnFamily(player, familyName, true);
            if (!family)
                return;
            if (IsMember(*family, to))
                return Tell(player, name + "'s account is already in " + family->name + ".");
        }
        else if (Shares(from, to))
            return Tell(player, name + "'s account is already in a family with you.");

        PurgeRequests();
        if (auto const it = requests.find({ from, to }); it != requests.end())
        {
            if (!it->second.declined)
                return Tell(player, "You have already asked " + name + "'s player. The request is open for 7 days.");
            uint32 const hours = (it->second.created + DECLINED_SECONDS - Now()) / HOUR + 1;
            return Tell(player, name + "'s player said no. You can ask again in " + std::to_string(hours) + (hours == 1 ? " hour." : " hours."));
        }
        if (std::count_if(requests.begin(), requests.end(), [&](auto const& entry) { return entry.second.from == from && !entry.second.declined; }) >= static_cast<std::ptrdiff_t>(MAX_OPEN_REQUESTS))
            return Tell(player, "You have " + std::to_string(MAX_OPEN_REQUESTS) + " open family requests. Wait for an answer first.");

        Request request;
        request.from = from;
        request.to = to;
        request.asker = player->GetGUID();
        request.character = character;
        request.family = family ? family->id : 0;
        request.created = Now();
        SaveRequest(request);
        // A blocked player gets the same answer as everyone else.
        Tell(player, name + " belongs to another player, who has been asked. " + name + " can come along once they accept.");
        if (!blocks.contains({ to, from }))
            if (Player* asked = PersonOn(to))
                Show(asked, request);
    }
}

class TofuBotFamily_CommandScript : public CommandScript
{
public:
    TofuBotFamily_CommandScript() : CommandScript("TofuBotFamily_CommandScript") {}

    ChatCommandTable GetCommands() const override
    {
        static ChatCommandTable familyTable =
        {
            { "", HandleList, SEC_PLAYER, Console::No },
            { "list", HandleList, SEC_PLAYER, Console::No },
            { "create", HandleCreate, SEC_PLAYER, Console::No },
            { "ask", HandleAsk, SEC_PLAYER, Console::No },
            { "accept", HandleAccept, SEC_PLAYER, Console::No },
            { "decline", HandleDecline, SEC_PLAYER, Console::No },
            { "block", HandleBlock, SEC_PLAYER, Console::No },
            { "unblock", HandleUnblock, SEC_PLAYER, Console::No },
            { "leave", HandleLeave, SEC_PLAYER, Console::No },
            { "remove", HandleRemove, SEC_PLAYER, Console::No },
            { "disband", HandleDisband, SEC_PLAYER, Console::No },
            { "add", HandleAdd, SEC_GAMEMASTER, Console::No },
        };
        static ChatCommandTable commandTable =
        {
            { "family", familyTable },
        };
        return commandTable;
    }

    static bool HandleList(ChatHandler* handler)
    {
        Player* player = Asker(handler);
        if (!player)
            return true;
        uint32 const account = player->GetSession()->GetAccountId();
        bool const gm = player->GetSession()->GetSecurity() >= SEC_GAMEMASTER;
        bool any = false;
        for (auto const& [id, family] : families)
        {
            if (!gm && !IsMember(family, account))
                continue;
            any = true;
            std::vector<std::string> names;
            for (Member const& member : family.members)
                names.push_back((member.account == account ? "you" : NameOf(member)) + (member.account == family.founder ? " (founder)" : ""));
            Tell(player, family.name + ": " + JoinNames(names) + ".");
        }
        if (!any)
            Tell(player, "You are in no family. Start one with .family create <name>, or ask someone with .family ask <character>.");
        PurgeRequests();
        for (auto const& [key, request] : requests)
            if (request.from == account && !request.declined)
                Tell(player, "Waiting for the player of " + NameOf(request.character) + " to answer.");
        ShowOpenRequests(player);
        return true;
    }

    static bool HandleCreate(ChatHandler* handler, Tail text)
    {
        Player* player = Asker(handler);
        if (!player)
            return true;
        uint32 const account = player->GetSession()->GetAccountId();
        std::string const name = Trim(text);
        if (player->GetSession()->GetSecurity() >= SEC_GAMEMASTER)
            Tell(player, "A GM can add anyone and needs no family.");
        else if (!IsValidName(name))
            Tell(player, "Type .family create <name>. A name has up to 32 letters, digits, and spaces.");
        else if (FindFamily(name))
            Tell(player, "There is already a family called " + name + ".");
        else if (TofuBots::Family::FoundedBy(account).size() >= MAX_FOUNDED)
            Tell(player, "You have founded " + std::to_string(MAX_FOUNDED) + " families, which is the most.");
        else
        {
            Create(name, { account, player->GetGUID() });
            Tell(player, "You founded the family " + name + ". Ask someone into it with .family ask <character> " + name + ".");
        }
        return true;
    }

    static bool HandleAsk(ChatHandler* handler, std::string name, Tail family)
    {
        Player* player = Asker(handler);
        ObjectGuid guid;
        if (player && AccountOfCharacter(player, name, guid))
            TofuBots::Family::Ask(player, guid, family);
        return true;
    }

    static bool HandleAccept(ChatHandler* handler, std::string asker)
    {
        if (Player* player = Asker(handler))
            if (Request* request = FindRequest(player, asker))
                Accept(player, *request);
        return true;
    }

    static bool HandleDecline(ChatHandler* handler, std::string asker)
    {
        Player* player = Asker(handler);
        Request* found = player ? FindRequest(player, asker) : nullptr;
        if (!found)
            return true;
        Request request = *found;
        request.declined = true;
        request.created = Now();
        SaveRequest(request);
        Tell(player, "You said no to " + NameOf(request.asker) + ".");
        Tell(PersonOn(request.from), NameOf(request.character) + "'s player said no to your family request. You can ask again in a day.");
        return true;
    }

    // Also works after the request is gone: any character of the account to block will do.
    static bool HandleBlock(ChatHandler* handler, std::string name)
    {
        Player* player = Asker(handler);
        ObjectGuid guid;
        uint32 const other = player ? AccountOfCharacter(player, name, guid) : 0;
        if (!other)
            return true;
        uint32 const account = player->GetSession()->GetAccountId();
        if (other == account)
            return true;
        blocks.insert({ account, other });
        CharacterDatabase.Execute("INSERT IGNORE INTO tofubots_family_block (account, blocked) VALUES ({}, {})", account, other);
        Tell(player, "You will get no more family requests from the player of " + name + ". They are not told. Undo it with .family unblock " + name + ".");
        return true;
    }

    static bool HandleUnblock(ChatHandler* handler, std::string name)
    {
        Player* player = Asker(handler);
        ObjectGuid guid;
        uint32 const other = player ? AccountOfCharacter(player, name, guid) : 0;
        if (!other)
            return true;
        uint32 const account = player->GetSession()->GetAccountId();
        blocks.erase({ account, other });
        CharacterDatabase.Execute("DELETE FROM tofubots_family_block WHERE account = {} AND blocked = {}", account, other);
        Tell(player, "The player of " + name + " can ask you into a family again.");
        return true;
    }

    static bool HandleLeave(ChatHandler* handler, Tail text)
    {
        Player* player = Asker(handler);
        if (!player)
            return true;
        uint32 const account = player->GetSession()->GetAccountId();
        ::Family* family = OwnFamily(player, text, false);
        if (!family)
            return true;
        if (!IsMember(*family, account))
        {
            Tell(player, "You are not in " + family->name + ".");
            return true;
        }
        TakeOut(player, *family, account, player->GetName() + " left the family " + family->name + ".", "You left the family " + family->name + ".");
        return true;
    }

    static bool HandleRemove(ChatHandler* handler, std::string name, Tail text)
    {
        Player* player = Asker(handler);
        ::Family* family = player ? OwnFamily(player, text, true) : nullptr;
        ObjectGuid guid;
        uint32 const account = family ? AccountOfCharacter(player, name, guid) : 0;
        if (!account)
            return true;
        if (!IsMember(*family, account))
            Tell(player, name + "'s account is not in " + family->name + ".");
        else
            TakeOut(player, *family, account, name + "'s account is no longer in the family " + family->name + ".", "You removed " + name + "'s account from " + family->name + ".");
        return true;
    }

    static bool HandleDisband(ChatHandler* handler, Tail text)
    {
        Player* player = Asker(handler);
        ::Family* family = player ? OwnFamily(player, text, true) : nullptr;
        if (!family)
            return true;
        std::string const line = "The family " + family->name + " is no more.";
        TellFamily(*family, line, player->GetSession()->GetAccountId());
        Tell(player, line);
        LOG_INFO("module", "TofuBotsAdjustments: family {} ({}) disbanded by {}.", family->id, family->name, player->GetName());
        Disband(family->id);
        TakeBackBots();
        return true;
    }

    // A GM puts an account in without asking it.
    static bool HandleAdd(ChatHandler* handler, std::string name, Tail text)
    {
        Player* player = Asker(handler);
        ::Family* family = player ? OwnFamily(player, text, true) : nullptr;
        ObjectGuid guid;
        uint32 const account = family ? AccountOfCharacter(player, name, guid) : 0;
        if (!account)
            return true;
        if (IsMember(*family, account))
            Tell(player, name + "'s account is already in " + family->name + ".");
        else if (sPlayerbotAIConfig.IsInRandomAccountList(account) || sRandomPlayerbotMgr.IsAddClassAccount(account) || IsGameMaster(account))
            Tell(player, "Bot and GM accounts are in no family.");
        else
        {
            AddMember(*family, { account, guid });
            LOG_INFO("module", "TofuBotsAdjustments: account {} put into family {} ({}) by GM {}.", account, family->id, family->name, player->GetName());
            Tell(player, name + "'s account is now in " + family->name + ".");
            TellFamily(*family, "A GM put " + name + "'s account into the family " + family->name + ".", 0);
        }
        return true;
    }

private:
    static void TakeOut(Player* player, ::Family& family, uint32 account, std::string const& others, std::string const& self)
    {
        TellFamily(family, others, player->GetSession()->GetAccountId());
        Tell(player, self);
        LOG_INFO("module", "TofuBotsAdjustments: account {} left family {} ({}), by {}.", account, family.id, family.name, player->GetName());
        RemoveMember(family, account);
        TakeBackBots();
    }
};

class TofuBotFamily_WorldScript : public WorldScript
{
public:
    TofuBotFamily_WorldScript() : WorldScript("TofuBotFamily_WorldScript", { WORLDHOOK_ON_STARTUP, WORLDHOOK_ON_UPDATE }) {}

    void OnStartup() override
    {
        Load();
        LOG_INFO("module", "TofuBotsAdjustments: loaded {} famil{} and {} family request(s).", families.size(), families.size() == 1 ? "y" : "ies", requests.size());
    }

    void OnUpdate(uint32 diff) override
    {
        elapsed += diff;
        if (elapsed < CHECK_MS)
            return;
        sincePurge += elapsed;
        for (auto it = greetings.begin(); it != greetings.end();)
        {
            if (it->second > elapsed)
            {
                it->second -= elapsed;
                ++it;
                continue;
            }
            Player* player = ObjectAccessor::FindPlayer(it->first);
            it = greetings.erase(it);
            if (player && TofuBots::IsClientPlayer(player))
                ShowOpenRequests(player);
        }
        if (sincePurge >= PURGE_SECONDS * IN_MILLISECONDS)
        {
            sincePurge = 0;
            PurgeRequests();
        }
        elapsed = 0;
    }

private:
    uint32 elapsed = 0;
    uint32 sincePurge = PURGE_SECONDS * IN_MILLISECONDS;
};

class TofuBotFamily_PlayerScript : public PlayerScript
{
public:
    TofuBotFamily_PlayerScript() : PlayerScript("TofuBotFamily_PlayerScript", { PLAYERHOOK_ON_LOGIN }) {}

    void OnPlayerLogin(Player* player) override
    {
        if (player->GetSession() && !player->GetSession()->IsHeadless())
            greetings[player->GetGUID()] = LOGIN_DELAY_MS;
    }
};

class TofuBotFamily_AccountScript : public AccountScript
{
public:
    TofuBotFamily_AccountScript() : AccountScript("TofuBotFamily_AccountScript", { ACCOUNTHOOK_ON_BEFORE_ACCOUNT_DELETE }) {}

    void OnBeforeAccountDelete(uint32 account) override
    {
        std::vector<uint32> joined;
        for (auto const& [id, family] : families)
            if (IsMember(family, account))
                joined.push_back(id);
        for (uint32 id : joined)
            RemoveMember(families[id], account);
        std::erase_if(requests, [&](auto const& entry) { return entry.second.from == account || entry.second.to == account; });
        std::erase_if(blocks, [&](auto const& entry) { return entry.first == account || entry.second == account; });
        CharacterDatabase.Execute("DELETE FROM tofubots_family_request WHERE from_account = {} OR to_account = {}", account, account);
        CharacterDatabase.Execute("DELETE FROM tofubots_family_block WHERE account = {} OR blocked = {}", account, account);
    }
};

void AddSC_tofubots_family()
{
    TofuFamily::SetShareCheck(TofuBots::Family::Shares);
    TofuFamily::SetRefusedHandler([](Player* player, ObjectGuid character)
    {
        TofuBots::Family::Ask(player, character, "");
        return true;
    });
    new TofuBotFamily_CommandScript();
    new TofuBotFamily_WorldScript();
    new TofuBotFamily_PlayerScript();
    new TofuBotFamily_AccountScript();
}
