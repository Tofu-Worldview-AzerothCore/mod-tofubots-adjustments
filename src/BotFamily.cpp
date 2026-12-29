/*
 * mod-tofubots-adjustments (Tofu Worldview): account sharing and account families.
 *
 * A player who is no GM may bring along characters of his own account, of the accounts it shares with, and of the accounts in his families, nobody else's. The playerbots fork asks MayUse through TofuFamily.h for every login and every order.
 * Account sharing: two accounts may use all of each other's characters. One asks, the other accepts, and either side can end it.
 * Family: everyone in it may use everyone's characters. An account can be in several, and members of one share nothing with those of another. Only the founder invites and removes accounts and renames the family, and nobody is in one without having accepted, except when a GM adds an account.
 * Whoever is asked gets a chat line and, with TofuBot, a popup, at once or 10 s after the next login. A bot can never answer. Asking opens the asker's own account too, so nothing asks by itself: a player who tries to add someone else's character is only told how, and TofuBot offers it (Suggest).
 * GM accounts are in no family and share with nobody: a GM may add anyone, and a GM's characters are nobody's bots.
 * Login names are never shown. An account shows as Guild Wealth shows it: the first and last character of its name, or its initial and number when it is in TofuBotsAdjustments.Family.ShortAccounts (ShortName).
 *
 * TofuBot's window asks with ".family window" on the core's addon command channel; the answers are hidden addon whispers with the prefix TofuFamily (SendWindow). In commands "#<account id>" stands for an account the window lists.
 *
 * Threads: the commands, the login hook, and WorldScript::OnUpdate run on the world thread, and so do the callbacks of the window's queries. MayUse is called from map threads, so the families and shares have a lock.
 */

#include "BotFamily.h"

#include "AccountMgr.h"
#include "AccountScript.h"
#include "AsyncCallbackProcessor.h"
#include "CharacterCache.h"
#include "Chat.h"
#include "CommandScript.h"
#include "Config.h"
#include "DatabaseEnv.h"
#include "GameTime.h"
#include "Group.h"
#include "Log.h"
#include "ObjectAccessor.h"
#include "ObjectMgr.h"
#include "Player.h"
#include "StringConvert.h"
#include "Tokenize.h"
#include "PlayerScript.h"
#include "QueryCallback.h"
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
#include <ctime>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <shared_mutex>
#include <unordered_map>
#include <utility>

using namespace Acore::ChatCommands;

