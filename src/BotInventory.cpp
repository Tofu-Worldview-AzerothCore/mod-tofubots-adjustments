/*
 * mod-tofubots-adjustments (Tofu Worldview): the server side of TofuBot's Manage Inventory window: one own bot's worn gear, bags, and bank, and what the player does with them there. No conf keys.
 *
 * What the player equips by hand is put on whether or not it is an upgrade (TofuBotItems::OrderedEquip lifts the rule that bots leave unbound bind on equip gear in their bags), in this window and in chat ("e [item]", outfits: EquipByChat). Moving within and between bags and bank works anywhere: "move" to the first place that fits, "place" to one bag or one slot of it, where stacks merge and other items swap places as in the client (Player::SwapItem). A mark is kept per stack as toggle "<sell|trade|deposit> <item GUID>" (BotToggles.h) with the item's entry as its value, one at most; it goes when the item leaves the bot. mod-autonomous-altbots sells what is marked to sell at the next Sell and Restock and deposits what is marked to deposit at the next guild bank visit. What is marked to trade goes to the player when he closes the window (HandOver): the core's own trade steps, without the trade window, from anywhere. Marks of items that are gone are purged at startup (BotToggles.cpp).
 * An item that is used on another item (a fishing line, a sharpening stone, a key) waits in the window for its target ("targets", then "apply"); the bot then uses it through the client's handler, standing still until the cast is over (BotOrderedCast.h).
 *
 * Requests on the core's addon command channel, as the other windows: ".tofubag open <bot>", ".tofubag close [give]" (give: hand over what is marked to trade), and ".tofubag item <verb> <bot> <item GUID> [argument]" with the verbs equip [slot], takeoff, use, move <bags|bank>, place <where>, mark <sell|trade|deposit|off>, targets, apply <target GUID>[.yes] (yes: the player agreed to what A asks), and destroy. Where: <b|k><container>, the first free slot of that bag, or <b|k><container>.<slot>, that slot (from 0); b bags, k bank; the containers are those of C below. Items are named by GUID, so nothing happens to another item when the bags changed meanwhile.
 * Answers are hidden addon whispers with the prefix TofuBag:
 *   B<bot>^<level>^<class>^<copper>^<bag slots>^<bank slots>   a new state begins
 *   C<container>~<container>...   container: <b|k><container>,<entry>,<slots>   in the order the items' index runs through them; container: the bag's own slot, or 255 for the backpack and the bank's own slots (entry 0); a bag slot with no bag in it has entry 0 and 0 slots (in the bank only slots that are bought)
 *   I<item>~<item>...   item: <g|b|k><index>,<GUID>,<entry>,<count>,<flags>[,<enchant>,<gem>,<gem>,<gem>,<random property>,<suffix factor>]   g worn (index: equipment slot), b bags, k bank (index: from 0 through all containers in order); flags: Flag below
 *   E   the state is complete
 *   S<text>   what the last request did, or why it did not
 *   T<item GUID>~<GUID>~<GUID>...   the items this item can be used on, in as many messages as it takes
 *   A<item GUID>^<target GUID>^<r|b|rb>   apply waits for a yes: it replaces an enchantment (r), or binds the target (b)
 *   X<text>   the bot is not the player's to manage any more
 * While a window is open the state is built once a second and sent when it differs from the last one sent. Everything here runs on the world thread, outside the map updates (chat is a thread-unsafe opcode).
 */

#include "Bag.h"
#include "Chat.h"
#include "CommandScript.h"
#include "Item.h"
#include "ItemPackets.h"
#include "Log.h"
#include "ObjectAccessor.h"
#include "ObjectMgr.h"
#include "Player.h"
#include "ScriptMgr.h"
#include "Spell.h"
#include "SpellHistory.h"
#include "SpellInfo.h"
#include "SpellMgr.h"
#include "Timer.h"
#include "WorldPacket.h"
#include "WorldSession.h"

#include "BotAutoBehaviors.h"
#include "BotContainers.h"
#include "BotOrderedCast.h"
#include "BotRiding.h"
#include "BotToggles.h"
#include "ChatHelper.h"
#include "Event.h"
#include "PlayerbotAIConfig.h"
#include "Playerbots.h"
#include "TofuBotItems.h"
#include "TofuBotReport.h"
#include "TofuReception.h"
#include "TofuBotsCommon.h"

#include <algorithm>
#include <charconv>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

using namespace Acore::ChatCommands;

namespace
{
    char const* const ADDON_PREFIX = "TofuBag";
    constexpr std::size_t ADDON_MAX = 240;
    char const* const NOT_YOURS = "Only on characters of your own or a linked account.";
    char const* const NOT_CLASS_BOTS = "Not on a class bot. This only works on altbots.";
    constexpr uint32 CHECK_MS = 1000;
    constexpr uint32 MISSING_MS = 15000; // a bot in a loading screen is not in the world for a while

    using TofuBotItems::Mark;

    enum Flag : uint32
    {
        FLAG_MARKED = 1,      // marked for sale
        FLAG_CANNOT_WEAR = 2, // gear the bot cannot wear
        FLAG_GEAR = 4,        // can be put on by someone (ammo and bags included)
        FLAG_OPENS = 8,       // a container it can open now
        FLAG_USE = 16,        // has a use
        FLAG_LOCKED = 32,     // a locked container
        FLAG_BINDS = 64,      // putting it on binds it
        FLAG_NO_SALE = 128,   // cannot be marked for sale
        FLAG_TARGET = 256,    // is used on another item
        FLAG_TRADE = 512,     // marked for the player
        FLAG_DEPOSIT = 1024,  // marked for the guild bank
        FLAG_NO_TRADE = 2048, // cannot be marked for the player
        FLAG_NO_DEPOSIT = 4096 // cannot be marked for the guild bank
    };

    struct Watch
    {
        ObjectGuid bot;
        std::string name;
        std::string sent;
        uint32 checkedMs = 0;
        uint32 seenMs = 0;
    };
    std::unordered_map<ObjectGuid, Watch> watches; // player -> the bot his window shows

    void Send(Player* player, std::string const& body)
    {
        if (!player->GetSession() || player->GetSession()->IsSocketClosed())
            return;
        WorldPacket data;
        ChatHandler::BuildChatPacket(data, CHAT_MSG_WHISPER, LANG_ADDON, player, player, std::string(ADDON_PREFIX) + "\t" + body);
        player->GetSession()->SendPacket(&data);
    }

    // A bot that uses an item on another one now. The cast runs on its map's thread, and a command of the master there may call it off.
    struct Applying
    {
        ObjectGuid player;
        std::string what; // "<item> on <target>"
        uint32 sinceMs = 0;
    };
    std::mutex applyLock;
    std::unordered_map<ObjectGuid, Applying> applying; // by bot

    // ---------------------------------------------------------------- marks

    std::string MarkToggle(Item* item, Mark mark)
    {
        char const* const word = mark == Mark::Sell ? "sell " : mark == Mark::Trade ? "trade " : "deposit ";
        return word + std::to_string(item->GetGUID().GetCounter());
    }

    bool HasMark(Player* bot, Item* item, Mark mark)
    {
        return TofuBots::Toggles::GetValue(bot->GetGUID().GetCounter(), MarkToggle(item, mark)) == std::to_string(item->GetEntry());
    }

