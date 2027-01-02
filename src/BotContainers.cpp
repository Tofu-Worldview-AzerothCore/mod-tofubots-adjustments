/*
 * mod-tofubots-adjustments (Tofu Worldview): see BotContainers.h.
 */

#include "BotContainers.h"

#include "DatabaseEnv.h"
#include "DBCStores.h"
#include "Item.h"
#include "LootItemStorage.h"
#include "LootMgr.h"
#include "Player.h"
#include "SpellInfo.h"
#include "SpellMgr.h"
#include "WorldPacket.h"
#include "WorldSession.h"

namespace
{
    void TakeItems(Player* bot, Loot* loot)
    {
        uint32 slots = uint32(loot->items.size());
        QuestItemMap const& questItems = loot->GetPlayerQuestItems();
        auto questItr = questItems.find(bot->GetGUID());
        if (questItr != questItems.end())
            slots += uint32(questItr->second->size());
        for (uint32 slot = 0; slot < slots && slot <= 0xFF; ++slot)
        {
            QuestItem* questItem = nullptr;
            QuestItem* ffaItem = nullptr;
            QuestItem* condItem = nullptr;
            LootItem* lootItem = loot->LootItemInSlot(slot, bot, &questItem, &ffaItem, &condItem);
            if (!lootItem)
                continue;
            bool const looted = questItem ? questItem->is_looted : (ffaItem ? ffaItem->is_looted : (condItem ? condItem->is_looted : lootItem->is_looted));
            if (looted || !lootItem->AllowedForPlayer(bot, loot->sourceWorldObjectGUID))
                continue;
            InventoryResult msg = EQUIP_ERR_OK;
            bot->StoreLootItem(uint8(slot), loot, msg);
        }
    }
}

namespace TofuBots::Containers
{
    bool CanOpen(Item* item)
    {
        ItemTemplate const* proto = item ? item->GetTemplate() : nullptr;
        if (!proto || !proto->HasFlag(ITEM_FLAG_HAS_LOOT) || item->IsWrapped())
            return false;
        if (proto->LockID && item->IsLocked())
            return false;
        return !item->IsInTrade() && !item->IsEquipped();
    }

    uint32 UseSpell(Item* item)
    {
        ItemTemplate const* proto = item ? item->GetTemplate() : nullptr;
        if (!proto)
            return 0;
        for (auto const& spell : proto->Spells)
            if (spell.SpellId > 0 && spell.SpellTrigger == ITEM_SPELLTRIGGER_ON_USE)
                return static_cast<uint32>(spell.SpellId);
        return 0;
    }

    bool OpensByUse(Item* item)
    {
        if (!item || item->GetTemplate()->StartQuest || item->IsInTrade())
            return false;
        SpellInfo const* spell = sSpellMgr->GetSpellInfo(UseSpell(item));
        return spell && spell->Effects[0].Effect == SPELL_EFFECT_CREATE_RANDOM_ITEM;
    }

    bool Open(Player* bot, Item* item)
    {
        ObjectGuid const itemGuid = item->GetGUID();
        WorldPacket packet(CMSG_OPEN_ITEM, 2);
        packet << item->GetBagSlot() << item->GetSlot();
        bot->GetSession()->HandleOpenItemOpcode(packet);
        if (bot->GetLootGUID() != itemGuid)
            return false;
        if (Item* open = bot->GetItemByGuid(itemGuid))
        {
            Loot* loot = &open->loot;
            TakeItems(bot, loot);
            if (loot->gold > 0)
            {
                bot->ModifyMoney(loot->gold);
                loot->gold = 0;
                // The core keeps the coins of an opened container in the database: without this they are there again after a relog (LootHandler.cpp, HandleLootMoneyOpcode).
                if (loot->containerGUID)
                {
                    CharacterDatabaseTransaction trans = CharacterDatabase.BeginTransaction();
                    sLootItemStorage->RemoveStoredLootMoney(loot->containerGUID, loot, trans);
                    if (trans->GetSize() > 0)
                    {
                        bot->SaveInventoryAndGoldToDB(trans);
                        CharacterDatabase.CommitTransaction(trans);
                    }
                }
            }
        }
        bot->GetSession()->DoLootRelease(itemGuid);
        return true;
    }

    void TakeOpenLoot(Player* bot)
    {
        ObjectGuid const lootGuid = bot->GetLootGUID();
        if (lootGuid.IsEmpty())
            return;
        if (lootGuid.IsItem())
            if (Item* item = bot->GetItemByGuid(lootGuid))
                TakeItems(bot, &item->loot);
        bot->GetSession()->DoLootRelease(lootGuid);
    }

    bool GlyphSlot(Player* bot, Item* item, uint32& slot, std::string& why)
    {
        slot = 0;
        SpellInfo const* info = sSpellMgr->GetSpellInfo(UseSpell(item));
        if (!info)
            return true;
        for (SpellEffectInfo const& effect : info->GetEffects())
        {
            if (!effect.IsEffect(SPELL_EFFECT_APPLY_GLYPH))
                continue;
            GlyphPropertiesEntry const* glyph = sGlyphPropertiesStore.LookupEntry(effect.MiscValue);
            if (!glyph)
                return true;
            if (bot->HasAura(glyph->SpellId))
            {
                why = "It already has that glyph.";
                return false;
            }
            // PLAYER_GLYPHS_ENABLED has one bit per slot the bot's level unlocks; the slot's kind must match the glyph's (major or minor). A filled slot is left alone: the core would destroy its glyph.
            for (uint8 i = 0; i < MAX_GLYPH_SLOT_INDEX; ++i)
            {
                if (!(bot->GetUInt32Value(PLAYER_GLYPHS_ENABLED) & (1 << i)) || bot->GetGlyph(i))
                    continue;
                GlyphSlotEntry const* entry = sGlyphSlotStore.LookupEntry(bot->GetGlyphSlot(i));
                if (entry && entry->TypeFlags == glyph->TypeFlags)
                {
                    slot = i;
                    return true;
                }
            }
            why = "It has no free slot for that glyph.";
            return false;
        }
        return true;
    }

    bool Use(Player* bot, Item* item, Item* target)
    {
        uint32 const spellId = UseSpell(item);
        uint32 glyphSlot = 0;
        std::string why;
        if (!spellId || !GlyphSlot(bot, item, glyphSlot, why))
            return false;
        // As the client sends it: bag, slot, cast count, spell, item, glyph slot, cast flags, then the targets (none: the bot itself).
        WorldPacket packet(CMSG_USE_ITEM, 1 + 1 + 1 + 4 + 8 + 4 + 1 + 4 + 9);
        packet << item->GetBagSlot() << item->GetSlot() << uint8(1) << spellId << item->GetGUID() << glyphSlot << uint8(0) << uint32(target ? TARGET_FLAG_ITEM : TARGET_FLAG_NONE);
        if (target)
            packet << target->GetPackGUID();
        bot->GetSession()->HandleUseItemOpcode(packet);
        return true;
    }
}