namespace
{
    char const* const ADDON_PREFIX = "TofuFamily";
    constexpr uint32 REQUEST_SECONDS = 7 * DAY;
    constexpr uint32 DECLINED_SECONDS = DAY;
    constexpr uint32 LOGIN_DELAY_MS = 10 * IN_MILLISECONDS; // the client's addons are loaded by then
    constexpr uint32 CHECK_MS = 250;
    constexpr uint32 PURGE_SECONDS = HOUR;
    constexpr std::size_t MAX_OPEN_REQUESTS = 10;
    constexpr std::size_t MAX_FOUNDED = 20;
    constexpr std::size_t MAX_NAME = 32;
    constexpr std::size_t MAX_SHARES = 50;
    constexpr std::size_t MAX_LISTED = 5;
    constexpr std::size_t ADDON_MAX = 240;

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
        uint32 family = 0; // 0: account sharing
        uint32 created = 0;
        bool declined = false;
    };

    std::map<uint32, Family> families; // written on the world thread under familyLock
    std::map<std::pair<uint32, uint32>, uint32> shares; // two accounts, the lower ID first, with the Unix time it began; written as families
    std::shared_mutex familyLock;
    std::map<std::pair<uint32, uint32>, Request> requests; // by asking and asked account
    std::set<std::pair<uint32, uint32>> blocks;            // account, whom it blocked
    std::unordered_map<ObjectGuid, uint32> greetings;      // players who logged in, with the ms left until their requests are shown
    std::unordered_set<ObjectGuid> windows;                // players whose TofuBot window is sent at the next check

    QueryCallbackProcessor queries;                        // of the window

    // What others see of an account.
    struct Account
    {
        std::string label; // its short name
        ObjectGuid main;   // its highest character
        std::string name;  // that character's name
    };

    std::pair<uint32, uint32> PairOf(uint32 a, uint32 b) { return { std::min(a, b), std::max(a, b) }; }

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

    std::string Lower(std::string text)
    {
        std::transform(text.begin(), text.end(), text.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        return text;
    }

    // Parts of login names whose accounts show as initial and number, in lower case.
    std::vector<std::string> ShortAccounts()
    {
        std::string list = Lower(sConfigMgr->GetOption<std::string>("TofuBotsAdjustments.Family.ShortAccounts", "", false));
        std::erase_if(list, [](unsigned char c) { return c == ' ' || c == '\t' || c == '"'; });
        std::vector<std::string> parts;
        for (std::string_view part : Acore::Tokenize(list, ',', false))
            parts.emplace_back(part);
        return parts;
    }

    // All that anyone may see of a login name, as in Guild Wealth (mod-tofu-exchange, DisplayAccount).
    std::string ShortName(std::string const& login, std::vector<std::string> const& parts)
    {
        if (login.empty())
            return "?";
        std::string const lower = Lower(login);
        if (std::any_of(parts.begin(), parts.end(), [&](std::string const& part) { return lower.find(part) != std::string::npos; }))
        {
            std::size_t digits = login.size();
            while (digits > 1 && std::isdigit(static_cast<unsigned char>(login[digits - 1])))
                --digits;
            return login.substr(0, 1) + login.substr(digits);
        }
        return login.size() <= 3 ? login.substr(0, 1) : login.substr(0, 1) + login.back();
    }

    std::string IdList(std::set<uint32> const& accounts)
    {
        std::string ids;
        for (uint32 account : accounts)
            ids += (ids.empty() ? "" : ",") + std::to_string(account);
        return ids;
    }

    // Two small queries by key for all of them together.
    std::unordered_map<uint32, Account> Describe(std::set<uint32> const& accounts)
    {
        std::unordered_map<uint32, Account> described;
        if (accounts.empty())
            return described;
        std::string const ids = IdList(accounts);
        for (uint32 account : accounts)
            described[account].label = "?";
        if (QueryResult result = CharacterDatabase.Query("SELECT account, guid, name FROM characters WHERE account IN ({}) AND deleteDate IS NULL ORDER BY level DESC, guid", ids))
            do
            {
                Field* fields = result->Fetch();
                Account& account = described[fields[0].Get<uint32>()];
                if (account.main)
                    continue;
                account.main = ObjectGuid::Create<HighGuid::Player>(fields[1].Get<uint32>());
                account.name = fields[2].Get<std::string>();
            } while (result->NextRow());
        std::vector<std::string> const parts = ShortAccounts();
        if (QueryResult result = LoginDatabase.Query("SELECT id, username FROM account WHERE id IN ({})", ids))
            do
                described[result->Fetch()[0].Get<uint32>()].label = ShortName(result->Fetch()[1].Get<std::string>(), parts);
            while (result->NextRow());
        return described;
    }

    // "Brakka (C2)": its highest character, because two accounts can have the same short name.
    std::string FullLabel(Account const& account)
    {
        return account.name.empty() ? "account " + account.label : account.name + " (" + account.label + ")";
    }

    std::string LabelOf(uint32 account)
    {
        return FullLabel(Describe({ account })[account]);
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
        std::set<uint32> accounts;
        for (Member const& member : family.members)
            if (member.account != without)
                accounts.insert(member.account);
        auto const described = Describe(accounts);
        std::vector<std::string> names;
        std::size_t more = 0;
        for (Member const& member : family.members)
        {
            if (member.account == without)
                continue;
            if (names.size() < MAX_LISTED)
                names.push_back(FullLabel(described.at(member.account)));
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

    // ---- TofuBot's window

    // The window of whoever plays on this account shows the change, when it is open.
    void Changed(uint32 account)
    {
        if (Player* player = PersonOn(account))
            SendAddon(player, "CH");
    }

    void Changed(Family const& family)
    {
        for (Member const& member : family.members)
            Changed(member.account);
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

    // Requests name the family by its ID, so open ones stay good.
    void Rename(Family& family, std::string name)
    {
        CharacterDatabase.Execute("UPDATE tofubots_family SET name = '{}' WHERE id = {}", name, family.id);
        std::unique_lock<std::shared_mutex> const lock(familyLock);
        family.name = std::move(name);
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

    // Takes an account out. The longest member follows a founder, and the family ends with its last one.
    void RemoveMember(Family& family, uint32 account)
    {
        if (family.members.size() <= 1)
            return Disband(family.id);
        CharacterDatabase.Execute("DELETE FROM tofubots_family_member WHERE family = {} AND account = {}", family.id, account);
        std::unique_lock<std::shared_mutex> const lock(familyLock);
        std::erase_if(family.members, [&](Member const& member) { return member.account == account; });
        if (family.founder == account)
        {
            family.founder = family.members.front().account;
            CharacterDatabase.Execute("UPDATE tofubots_family SET founder = {} WHERE id = {}", family.founder, family.id);
        }
    }

    void AddShare(uint32 a, uint32 b)
    {
        auto const key = PairOf(a, b);
        CharacterDatabase.Execute("REPLACE INTO tofubots_account_share (low, high, since) VALUES ({}, {}, {})", key.first, key.second, Now());
        LOG_INFO("module", "TofuBotsAdjustments: accounts {} and {} share their characters.", key.first, key.second);
        std::unique_lock<std::shared_mutex> const lock(familyLock);
        shares[key] = Now();
    }

    void DropShare(uint32 a, uint32 b)
    {
        auto const key = PairOf(a, b);
        CharacterDatabase.Execute("DELETE FROM tofubots_account_share WHERE low = {} AND high = {}", key.first, key.second);
        LOG_INFO("module", "TofuBotsAdjustments: accounts {} and {} no longer share their characters.", key.first, key.second);
        std::unique_lock<std::shared_mutex> const lock(familyLock);
        shares.erase(key);
    }

    bool SharesWithMost(uint32 account)
    {
        return std::count_if(shares.begin(), shares.end(), [&](auto const& entry) { return entry.first.first == account || entry.first.second == account; }) >= static_cast<std::ptrdiff_t>(MAX_SHARES);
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

    // What a request asks for. The popup sends it back, so a yes never counts for another request than the one that was read.
    std::string TokenOf(Request const& request)
    {
        return std::to_string(request.created) + "-" + std::to_string(request.family);
    }

    // <asker>^<his account ID>^<its short name>^<character asked for>^<family, empty for account sharing>^<its members>^<token>, or nothing when it is no longer good.
    std::string WireOf(Request const& request)
    {
        std::string const asker = NameOf(request.asker);
        std::string const character = NameOf(request.character);
        auto const family = families.find(request.family);
        if (asker.empty() || character.empty() || (request.family && family == families.end()))
            return "";
        return asker + "^" + std::to_string(request.from) + "^" + Describe({ request.from })[request.from].label + "^" + character + "^" + (request.family ? family->second.name + "^" + MemberNames(family->second) : "^") + "^" + TokenOf(request);
    }

    // The popup of TofuBot and chat lines for anyone without it.
    void Show(Player* player, Request const& request)
    {
        std::string const wire = WireOf(request);
        if (wire.empty())
            return;
        std::string const asker = NameOf(request.asker);
        if (request.family)
        {
            Family const& family = families.at(request.family);
            Tell(player, asker + " (" + Describe({ request.from })[request.from].label + ") invites your account into the family " + family.name + ", with " + MemberNames(family) + ". Everyone in a family can play all of each other's characters as bots, and use, sell, or destroy what they carry. " + asker + " can invite more accounts later. You can leave at any time.");
        }
        else
            Tell(player, asker + " (" + Describe({ request.from })[request.from].label + ") asks your account for account sharing. If you accept, you can each play all characters of the other's account as bots, and use, sell, or destroy what they carry. Either of you can end it at any time.");
        Tell(player, "Type .family accept " + asker + ", .family decline " + asker + ", or .family block " + asker + ".");
        SendAddon(player, "RQ" + wire);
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
        Tell(player, "There is no request from " + asker + ".");
        return nullptr;
    }

    void Accept(Player* player, Request const request)
    {
        DropRequest(request.from, request.to);
        std::string const asker = NameOf(request.asker);
        SendAddon(player, "RX" + asker);
        auto const it = families.find(request.family);
        bool const lost = request.family && (it == families.end() || it->second.founder != request.from);
        if (asker.empty() || lost || IsGameMaster(request.from) || IsGameMaster(request.to))
            return Tell(player, "That request is no longer good.");
        if (!request.family)
        {
            if (SharesWithMost(request.from) || SharesWithMost(request.to))
                return Tell(player, "One of you shares with " + std::to_string(MAX_SHARES) + " accounts, which is the most.");
            AddShare(request.from, request.to);
            // Both may have asked.
            if (auto const back = requests.find({ request.to, request.from }); back != requests.end() && !back->second.family)
                DropRequest(request.to, request.from);
            Tell(player, "You and " + LabelOf(request.from) + " now share accounts: you can bring each other's characters along as bots. End it with .share stop " + asker + ".");
            Tell(PersonOn(request.from), player->GetName() + " said yes. You now share accounts and can bring each other's characters along as bots.");
        }
        else if (IsMember(it->second, request.to))
            Tell(player, "You are already in " + it->second.name + ".");
        else
        {
            Family& family = it->second;
            AddMember(family, { request.to, player->GetGUID() });
            LOG_INFO("module", "TofuBotsAdjustments: account {} joined family {} ({}), asked by account {}.", request.to, family.id, family.name, request.from);
            Tell(player, "You are now in the family " + family.name + ", with " + MemberNames(family, request.to) + ".");
            TellFamily(family, player->GetName() + " joined your family " + family.name + ". You can now bring each other's characters along as bots.", request.to);
            Changed(family);
        }
        Changed(request.from);
        Changed(request.to);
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

    // Bots, class bots, and GMs are in no family and share with nobody. One answer for all of them, so nobody learns who is a GM or a bot.
    bool IsPlayerAccount(uint32 account)
    {
        return account && !sPlayerbotAIConfig.IsInRandomAccountList(account) && !sRandomPlayerbotMgr.IsAddClassAccount(account) && !IsGameMaster(account);
    }

    // The accounts he shares with or is in a family with, and his own. For a GM those of every share and family.
    std::set<uint32> ConnectedWith(Player* player)
    {
        uint32 const own = player->GetSession()->GetAccountId();
        bool const gm = player->GetSession()->GetSecurity() >= SEC_GAMEMASTER;
        std::set<uint32> accounts{ own };
        for (auto const& [id, family] : families)
            if (gm || IsMember(family, own))
                for (Member const& member : family.members)
                    accounts.insert(member.account);
        for (auto const& [key, since] : shares)
            if (gm || key.first == own || key.second == own)
                accounts.insert({ key.first, key.second });
        return accounts;
    }

    // The account of a character, or the account the window named with "#<id>": then the character is its highest one.
    uint32 AccountOfCharacter(Player* player, std::string& name, ObjectGuid& guid)
    {
        if (name.starts_with('#'))
        {
            uint32 const id = Acore::StringTo<uint32>(std::string_view(name).substr(1)).value_or(0);
            Account const account = id ? Describe({ id })[id] : Account();
            if (!id || (!ConnectedWith(player).contains(id) && (!account.main || !IsPlayerAccount(id))))
            {
                Tell(player, "That account is no longer on your list.");
                return 0;
            }
            guid = account.main;
            name = account.name.empty() ? "account " + account.label : account.name;
            return id;
        }
        guid = normalizePlayerName(name) ? sCharacterCache->GetCharacterGuidByName(name) : ObjectGuid::Empty;
        uint32 const account = guid ? sCharacterCache->GetCharacterAccountIdByGuid(guid) : 0;
        if (!account)
            Tell(player, "There is no character called " + name + ".");
        return account;
    }

    void Load()
    {
        std::unique_lock<std::shared_mutex> const lock(familyLock);
        if (QueryResult result = CharacterDatabase.Query("SELECT low, high, since FROM tofubots_account_share"))
            do
                shares[{ result->Fetch()[0].Get<uint32>(), result->Fetch()[1].Get<uint32>() }] = result->Fetch()[2].Get<uint32>();
            while (result->NextRow());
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

    // Whether he may ask this account now. False, and said so, when not.
    bool MayAsk(Player* player, uint32 to, std::string const& name)
    {
        uint32 const from = player->GetSession()->GetAccountId();
        PurgeRequests();
        if (auto const it = requests.find({ from, to }); it != requests.end())
        {
            if (!it->second.declined)
                Tell(player, "You have already asked " + name + "'s player. The request is open for 7 days; take it back with .family cancel " + name + ".");
            else
            {
                uint32 const hours = (it->second.created + DECLINED_SECONDS - Now() + HOUR - 1) / HOUR;
                Tell(player, name + "'s player said no. You can ask again in " + std::to_string(hours) + (hours == 1 ? " hour." : " hours."));
            }
            return false;
        }
        if (std::count_if(requests.begin(), requests.end(), [&](auto const& entry) { return entry.second.from == from && !entry.second.declined; }) >= static_cast<std::ptrdiff_t>(MAX_OPEN_REQUESTS))
        {
            Tell(player, "You have " + std::to_string(MAX_OPEN_REQUESTS) + " open requests. Wait for an answer first.");
            return false;
        }
        return true;
    }

    // Saves a new request and shows it to whoever plays on the asked account. False when one may not be made now.
    bool Send(Player* player, uint32 to, ObjectGuid character, uint32 family)
    {
        if (!MayAsk(player, to, NameOf(character)))
            return false;
        uint32 const from = player->GetSession()->GetAccountId();
        Request request;
        request.from = from;
        request.to = to;
        request.asker = player->GetGUID();
        request.character = character;
        request.family = family;
        request.created = Now();
        SaveRequest(request);
        Changed(from);
        // A blocked player gets the same answer as everyone else.
        if (!blocks.contains({ to, from }))
            if (Player* asked = PersonOn(to))
            {
                Show(asked, request);
                Changed(to);
            }
        return true;
    }

    void SendPacked(Player* player, std::string const& kind, std::vector<std::string> const& entries)
    {
        std::string body;
        for (std::string const& entry : entries)
        {
            if (!body.empty() && body.size() + entry.size() + 1 > ADDON_MAX)
            {
                SendAddon(player, body);
                body.clear();
            }
            body += (body.empty() ? kind : std::string("~")) + entry;
        }
        if (!body.empty())
            SendAddon(player, body);
    }

    std::string DayOf(uint32 time)
    {
        std::time_t const when = time;
        std::tm const day = Acore::Time::TimeBreakdown(when);
        char text[32];
        std::strftime(text, sizeof(text), "%d %b %Y", &day);
        return text;
    }

    // An account in the window, with its characters, the highest first.
    struct Listed
    {
        std::string label;
        std::vector<std::string> characters; // <name>^<class>^<level>
    };

    // Everything TofuBot's window shows; the fields are listed in Family.lua. A GM gets every family and every share.
    void SendWindow(Player* player, std::map<uint32, Listed> const& listed)
    {
        uint32 const own = player->GetSession()->GetAccountId();
        bool const gm = player->GetSession()->GetSecurity() >= SEC_GAMEMASTER;
        PurgeRequests();
        std::set<uint32> const connected = ConnectedWith(player);
        std::vector<std::string> accountRows, characterRows, familyRows, memberRows, shareRows, incoming, outgoing;
        for (auto const& [id, account] : listed)
        {
            if (account.characters.empty() && !connected.contains(id))
                continue;
            accountRows.push_back(std::to_string(id) + "^" + account.label);
            for (std::string const& character : account.characters)
                characterRows.push_back(std::to_string(id) + "^" + character);
        }
        for (auto const& [id, family] : families)
        {
            if (!gm && !IsMember(family, own))
                continue;
            familyRows.push_back(std::to_string(id) + "^" + family.name + "^" + std::to_string(family.founder));
            for (Member const& member : family.members)
                memberRows.push_back(std::to_string(id) + "^" + std::to_string(member.account) + "^" + NameOf(member.face));
        }
        for (auto const& [key, since] : shares)
            if (gm || key.first == own || key.second == own)
                shareRows.push_back(std::to_string(key.first) + "^" + std::to_string(key.second) + "^" + DayOf(since));
        for (auto const& [key, request] : requests)
        {
            if (request.declined)
                continue;
            if (request.to == own && !blocks.contains({ own, request.from }))
            {
                if (std::string const wire = WireOf(request); !wire.empty())
                    incoming.push_back(wire);
            }
            else if (request.from == own)
                outgoing.push_back(std::to_string(request.to) + "^" + NameOf(request.character) + "^" + std::to_string(request.family));
        }
        auto const self = listed.find(own);
        SendAddon(player, "WB" + std::to_string(own) + "^" + (self == listed.end() ? "?" : self->second.label) + "^" + (gm ? "1" : "0"));
        SendPacked(player, "WA", accountRows);
        SendPacked(player, "WC", characterRows);
        SendPacked(player, "WF", familyRows);
        SendPacked(player, "WM", memberRows);
        SendPacked(player, "WS", shareRows);
        SendPacked(player, "WI", incoming);
        SendPacked(player, "WO", outgoing);
        SendAddon(player, "WE");
    }

    // Reads every player account and its characters, without bots and GMs, then sends the window. Asynchronous, because it is every account and not a few by key.
    void StartWindow(Player* player)
    {
        ObjectGuid const guid = player->GetGUID();
        queries.AddCallback(LoginDatabase.AsyncQuery("SELECT a.id, a.username FROM account a WHERE a.username NOT LIKE 'RND%' AND (a.id IN (" + IdList(ConnectedWith(player)) + ") OR NOT EXISTS (SELECT 1 FROM account_access aa WHERE aa.id = a.id AND aa.gmlevel >= " + std::to_string(SEC_GAMEMASTER) + "))")
            .WithCallback([guid](QueryResult result)
            {
                auto listed = std::make_shared<std::map<uint32, Listed>>();
                std::set<uint32> ids;
                std::vector<std::string> const parts = ShortAccounts();
                if (result)
                    do
                    {
                        uint32 const id = result->Fetch()[0].Get<uint32>();
                        if (sPlayerbotAIConfig.IsInRandomAccountList(id) || sRandomPlayerbotMgr.IsAddClassAccount(id))
                            continue;
                        (*listed)[id].label = ShortName(result->Fetch()[1].Get<std::string>(), parts);
                        ids.insert(id);
                    } while (result->NextRow());
                if (ids.empty())
                    return;
                queries.AddCallback(CharacterDatabase.AsyncQuery("SELECT account, name, class, level FROM characters WHERE deleteDate IS NULL AND account IN (" + IdList(ids) + ") ORDER BY level DESC, guid")
                    .WithCallback([guid, listed](QueryResult characters)
                    {
                        if (characters)
                            do
                            {
                                Field* fields = characters->Fetch();
                                (*listed)[fields[0].Get<uint32>()].characters.push_back(fields[1].Get<std::string>() + "^" + std::to_string(fields[2].Get<uint8>()) + "^" + std::to_string(fields[3].Get<uint8>()));
                            } while (characters->NextRow());
                        if (Player* asker = ObjectAccessor::FindPlayer(guid); asker && TofuBots::IsClientPlayer(asker))
                            SendWindow(asker, *listed);
                    }));
            }));
    }

    Player* Asker(ChatHandler* handler)
    {
        Player* player = handler->GetSession() ? handler->GetSession()->GetPlayer() : nullptr;
        return player && TofuBots::IsClientPlayer(player) ? player : nullptr;
    }
}

namespace TofuBots::Family
{
    bool MayUse(uint32 owner, uint32 user)
    {
        if (owner == user)
            return false;
        std::shared_lock<std::shared_mutex> const lock(familyLock);
        return shares.contains(PairOf(owner, user)) || std::any_of(families.begin(), families.end(), [&](auto const& entry) { return IsMember(entry.second, owner) && IsMember(entry.second, user); });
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

    std::unordered_set<uint32> SharedWith(uint32 account)
    {
        std::unordered_set<uint32> accounts;
        for (auto const& [key, since] : shares)
            if (key.first == account || key.second == account)
                accounts.insert(key.first == account ? key.second : key.first);
        return accounts;
    }

    void Suggest(Player* player, ObjectGuid character)
    {
        uint32 const from = player->GetSession()->GetAccountId();
        uint32 const to = sCharacterCache->GetCharacterAccountIdByGuid(character);
        std::string const name = NameOf(character);
        if (name.empty() || from == to || IsGameMaster(from) || !IsPlayerAccount(to))
            return Tell(player, "That character cannot be added.");
        // The other one may have asked already: then the popup's yes accepts that.
        auto const asked = requests.find({ to, from });
        if ((asked == requests.end() || asked->second.declined) && !MayAsk(player, to, name))
            return;
        Tell(player, name + " belongs to another player. Ask for account sharing with .share ask " + name + ". Once they accept, you can each bring all characters of the other's account along.");
        SendAddon(player, "AS" + name + "^" + Describe({ to })[to].label);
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
            { "window", HandleWindow, SEC_PLAYER, Console::No },
            { "create", HandleCreate, SEC_PLAYER, Console::No },
            { "invite", HandleInvite, SEC_PLAYER, Console::No },
            { "cancel", HandleCancel, SEC_PLAYER, Console::No },
            { "accept", HandleAccept, SEC_PLAYER, Console::No },
            { "decline", HandleDecline, SEC_PLAYER, Console::No },
            { "block", HandleBlock, SEC_PLAYER, Console::No },
            { "unblock", HandleUnblock, SEC_PLAYER, Console::No },
            { "leave", HandleLeave, SEC_PLAYER, Console::No },
            { "remove", HandleRemove, SEC_PLAYER, Console::No },
            { "rename", HandleRename, SEC_PLAYER, Console::No },
            { "disband", HandleDisband, SEC_PLAYER, Console::No },
            { "add", HandleAdd, SEC_GAMEMASTER, Console::No },
        };
        // A request is answered the same way whatever it asks for, so those words are in both.
        static ChatCommandTable shareTable =
        {
            { "", HandleList, SEC_PLAYER, Console::No },
            { "list", HandleList, SEC_PLAYER, Console::No },
            { "ask", HandleAsk, SEC_PLAYER, Console::No },
            { "stop", HandleStop, SEC_PLAYER, Console::No },
            { "cancel", HandleCancel, SEC_PLAYER, Console::No },
            { "accept", HandleAccept, SEC_PLAYER, Console::No },
            { "decline", HandleDecline, SEC_PLAYER, Console::No },
            { "block", HandleBlock, SEC_PLAYER, Console::No },
            { "unblock", HandleUnblock, SEC_PLAYER, Console::No },
            { "end", HandleEnd, SEC_GAMEMASTER, Console::No },
        };
        static ChatCommandTable commandTable =
        {
            { "family", familyTable },
            { "share", shareTable },
        };
        return commandTable;
    }

    static bool HandleWindow(ChatHandler* handler)
    {
        if (Player* player = Asker(handler))
            windows.insert(player->GetGUID());
        return true;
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
            std::set<uint32> accounts;
            for (Member const& member : family.members)
                accounts.insert(member.account);
            auto const described = Describe(accounts);
            std::vector<std::string> names;
            for (Member const& member : family.members)
                names.push_back((member.account == account ? "you" : FullLabel(described.at(member.account))) + (member.account == family.founder ? " (founder)" : ""));
            Tell(player, "Family " + family.name + ": " + JoinNames(names) + ".");
        }
        std::set<uint32> sharing;
        for (auto const& [key, since] : shares)
            if (gm || key.first == account || key.second == account)
            {
                sharing.insert(key.first);
                sharing.insert(key.second);
            }
        auto const described = Describe(sharing);
        for (auto const& [key, since] : shares)
        {
            if (!gm && key.first != account && key.second != account)
                continue;
            any = true;
            Tell(player, "Account sharing: " + (key.first == account || key.second == account ? "you and " + FullLabel(described.at(key.first == account ? key.second : key.first)) : FullLabel(described.at(key.first)) + " and " + FullLabel(described.at(key.second))) + ".");
        }
        if (!any)
            Tell(player, "You are in no family and share with nobody. Found a family with .family create <name>, or ask for account sharing with .share ask <character>.");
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
        else if (static_cast<std::size_t>(std::count_if(families.begin(), families.end(), [&](auto const& entry) { return entry.second.founder == account; })) >= MAX_FOUNDED)
            Tell(player, "You have founded " + std::to_string(MAX_FOUNDED) + " families, which is the most.");
        else
        {
            Create(name, { account, player->GetGUID() });
            Tell(player, "You founded the family " + name + ". Invite someone with .family invite <character> " + name + ".");
            Changed(account);
        }
        return true;
    }

    static bool HandleInvite(ChatHandler* handler, std::string name, Tail text)
    {
        Player* player = Asker(handler);
        ::Family* family = player ? OwnFamily(player, text, true) : nullptr;
        ObjectGuid guid;
        uint32 const to = family ? AccountOfCharacter(player, name, guid) : 0;
        if (!to)
            return true;
        if (player->GetSession()->GetSecurity() >= SEC_GAMEMASTER)
            Tell(player, "A GM puts an account in with .family add " + name + " " + family->name + ".");
        else if (IsMember(*family, to))
            Tell(player, name + "'s account is already in " + family->name + ".");
        else if (!guid || !IsPlayerAccount(to))
            Tell(player, "That character's account cannot join.");
        else if (Send(player, to, guid, family->id))
            Tell(player, name + "'s player has been invited into " + family->name + ".");
        return true;
    }

    // Asks the account of a character for account sharing.
    static bool HandleAsk(ChatHandler* handler, std::string name)
    {
        Player* player = Asker(handler);
        ObjectGuid guid;
        uint32 const to = player ? AccountOfCharacter(player, name, guid) : 0;
        if (!to)
            return true;
        uint32 const from = player->GetSession()->GetAccountId();
        auto const asked = requests.find({ to, from });
        if (player->GetSession()->GetSecurity() >= SEC_GAMEMASTER)
            Tell(player, "A GM can add anyone and needs no account sharing.");
        else if (from == to)
            Tell(player, name + " is on your own account.");
        else if (!guid || !IsPlayerAccount(to))
            Tell(player, "You cannot share with that account.");
        else if (shares.contains(PairOf(from, to)))
            Tell(player, "You already share accounts with " + name + "'s player.");
        else if (SharesWithMost(from))
            Tell(player, "You share with " + std::to_string(MAX_SHARES) + " accounts, which is the most.");
        // Both want it.
        else if (asked != requests.end() && !asked->second.declined && !asked->second.family && !blocks.contains({ from, to }))
            Accept(player, asked->second);
        else if (Send(player, to, guid, 0))
            Tell(player, "You asked " + name + "'s player for account sharing. It starts once they accept.");
        return true;
    }

    static bool HandleCancel(ChatHandler* handler, std::string name)
    {
        Player* player = Asker(handler);
        ObjectGuid guid;
        uint32 const to = player ? AccountOfCharacter(player, name, guid) : 0;
        if (!to)
            return true;
        uint32 const from = player->GetSession()->GetAccountId();
        auto const it = requests.find({ from, to });
        if (it == requests.end() || it->second.declined)
        {
            Tell(player, "You have no open request to " + name + "'s player.");
            return true;
        }
        std::string const asker = NameOf(it->second.asker);
        std::string const character = NameOf(it->second.character);
        DropRequest(from, to);
        Tell(player, "You took back your request to the player of " + character + ".");
        if (Player* asked = PersonOn(to))
            SendAddon(asked, "RX" + asker);
        Changed(from);
        Changed(to);
        return true;
    }

    static bool HandleStop(ChatHandler* handler, std::string name)
    {
        Player* player = Asker(handler);
        ObjectGuid guid;
        if (uint32 const other = player ? AccountOfCharacter(player, name, guid) : 0)
            EndShare(player, player->GetSession()->GetAccountId(), other);
        return true;
    }

    static bool HandleEnd(ChatHandler* handler, std::string name, std::string otherName)
    {
        Player* player = Asker(handler);
        ObjectGuid guid;
        uint32 const account = player ? AccountOfCharacter(player, name, guid) : 0;
        if (uint32 const other = account ? AccountOfCharacter(player, otherName, guid) : 0)
            EndShare(player, account, other);
        return true;
    }

    // The popup adds the token of the request it showed.
    static bool HandleAccept(ChatHandler* handler, std::string asker, Optional<std::string> token)
    {
        Player* player = Asker(handler);
        Request* request = player ? FindRequest(player, asker) : nullptr;
        if (!request)
            return true;
        if (token && *token != TokenOf(*request))
        {
            Tell(player, "That request has changed. Read it again before you answer.");
            Show(player, *request);
            return true;
        }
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
        SendAddon(player, "RX" + NameOf(request.asker));
        Tell(player, "You said no to " + NameOf(request.asker) + ".");
        Tell(PersonOn(request.from), NameOf(request.character) + "'s player said no to your request. You can ask again in a day.");
        Changed(request.from);
        Changed(request.to);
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
        if (auto const it = requests.find({ other, account }); it != requests.end())
            SendAddon(player, "RX" + NameOf(it->second.asker));
        Tell(player, "You will get no more requests from the player of " + name + ". They are not told. Undo it with .family unblock " + name + ".");
        Changed(account);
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
        Tell(player, "The player of " + name + " can ask you again.");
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

    // Names can hold spaces but no slash, so a slash stands between the old and the new one.
    static bool HandleRename(ChatHandler* handler, Tail text)
    {
        Player* player = Asker(handler);
        if (!player)
            return true;
        std::string_view const words = text;
        std::size_t const slash = words.find('/');
        if (slash == std::string_view::npos)
        {
            Tell(player, "Type .family rename <family> / <new name>.");
            return true;
        }
        ::Family* family = OwnFamily(player, words.substr(0, slash), true);
        if (!family)
            return true;
        std::string const name = Trim(words.substr(slash + 1));
        ::Family const* taken = FindFamily(name);
        if (!IsValidName(name))
            Tell(player, "A name has up to 32 letters, digits, and spaces.");
        else if (name == family->name)
            Tell(player, "The family is already called " + name + ".");
        else if (taken && taken != family)
            Tell(player, "There is already a family called " + taken->name + ".");
        else
        {
            std::string const old = family->name;
            Rename(*family, name);
            LOG_INFO("module", "TofuBotsAdjustments: family {} renamed from {} to {} by {}.", family->id, old, name, player->GetName());
            TellFamily(*family, "Your family " + old + " is now called " + name + ".", player->GetSession()->GetAccountId());
            Tell(player, "The family " + old + " is now called " + name + ".");
            Changed(*family);
            for (auto const& [pair, request] : requests)
                if (request.family == family->id)
                    Changed(request.to);
            Changed(player->GetSession()->GetAccountId());
        }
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
        std::vector<Member> const members = family->members;
        Disband(family->id);
        TakeBackBots();
        for (Member const& member : members)
            Changed(member.account);
        Changed(player->GetSession()->GetAccountId());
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
        else if (!guid || !IsPlayerAccount(account))
            Tell(player, "Bot and GM accounts are in no family.");
        else
        {
            AddMember(*family, { account, guid });
            LOG_INFO("module", "TofuBotsAdjustments: account {} put into family {} ({}) by GM {}.", account, family->id, family->name, player->GetName());
            Tell(player, name + "'s account is now in " + family->name + ".");
            TellFamily(*family, "A GM put " + name + "'s account into the family " + family->name + ".", 0);
            Changed(*family);
            Changed(player->GetSession()->GetAccountId());
        }
        return true;
    }

private:
    static void EndShare(Player* player, uint32 a, uint32 b)
    {
        if (!shares.contains(PairOf(a, b)))
            return Tell(player, "There is no account sharing to end.");
        uint32 const self = player->GetSession()->GetAccountId();
        DropShare(a, b);
        for (auto const& [account, other] : { std::pair(a, b), std::pair(b, a) })
            Tell(account == self ? player : PersonOn(account), "Your account sharing with " + LabelOf(other) + " has ended.");
        if (self != a && self != b)
            Tell(player, LabelOf(a) + " and " + LabelOf(b) + " no longer share accounts.");
        // Characters he may still use through a family stay.
        TakeBackBots();
        for (uint32 account : std::set<uint32>{ a, b, self })
            Changed(account);
    }

    static void TakeOut(Player* player, ::Family& family, uint32 account, std::string const& others, std::string const& self)
    {
        std::vector<Member> const members = family.members;
        TellFamily(family, others, player->GetSession()->GetAccountId());
        Tell(player, self);
        LOG_INFO("module", "TofuBotsAdjustments: account {} left family {} ({}), by {}.", account, family.id, family.name, player->GetName());
        RemoveMember(family, account);
        TakeBackBots();
        for (Member const& member : members)
            Changed(member.account);
        Changed(player->GetSession()->GetAccountId());
    }
};

class TofuBotFamily_WorldScript : public WorldScript
{
public:
    TofuBotFamily_WorldScript() : WorldScript("TofuBotFamily_WorldScript", { WORLDHOOK_ON_STARTUP, WORLDHOOK_ON_UPDATE }) {}

    void OnStartup() override
    {
        Load();
        LOG_INFO("module", "TofuBotsAdjustments: loaded {} famil{}, {} account share(s), and {} open or refused request(s).", families.size(), families.size() == 1 ? "y" : "ies", shares.size(), requests.size());
    }

    void OnUpdate(uint32 diff) override
    {
        queries.ProcessReadyCallbacks();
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
        for (ObjectGuid guid : std::exchange(windows, {}))
            if (Player* player = ObjectAccessor::FindPlayer(guid); player && TofuBots::IsClientPlayer(player))
                StartWindow(player);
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
        {
            std::unique_lock<std::shared_mutex> const lock(familyLock);
            std::erase_if(shares, [&](auto const& entry) { return entry.first.first == account || entry.first.second == account; });
        }
        CharacterDatabase.Execute("DELETE FROM tofubots_account_share WHERE low = {} OR high = {}", account, account);
        std::erase_if(requests, [&](auto const& entry) { return entry.second.from == account || entry.second.to == account; });
        std::erase_if(blocks, [&](auto const& entry) { return entry.first == account || entry.second == account; });
        CharacterDatabase.Execute("DELETE FROM tofubots_family_request WHERE from_account = {} OR to_account = {}", account, account);
        CharacterDatabase.Execute("DELETE FROM tofubots_family_block WHERE account = {} OR blocked = {}", account, account);
    }
};

void AddSC_tofubots_family()
{
    TofuFamily::SetShareCheck(TofuBots::Family::MayUse);
    TofuFamily::SetRefusedHandler([](Player* player, ObjectGuid character)
    {
        TofuBots::Family::Suggest(player, character);
        return true;
    });
    new TofuBotFamily_CommandScript();
    new TofuBotFamily_WorldScript();
    new TofuBotFamily_PlayerScript();
    new TofuBotFamily_AccountScript();
}