    void ClearMarks(Player* bot, Item* item)
    {
        uint32 const guidLow = bot->GetGUID().GetCounter();
        for (Mark const mark : { Mark::Sell, Mark::Trade, Mark::Deposit })
            if (std::string const toggle = MarkToggle(item, mark); TofuBots::Toggles::IsOn(guidLow, toggle))
                TofuBots::Toggles::Set(guidLow, toggle, false);
    }

    // Why an item cannot be sold, as the end of a sentence, or empty.
    std::string NoSaleReason(Item* item)
    {
        ItemTemplate const* proto = item->GetTemplate();
        if (proto->Class == ITEM_CLASS_QUEST)
            return "quest items cannot be sold.";
        if (!proto->SellPrice)
            return "no vendor buys it.";
        if (TofuAutonomousAlt::IsKeptItem(proto->ItemId))
            return "bots always keep it.";
        return "";
    }

    // Why a bot cannot give an item to the player, or empty. The rules of a trade.
    std::string NoTradeReason(Player* player, Player* bot, Item* item)
    {
        if (TofuAutonomousAlt::IsHeldItem(bot, item))
            return "it is only put away for now.";
        if (item->IsNotEmptyBag())
            return "the bag is not empty.";
        if (item->IsBindedNotWith(player))
            return "it is bound.";
        if (!item->CanBeTraded(false, true))
            return "it cannot be traded.";
        return "";
    }

    // Why an item cannot go into the guild bank, or empty.
    std::string NoDepositReason(Player* bot, Item* item)
    {
        if (TofuAutonomousAlt::IsKeptItem(item->GetEntry()))
            return "bots always keep it.";
        if (TofuAutonomousAlt::IsHeldItem(bot, item))
            return "it is only put away for now.";
        if (item->IsNotEmptyBag())
            return "the bag is not empty.";
        if (item->IsSoulBound())
            return "it is bound.";
        if (item->GetTemplate()->Duration || item->IsConjuredConsumable())
            return "it does not last.";
        if (!item->CanBeTraded())
            return "it cannot be traded.";
        return "";
    }

    // ---------------------------------------------------------------- items used on items

    // The spell of an item that is used on another item, or null. A quest key opens something in the world, so it does not count.
    SpellInfo const* TargetSpell(Item* item)
    {
        ItemTemplate const* proto = item->GetTemplate();
        if (proto->InventoryType != INVTYPE_NON_EQUIP || proto->StartQuest)
            return nullptr;
        SpellInfo const* spell = sSpellMgr->GetSpellInfo(TofuBots::Containers::UseSpell(item));
        if (!spell)
            return nullptr;
        if (spell->GetExplicitTargetMask() & TARGET_FLAG_ITEM)
            return spell;
        if ((spell->GetExplicitTargetMask() & TARGET_FLAG_GAMEOBJECT_ITEM) && proto->Class != ITEM_CLASS_QUEST && spell->HasEffect(SPELL_EFFECT_OPEN_LOCK))
            return spell;
        return nullptr;
    }

    // Whether the kind of item is right. Level, skill, and the like are the core's to check when it is used.
    bool Fits(SpellInfo const* spell, Item* item, Item* target)
    {
        if (target == item || target->IsInTrade() || Player::IsBankPos(target->GetPos()) || Player::IsBagPos(target->GetPos()))
            return false;
        ItemTemplate const* proto = target->GetTemplate();
        if (spell->HasEffect(SPELL_EFFECT_OPEN_LOCK))
            return proto->LockID && target->IsLocked();
        if ((spell->HasEffect(SPELL_EFFECT_ENCHANT_ITEM) || spell->HasEffect(SPELL_EFFECT_ENCHANT_ITEM_TEMPORARY) || spell->HasEffect(SPELL_EFFECT_ENCHANT_ITEM_PRISMATIC)) && proto->Class != ITEM_CLASS_WEAPON && proto->Class != ITEM_CLASS_ARMOR)
            return false;
        return target->IsFitToSpellRequirements(spell);
    }

    // What the client asks before an enchantment: "r" it replaces another one, "b" it binds the item.
    std::string NeedsYes(SpellInfo const* spell, Item* target)
    {
        bool replaces = false;
        bool binds = false;
        for (SpellEffectInfo const& effect : spell->GetEffects())
        {
            EnchantmentSlot slot = PERM_ENCHANTMENT_SLOT;
            if (effect.Effect == SPELL_EFFECT_ENCHANT_ITEM_TEMPORARY)
                slot = TEMP_ENCHANTMENT_SLOT;
            else if (effect.Effect == SPELL_EFFECT_ENCHANT_ITEM_PRISMATIC)
                slot = PRISMATIC_ENCHANTMENT_SLOT;
            else if (effect.Effect != SPELL_EFFECT_ENCHANT_ITEM)
                continue;
            uint32 const now = target->GetEnchantmentId(slot);
            uint32 const then = static_cast<uint32>(effect.MiscValue);
            replaces = replaces || (now && now != then);
            SpellItemEnchantmentEntry const* entry = sSpellItemEnchantmentStore.LookupEntry(then);
            binds = binds || target->IsBOPTradable() || (entry && (entry->slot & ENCHANTMENT_CAN_SOULBOUND) && !target->IsSoulBound());
        }
        return std::string(replaces ? "r" : "") + (binds ? "b" : "");
    }

    std::string CastErrorText(SpellCastResult result)
    {
        switch (result)
        {
            case SPELL_FAILED_NOT_READY:
                return "It is not ready yet.";
            case SPELL_FAILED_LOWLEVEL:
                return "The target's level is too low for that.";
            case SPELL_FAILED_HIGHLEVEL:
                return "The target's level is too high for that.";
            case SPELL_FAILED_LOW_CASTLEVEL:
            case SPELL_FAILED_MIN_SKILL:
                return "Its skill is too low for that.";
            case SPELL_FAILED_EQUIPPED_ITEM_CLASS:
            case SPELL_FAILED_BAD_TARGETS:
            case SPELL_FAILED_ON_USE_ENCHANT:
                return "That does not work on this item.";
            case SPELL_FAILED_MAX_SOCKETS:
                return "It cannot take another socket.";
            case SPELL_FAILED_ALREADY_OPEN:
                return "It is open already.";
            case SPELL_FAILED_AFFECTING_COMBAT:
                return "Not in combat.";
            case SPELL_FAILED_NOT_SHAPESHIFT:
                return "Not in this form.";
            case SPELL_FAILED_REAGENTS:
                return "It lacks what that needs.";
            case SPELL_FAILED_STUNNED:
            case SPELL_FAILED_SILENCED:
            case SPELL_FAILED_CONFUSED:
            case SPELL_FAILED_FLEEING:
                return "It has no control of itself.";
            default:
                return "It cannot do that right now (error " + std::to_string(static_cast<uint32>(result)) + ").";
        }
    }

    // ---------------------------------------------------------------- the state

    bool IsWorn(Item* item) { return Player::IsEquipmentPos(item->GetPos()); }

    uint32 FlagsOf(Player* player, Player* bot, Item* item)
    {
        ItemTemplate const* proto = item->GetTemplate();
        uint32 flags = 0;
        if (HasMark(bot, item, Mark::Sell))
            flags |= FLAG_MARKED;
        else if (HasMark(bot, item, Mark::Trade))
            flags |= FLAG_TRADE;
        else if (HasMark(bot, item, Mark::Deposit))
            flags |= FLAG_DEPOSIT;
        if (proto->InventoryType != INVTYPE_NON_EQUIP)
        {
            flags |= FLAG_GEAR;
            if (bot->CanUseItem(proto) != EQUIP_ERR_OK)
                flags |= FLAG_CANNOT_WEAR;
            else if (proto->Bonding == BIND_WHEN_EQUIPPED && !item->IsSoulBound())
                flags |= FLAG_BINDS;
        }
        if (proto->HasFlag(ITEM_FLAG_HAS_LOOT) && proto->LockID && item->IsLocked())
            flags |= FLAG_LOCKED;
        else if (TofuBots::Containers::CanOpen(item) || TofuBots::Containers::OpensByUse(item))
            flags |= FLAG_OPENS;
        else if (proto->InventoryType == INVTYPE_NON_EQUIP && (TofuBots::Containers::UseSpell(item) || proto->StartQuest))
            flags |= TargetSpell(item) ? uint32(FLAG_USE | FLAG_TARGET) : uint32(FLAG_USE);
        if (!NoTradeReason(player, bot, item).empty())
            flags |= FLAG_NO_TRADE;
        if (!NoDepositReason(bot, item).empty())
            flags |= FLAG_NO_DEPOSIT;
        if (!NoSaleReason(item).empty())
            flags |= FLAG_NO_SALE;
        return flags;
    }

    std::string ItemText(Player* player, Player* bot, Item* item, char where, uint32 index)
    {
        std::string text = where + std::to_string(index) + "," + std::to_string(item->GetGUID().GetCounter()) + "," + std::to_string(item->GetEntry()) + "," + std::to_string(item->GetCount()) + "," + std::to_string(FlagsOf(player, bot, item));
        uint32 const enchant = item->GetEnchantmentId(PERM_ENCHANTMENT_SLOT);
        uint32 const gems[3] = { item->GetEnchantmentId(SOCK_ENCHANTMENT_SLOT), item->GetEnchantmentId(SOCK_ENCHANTMENT_SLOT_2), item->GetEnchantmentId(SOCK_ENCHANTMENT_SLOT_3) };
        int32 const random = item->GetItemRandomPropertyId();
        if (enchant || gems[0] || gems[1] || gems[2] || random)
            text += "," + std::to_string(enchant) + "," + std::to_string(gems[0]) + "," + std::to_string(gems[1]) + "," + std::to_string(gems[2]) + "," + std::to_string(random) + "," + std::to_string(item->GetItemSuffixFactor());
        return text;
    }

    // Where bags and bank have their slots. The bank's bag slots end with those that are bought.
    struct Side
    {
        char letter;
        uint8 slotStart;
        uint8 slotEnd;
        uint8 bagStart;
        uint8 bagEnd;
    };

    Side SideOf(Player* bot, bool bank)
    {
        if (!bank)
            return { 'b', INVENTORY_SLOT_ITEM_START, INVENTORY_SLOT_ITEM_END, INVENTORY_SLOT_BAG_START, INVENTORY_SLOT_BAG_END };
        uint32 const bought = std::min<uint32>(bot->GetBankBagSlotCount(), BANK_SLOT_BAG_END - BANK_SLOT_BAG_START);
        return { 'k', BANK_SLOT_ITEM_START, BANK_SLOT_ITEM_END, BANK_SLOT_BAG_START, static_cast<uint8>(BANK_SLOT_BAG_START + bought) };
    }

    // Adds the containers of a side and the items in them; returns how many slots there are.
    uint32 AddContainers(Player* player, Player* bot, bool bank, std::vector<std::string>& containers, std::vector<std::string>& items)
    {
        auto const [where, slotStart, slotEnd, bagStart, bagEnd] = SideOf(bot, bank);
        auto container = [&containers, letter = where](uint32 position, uint32 entry, uint32 size) { containers.push_back(letter + std::to_string(position) + "," + std::to_string(entry) + "," + std::to_string(size)); };
        uint32 index = 0;
        container(INVENTORY_SLOT_BAG_0, 0, slotEnd - slotStart);
        for (uint8 slot = slotStart; slot < slotEnd; ++slot, ++index)
            if (Item* item = bot->GetItemByPos(INVENTORY_SLOT_BAG_0, slot))
                items.push_back(ItemText(player, bot, item, where, index));
        for (uint8 slot = bagStart; slot < bagEnd; ++slot)
        {
            Bag* bag = bot->GetBagByPos(slot);
            container(slot, bag ? bag->GetEntry() : 0, bag ? bag->GetBagSize() : 0);
            if (!bag)
                continue;
            for (uint32 inner = 0; inner < bag->GetBagSize(); ++inner, ++index)
                if (Item* item = bag->GetItemByPos(static_cast<uint8>(inner)))
                    items.push_back(ItemText(player, bot, item, where, index));
        }
        return index;
    }

    // Adds the entries as messages of one kind, as many in each as fit.
    void AddMessages(std::vector<std::string>& messages, char const* kind, std::vector<std::string> const& entries)
    {
        std::string body;
        for (std::string const& entry : entries)
        {
            if (!body.empty() && body.size() + entry.size() + 1 > ADDON_MAX)
            {
                messages.push_back(body);
                body.clear();
            }
            body += (body.empty() ? kind : "~") + entry;
        }
        if (!body.empty())
            messages.push_back(body);
    }

    std::vector<std::string> StateOf(Player* player, Player* bot)
    {
        std::vector<std::string> containers, items;
        for (uint8 slot = EQUIPMENT_SLOT_START; slot < EQUIPMENT_SLOT_END; ++slot)
            if (Item* item = bot->GetItemByPos(INVENTORY_SLOT_BAG_0, slot))
                items.push_back(ItemText(player, bot, item, 'g', slot));
        uint32 const bagSlots = AddContainers(player, bot, false, containers, items);
        uint32 const bankSlots = AddContainers(player, bot, true, containers, items);

        std::vector<std::string> messages;
        messages.push_back("B" + bot->GetName() + "^" + std::to_string(bot->GetLevel()) + "^" + std::to_string(bot->getClass()) + "^" + std::to_string(bot->GetMoney()) + "^" + std::to_string(bagSlots) + "^" + std::to_string(bankSlots));
        AddMessages(messages, "C", containers);
        AddMessages(messages, "I", items);
        messages.push_back("E");
        return messages;
    }

    void SendState(Player* player, Player* bot, Watch& watch)
    {
        std::vector<std::string> const messages = StateOf(player, bot);
        std::string all;
        for (std::string const& message : messages)
            all += message + "\n";
        watch.checkedMs = getMSTime();
        if (all == watch.sent)
            return;
        watch.sent = std::move(all);
        for (std::string const& message : messages)
            Send(player, message);
    }

    Player* FindOwnBot(Player* player, std::string const& name)
    {
        for (Player* bot : TofuBots::AutoBehaviors::OwnBots(player))
            if (bot->GetName() == name)
                return bot;
        return nullptr;
    }

    // ---------------------------------------------------------------- what the player does

    std::string ErrorText(InventoryResult result, Item* item)
    {
        ItemTemplate const* proto = item->GetTemplate();
        switch (result)
        {
            case EQUIP_ERR_CANT_EQUIP_LEVEL_I:
                return "Needs level " + std::to_string(proto->RequiredLevel) + ".";
            case EQUIP_ERR_CANT_EQUIP_SKILL:
            case EQUIP_ERR_NO_REQUIRED_PROFICIENCY:
                return "It does not have the skill for that.";
            case EQUIP_ERR_YOU_CAN_NEVER_USE_THAT_ITEM:
            case EQUIP_ERR_YOU_CAN_NEVER_USE_THAT_ITEM2:
                return "Its class or race can never use that.";
            case EQUIP_ERR_ITEM_DOESNT_GO_TO_SLOT:
                return "That does not go in this slot.";
            case EQUIP_ERR_NO_EQUIPMENT_SLOT_AVAILABLE:
            case EQUIP_ERR_NO_EQUIPMENT_SLOT_AVAILABLE2:
            case EQUIP_ERR_NO_EQUIPMENT_SLOT_AVAILABLE3:
                return "No free slot for that.";
            case EQUIP_ERR_CANT_EQUIP_WITH_TWOHANDED:
                return "Not together with a two-handed weapon.";
            case EQUIP_ERR_CANT_DUAL_WIELD:
                return "It cannot dual wield.";
            case EQUIP_ERR_BAG_FULL:
            case EQUIP_ERR_BAG_FULL3:
            case EQUIP_ERR_BAG_FULL4:
            case EQUIP_ERR_BAG_FULL6:
            case EQUIP_ERR_INVENTORY_FULL:
                return "Its bags are full.";
            case EQUIP_ERR_BANK_FULL:
                return "Its bank is full.";
            case EQUIP_ERR_CANT_CARRY_MORE_OF_THIS:
                return "It cannot carry more of these.";
            case EQUIP_ERR_CAN_ONLY_DO_WITH_EMPTY_BAGS:
            case EQUIP_ERR_NONEMPTY_BAG_OVER_OTHER_BAG:
                return "Only empty bags can be moved.";
            case EQUIP_ERR_ITEM_LOCKED:
                return "It is locked.";
            case EQUIP_ERR_YOU_ARE_STUNNED:
                return "Not while stunned.";
            case EQUIP_ERR_YOU_ARE_DEAD:
                return "Not while dead.";
            case EQUIP_ERR_NOT_IN_COMBAT:
                return "Not in combat.";
            case EQUIP_ERR_NOT_WHILE_DISARMED:
                return "Not while disarmed.";
            case EQUIP_ERR_CANT_EQUIP_RANK:
                return "Needs a higher honor rank.";
            case EQUIP_ERR_CANT_EQUIP_REPUTATION:
                return "Needs more reputation.";
            case EQUIP_ERR_ITEM_UNIQUE_EQUIPABLE:
            case EQUIP_ERR_ITEM_MAX_COUNT_EQUIPPED_SOCKETED:
            case EQUIP_ERR_ITEM_UNIQUE_EQUIPPABLE_SOCKETED:
            case EQUIP_ERR_ITEM_MAX_LIMIT_CATEGORY_EQUIPPED_EXCEEDED:
                return "Only one like that can be worn.";
            case EQUIP_ERR_CAN_EQUIP_ONLY1_QUIVER:
            case EQUIP_ERR_CAN_EQUIP_ONLY1_BOLT:
            case EQUIP_ERR_CAN_EQUIP_ONLY1_AMMOPOUCH:
                return "Only one quiver or ammo pouch can be worn.";
            case EQUIP_ERR_CANT_EQUIP_NEED_TALENT:
                return "Needs a talent it does not have.";
            case EQUIP_ERR_ITEM_CANT_BE_EQUIPPED:
                return "That cannot be equipped.";
            default:
                return "It cannot do that right now.";
        }
    }

    // Destroying an item and binding one is for characters of the player's own account and accounts linked with it: a guildmate's character can be his bot too, and a class bot is nobody's. The same goes for taking its items. A GM account is linked with nobody and may bring any character along (TofuFamily::MayBecomeMaster), so it decides about every bot but class bots. Marking for sale or for the guild bank works on every own bot.
    bool MayDecide(Player* player, Player* bot)
    {
        uint32 const account = player->GetSession()->GetAccountId();
        uint32 const owner = bot->GetSession()->GetAccountId();
        if (TofuBots::GetBotType(bot) == TofuBots::BotType::AddclassBot)
            return false;
        PlayerbotMgr* mgr = GET_PLAYERBOT_MGR(player);
        return account == owner || player->GetSession()->GetSecurity() >= SEC_GAMEMASTER || (mgr && sPlayerbotAIConfig.AllowTrustedAccountBots && mgr->IsAccountLinked(owner, account));
    }

    // What he is told when MayDecide says no.
    char const* WhyNotHis(Player* bot) { return TofuBots::GetBotType(bot) == TofuBots::BotType::AddclassBot ? NOT_CLASS_BOTS : NOT_YOURS; }

    bool CannotBeUndone(Item* item, std::string const& verb, std::string const& argument = "")
    {
        return verb == "destroy" || (verb == "mark" && argument == "trade") || (verb == "apply" && argument.ends_with(".yes")) || (verb == "equip" && item->GetTemplate()->Bonding == BIND_WHEN_EQUIPPED && !item->IsSoulBound());
    }

    // Links do not fit the status line, so it names items by their plain name.
    std::string NameOf(Item* item) { return item->GetTemplate()->Name1; }

    std::string Equip(Player* bot, Item* item, std::optional<uint8> slot)
    {
        if (!bot->IsAlive())
            return "Not while dead.";
        ItemTemplate const* proto = item->GetTemplate();
        std::string const name = NameOf(item);
        if (proto->InventoryType == INVTYPE_AMMO)
        {
            if (Player::IsBankPos(item->GetPos()))
                return "Move it to the bags first.";
            InventoryResult const result = bot->CanUseAmmo(proto->ItemId);
            if (result != EQUIP_ERR_OK)
                return ErrorText(result, item);
            bot->SetAmmo(proto->ItemId);
            return "Now uses " + name + ".";
        }
        if (proto->InventoryType == INVTYPE_NON_EQUIP)
            return "That cannot be equipped.";
        if (slot && *slot >= EQUIPMENT_SLOT_END)
            return "That does not go in this slot.";

        TofuBotItems::OrderedEquip const ordered(bot);
        uint16 dest = 0;
        InventoryResult const result = bot->CanEquipItem(slot ? *slot : uint8(NULL_SLOT), dest, item, !item->IsBag());
        if (result != EQUIP_ERR_OK)
            return ErrorText(result, item);
        ObjectGuid const guid = item->GetGUID();
        if (slot)
        {
            WorldPacket packet(CMSG_AUTOEQUIP_ITEM_SLOT, 9);
            packet << guid << *slot;
            WorldPackets::Item::AutoEquipItemSlot read(std::move(packet));
            read.Read();
            bot->GetSession()->HandleAutoEquipItemSlotOpcode(read);
        }
        else
        {
            WorldPacket packet(CMSG_AUTOEQUIP_ITEM, 2);
            packet << item->GetBagSlot() << item->GetSlot();
            WorldPackets::Item::AutoEquipItem read(std::move(packet));
            read.Read();
            bot->GetSession()->HandleAutoEquipItemOpcode(read);
        }
        Item* after = bot->GetItemByGuid(guid);
        if (after && (IsWorn(after) || Player::IsBagPos(after->GetPos())))
            return "Equipped " + name + ".";
        return "There is no room to swap that.";
    }

    // "e [item]", "equip [item]", and outfits in chat (playerbots fork, EquipAction::EquipOrdered). Runs on map threads. Bags: nothing, so stock swaps them for the smallest one worn.
    std::optional<std::string> EquipByChat(Player* asker, Player* bot, Item* item, uint8 slot)
    {
        if (item->IsInTrade())
            return "Cannot equip " + NameOf(item) + ": it is in a trade.";
        if (CannotBeUndone(item, "equip") && (!asker || !MayDecide(asker, bot)))
            return WhyNotHis(bot);
        if (item->IsBag())
            return std::nullopt;
        std::string const said = Equip(bot, item, slot == NULL_SLOT ? std::nullopt : std::optional<uint8>(slot));
        return said.starts_with("Equipped ") || said.starts_with("Now uses ") ? said : "Cannot equip " + NameOf(item) + ": " + said;
    }

    // To the first place that fits, or to one empty slot.
    std::string Move(Player* bot, Item* item, bool toBank, uint8 bag = NULL_BAG, uint8 slot = NULL_SLOT)
    {
        uint16 const from = item->GetPos();
        bool const fromBank = Player::IsBankPos(from);
        if (bag == NULL_BAG && fromBank == toBank && !IsWorn(item))
            return "";
        if (bot->GetLootGUID() == item->GetGUID() || !bot->IsAlive())
            return bot->IsAlive() ? "It is looting that." : "Not while dead.";
        if (item->IsNotEmptyBag())
            return ErrorText(EQUIP_ERR_CAN_ONLY_DO_WITH_EMPTY_BAGS, item);
        bool const worn = IsWorn(item);
        if (worn)
        {
            InventoryResult const result = bot->CanUnequipItem(from, false);
            if (result != EQUIP_ERR_OK)
                return ErrorText(result, item);
        }
        std::string const name = NameOf(item);
        ItemPosCountVec dest;
        InventoryResult const result = toBank ? bot->CanBankItem(bag, slot, dest, item, false) : bot->CanStoreItem(bag, slot, dest, item, false);
        if (result != EQUIP_ERR_OK)
            return ErrorText(result, item);

        // As the core's bank and bag handlers do, without their banker check. A stack that merges into another ends here.
        uint32 const entry = item->GetEntry();
        uint32 const count = item->GetCount();
        bot->RemoveItem(item->GetBagSlot(), item->GetSlot(), true);
        if (toBank)
        {
            if (!fromBank)
                bot->ItemRemovedQuestCheck(entry, count);
            bot->BankItem(dest, item, true);
        }
        else
        {
            Item const* stored = bot->StoreItem(dest, item, true);
            if (stored && fromBank)
                bot->ItemAddedQuestCheck(entry, count);
        }
        bot->UpdateTitansGrip();
        if (worn && !toBank)
            return "Took off " + name + ".";
        if (fromBank == toBank)
            return "Moved " + name + ".";
        return "Moved " + name + (toBank ? " to the bank." : " to the bags.");
    }

    // Why an item cannot lie at a place in the bags or the bank, or empty. An item that lies there now does not count.
    std::string NoPlaceReason(Player* bot, Item* item, uint16 position)
    {
        uint8 const bag = position >> 8;
        uint8 const slot = position & 255;
        ItemPosCountVec dest;
        InventoryResult const result = Player::IsBankPos(position) ? bot->CanBankItem(bag, slot, dest, item, true) : bot->CanStoreItem(bag, slot, dest, item, true);
        if (result == EQUIP_ERR_OK)
            return "";
        if (result == EQUIP_ERR_ITEM_DOESNT_GO_INTO_BAG || result == EQUIP_ERR_ITEM_DOESNT_GO_TO_SLOT || result == EQUIP_ERR_ONLY_AMMO_CAN_GO_HERE)
            return NameOf(item) + " does not fit in that kind of bag.";
        return ErrorText(result, item);
    }

    // To one container, or one slot of it. text: "<b|k><container>[.<slot>]", as the window names them.
    std::string Place(Player* bot, Item* item, std::string const& text)
    {
        if (text.size() < 2 || (text[0] != 'b' && text[0] != 'k'))
            return "";
        bool const toBank = text[0] == 'k';
        char const* const end = text.data() + text.size();
        uint32 container = 0;
        auto const [afterContainer, containerError] = std::from_chars(text.data() + 1, end, container);
        if (containerError != std::errc())
            return "";
        std::optional<uint32> chosen;
        if (afterContainer != end)
        {
            uint32 number = 0;
            auto const [afterSlot, slotError] = std::from_chars(afterContainer + 1, end, number);
            if (*afterContainer != '.' || slotError != std::errc() || afterSlot != end)
                return "";
            chosen = number;
        }

        Side const side = SideOf(bot, toBank);
        uint32 first = 0;
        uint32 size = 0;
        if (container == INVENTORY_SLOT_BAG_0)
        {
            first = side.slotStart;
            size = side.slotEnd - side.slotStart;
        }
        else if (container >= side.bagStart && container < side.bagEnd)
        {
            if (Bag* bag = bot->GetBagByPos(static_cast<uint8>(container)))
                size = bag->GetBagSize();
        }
        if (!size || (chosen && *chosen >= size))
            return "That bag is gone.";
        uint8 const bag = static_cast<uint8>(container);
        if (!chosen)
        {
            if (!IsWorn(item) && item->GetBagSlot() == bag && Player::IsBankPos(item->GetPos()) == toBank)
                return ""; // it lies there already
            for (uint32 inner = 0; inner < size && !chosen; ++inner)
                if (!bot->GetItemByPos(bag, static_cast<uint8>(first + inner)))
                    chosen = inner;
            if (!chosen)
                return "That bag is full.";
        }
        uint8 const slot = static_cast<uint8>(first + *chosen);
        Item* target = bot->GetItemByPos(bag, slot);
        if (target == item)
            return "";
        // Worn gear never trades places here: the other item would be put on, and perhaps bound, without a question.
        if (target && IsWorn(item))
            return Move(bot, item, toBank);
        if (!target)
        {
            if (std::string const reason = NoPlaceReason(bot, item, static_cast<uint16>((bag << 8) | slot)); !reason.empty())
                return reason;
            return Move(bot, item, toBank, bag, slot);
        }

        if (!bot->IsAlive())
            return "Not while dead.";
        if (target->IsInTrade())
            return "It is trading that.";
        if (bot->GetLootGUID() == item->GetGUID() || bot->GetLootGUID() == target->GetGUID())
            return "It is looting that.";
        ObjectGuid const guid = item->GetGUID();
        uint16 const from = item->GetPos();
        uint16 const to = target->GetPos();
        bool const fromBank = Player::IsBankPos(from);
        uint32 const entry = item->GetEntry();
        uint32 const count = item->GetCount();
        std::string const name = NameOf(item);
        std::string const targetName = NameOf(target);
        bot->SwapItem(from, to); // says nothing; a stack that merges into the other whole ends here
        Item* after = bot->GetItemByGuid(guid);
        bool const swapped = after && after->GetPos() != from;
        if (after && !swapped && after->GetCount() == count)
        {
            std::string reason = NoPlaceReason(bot, item, to);
            if (reason.empty())
                reason = NoPlaceReason(bot, target, from);
            return reason.empty() ? "It cannot do that right now." : reason;
        }
        if (fromBank != toBank)
        {
            // The core counts quest items only when one moves to an empty slot.
            uint32 const moved = after && !swapped ? count - after->GetCount() : count;
            if (toBank)
            {
                bot->ItemRemovedQuestCheck(entry, moved);
                if (swapped)
                    bot->ItemAddedQuestCheck(target->GetEntry(), target->GetCount());
            }
            else
            {
                if (swapped)
                    bot->ItemRemovedQuestCheck(target->GetEntry(), target->GetCount());
                bot->ItemAddedQuestCheck(entry, moved);
            }
        }
        return swapped ? "Swapped " + name + " and " + targetName + "." : "Stacked " + name + ".";
    }

    std::string UseIt(Player* bot, Item* item)
    {
        if (Player::IsBankPos(item->GetPos()))
            return "Move it to the bags first.";
        if (!bot->IsAlive())
            return "Not while dead.";
        ItemTemplate const* proto = item->GetTemplate();
        std::string const name = NameOf(item);
        if (proto->HasFlag(ITEM_FLAG_HAS_LOOT) && proto->LockID && item->IsLocked())
            return "It is locked.";
        if (TofuBots::Containers::CanOpen(item))
        {
            if (!bot->GetLootGUID().IsEmpty())
                return "It is looting something else, try again.";
            ObjectGuid const guid = item->GetGUID();
            uint32 const count = item->GetCount();
            if (!TofuBots::Containers::Open(bot, item))
                return "Could not open " + name + ".";
            Item* left = bot->GetItemByGuid(guid);
            return left && left->GetCount() == count ? "Opened " + name + ", but not everything fits in the bags." : "Opened " + name + ".";
        }
        if (proto->StartQuest)
        {
            // The stock command accepts the quest it starts.
            PlayerbotAI* botAI = GET_PLAYERBOT_AI(bot);
            bool const done = botAI && botAI->DoSpecificAction("use", Event("use", ChatHelper::FormatItem(proto)), true);
            return done ? "Used " + name + "." : "It cannot take the quest of " + name + ".";
        }
        if (!TofuBots::Containers::UseSpell(item))
            return name + " has no use.";
        if (TargetSpell(item))
            return "Choose what to use " + name + " on.";
        InventoryResult const result = bot->CanUseItem(item);
        if (result != EQUIP_ERR_OK)
            return ErrorText(result, item);
        uint32 glyphSlot = 0;
        std::string why;
        if (!TofuBots::Containers::GlyphSlot(bot, item, glyphSlot, why))
            return why;
        if (bot->IsNonMeleeSpellCast(false))
            return "It is casting, try again.";
        if (bot->isMoving())
            bot->StopMoving();
        ObjectGuid const guid = item->GetGUID();
        uint32 const count = item->GetCount();
        TofuBots::Containers::Use(bot, item);
        Item* left = bot->GetItemByGuid(guid);
        if (!left || left->GetCount() < count)
            return "Used " + name + ".";
        if (bot->IsNonMeleeSpellCast(false))
            return "Using " + name + "...";
        return "Asked it to use " + name + ". If nothing happens, it cannot use it right now.";
    }

    // word: sell, trade, deposit, or off. A stack has one mark, so a new one takes the old one's place.
    std::string SetMark(Player* player, Player* bot, Item* item, std::string const& word)
    {
        std::string const name = NameOf(item);
        if (word == "off")
        {
            ClearMarks(bot, item);
            return name + " is not marked any more.";
        }
        if (word != "sell" && word != "trade" && word != "deposit")
            return "";
        if (!Player::IsInventoryPos(item->GetPos()))
            return IsWorn(item) ? "Take it off first." : "Move it to the bags first.";
        Mark mark = Mark::Sell;
        std::string reason;
        std::string refused = " cannot be marked for sale: ";
        std::string done = " is marked. It sells at your next vendor visit or Sell and Restock.";
        if (word == "trade")
        {
            mark = Mark::Trade;
            reason = NoTradeReason(player, bot, item);
            refused = " cannot be marked to trade: ";
            done = " is marked. You get it when you close this window.";
        }
        else if (word == "deposit")
        {
            mark = Mark::Deposit;
            reason = NoDepositReason(bot, item);
            refused = " cannot be marked to deposit: ";
            done = " is marked. It goes into the guild bank at your next visit or Deposit to Guild Bank.";
        }
        else
            reason = NoSaleReason(item);
        if (!reason.empty())
            return name + refused + reason;
        ClearMarks(bot, item);
        TofuBots::Toggles::SetValue(bot->GetGUID().GetCounter(), MarkToggle(item, mark), std::to_string(item->GetEntry()));
        return name + done;
    }

    template <typename Visit>
    void ForBagItems(Player* bot, Visit&& visit)
    {
        for (uint8 slot = INVENTORY_SLOT_ITEM_START; slot < INVENTORY_SLOT_ITEM_END; ++slot)
            if (Item* item = bot->GetItemByPos(INVENTORY_SLOT_BAG_0, slot))
                visit(item);
        for (uint8 slot = INVENTORY_SLOT_BAG_START; slot < INVENTORY_SLOT_BAG_END; ++slot)
            if (Bag* bag = bot->GetBagByPos(slot))
                for (uint32 inner = 0; inner < bag->GetBagSize(); ++inner)
                    if (Item* item = bag->GetItemByPos(static_cast<uint8>(inner)))
                        visit(item);
    }

    // The player closed the window: he gets every stack marked to trade. The steps of a trade (TradeHandler.cpp, HandleAcceptTradeOpcode and moveItems) without its window, so the items stay the same ones. What does not go keeps its mark.
    void HandOver(Player* player, Player* bot)
    {
        std::vector<ObjectGuid> marked;
        ForBagItems(bot, [&](Item* item) { if (HasMark(bot, item, Mark::Trade)) marked.push_back(item->GetGUID()); });
        if (marked.empty() || TofuReception::Ignoring(bot))
            return;
        if (!MayDecide(player, bot))
            return TofuBotReport::Say(bot, "Kept what is marked to trade", TofuBots::GetBotType(bot) == TofuBots::BotType::AddclassBot ? "class bots give nothing away" : "only from characters of your own or a linked account");
        if (!sScriptMgr->OnPlayerCanInitTrade(bot, player))
            return TofuBotReport::Say(bot, "Kept what is marked to trade", "you two may not trade");

        uint32 given = 0;
        uint32 noRoom = 0;
        uint32 refused = 0;
        std::string link;
        for (ObjectGuid const guid : marked)
        {
            Item* item = bot->GetItemByGuid(guid);
            if (!item || item->IsInTrade() || !NoTradeReason(player, bot, item).empty())
            {
                ++refused;
                continue;
            }
            ItemPosCountVec dest;
            if (player->CanStoreItem(NULL_BAG, NULL_SLOT, dest, item, false) != EQUIP_ERR_OK)
            {
                ++noRoom;
                continue;
            }
            uint32 const entry = item->GetEntry();
            uint32 const count = item->GetCount();
            link = ChatHelper::FormatItem(item->GetTemplate(), count);
            LOG_INFO("module", "TofuBotsAdjustments: inventory: {} gave {} ({}) x{} to {}.", bot->GetName(), entry, NameOf(item), count, player->GetName());
            item->SetGuidValue(ITEM_FIELD_GIFTCREATOR, bot->GetGUID());
            bot->MoveItemFromInventory(item->GetBagSlot(), item->GetSlot(), true); // its mark goes here (OnPlayerAfterMoveItemFromInventory)
            if (item->IsBOPTradable())
                item->SetUInt32Value(ITEM_FIELD_CREATE_PLAYED_TIME, player->GetTotalPlayedTime() - (bot->GetTotalPlayedTime() - item->GetUInt32Value(ITEM_FIELD_CREATE_PLAYED_TIME)));
            player->MoveItemToInventory(dest, item, true, true); // a stack that merges into the player's ends here
            ++given;
        }
        if (given)
        {
            CharacterDatabaseTransaction trans = CharacterDatabase.BeginTransaction();
            bot->SaveInventoryAndGoldToDB(trans);
            player->SaveInventoryAndGoldToDB(trans);
            CharacterDatabase.CommitTransaction(trans);
            TofuBotReport::Say(bot, "Handed over", given == 1 ? link : std::to_string(given) + " items");
        }
        if (noRoom)
            TofuBotReport::Say(bot, "Still holds marked items, you have no room for them", std::to_string(noRoom));
        if (refused)
            TofuBotReport::Say(bot, "Still holds marked items that cannot be traded now", std::to_string(refused));
    }

    // Tells the window what an item can be used on.
    std::string Targets(Player* player, Player* bot, Item* item)
    {
        SpellInfo const* spell = TargetSpell(item);
        if (!spell)
            return NameOf(item) + " is not used on other items.";
        std::vector<std::string> guids;
        auto add = [&](Item* target) { if (Fits(spell, item, target)) guids.push_back(std::to_string(target->GetGUID().GetCounter())); };
        for (uint8 slot = EQUIPMENT_SLOT_START; slot < EQUIPMENT_SLOT_END; ++slot)
            if (Item* target = bot->GetItemByPos(INVENTORY_SLOT_BAG_0, slot))
                add(target);
        ForBagItems(bot, add);
        std::string const head = "T" + std::to_string(item->GetGUID().GetCounter()) + "~";
        std::vector<std::string> messages;
        AddMessages(messages, head.c_str(), guids);
        if (messages.empty())
            messages.push_back(head);
        for (std::string const& message : messages)
            Send(player, message);
        return guids.empty() ? bot->GetName() + " has nothing to use " + NameOf(item) + " on." : "";
    }

    // Uses an item on another one, as a click on both does in the client.
    std::string Apply(Player* player, Player* bot, Item* item, std::string const& text)
    {
        uint32 guidLow = 0;
        char const* const end = text.data() + text.size();
        auto const [after, error] = std::from_chars(text.data(), end, guidLow);
        if (error != std::errc())
            return "";
        bool const agreed = std::string_view(after, static_cast<std::size_t>(end - after)) == ".yes";
        Item* target = bot->GetItemByGuid(ObjectGuid::Create<HighGuid::Item>(guidLow));
        SpellInfo const* spell = TargetSpell(item);
        if (!target)
            return "That item is gone.";
        if (!spell)
            return NameOf(item) + " is not used on other items.";
        if (Player::IsBankPos(item->GetPos()) || Player::IsBankPos(target->GetPos()))
            return "Move it to the bags first.";
        if (!Fits(spell, item, target))
            return "That does not work on this item.";
        if (!bot->IsAlive())
            return "Not while dead.";
        if (bot->IsInFlight() || bot->GetVehicle())
            return "Not from a flight or a vehicle.";
        if (InventoryResult const result = bot->CanUseItem(item); result != EQUIP_ERR_OK)
            return ErrorText(result, item);
        if (bot->IsNonMeleeSpellCast(false) || bot->GetSpellHistory()->HasGlobalCooldown(spell) || TofuBots::OrderedCast::Holds(bot))
            return "It is busy, try again.";
        if (std::string const ask = NeedsYes(spell, target); !ask.empty() && !agreed)
        {
            if (!MayDecide(player, bot))
                return WhyNotHis(bot);
            Send(player, "A" + std::to_string(item->GetGUID().GetCounter()) + "^" + std::to_string(guidLow) + "^" + ask);
            return "";
        }

        if (!bot->IsStandState())
            bot->SetStandState(UNIT_STAND_STATE_STAND);
        if (bot->IsMounted() && !spell->HasAttribute(SPELL_ATTR0_ALLOW_WHILE_MOUNTED))
            TofuBots::Riding::GetOffFor(bot, TofuBots::Riding::ERRAND_MS);
        PlayerbotAI* botAI = GET_PLAYERBOT_AI(bot);
        if (botAI && spell->CalcCastTime() > 0 && !bot->Unit::IsFalling() && !bot->HasUnitState(UNIT_STATE_LOST_CONTROL))
            TofuBots::OrderedCast::Halt(bot, botAI);

        // The handler tells only the client why it refuses, so the same check runs here first (Player::CastItemUseSpell).
        {
            SpellCastTargets targets;
            targets.SetItemTarget(target);
            Spell* test = new Spell(bot, spell, TRIGGERED_NONE);
            test->m_CastItem = item;
            test->InitExplicitTargets(targets);
            SpellCastResult const result = test->CheckCast(true);
            delete test;
            if (result != SPELL_CAST_OK)
                return CastErrorText(result);
        }

        using TofuBots::OrderedCast::Owner;
        using TofuBots::OrderedCast::Progress;
        std::string const what = NameOf(item) + " on " + NameOf(target);
        TofuBots::OrderedCast::Begin(bot, Owner::Inventory, spell->Id, item->GetGUID());
        TofuBots::Containers::Use(bot, item, target); // an instant one is over, and the item perhaps gone, when this returns
        Progress const progress = TofuBots::OrderedCast::Look(bot, Owner::Inventory);
        if (progress == Progress::Running)
        {
            std::lock_guard<std::mutex> guard(applyLock);
            applying[bot->GetGUID()] = { player->GetGUID(), what, getMSTime() };
            return "Using " + what + "...";
        }
        TofuBots::OrderedCast::End(bot->GetGUID(), Owner::Inventory);
        return progress == Progress::Done ? "Used " + what + "." : "It could not use " + what + " right now.";
    }

    // Tells the player how the casts that Apply began ended.
    void WatchApplying()
    {
        using TofuBots::OrderedCast::Owner;
        using TofuBots::OrderedCast::Progress;
        std::vector<std::pair<ObjectGuid, Applying>> running;
        {
            std::lock_guard<std::mutex> guard(applyLock);
            running.assign(applying.begin(), applying.end());
        }
        for (auto const& [guid, cast] : running)
        {
            Player* bot = ObjectAccessor::FindConnectedPlayer(guid);
            Progress const progress = bot && bot->IsInWorld() ? TofuBots::OrderedCast::Look(bot, Owner::Inventory) : Progress::None;
            if (progress == Progress::Running)
                continue;
            TofuBots::OrderedCast::End(guid, Owner::Inventory);
            {
                std::lock_guard<std::mutex> guard(applyLock);
                applying.erase(guid);
            }
            if (Player* player = ObjectAccessor::FindConnectedPlayer(cast.player))
                Send(player, "S" + (progress == Progress::Done ? "Used " + cast.what + "." : "The cast was broken off: " + cast.what + "."));
        }
    }

    // A command of the master ends a cast that began before it. The world thread reports it (WatchApplying).
    bool CallOffApply(Player* bot, uint32 beforeMs)
    {
        {
            std::lock_guard<std::mutex> guard(applyLock);
            auto const it = applying.find(bot->GetGUID());
            if (it == applying.end() || !TofuBots::OrderedCast::GivenBefore(it->second.sinceMs, beforeMs))
                return false;
        }
        TofuBots::OrderedCast::Break(bot, TofuBots::OrderedCast::Owner::Inventory);
        return true;
    }

    std::string Destroy(Player* bot, Item* item)
    {
        if (IsWorn(item) || Player::IsBagPos(item->GetPos()))
            return "Take it off first.";
        if (item->GetTemplate()->HasFlag(ITEM_FLAG_NO_USER_DESTROY))
            return "That cannot be destroyed.";
        if (item->IsNotEmptyBag())
            return ErrorText(EQUIP_ERR_CAN_ONLY_DO_WITH_EMPTY_BAGS, item);
        if (bot->GetLootGUID() == item->GetGUID())
            return "It is looting that.";
        std::string const name = NameOf(item);
        uint32 const count = item->GetCount();
        ClearMarks(bot, item);
        LOG_INFO("module", "TofuBotsAdjustments: inventory: {} destroyed {} ({}) x{} at its player's order.", bot->GetName(), item->GetEntry(), name, count);
        bot->DestroyItem(item->GetBagSlot(), item->GetSlot(), true);
        return "Destroyed " + name + (count > 1 ? " x" + std::to_string(count) : "") + ".";
    }

    std::string Do(Player* player, Player* bot, Item* item, std::string const& verb, std::string const& argument)
    {
        if (item->IsInTrade())
            return "It is trading that.";
        if (verb == "equip")
        {
            if (argument.empty())
                return Equip(bot, item, std::nullopt);
            uint32 slot = 0;
            auto const [end, error] = std::from_chars(argument.data(), argument.data() + argument.size(), slot);
            if (error != std::errc() || end != argument.data() + argument.size() || slot >= EQUIPMENT_SLOT_END)
                return "That does not go in this slot.";
            return Equip(bot, item, static_cast<uint8>(slot));
        }
        if (verb == "takeoff")
            return IsWorn(item) ? Move(bot, item, false) : "";
        if (verb == "use")
            return UseIt(bot, item);
        if (verb == "move" && (argument == "bags" || argument == "bank"))
            return Move(bot, item, argument == "bank");
        if (verb == "place")
            return Place(bot, item, argument);
        if (verb == "mark")
            return SetMark(player, bot, item, argument);
        if (verb == "targets")
            return Targets(player, bot, item);
        if (verb == "apply")
            return Apply(player, bot, item, argument);
        if (verb == "destroy")
            return Destroy(bot, item);
        return "";
    }

    Player* Asker(ChatHandler* handler)
    {
        Player* player = handler->GetSession() ? handler->GetSession()->GetPlayer() : nullptr;
        return TofuBots::IsClientPlayer(player) ? player : nullptr;
    }
}

class TofuBotInventory_CommandScript : public CommandScript
{
public:
    TofuBotInventory_CommandScript() : CommandScript("TofuBotInventory_CommandScript") {}

    ChatCommandTable GetCommands() const override
    {
        static ChatCommandTable bagTable =
        {
            { "open", HandleOpen, SEC_PLAYER, Console::No },
            { "close", HandleClose, SEC_PLAYER, Console::No },
            { "item", HandleItem, SEC_PLAYER, Console::No },
        };
        static ChatCommandTable commandTable =
        {
            { "tofubag", bagTable },
        };
        return commandTable;
    }

    static bool HandleOpen(ChatHandler* handler, std::string name)
    {
        Player* player = Asker(handler);
        if (!player || !normalizePlayerName(name))
            return true;
        watches.erase(player->GetGUID());
        Player* bot = FindOwnBot(player, name);
        if (!bot)
        {
            Send(player, "X" + name + " is not one of your bots.");
            return true;
        }
        Watch& watch = watches[player->GetGUID()];
        watch.bot = bot->GetGUID();
        watch.name = name;
        watch.seenMs = getMSTime();
        SendState(player, bot, watch);
        return true;
    }

    static bool HandleClose(ChatHandler* handler, Optional<std::string> what)
    {
        Player* player = Asker(handler);
        if (!player)
            return true;
        auto const watch = watches.find(player->GetGUID());
        if (watch == watches.end())
            return true;
        std::string const name = watch->second.name;
        watches.erase(watch);
        if (what && *what == "give")
            if (Player* bot = FindOwnBot(player, name))
                HandOver(player, bot);
        return true;
    }

    static bool HandleItem(ChatHandler* handler, std::string verb, std::string name, uint32 guidLow, Optional<std::string> argument)
    {
        Player* player = Asker(handler);
        if (!player || !normalizePlayerName(name))
            return true;
        Player* bot = FindOwnBot(player, name);
        if (!bot)
        {
            Send(player, "S" + name + " is not here right now.");
            return true;
        }
        Item* item = bot->GetItemByGuid(ObjectGuid::Create<HighGuid::Item>(guidLow));
        std::string text = "That item is gone.";
        if (TofuReception::Ignoring(bot))
            text = name + "'s Reception is off.";
        else if (item && CannotBeUndone(item, verb, argument.value_or("")) && !MayDecide(player, bot))
            text = WhyNotHis(bot);
        else if (item)
            text = Do(player, bot, item, verb, argument.value_or(""));
        if (!text.empty())
            Send(player, "S" + text);
        auto watch = watches.find(player->GetGUID());
        if (watch != watches.end() && watch->second.bot == bot->GetGUID())
            SendState(player, bot, watch->second);
        return true;
    }
};

class TofuBotInventory_WorldScript : public WorldScript
{
public:
    TofuBotInventory_WorldScript() : WorldScript("TofuBotInventory_WorldScript", { WORLDHOOK_ON_STARTUP, WORLDHOOK_ON_UPDATE }) {}

    void OnStartup() override
    {
        TofuBotItems::SetMarkCheck(HasMark);
        TofuBots::OrderedCast::RegisterCallOff(TofuBots::OrderedCast::Owner::Inventory, CallOffApply);
        TofuBotItems::SetEquipOrder(EquipByChat);
        LOG_INFO("module", "TofuBotsAdjustments: bot inventory window enabled (gear, bags, bank, marks, and items used on items).");
    }

    void OnUpdate(uint32 /*diff*/) override
    {
        uint32 const now = getMSTime();
        WatchApplying();
        for (auto itr = watches.begin(); itr != watches.end();)
        {
            Watch& watch = itr->second;
            if (getMSTimeDiff(watch.checkedMs, now) < CHECK_MS)
            {
                ++itr;
                continue;
            }
            watch.checkedMs = now;
            Player* player = ObjectAccessor::FindConnectedPlayer(itr->first);
            if (!player || !player->GetSession() || player->GetSession()->IsSocketClosed())
            {
                itr = watches.erase(itr);
                continue;
            }
            if (Player* bot = FindOwnBot(player, watch.name))
            {
                watch.seenMs = now;
                SendState(player, bot, watch);
            }
            else if (getMSTimeDiff(watch.seenMs, now) > MISSING_MS)
            {
                Send(player, "X" + watch.name + " is not in your group any more.");
                itr = watches.erase(itr);
                continue;
            }
            ++itr;
        }
    }
};

class TofuBotInventory_PlayerScript : public PlayerScript
{
public:
    TofuBotInventory_PlayerScript() : PlayerScript("TofuBotInventory_PlayerScript", { PLAYERHOOK_ON_AFTER_MOVE_ITEM_FROM_INVENTORY }) {}

    // By trade, mail, auction, or guild bank: an item that comes back later has no mark.
    void OnPlayerAfterMoveItemFromInventory(Player* player, Item* item, uint8 /*bag*/, uint8 /*slot*/, bool /*update*/) override
    {
        if (player && item)
            ClearMarks(player, item);
    }
};

void AddSC_tofubots_inventory()
{
    new TofuBotInventory_PlayerScript();
    new TofuBotInventory_CommandScript();
    new TofuBotInventory_WorldScript();
}
