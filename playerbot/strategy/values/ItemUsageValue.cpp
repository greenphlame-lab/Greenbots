
#include "playerbot/playerbot.h"
#include "playerbot/strategy/silvermoon/Policies.h"
#include "playerbot/silvermoon/Recovery.h"
#include "ItemUsageValue.h"
#include "AuctionHouse/AuctionHouseMgr.h"
#include "CraftValues.h"
#include "MountValues.h"
#include "BudgetValues.h"
#include "GuildValues.h"

#include "playerbot/RandomItemMgr.h"
#include "playerbot/ServerFacade.h"

using namespace ai;

// Silvermoon patch: items any vendor sells (Mild Spices, Coarse Thread, ...). Bots no
// longer flood the auction house with them.
bool SilvermoonSoldByVendor(uint32 itemId)
{
    static std::set<uint32> vendorItems;
    static bool loaded = false;
    if (!loaded)
    {
        loaded = true;
        auto result = WorldDatabase.Query("SELECT DISTINCT `item` FROM `npc_vendor` WHERE `maxcount` = 0 UNION SELECT DISTINCT `item` FROM `npc_vendor_template` WHERE `maxcount` = 0");
        if (result)
        {
            do
                vendorItems.insert(result->Fetch()[0].GetUInt32());
            while (result->NextRow());
        }
    }
    return vendorItems.count(itemId) > 0;
}

std::unordered_map<uint32, std::unordered_set<uint32>> ItemUsageValue::m_reagentItemIdsForCraftingSkills;
std::unordered_set<uint32> ItemUsageValue::m_allReagentItemIdsForCraftingSkills;
std::vector<uint32> ItemUsageValue::m_allReagentItemIdsForCraftingSkillsVector;

std::unordered_map<uint32, std::vector<std::pair<uint32, uint32>>> ItemUsageValue::m_craftingReagentItemIdsForCraftableItem;

std::unordered_set<uint32> ItemUsageValue::m_allItemIdsSoldByAnyVendors;
std::unordered_set<uint32> ItemUsageValue::m_itemIdsSoldByAnyVendorsWithLimitedMaxCount;

ItemQualifier::ItemQualifier(std::string qualifier, bool linkQualifier) : itemId(0), enchantId(0), randomPropertyId(0), gem1(0), gem2(0), gem3(0), gem4(0), proto(nullptr) {
    std::vector<std::string> numbers = Qualified::getMultiQualifiers(qualifier, ":");

    if (numbers.empty())
        return;

    if (!std::all_of(numbers[0].begin(), numbers[0].end(), ::isdigit))
        return;

    itemId = stoi(numbers[0]);

#ifdef MANGOSBOT_ZERO
    uint32 propertyPosition = linkQualifier ? 2 : 6;
#else
    uint32 propertyPosition = linkQualifier ? 6 : 6;
#endif

    if (numbers.size() > 1 && !numbers[1].empty())
        enchantId = stoi(numbers[1]);

    if (numbers.size() > propertyPosition && !numbers[propertyPosition].empty())
        randomPropertyId = stoi(numbers[propertyPosition]);

#ifndef MANGOSBOT_ZERO
    uint8 gemPosition = linkQualifier ? 2 : 2;

    if (numbers.size() > gemPosition + 3)
    {
        if (!numbers[gemPosition].empty())
            gem1 = stoi(numbers[gemPosition]);
        if (!numbers[gemPosition + 1].empty())
            gem2 = stoi(numbers[gemPosition + 1]);
        if (!numbers[gemPosition + 2].empty())
            gem3 = stoi(numbers[gemPosition + 2]);
        if (!numbers[gemPosition + 3].empty())
            gem4 = stoi(numbers[gemPosition + 3]);
    }
#endif
}

uint32 ItemQualifier::GemId(Item* item, uint8 gemSlot)
{
#ifdef MANGOSBOT_ZERO
    return 0;
#else
    uint32 enchantId = item->GetEnchantmentId(EnchantmentSlot(SOCK_ENCHANTMENT_SLOT + gemSlot));

    if (!enchantId)
        return 0;

    return enchantId;
#endif
}

// Silvermoon 1.6.20 (S): cash-out. A random bot with broken gear and less money than a full repair
// sells what it would otherwise auction, craft with, disenchant or bank (below rare; quest items,
// tools and the Hearthstone stay). Cavol, all gear at 0 and 2 silver, carried 1g 23s of gems, a
// Gold Bar and wool marked for the auction house - from a zone with no auction house.
// Silvermoon 1.7 (S: Omandric sold his broken green mace and fought on with a white Club): a broken
// weapon or armor piece, green or better, that beats what is in its slot now is never sold, auctioned,
// disenchanted or banked. It waits in the bags, the next repair-all mends it and the equip logic puts
// it back on.
static bool SilvermoonKeepForRepair(Player* bot, ItemPrototype const* proto, Item* item)
{
    if (!proto || !item || (proto->Class != ITEM_CLASS_WEAPON && proto->Class != ITEM_CLASS_ARMOR) || proto->Quality < ITEM_QUALITY_UNCOMMON)
        return false;
    if (item->GetUInt32Value(ITEM_FIELD_MAXDURABILITY) == 0 || item->GetUInt32Value(ITEM_FIELD_DURABILITY) > 0)
        return false;
    if (item->IsEquipped() || bot->CanUseItem(proto) != EQUIP_ERR_OK)
        return false;
    uint8 slot = bot->FindEquipSlot(proto, NULL_SLOT, true);
    if (slot >= EQUIPMENT_SLOT_END)
        return false;
    Item* old = bot->GetItemByPos(INVENTORY_SLOT_BAG_0, slot);
    if (!old || old == item)
        return true;
    ItemPrototype const* op = old->GetProto();
    if (!op)
        return true;
    if (proto->Quality > op->Quality)
        return true;
    if (proto->Class == ITEM_CLASS_WEAPON && op->Class == ITEM_CLASS_WEAPON && proto->Delay && op->Delay)
    {
        float newDps = (proto->Damage[0].DamageMin + proto->Damage[0].DamageMax) / 2.0f / (proto->Delay / 1000.0f);
        float oldDps = (op->Damage[0].DamageMin + op->Damage[0].DamageMax) / 2.0f / (op->Delay / 1000.0f);
        if (newDps >= oldDps * 1.1f)
            return true;
    }
    return proto->Quality == op->Quality && proto->ItemLevel > op->ItemLevel;
}

bool SilvermoonTraderHolds(uint32 guid, uint32 itemId);   // SilvermoonMgr.cpp (1.8.11 AH traders)
bool SilvermoonUnsoldTagged(uint32 guid, uint32 itemId);  // SilvermoonMgr.cpp (1.8.20)
uint32 SilvermoonEnchantMatPrice(uint32 itemId);          // below (1.8.21)

ItemUsage ItemUsageValue::Calculate()
{
    // 1.8.11 (S: "flag a couple of bots who do resale buy"): what a trader bot bought to flip waits for
    // its own repost - never vendored or auctioned the normal way
    {
        ItemQualifier tq(qualifier, false);
        if (SilvermoonTraderHolds(bot->GetGUIDLow(), tq.GetId()))
            return ItemUsage::ITEM_USAGE_KEEP;
        // 1.8.20 (S): came back from the auction house unsold once - a random bot vendors it now (unless it can wear
        // it or a quest needs it: those keep their usage)
        if (sRandomPlayerbotMgr.IsRandomBot(bot) && !SilvermoonIsOwn(bot) && SilvermoonUnsoldTagged(bot->GetGUIDLow(), tq.GetId()))
        {
            ItemUsage stock = CalculateStock();
            if (stock == ItemUsage::ITEM_USAGE_EQUIP || stock == ItemUsage::ITEM_USAGE_QUEST || stock == ItemUsage::ITEM_USAGE_USE ||
                stock == ItemUsage::ITEM_USAGE_AMMO || stock == ItemUsage::ITEM_USAGE_SKILL)
                return stock;
            return ItemUsage::ITEM_USAGE_VENDOR;
        }
    }
    ItemUsage usage = CalculateStock();
    if (usage == ItemUsage::ITEM_USAGE_VENDOR || usage == ItemUsage::ITEM_USAGE_AH || usage == ItemUsage::ITEM_USAGE_BROKEN_AH ||
        usage == ItemUsage::ITEM_USAGE_DISENCHANT || usage == ItemUsage::ITEM_USAGE_BANK || usage == ItemUsage::ITEM_USAGE_NONE)
    {
        ItemQualifier keepQualifier(qualifier, false);
        ItemPrototype const* keepProto = sObjectMgr.GetItemPrototype(keepQualifier.GetId());
        if (keepProto && SilvermoonKeepForRepair(bot, keepProto, CurrentItem(keepProto, bot)))
            return ItemUsage::ITEM_USAGE_KEEP;
    }
    if (usage != ItemUsage::ITEM_USAGE_AH && usage != ItemUsage::ITEM_USAGE_BROKEN_AH && usage != ItemUsage::ITEM_USAGE_SKILL &&
        usage != ItemUsage::ITEM_USAGE_DISENCHANT && usage != ItemUsage::ITEM_USAGE_BANK)
        return usage;
    if (SilvermoonIsOwn(bot) || !sRandomPlayerbotMgr.IsRandomBot(bot) || !SilvermoonCashOut(bot))
        return usage;
    ItemQualifier itemQualifier(qualifier, false);
    ItemPrototype const* proto = sObjectMgr.GetItemPrototype(itemQualifier.GetId());
    if (!proto || !proto->SellPrice || proto->Quality >= ITEM_QUALITY_RARE || proto->Class == ITEM_CLASS_QUEST ||
        proto->Bonding == BIND_QUEST_ITEM)
        return usage;
    // gathered materials going to the AH stay there while the deposit is payable (S, 1.6.21)
    if (usage == ItemUsage::ITEM_USAGE_AH && proto->Class == ITEM_CLASS_TRADE_GOODS &&
        (proto->SubClass == ITEM_SUBCLASS_HERB || proto->SubClass == ITEM_SUBCLASS_METAL_STONE ||
         proto->SubClass == ITEM_SUBCLASS_LEATHER || proto->SubClass == ITEM_SUBCLASS_CLOTH) &&
        GetAhDepositCost(proto, 1) <= bot->GetMoney())
        return usage;
    uint32 id = proto->ItemId;
    if (id == 6948 || id == 2901 || id == 7005 || id == 5956 || id == 6219 || id == 6218 ||
        (proto->Class == ITEM_CLASS_WEAPON && proto->SubClass == ITEM_SUBCLASS_WEAPON_FISHING_POLE))
        return usage;
    return ItemUsage::ITEM_USAGE_VENDOR;
}

ItemUsage ItemUsageValue::CalculateStock()
{
    ItemQualifier itemQualifier(qualifier, false);
    uint32 itemId = itemQualifier.GetId();
    if (!itemId)
        return ItemUsage::ITEM_USAGE_NONE;

    const ItemPrototype* proto = sObjectMgr.GetItemPrototype(itemId);
    if (!proto)
        return ItemUsage::ITEM_USAGE_NONE;

    // Silvermoon (S): your item rules (sell / auction / keep) win for your own characters
    if (SilvermoonIsOwn(bot))
        switch (SilvermoonItemRule(bot->GetGUIDLow(), itemId))
        {
            case 1: return ItemUsage::ITEM_USAGE_VENDOR;
            case 2: return ItemUsage::ITEM_USAGE_AH;
            case 4: return ItemUsage::ITEM_USAGE_KEEP;
            case 5: return ItemUsage::ITEM_USAGE_BANK;     // 1.7.8: "bank" rule
            default: break;
        }

    // Silvermoon (S): white trade goods and white junk (misc) on your own characters - always-online
    // alts and your character on Auto - go to the vendor unless one of the character's professions
    // uses them; those are marked for the bank. Random bots keep their own sell-everything rules.
    // Silvermoon (S): things your characters must never sell or lose - the Hearthstone, and the
    // tools of the professions they have (fishing poles, Mining Pick, Skinning Knife, Blacksmith
    // Hammer, Arclight Spanner, Runed Copper Rod). Mommy's Hearthstone (a white "junk" item) and
    // Fishing Pole were marked for the vendor and then destroyed when her bags filled up.
    if (SilvermoonIsOwn(bot))
    {
        if (itemId == 6948)
            return ItemUsage::ITEM_USAGE_KEEP;
        if (proto->Class == ITEM_CLASS_WEAPON && proto->SubClass == ITEM_SUBCLASS_WEAPON_FISHING_POLE && bot->HasSkill(SKILL_FISHING))
            return ItemUsage::ITEM_USAGE_KEEP;
        if ((itemId == 2901 && bot->HasSkill(SKILL_MINING)) || (itemId == 7005 && bot->HasSkill(SKILL_SKINNING)) ||
            (itemId == 5956 && bot->HasSkill(SKILL_BLACKSMITHING)) || (itemId == 6219 && bot->HasSkill(SKILL_ENGINEERING)) ||
            (itemId == 6218 && bot->HasSkill(SKILL_ENCHANTING)))
            return ItemUsage::ITEM_USAGE_KEEP;
        // white "junk" with a use (an on-use spell) isn't junk
        if (proto->Class == ITEM_CLASS_MISC && proto->Spells[0].SpellId)
            return ItemUsage::ITEM_USAGE_KEEP;
    }

    // trade goods policy (S): keep all, keep the ones its professions use (default), or neither
    if (proto->Class == ITEM_CLASS_TRADE_GOODS && SilvermoonIsOwn(bot))
    {
        uint8 tg = SilvermoonPolicyFor(bot->GetGUIDLow()).tradeGoods;
        if (tg == 1)
            return ItemUsage::ITEM_USAGE_KEEP;
        if (tg == 2 && (IsItemNeededForSkill(proto) || IsItemUsefulForSkill(proto) || IsItemNeededForUsefullCraft(proto, false)))
            return ItemUsage::ITEM_USAGE_KEEP;
        // ...and what its gathering professions bring in (S: Mommy, an herbalist, sold her
        // Peacebloom and Silverleaf - no crafting profession of hers "uses" herbs)
        if (tg == 2)
        {
            std::string name = proto->Name1;
            bool herb = proto->SubClass == 9;
            bool ore = name.find(" Ore") != std::string::npos || name.find(" Stone") != std::string::npos;
            bool leather = name.find("Leather") != std::string::npos || name.find(" Hide") != std::string::npos;
            if ((herb && bot->HasSkill(SKILL_HERBALISM)) || (ore && bot->HasSkill(SKILL_MINING)) || (leather && bot->HasSkill(SKILL_SKINNING)))
                return ItemUsage::ITEM_USAGE_KEEP;
        }
    }
    if (proto->Quality == ITEM_QUALITY_NORMAL && !sRandomPlayerbotMgr.IsRandomBot(bot) &&
        (proto->Class == ITEM_CLASS_TRADE_GOODS || (proto->Class == ITEM_CLASS_MISC && proto->SubClass == ITEM_SUBCLASS_JUNK)))
    {
        if (IsItemNeededForSkill(proto) || IsItemUsefulForSkill(proto) || IsItemNeededForUsefullCraft(proto, false))
            return ItemUsage::ITEM_USAGE_BANK;
        return ItemUsage::ITEM_USAGE_VENDOR;
    }

    // Silvermoon auto mode: S's own character playing itself (self-bot) sells only grey junk and
    // keeps everything else - nothing is auctioned, destroyed or swapped in or out of its gear
    // (S, 2026-11-24: it does equip upgrades - weapons, armor and bags it can use are judged by the
    // normal equip rules; a policy such as "ask me before equipping BoE" can limit this later)
    if (ai->IsRealPlayer())
    {
        // gear first, whatever its quality: a grey Flimsy Chain Vest for an empty chest slot is an
        // upgrade, not junk (S: Mommy kept it in the bags and sold it as grey)
        if (proto->Class == ITEM_CLASS_WEAPON || proto->Class == ITEM_CLASS_ARMOR || proto->Class == ITEM_CLASS_CONTAINER)
        {
            ItemUsage equip = QueryItemUsageForEquip(itemQualifier, bot);
            if (equip == ItemUsage::ITEM_USAGE_EQUIP)
                return equip;
            // 1.8.2 (S: Chino kept the Ragged Leather Vest and the Boar Handler Gloves in his bags with
            // his chest and hands bare): armor with no stats scores 0 for the spec, so for an empty slot
            // it's only "wear it if nothing else" - which this check then sold as grey/white gear.
            // Any armor beats a bare slot.
            if (equip == ItemUsage::ITEM_USAGE_BAD_EQUIP && proto->Class == ITEM_CLASS_ARMOR)
                return equip;
            // blues it won't wear go to the auction house (S), when they can be sold there
            if (proto->Class != ITEM_CLASS_CONTAINER && proto->Quality == ITEM_QUALITY_RARE && proto->Bonding != BIND_WHEN_PICKED_UP)
                return ItemUsage::ITEM_USAGE_AH;
            // policy (S): "disenchant green items" - greens it won't wear, with Enchanting
            if (proto->Class != ITEM_CLASS_CONTAINER && proto->Quality == ITEM_QUALITY_UNCOMMON && proto->DisenchantID &&
                ai->HasSkill(SKILL_ENCHANTING) && SilvermoonPolicyFor(bot->GetGUIDLow()).disenchant)
                return ItemUsage::ITEM_USAGE_DISENCHANT;
            // grey and white gear it isn't going to wear (not an upgrade, or not for its class) is sold (S)
            if (proto->Quality <= ITEM_QUALITY_NORMAL && proto->Class != ITEM_CLASS_CONTAINER)
                return ItemUsage::ITEM_USAGE_VENDOR;
        }
        if (proto->Quality == ITEM_QUALITY_POOR)
            return ItemUsage::ITEM_USAGE_VENDOR;
        return ItemUsage::ITEM_USAGE_KEEP;
    }

    //FORCE
    ForceItemUsage forceUsage = AI_VALUE2_EXISTS(ForceItemUsage, "force item usage", proto->ItemId, ForceItemUsage::FORCE_USAGE_NONE);

    if (forceUsage == ForceItemUsage::FORCE_USAGE_GREED)
        return ItemUsage::ITEM_USAGE_FORCE_GREED;

    if (forceUsage == ForceItemUsage::FORCE_USAGE_NEED)
        return ItemUsage::ITEM_USAGE_FORCE_NEED;

    if (forceUsage == ForceItemUsage::FORCE_USAGE_KEEP)
    {
        ItemUsage equip = QueryItemUsageForEquip(itemQualifier, bot);
        if (equip == ItemUsage::ITEM_USAGE_EQUIP || equip == ItemUsage::ITEM_USAGE_BAD_EQUIP || equip == ItemUsage::ITEM_USAGE_BROKEN_EQUIP)
            return equip;
        return ItemUsage::ITEM_USAGE_KEEP;
    }

    if (forceUsage == ForceItemUsage::FORCE_USAGE_EQUIP)
    {
        ItemUsage equip = QueryItemUsageForEquip(itemQualifier, bot);
        if (equip == ItemUsage::ITEM_USAGE_EQUIP || equip == ItemUsage::ITEM_USAGE_BAD_EQUIP || equip == ItemUsage::ITEM_USAGE_BROKEN_EQUIP)
            return equip;
        if (bot->CanUseItem(proto) == EQUIP_ERR_OK && proto->InventoryType != INVTYPE_NON_EQUIP)
            return ItemUsage::ITEM_USAGE_EQUIP;
        return ItemUsage::ITEM_USAGE_KEEP;
    }

    if (forceUsage == ForceItemUsage::FORCE_USAGE_BAG)
        return ItemUsage::ITEM_USAGE_KEEP;

    if (bot->GetGuildId())
    {
        std::vector<GuildShareItemEntry> shareList = AI_VALUE(std::vector<GuildShareItemEntry>, "guild share list");
        if (!shareList.empty())
        {
            for (const auto& entry : shareList)
            {
                if (entry.itemId == itemId)
                    return ItemUsage::ITEM_USAGE_KEEP;

                ItemPrototype const* craftProto = sObjectMgr.GetItemPrototype(entry.itemId);
                if (craftProto)
                {
                    std::vector<std::pair<uint32, uint32>> reagents = GetAllReagentItemIdsForCraftingItem(craftProto);
                    for (const auto& [reagentId, reagentCount] : reagents)
                    {
                        if (reagentId == itemId)
                            return ItemUsage::ITEM_USAGE_KEEP;
                    }
                }
            }
        }
    }

    //KEEP HEARTHSTONE/SCOURGESTONE
    if (proto->ItemId == 6948 || proto->ItemId == 40582)
        return ItemUsage::ITEM_USAGE_KEEP;

    //WARLOCKS GOT TO KEEP SOULSHARDS (keep at least 10)
    if (bot->getClass() == CLASS_WARLOCK && proto->ItemId == 6265 && CurrentStacks(ai, proto) <= 10)
        return ItemUsage::ITEM_USAGE_KEEP;

    //SKILL
    if (ai->HasActivePlayerMaster())
    {
        if (IsItemUsefulForSkill(proto))
            return ItemUsage::ITEM_USAGE_SKILL;

        if (IsItemNeededForSkill(proto))
        {
            float stacks = CurrentStacks(ai, proto);
            if (stacks < 1)
                return ItemUsage::ITEM_USAGE_SKILL; //Buy more.
            else if (stacks == 1)
                return ItemUsage::ITEM_USAGE_KEEP; //Keep in inventory.
        }
    }
    else
    {
        bool needItem = false;

        if (IsItemNeededForSkill(proto))
        {
            float stacks = CurrentStacks(ai, proto);
            if (stacks < 1)
                return ItemUsage::ITEM_USAGE_SKILL; //Buy more.
            else if (stacks == 1)
                return ItemUsage::ITEM_USAGE_KEEP; //Keep in inventory.
        }
        else
        {
            bool lowBagSpace = AI_VALUE(uint8, "bag space") > 50;

            if (proto->Class == ITEM_CLASS_TRADE_GOODS || proto->Class == ITEM_CLASS_MISC || proto->Class == ITEM_CLASS_REAGENT)
                needItem =!ai->HasCheat(BotCheatMask::item) && IsItemNeededForUsefullCraft(proto, lowBagSpace);
            else if (proto->Class == ITEM_CLASS_RECIPE)
            {
                if (bot->HasSpell(GetRecipeSpell(proto)))
                    needItem = false;
                else
                    needItem = bot->CanUseItem(proto) == EQUIP_ERR_OK;
            }
        }

        if (needItem)
        {
            float stacks = CurrentStacks(ai, proto);

            if (proto->Class == ITEM_CLASS_RECIPE && stacks > 0) //Only buy one recipe.
                return ItemUsage::ITEM_USAGE_KEEP;

            if (stacks < 1)
                return ItemUsage::ITEM_USAGE_SKILL; //Buy more.
            // Silvermoon (S): materials that still give profession skill-ups are held, not sold or
            // auctioned - up to 4 stacks (was 1), e.g. 5-6 stacks of Linen Cloth with First Aid
            else if (stacks <= 4)
                return ItemUsage::ITEM_USAGE_KEEP; //Do not buy more.
        }
    }

    //USE
    if (proto->Class == ITEM_CLASS_KEY)
        return ItemUsage::ITEM_USAGE_USE;

    if (proto->Class == ITEM_CLASS_CONSUMABLE && !ai->HasCheat(BotCheatMask::item))
    {
        std::string foodType = "";

        if (IsHpFoodOrDrink(proto))
        {
            foodType = "food";
        }
        else if (IsManaFoodOrDrink(proto))
        {
            foodType = "drink";
        }
        else if (IsHealingPotion(proto))
        {
            foodType = "healing potion";
        }
        else if (IsManaPotion(proto))
        {
            foodType = "mana potion";
        }
        else if (IsBandage(proto))
        {
            foodType = "bandage";
        }

        bool botHasHealingSpells = bot->getClass() == CLASS_PALADIN || bot->getClass() == CLASS_PRIEST || bot->getClass() == CLASS_DRUID || bot->getClass() == CLASS_SHAMAN;

        //itemlevel 1 consumables are mostly level-independent
        bool isAppropriateConsumableLevel = proto->RequiredLevel <= bot->GetLevel()
            && (proto->ItemLevel == 1 || proto->ItemLevel >= bot->GetLevel());

        bool isAppropriateConsumable = isAppropriateConsumableLevel
            && (IsHpFoodOrDrink(proto) || IsHealingPotion(proto) || (IsBandage(proto) && !botHasHealingSpells) || (bot->HasMana() && (IsManaFoodOrDrink(proto) || IsManaPotion(proto))));

        if (isAppropriateConsumable && bot->CanUseItem(proto) == EQUIP_ERR_OK)
        {
            float stacks = BetterStacks(proto, foodType);

            if (stacks < 1)
            {
                stacks += CurrentStacks(ai, proto);

                if (stacks < 1)
                    return ItemUsage::ITEM_USAGE_USE; //Buy some to get to 1 stack
                else if (stacks < 2)       
                    return ItemUsage::ITEM_USAGE_KEEP; //Keep the item if less than 2 stack
            }
        }
    }

    if (proto->Class == ITEM_CLASS_REAGENT && SpellsUsingItem(proto->ItemId, bot).size())
    {
        float stacks = CurrentStacks(ai, proto);

        if (stacks < 1)
            return ItemUsage::ITEM_USAGE_USE;
        else if (stacks < 2)
            return ItemUsage::ITEM_USAGE_KEEP;
    }

    //EQUIP
    if (MountValue::GetMountSpell(itemId) && bot->CanUseItem(proto) == EQUIP_ERR_OK && MountValue::GetSpeed(MountValue::GetMountSpell(itemId)))
    {
        std::vector<MountValue> mounts = AI_VALUE(std::vector<MountValue>, "mount list");

        if (mounts.empty())
            return ItemUsage::ITEM_USAGE_EQUIP;

        uint32 newSpeed[2] = { MountValue::GetSpeed(MountValue::GetMountSpell(itemId), false), MountValue::GetSpeed(MountValue::GetMountSpell(itemId), true) };

        bool hasBetterMount = false, hasSameMount = false;

        for (auto& mount : mounts)
        {
            for (bool canFly : {true, false})
            {
                if (!newSpeed[canFly])
                    continue;

                uint32 currentSpeed = mount.GetSpeed(canFly);

                if (currentSpeed > newSpeed[canFly])
                    hasBetterMount = true;
                else if (currentSpeed == newSpeed[canFly])
                    hasSameMount = true;
            }

            if (hasBetterMount)
                break;
        }

        if (!hasBetterMount)
            return hasSameMount ? ItemUsage::ITEM_USAGE_KEEP : ItemUsage::ITEM_USAGE_EQUIP;
    }

    ItemUsage equip = QueryItemUsageForEquip(itemQualifier, bot);
    if (equip != ItemUsage::ITEM_USAGE_NONE)
        return equip;

#ifdef MANGOSBOT_TWO
    if (proto->Class == ITEM_CLASS_GLYPH)
        if (!ai->HasCheat(BotCheatMask::glyph) && AI_VALUE2(bool, "glyph is upgrade", itemId))
            return ItemUsage::ITEM_USAGE_EQUIP;
#endif

    if (forceUsage == ForceItemUsage::FORCE_USAGE_EQUIP)
        return ItemUsage::ITEM_USAGE_KEEP;

    //DISENCHANT
    // Silvermoon (S): blue weapons and armor that aren't an upgrade go to the auction house first
    // (before disenchanting or selling), for every bot, when they can be sold there
    if ((proto->Class == ITEM_CLASS_ARMOR || proto->Class == ITEM_CLASS_WEAPON) && proto->Quality == ITEM_QUALITY_RARE &&
        proto->Bonding != BIND_WHEN_PICKED_UP)
    {
        ItemUsage equip = QueryItemUsageForEquip(itemQualifier, bot);
        if (equip != ItemUsage::ITEM_USAGE_EQUIP && equip != ItemUsage::ITEM_USAGE_BAD_EQUIP && equip != ItemUsage::ITEM_USAGE_BROKEN_EQUIP)
            return ItemUsage::ITEM_USAGE_AH;
    }
    // Silvermoon (S): your own characters disenchant only with the "disenchant green items" policy,
    // and then only greens (blues and epics are kept)
    bool ownDisenchant = !SilvermoonIsOwn(bot) ||
        (SilvermoonPolicyFor(bot->GetGUIDLow()).disenchant && proto->Quality == ITEM_QUALITY_UNCOMMON);
    if ((proto->Class == ITEM_CLASS_ARMOR || proto->Class == ITEM_CLASS_WEAPON) && proto->Bonding != BIND_WHEN_PICKED_UP &&
        ai->HasSkill(SKILL_ENCHANTING) && proto->Quality >= ITEM_QUALITY_UNCOMMON && ownDisenchant)
    {
        if (proto->DisenchantID)
        {

#ifndef MANGOSBOT_ZERO
            // 2.0.x addon: Check player enchanting level against the item disenchanting requirements
            int32 item_disenchantskilllevel = proto->RequiredDisenchantSkill;
            if (item_disenchantskilllevel <= int32(bot->GetSkillValue(SKILL_ENCHANTING)))
            {
#endif
                Item* item = CurrentItem(proto, bot);

                //Bot has budget to replace the item it wants to disenchant.
                if (!item || !sRandomPlayerbotMgr.IsRandomBot(bot) || AI_VALUE2(uint32, "free money for", (uint32)NeedMoneyFor::tradeskill) > proto->BuyPrice)
                    return ItemUsage::ITEM_USAGE_DISENCHANT;

#ifndef MANGOSBOT_ZERO
            }
#endif
        }
    }

    //QUEST
    if (!ai->GetMaster() || !ai->SilvermoonSyncQuests() || !IsNeededForQuest(ai->GetMaster(), itemId))
    {
        if (IsNeededForQuest(bot, itemId))
            return ItemUsage::ITEM_USAGE_QUEST;
        else if (IsNeededForQuest(bot, itemId, true) && CurrentStacks(ai, proto) < 2) //Do not sell quest items unless selling a full stack will stil keep enough in inventory.
            return ItemUsage::ITEM_USAGE_KEEP;
    }

    // Silvermoon (S): throwing weapons - see below (1.8.1: one stack worn, one spare). A
    // copy in the bags is equipped only when the ranged slot is empty, otherwise it's sold.
    if (proto->Class == ITEM_CLASS_WEAPON && proto->SubClass == ITEM_SUBCLASS_WEAPON_THROWN &&
        (bot->getClass() == CLASS_ROGUE || bot->getClass() == CLASS_WARRIOR))
    {
        Item* ranged = bot->GetItemByPos(INVENTORY_SLOT_BAG_0, EQUIPMENT_SLOT_RANGED);
        if (!ranged && bot->CanUseItem(proto) == EQUIP_ERR_OK)
            return ItemUsage::ITEM_USAGE_EQUIP;
        // 1.8.1 (S: Guile still bought several stacks of throwing axes): in 1.12 thrown weapons come
        // in stacks of up to 200 and get used up, so the rule is one stack on the paper doll plus at
        // most one spare stack in the bags. A vendor's stack is bought only when the worn one is
        // below 50 and there's no spare; the old rule called a vendor's stack "keep" whenever the
        // bags held none, so it bought one, sold it as a spare, and bought again
        if (ranged && ranged->GetEntry() == proto->ItemId)
        {
            uint32 worn = ranged->GetCount();
            uint32 total = bot->GetItemCount(proto->ItemId);
            uint32 spare = total > worn ? total - worn : 0;
            if (!spare)
                return worn < 50 ? ItemUsage::ITEM_USAGE_AMMO : ItemUsage::ITEM_USAGE_NONE;
            return spare <= std::max<uint32>(proto->GetMaxStackSize(), 1u) ? ItemUsage::ITEM_USAGE_KEEP : ItemUsage::ITEM_USAGE_VENDOR;
        }
        return ItemUsage::ITEM_USAGE_VENDOR;
    }

    // AMMO
if ((proto->Class == ITEM_CLASS_PROJECTILE || 
     (proto->Class == ITEM_CLASS_WEAPON && proto->SubClass == ITEM_SUBCLASS_WEAPON_THROWN)) &&
    bot->CanUseItem(proto) == EQUIP_ERR_OK)
{
    if ((bot->getClass() == CLASS_HUNTER && proto->Class != ITEM_CLASS_WEAPON) ||
        bot->getClass() == CLASS_ROGUE ||
        bot->getClass() == CLASS_WARRIOR)
    {
        Item* const pItem = bot->GetItemByPos(INVENTORY_SLOT_BAG_0, EQUIPMENT_SLOT_RANGED);
        if (pItem)
        {
            uint32 ammoClass = ITEM_CLASS_PROJECTILE;
            uint32 subClass = 0;

            switch (pItem->GetProto()->SubClass)
            {
                case ITEM_SUBCLASS_WEAPON_GUN:
                    subClass = ITEM_SUBCLASS_BULLET;
                    break;
                case ITEM_SUBCLASS_WEAPON_BOW:
                case ITEM_SUBCLASS_WEAPON_CROSSBOW:
                    subClass = ITEM_SUBCLASS_ARROW;
                    break;
                case ITEM_SUBCLASS_WEAPON_THROWN:
                    ammoClass = ITEM_CLASS_WEAPON;
                    subClass = ITEM_SUBCLASS_WEAPON_THROWN;
                    break;
            }

            if (proto->Class == ammoClass && proto->SubClass == subClass)
            {
                uint32 currentAmmoId = bot->GetUInt32Value(PLAYER_AMMO_ID);
                const ItemPrototype* currentAmmoProto = nullptr;
                if (currentAmmoId)
                    currentAmmoProto = sObjectMgr.GetItemPrototype(currentAmmoId);

                float betterAmmoStacks = BetterStacks(proto, "ammo"); // how much better ammo we have
                float needAmmo = (bot->getClass() == CLASS_HUNTER) ? 8 : 2;

                if (ai->HasCheat(BotCheatMask::item))
                    needAmmo = 1;

                                    // fallback: equip any ammo if no ammo equipped
                if (!currentAmmoId)
                {
                                    // check if this proto exists in bags
                if (ai->HasItemInInventory(proto->ItemId))
                return ItemUsage::ITEM_USAGE_EQUIP;
                }

                // If no better ammo exists
                if (betterAmmoStacks <= 0)
                {
                    // Equip this ammo if not already equipped
                    if (currentAmmoId != proto->ItemId)
                        return ItemUsage::ITEM_USAGE_EQUIP;
                }

                // If this ammo is already equipped or after equipping
                float totalStacks = betterAmmoStacks + CurrentStacks(ai, proto);

                if (totalStacks < needAmmo)            // Not enough ammo, buy more
                    return ItemUsage::ITEM_USAGE_AMMO;
                else if (totalStacks < needAmmo + 1)   // Enough ammo, but keep it
                    return ItemUsage::ITEM_USAGE_KEEP;
            }
        }
    }
}

    //KEEP
    if (proto->Quality >= ITEM_QUALITY_EPIC && sPlayerbotAIConfig.botsSaveEpics && !sRandomPlayerbotMgr.IsRandomBot(bot))
        return ItemUsage::ITEM_USAGE_KEEP;

    // Silvermoon 1.8.21: enchanting materials the bot's own professions don't use (those were kept above) go to the
    // auction house - not to the bank for later - while the deposit is payable; otherwise they wait in the bags
    if (sRandomPlayerbotMgr.IsRandomBot(bot) && !SilvermoonIsOwn(bot) && !proto->SellPrice && SilvermoonEnchantMatPrice(itemId))
        return GetAhDepositCost(proto, 1) <= bot->GetMoney() ? ItemUsage::ITEM_USAGE_AH : ItemUsage::ITEM_USAGE_KEEP;

    //BANK - items for future use
    if (!ai->HasActivePlayerMaster() && sRandomPlayerbotMgr.IsFreeBot(bot))
    {
        if (IsItemUsefulForFutureEquip(proto))
            return ItemUsage::ITEM_USAGE_BANK;

        if (IsItemUsefulForFutureCraft(proto))
            return ItemUsage::ITEM_USAGE_BANK;
    }

    if (proto->Class == ItemClass::ITEM_CLASS_CONSUMABLE)
    {
        uint8 maxExpansionCharacterLevel = 60;
#ifdef MANGOSBOT_ONE
        maxExpansionCharacterLevel = 70;
#endif
#ifdef MANGOSBOT_TWO
        maxExpansionCharacterLevel = 80;
#endif

        //keep relevant class consumables (e.g. rogue poisons)
        if (proto->AllowableClass == bot->getClass() && proto->RequiredLevel + 6 >= bot->GetLevel())
        {
            if (bot->GetLevel() == maxExpansionCharacterLevel && proto->RequiredLevel + 6 >= bot->GetLevel())
            {
                return ItemUsage::ITEM_USAGE_USE;
            }

            if (bot->GetLevel() == maxExpansionCharacterLevel && proto->RequiredLevel + 10 >= bot->GetLevel())
            {
                return ItemUsage::ITEM_USAGE_USE;
            }
        }
    }

    uint32 ahPrice = 0;

    //VENDOR/AH
    if (proto->SellPrice > 0 || AI_VALUE2_EXISTS(int, "manual int", "expected ah sell price for " + std::to_string(itemId),-1) != 0)
    {
        ItemUsage sellUsage = ItemUsage::ITEM_USAGE_VENDOR;

        if (!ai->HasActivePlayerMaster())
        {
            uint32 maxSellPrice = proto->SellPrice;

            if (proto->Stackable)
                maxSellPrice *= proto->Stackable;

            uint32 minimumSellPrice = bot->GetMoney() / 1000;

            if (maxSellPrice < minimumSellPrice) //Do not loot items less than 0.1% of bot's gold per stack. 
                sellUsage = ItemUsage::ITEM_USAGE_NONE;
        }

#ifdef MANGOSBOT_TWO
        if(bot->GetMapId() == 609)
            return sellUsage;
#endif

        //if item value is significantly higher than its vendor sell price and we actually have money to place the item on ah.
        uint32 ahMoney = AI_VALUE2(uint32, "free money for", (uint32)NeedMoneyFor::ah);

        // Silvermoon patch: broke with gear to repair: sell to a vendor right away for quick money.
        // (An earlier version also vendored whenever "free money for ah" was 0 - that is money
        // left after reserves, 0 for most bots - and the auction houses emptied to ~50 listings.
        // Now only a deposit the bot really can't pay sends the item to a vendor, below.)
        // gathered materials the bot can't craft with (it already kept what its crafting needs,
        // above): with two or more it posts them on the AH instead of vendoring them, broke or not
        // (bots carried hundreds of herbs while the AH saw about 30 material listings a day)
        bool spareMaterials = proto->Class == ITEM_CLASS_TRADE_GOODS && proto->Stackable > 1 &&
            bot->GetItemCount(proto->ItemId) >= 2 && sRandomPlayerbotMgr.IsRandomBot(bot);

        // Silvermoon (S, 1.6.21): gathered materials (herbs, ore and stone, leather, cloth) the bot's own
        // professions don't use - those were kept above - go to the auction house at its next visit,
        // whatever its bag fill or how small the markup, even a single one. Only a deposit it can't
        // pay, or an AH price that wouldn't beat the vendor after the deposit, sends them to a vendor.
        if (sRandomPlayerbotMgr.IsRandomBot(bot) && proto->Class == ITEM_CLASS_TRADE_GOODS &&
            (proto->SubClass == ITEM_SUBCLASS_HERB || proto->SubClass == ITEM_SUBCLASS_METAL_STONE ||
             proto->SubClass == ITEM_SUBCLASS_LEATHER || proto->SubClass == ITEM_SUBCLASS_CLOTH) &&
            !SilvermoonSoldByVendor(itemId))
        {
            Item* mat = CurrentItem(proto, bot);
            uint32 matCount = mat ? mat->GetCount() : 1;
            uint32 deposit = GetAhDepositCost(proto, matCount);
            uint32 ah = ItemUsageValue::GetBotSellPrice(proto, bot) * matCount;
            uint32 vendor = proto->SellPrice * matCount;
            if (deposit <= bot->GetMoney() && ah >= deposit && ah - deposit >= vendor)
                return ItemUsage::ITEM_USAGE_AH;
            return sellUsage;
        }

        if (!ahMoney && AI_VALUE(uint8, "bag space") > 80 && !spareMaterials)
            return sellUsage;
        // ...except rare and better: those are worth far more on the AH (3 blues were listed in
        // 3 days while bots vendored them), so they keep going there whenever the deposit is payable
        if (AI_VALUE(bool, "should repair") && !AI_VALUE(bool, "can repair") && proto->Quality < ITEM_QUALITY_RARE && !spareMaterials)
            return sellUsage;

        if (!IsMoreProfitableToSellToAHThanToVendor(proto, bot))
            return sellUsage;

        Item* item = CurrentItem(proto, bot);
        uint32 count = item ? item->GetCount() : 1;

        uint32 sellPrice = proto->SellPrice * count;

        uint32 depositCost = GetAhDepositCost(proto, count);
        
        uint32 ahPrice = ItemUsageValue::GetBotSellPrice(proto, bot) * count;

        if(proto->SellPrice == 0)
            SET_AI_VALUE2(int, "manual int", "expected ah sell price for " + std::to_string(itemId), ahPrice);

        if (SilvermoonSoldByVendor(itemId))
            return sellUsage; // Silvermoon patch: anyone can buy this from a vendor, so it does not belong on the AH

        if (ahPrice < depositCost)
            return sellUsage; //The AH desposit is higher than the money gained.

        if (ahPrice - depositCost < sellPrice)
            return sellUsage; //It costs more to AH then sell.

        if (ahPrice - depositCost - sellPrice < bot->GetMoney() / 500)
            return sellUsage; //Do not move to AH for items with less than 0.2% of bots gold markup.

        // Silvermoon patch: gear and other non-materials only go to the AH when it is clearly worth
        // the trip (at least 1.5x vendor and 50 silver more), and not at all once the bags are
        // filling up away from a city - a bot kept a bag of low greens for hours waiting to reach an AH.
        // Trade goods (ore, herbs, cloth, leather) keep the stock rules.
        // Green and better gear keeps the stock AH rules (the margin rule above emptied the AH of
        // gear): it only goes to a vendor when the bags are nearly full away from a city.
        if (proto->Class != ITEM_CLASS_TRADE_GOODS && !RandomPlayerbotMgr::SilvermoonIsCrafter(bot->GetGUIDLow())) // crafters sell what they make
        {
            uint32 ahNet = ahPrice - depositCost;
            bool gear = proto->Quality >= ITEM_QUALITY_UNCOMMON && (proto->Class == ITEM_CLASS_WEAPON || proto->Class == ITEM_CLASS_ARMOR);
            if (!gear && (ahNet * 2 < sellPrice * 3 || ahNet < sellPrice + 5000))
                return sellUsage;
            if (AI_VALUE(uint8, "bag space") > (gear ? 90 : 75) && !ai->IsInCapitalCity())
                return sellUsage;
        }

        if (depositCost > bot->GetMoney())
            return sellUsage; // Silvermoon: can't pay the deposit at all - vendor it, whatever the bag space
        if (depositCost > ahMoney && AI_VALUE(uint8, "bag space") > 80)
            return sellUsage; //We simply do not have the money to put this on AH.

        if(!item) 
            return ItemUsage::ITEM_USAGE_AH;   //We can't determine if this item is soulboud (yet) or broken so we assume we can AH this.      

        bool soulBound = (proto->Bonding == BIND_WHEN_EQUIPPED) && item->IsSoulBound();

        if (soulBound)
            return sellUsage; //Item is soulbound so can't AH.

        uint32 repairCost = RepairCostValue::RepairCost(item);

        if (ahPrice < proto->SellPrice + repairCost)
            return sellUsage;  //Repairing costs more than the AH profit.

        if (repairCost > 0)
            return ItemUsage::ITEM_USAGE_BROKEN_AH; //Keep until repaired so we can AH later.

        return ItemUsage::ITEM_USAGE_AH;
    }

    //NONE
    return ItemUsage::ITEM_USAGE_NONE;
}

ItemUsage ItemUsageValue::QueryItemUsageForEquip(ItemQualifier& itemQualifier, Player* bot)
{
    PlayerbotAI* ai = bot->GetPlayerbotAI();
    AiObjectContext* context = ai->GetAiObjectContext();
    ChatHelper* chat = ai->GetChatHelper();
    ItemPrototype const* itemProto = itemQualifier.GetProto();

    if (bot->CanUseItem(itemProto) != EQUIP_ERR_OK)
        return ItemUsage::ITEM_USAGE_NONE;

    if (itemProto->InventoryType == INVTYPE_NON_EQUIP)
        return ItemUsage::ITEM_USAGE_NONE;

    // Silvermoon patch: warriors and rogues never use a held-in-off-hand item (orbs, tomes,
    // lanterns): their off hand is for a weapon, or a shield for warriors.
    if (itemProto->InventoryType == INVTYPE_HOLDABLE && (bot->getClass() == CLASS_WARRIOR || bot->getClass() == CLASS_ROGUE))
        return ItemUsage::ITEM_USAGE_NONE;

    uint16 dest;

    std::list<Item*> items = AI_VALUE2(std::list<Item*>, "inventory items", chat->formatItem(itemQualifier));
    InventoryResult result;
    if (!items.empty())
    {
        result = bot->CanEquipItem(NULL_SLOT, dest, items.front(), true, false);
    }
    else
    {
        result = RandomPlayerbotMgr::CanEquipUnseenItem(bot, NULL_SLOT, dest, itemProto->ItemId);
    }

    if (result != EQUIP_ERR_OK)
        return ItemUsage::ITEM_USAGE_NONE;

    if (itemProto->Class == ITEM_CLASS_QUIVER)
    {
        Item* equippedRangedWeapon = bot->GetWeaponForAttack(WeaponAttackType::RANGED_ATTACK, false, false);

        if (bot->getClass() == CLASS_HUNTER && equippedRangedWeapon)
        {
            ItemPrototype const* rangedWeaponItemProto = equippedRangedWeapon->GetProto();
            if (!rangedWeaponItemProto)
                return ItemUsage::ITEM_USAGE_NONE;

            bool isCorrectQuiverTypeForCurrentWeapon = false;

            if (itemProto->SubClass == ITEM_SUBCLASS_AMMO_POUCH)
            {
                if (rangedWeaponItemProto->SubClass == ItemSubclassWeapon::ITEM_SUBCLASS_WEAPON_GUN)
                {
                    isCorrectQuiverTypeForCurrentWeapon = true;
                }
            }
            else {
                if (rangedWeaponItemProto->SubClass == ItemSubclassWeapon::ITEM_SUBCLASS_WEAPON_BOW
                    || rangedWeaponItemProto->SubClass == ItemSubclassWeapon::ITEM_SUBCLASS_WEAPON_CROSSBOW)
                {
                    isCorrectQuiverTypeForCurrentWeapon = true;
                }
            }

            if (!isCorrectQuiverTypeForCurrentWeapon)
                return ItemUsage::ITEM_USAGE_NONE;

            std::vector<Bag*> equippedQuivers = bot->GetPlayerbotAI()->GetEquippedQuivers();

            for (auto quiver : equippedQuivers)
            {
                if (quiver->GetProto()->ItemLevel < itemProto->ItemLevel)
                {
                    return ItemUsage::ITEM_USAGE_EQUIP;
                }

                if (quiver->GetProto()->ItemLevel == itemProto->ItemLevel && quiver->GetProto()->Quality < itemProto->Quality)
                {
                    return ItemUsage::ITEM_USAGE_EQUIP;
                }

                //no need to check for quiver container slots size, higher ilvl/quality checks is enough
            }
        }

        return ItemUsage::ITEM_USAGE_NONE;
    }

    if (itemProto->Class == ITEM_CLASS_CONTAINER)
    {
        if (itemProto->SubClass != ITEM_SUBCLASS_CONTAINER)
            return ItemUsage::ITEM_USAGE_NONE; //Todo add logic for non-bag containers. We want to look at professions/class and only replace if non-bag is larger than bag.

        if (GetSmallestBagSize(bot) >= itemProto->ContainerSlots)
            return ItemUsage::ITEM_USAGE_NONE;

        return ItemUsage::ITEM_USAGE_EQUIP;
    }

    bool shouldEquip = false;

    uint32 specId = sRandomItemMgr.GetPlayerSpecId(bot);

    uint32 statWeight = sRandomItemMgr.ItemStatWeight(bot, itemQualifier);
    if (statWeight)
        shouldEquip = true;

    if (itemProto->Class == ITEM_CLASS_WEAPON && !sRandomItemMgr.ShouldEquipWeaponForSpec(bot->getClass(), specId, itemProto))
        shouldEquip = false;
    if (itemProto->Class == ITEM_CLASS_ARMOR && !sRandomItemMgr.ShouldEquipArmorForSpec(bot->getClass(), specId, itemProto))
        shouldEquip = false;

    Item* oldItem = bot->GetItemByPos(dest);
    uint8 slot = dest & 255;

    ai->TellDebug(ai->GetMaster(), "Checking equip: " + chat->formatItem(itemProto) + " to " + chat->formatSlot(slot) + " vs " + (oldItem ? chat->formatItem(oldItem->GetProto()) : "empty"), "debug equip");

    if (itemProto->Class == ITEM_CLASS_WEAPON &&
        !sRandomItemMgr.ShouldEquipWeaponForSpec(bot->getClass(), specId, itemProto))
    {
        // Silvermoon 1.8.11 (S: Chino didn't put on Blade of Cunning, a quest-reward dagger far better than
        // his broken Anvilmar Knife): a level-11 rogue with no talents counts as "combat", which only
        // takes swords and maces - so a dagger was never an upgrade over a dagger. A weapon of the type
        // it already wields, or with clearly more damage per second (25%+) or replacing a broken one,
        // is still an upgrade
        ItemPrototype const* op = oldItem ? oldItem->GetProto() : nullptr;
        bool sameType = op && op->Class == ITEM_CLASS_WEAPON && op->SubClass == itemProto->SubClass;
        auto dpsOf = [](ItemPrototype const* p) { return p && p->Delay ? (p->Damage[0].DamageMin + p->Damage[0].DamageMax) / 2.0f / (p->Delay / 1000.0f) : 0.0f; };
        bool oldBroken = oldItem && oldItem->GetUInt32Value(ITEM_FIELD_MAXDURABILITY) && !oldItem->GetUInt32Value(ITEM_FIELD_DURABILITY);
        // 1.8.15 (S: "bots still buying white swords when their green weapons have stats, like Demonade" - a level 33
        // warlock swapped her green caster weapon for a white Gladius): damage per second only counts for the
        // classes that hit with their weapon, and never trades a better-quality weapon (stats) for a plainer one
        bool hitsWithWeapon = bot->getClass() == CLASS_WARRIOR || bot->getClass() == CLASS_ROGUE || bot->getClass() == CLASS_PALADIN ||
            bot->getClass() == CLASS_HUNTER || bot->getClass() == CLASS_SHAMAN || bot->getClass() == CLASS_DRUID;
        bool notPlainer = op && itemProto->Quality >= op->Quality;
        bool clearlyBetter = op && op->Class == ITEM_CLASS_WEAPON && hitsWithWeapon && notPlainer &&
            (dpsOf(itemProto) >= dpsOf(op) * 1.25f || (oldBroken && dpsOf(itemProto) >= dpsOf(op)));
        if (!hitsWithWeapon)
            sameType = sameType && notPlainer;
        if (oldItem && !sameType && !clearlyBetter)
            return ItemUsage::ITEM_USAGE_NONE;
        if (oldItem && (sameType || clearlyBetter) && dpsOf(itemProto) > dpsOf(op))
            return ItemUsage::ITEM_USAGE_EQUIP;
        if (oldItem)
            return ItemUsage::ITEM_USAGE_NONE;
    }


    // Silvermoon 1.8.18 (S: "why is Rohannon still prioritising Red Rose, an item with no stats"): an off-hand
    // or other armor piece with no stats and no armor (Red Rose, shirts, flowers...) isn't gear - never an equip,
    // a need roll or an AH purchase
    if (!statWeight && itemProto->Class == ITEM_CLASS_ARMOR && !itemProto->Armor && itemProto->InventoryType != INVTYPE_BAG &&
        itemProto->InventoryType != INVTYPE_QUIVER && itemProto->InventoryType != INVTYPE_AMMO)
        return ItemUsage::ITEM_USAGE_NONE;

    //No item equiped
    if (!oldItem)
    {
        if (shouldEquip)
            return ItemUsage::ITEM_USAGE_EQUIP;
        else
            return ItemUsage::ITEM_USAGE_BAD_EQUIP;
    }

    const ItemPrototype* oldItemProto = oldItem->GetProto();

    if(MustEquipForQuest(itemProto, bot) && !MustEquipForQuest(oldItemProto, bot))
        return ItemUsage::ITEM_USAGE_EQUIP;

    if (MustEquipForQuest(oldItemProto, bot))
        return ItemUsage::ITEM_USAGE_KEEP;

    // Silvermoon (S: Mommy kept a Kobold Mining Shovel with a better two-handed mace in her bags):
    // for melee classes and hunters under level 40, a weapon for the same slot that hits 15%+ harder
    // (damage per second) is an upgrade, whatever the stat weights or spec tables say - plain white
    // and green weapons have no stats, so the stat comparison never saw the difference
    if (itemProto->Class == ITEM_CLASS_WEAPON && oldItemProto->Class == ITEM_CLASS_WEAPON && bot->GetLevel() < 40 &&
        (bot->getClass() == CLASS_WARRIOR || bot->getClass() == CLASS_ROGUE || bot->getClass() == CLASS_PALADIN ||
         bot->getClass() == CLASS_HUNTER || bot->getClass() == CLASS_SHAMAN) &&
        itemProto->Delay && oldItemProto->Delay && itemProto->SubClass != ITEM_SUBCLASS_WEAPON_FISHING_POLE)
    {
        float newDps = (itemProto->Damage[0].DamageMin + itemProto->Damage[0].DamageMax) / 2.0f / (itemProto->Delay / 1000.0f);
        float oldDps = (oldItemProto->Damage[0].DamageMin + oldItemProto->Damage[0].DamageMax) / 2.0f / (oldItemProto->Delay / 1000.0f);
        if (newDps >= oldDps * 1.15f && newDps > 0.0f && bot->CanUseItem(itemProto) == EQUIP_ERR_OK)
        {
            // a broken weapon never replaces a working one: it waits for the repairer (1.7)
            Item* cand = CurrentItem(itemProto, bot);
            bool candBroken = cand && cand->GetUInt32Value(ITEM_FIELD_DURABILITY) == 0 && cand->GetUInt32Value(ITEM_FIELD_MAXDURABILITY) > 0;
            bool oldBroken = oldItem->GetUInt32Value(ITEM_FIELD_DURABILITY) == 0 && oldItem->GetUInt32Value(ITEM_FIELD_MAXDURABILITY) > 0;
            return (candBroken && !oldBroken) ? ItemUsage::ITEM_USAGE_BROKEN_EQUIP : ItemUsage::ITEM_USAGE_EQUIP;
        }
    }

    if (itemProto->Class == ITEM_CLASS_ARMOR && itemProto->InventoryType == INVTYPE_TABARD)
    {
        uint32 currentStacks = CurrentStacks(ai, itemProto);

        if (currentStacks > 0)
        {
            if (itemProto->ItemId != oldItemProto->ItemId && urand(1, 100) <= 10) //Not equiped. Random 10% equip it.
                return ItemUsage::ITEM_USAGE_EQUIP;

            return ItemUsage::ITEM_USAGE_KEEP;
        }

        return ItemUsage::ITEM_USAGE_EQUIP; //Do not have it yet. Buy/get it.
    }

    if (AI_VALUE2_EXISTS(ForceItemUsage, "force item usage", oldItemProto->ItemId, ForceItemUsage::FORCE_USAGE_NONE) == ForceItemUsage::FORCE_USAGE_EQUIP) //Current equip is forced. Do not unequip.
    {
        if (AI_VALUE2_EXISTS(ForceItemUsage, "force item usage", itemProto->ItemId, ForceItemUsage::FORCE_USAGE_NONE) == ForceItemUsage::FORCE_USAGE_EQUIP)
            return ItemUsage::ITEM_USAGE_KEEP;
        else
            return ItemUsage::ITEM_USAGE_NONE;
    }

    uint32 oldStatWeight = sRandomItemMgr.ItemStatWeight(bot, oldItem);
    if (statWeight && oldStatWeight)
    {
        shouldEquip = statWeight >= oldStatWeight;
    }
    else
    {
        shouldEquip = itemProto->Quality >= oldItemProto->Quality && itemProto->ItemLevel > oldItemProto->ItemLevel;
    }

    if (AI_VALUE2_EXISTS(ForceItemUsage, "force item usage", itemProto->ItemId, ForceItemUsage::FORCE_USAGE_NONE) == ForceItemUsage::FORCE_USAGE_EQUIP) //New item is forced. Always equip it.
        return ItemUsage::ITEM_USAGE_EQUIP;

    bool existingShouldEquip = true;
    if (oldItemProto->Class == ITEM_CLASS_WEAPON && !oldStatWeight)
        existingShouldEquip = false;
    if (oldItemProto->Class == ITEM_CLASS_ARMOR && !oldStatWeight)
        existingShouldEquip = false;

    //Compare items based on item level, quality.
    bool isBetter = false;
    if (statWeight > oldStatWeight)
        isBetter = true;
    else if (statWeight == oldStatWeight && itemProto->Quality > oldItemProto->Quality)
        isBetter = true;
    else if (statWeight == oldStatWeight && itemProto->Quality == oldItemProto->Quality && itemProto->ItemLevel > oldItemProto->ItemLevel)
        isBetter = true;

    Item* item = CurrentItem(itemProto, bot);
    bool itemIsBroken = item && item->GetUInt32Value(ITEM_FIELD_DURABILITY) == 0 && item->GetUInt32Value(ITEM_FIELD_MAXDURABILITY) > 0;
    bool oldItemIsBroken = oldItem->GetUInt32Value(ITEM_FIELD_DURABILITY) == 0 && oldItem->GetUInt32Value(ITEM_FIELD_MAXDURABILITY) > 0;
    if (itemProto->ItemId != oldItemProto->ItemId && (shouldEquip || !existingShouldEquip) && isBetter)
    {
        switch (itemProto->Class)
        {
        case ITEM_CLASS_ARMOR:
            if (oldItemProto->SubClass <= itemProto->SubClass) {
                if (itemIsBroken && !oldItemIsBroken)
                    return ItemUsage::ITEM_USAGE_BROKEN_EQUIP;
                else
                    if (shouldEquip)
                        return ItemUsage::ITEM_USAGE_EQUIP;
                    else
                        return ItemUsage::ITEM_USAGE_BAD_EQUIP;
            }
            break;
        default:
            if (itemIsBroken && !oldItemIsBroken)
                return ItemUsage::ITEM_USAGE_BROKEN_EQUIP;
            else
                if (shouldEquip)
                    return ItemUsage::ITEM_USAGE_EQUIP;
                else
                    return ItemUsage::ITEM_USAGE_BAD_EQUIP;
        }
    }
    //Item is not better but current item is broken and new one is not.
    if (oldItemIsBroken && !itemIsBroken)
        return ItemUsage::ITEM_USAGE_EQUIP;

    return ItemUsage::ITEM_USAGE_NONE;
}

//Return smaltest bag size equipped
uint32 ItemUsageValue::GetSmallestBagSize(Player* bot)
{
    int8 curSlot = 0;
    uint32 curSlots = 0;
    for (uint8 bag = INVENTORY_SLOT_BAG_START; bag < INVENTORY_SLOT_BAG_END; ++bag)
    {
        const Bag* const pBag = (Bag*)bot->GetItemByPos(INVENTORY_SLOT_BAG_0, bag);
        if (pBag)
        {
            if (curSlot > 0 && curSlots < pBag->GetBagSize())
                continue;

            curSlot = pBag->GetSlot();
            curSlots = pBag->GetBagSize();
        }
        else
            return 0;
    }

    return curSlots;
}

std::string ItemUsageValue::ReasonForNeed(ItemUsage usage, ItemQualifier qualifier, uint32 count, Player* bot)
{
    std::map<std::string, std::string> placeholders;
    placeholders["%item"] = ChatHelper::formatItem(qualifier);

    switch (usage)
    {
    case ItemUsage::ITEM_USAGE_EQUIP:
    {
        if (!qualifier || !bot)
            return BOT_TEXT2("for equiping as upgrade.", placeholders);

        Item* currentItem = ItemUsageValue::CurrentItemInSlot(qualifier.GetProto(), bot);
        if (!currentItem)
            return BOT_TEXT2("for equiping as upgrade because the slot is empty.", placeholders);

        placeholders["%current"] = ChatHelper::formatItem(currentItem);

        if (currentItem->GetUInt32Value(ITEM_FIELD_DURABILITY) == 0 && currentItem->GetUInt32Value(ITEM_FIELD_MAXDURABILITY) > 0)
            return BOT_TEXT2("for equiping as a replacement of %current because it is broken.", placeholders);

        uint32 currentStatWeight = sRandomItemMgr.ItemStatWeight(bot, currentItem);
        uint32 newStatWeight = sRandomItemMgr.ItemStatWeight(bot, qualifier);
        placeholders["%cPower"] = std::to_string(currentStatWeight);
        placeholders["%nPower"] = std::to_string(newStatWeight);
        if (newStatWeight && currentStatWeight)
            return BOT_TEXT2("for equiping as a replacement of %current (%cPower) because it is stronger (%nPower).", placeholders);

        return BOT_TEXT2("for equiping as a replacement of %current because it has a higher level or quality.", placeholders);     
    }
    case ItemUsage::ITEM_USAGE_BAD_EQUIP:
        return BOT_TEXT2("for equiping until I can find something better.", placeholders);
    case ItemUsage::ITEM_USAGE_USE:
        return BOT_TEXT2("to use it when I need it.", placeholders);
    case ItemUsage::ITEM_USAGE_SKILL:
    case ItemUsage::ITEM_USAGE_DISENCHANT:
        return BOT_TEXT2("to use it for my profession.", placeholders);
    case ItemUsage::ITEM_USAGE_AMMO:
        return BOT_TEXT2("to use as ammo.", placeholders);
    case ItemUsage::ITEM_USAGE_QUEST:
        return BOT_TEXT2("to complete an objective for a quest.", placeholders);
    case ItemUsage::ITEM_USAGE_AH:
        if (!qualifier)
            return BOT_TEXT2("to repost on AH.", placeholders);

        placeholders["%price_min"] = ChatHelper::formatMoney(ItemUsageValue::GetBotSellPrice(qualifier.GetProto(), bot) * 0.75 * count);
        placeholders["%price_max"] = ChatHelper::formatMoney(ItemUsageValue::GetBotSellPrice(qualifier.GetProto(), bot) * count);
        return BOT_TEXT2("to repost on AH for %price_min to %price_max.", placeholders);
    case ItemUsage::ITEM_USAGE_VENDOR:
        if (!qualifier)
            return BOT_TEXT2("to sell to a vendor.", placeholders);

        placeholders["%price"] = ChatHelper::formatMoney(qualifier.GetProto()->SellPrice * count);
        return BOT_TEXT2("to sell to a vendor for %price.", placeholders);
    case ItemUsage::ITEM_USAGE_FORCE_NEED:
    case ItemUsage::ITEM_USAGE_FORCE_GREED:
        return BOT_TEXT2("because I was told to get this item.", placeholders);
    case ItemUsage::ITEM_USAGE_BANK:
        return BOT_TEXT2("to bank for future use.", placeholders);
    }

    return "";
}

uint32 ItemUsageValue::GetAhDepositCost(ItemPrototype const* proto, uint32 count)
{
    uint32 time;
#ifdef MANGOSBOT_ZERO
    time = 8 * HOUR;
#else
    time = 12 * HOUR;
#endif

    float deposit = float(proto->SellPrice * count * (time / MIN_AUCTION_TIME));

    // Silvermoon 1.8.25 (S: "why aren't blues getting posted to the AH"): the faction auction houses take 15% (live
    // auctions show deposits of 0.6x the vendor price for 8 hours); the "* 3" here priced every deposit at the neutral
    // houses' 3x rate, so bots thought a blue cost 1.8x its vendor price to list and held it
    deposit = deposit * 15 / 100.0f;

    float min_deposit = float(sWorld.getConfig(CONFIG_UINT32_AUCTION_DEPOSIT_MIN));

    if (deposit < min_deposit)
        deposit = min_deposit;

    deposit *= sWorld.getConfig(CONFIG_FLOAT_RATE_AUCTION_DEPOSIT);

    return deposit;
}

uint32 ItemUsageValue::ItemCreatedFrom(uint32 wantItemId)
{
    switch (wantItemId) {
    case 38631: //Runebladed Sword 
        return 38607; //Battle-worn Sword
    default:
        return 0;
    }

    return 0;
}

bool ItemUsageValue::IsNeededForQuest(Player* player, uint32 itemId, bool ignoreInventory)
{
    if (!itemId)
        return false;

    for (uint8 slot = 0; slot < MAX_QUEST_LOG_SIZE; ++slot)
    {
        uint32 entry = player->GetQuestSlotQuestId(slot);
        Quest const* quest = sObjectMgr.GetQuestTemplate(entry);
        if (!quest)
            continue;

        QuestStatusData& qData = player->getQuestStatusMap()[quest->GetQuestId()];
        if (qData.m_status != QUEST_STATUS_INCOMPLETE)
            continue;

        for (int i = 0; i < 4; i++)
        {
            if (!quest->ReqItemCount[i])
                continue;

            if (quest->ReqItemId[i] != itemId && ItemCreatedFrom(quest->ReqItemId[i]) != itemId)
                continue;

            if (!ignoreInventory && player->GetItemCount(itemId, false) >= quest->ReqItemCount[i])
                continue;

            return true;
        }
    }

    return false;
}

bool ItemUsageValue::IsItemNeededForSkill(ItemPrototype const* proto)
{
    switch (proto->ItemId)
    {
    case 2901: //Mining pick
        return ai->HasSkill(SKILL_MINING);
    case 5956: //Blacksmith Hammer
        return ai->HasSkill(SKILL_BLACKSMITHING) || ai->HasSkill(SKILL_ENGINEERING);
    case 6219: //Arclight Spanner
        return ai->HasSkill(SKILL_ENGINEERING);
    case 6218: //Runed copper rod
        return ai->HasSkill(SKILL_ENCHANTING);
    case 6339: //Runed silver rod
        return ai->HasSkill(SKILL_ENCHANTING);
    case 11130: //Runed golden rod
        return ai->HasSkill(SKILL_ENCHANTING);
    case 11145: //Runed truesilver rod
        return ai->HasSkill(SKILL_ENCHANTING);
    case 16207: //Runed Arcanite Rod
        return ai->HasSkill(SKILL_ENCHANTING);
    case 7005: //Skinning Knife
        return ai->HasSkill(SKILL_SKINNING);
    case 4471: //Flint and Tinder
        return ai->HasSkill(SKILL_COOKING);
    case 4470: //Simple Wood
        return ai->HasSkill(SKILL_COOKING);
    case 6256: //Fishing Rod
        return ai->HasSkill(SKILL_FISHING);
    }

    return false;
}


bool ItemUsageValue::IsItemUsefulForSkill(ItemPrototype const* proto)
{
    switch (proto->Class)
    {
    case ITEM_CLASS_TRADE_GOODS:
    case ITEM_CLASS_MISC:
    case ITEM_CLASS_REAGENT:
    {
        if (ai->HasSkill(SKILL_TAILORING) && IsItemUsedBySkill(proto, SKILL_TAILORING))
            return true;
        if (ai->HasSkill(SKILL_LEATHERWORKING) && IsItemUsedBySkill(proto, SKILL_LEATHERWORKING))
            return true;
        if (ai->HasSkill(SKILL_ENGINEERING) && IsItemUsedBySkill(proto, SKILL_ENGINEERING))
            return true;
        if (ai->HasSkill(SKILL_BLACKSMITHING) && IsItemUsedBySkill(proto, SKILL_BLACKSMITHING))
            return true;
        if (ai->HasSkill(SKILL_ALCHEMY) && IsItemUsedBySkill(proto, SKILL_ALCHEMY))
            return true;
        if (ai->HasSkill(SKILL_ENCHANTING) && IsItemUsedBySkill(proto, SKILL_ENCHANTING))
            return true;
        if (ai->HasSkill(SKILL_FISHING) && IsItemUsedBySkill(proto, SKILL_FISHING))
            return true;
        if (ai->HasSkill(SKILL_FIRST_AID) && IsItemUsedBySkill(proto, SKILL_FIRST_AID))
            return true;
        if (ai->HasSkill(SKILL_COOKING) && IsItemUsedBySkill(proto, SKILL_COOKING))
            return true;
#ifndef MANGOSBOT_ZERO
        if (ai->HasSkill(SKILL_JEWELCRAFTING) && IsItemUsedBySkill(proto, SKILL_JEWELCRAFTING))
            return true;
#endif
        if (ai->HasSkill(SKILL_MINING) &&
            (
                IsItemUsedBySkill(proto, SKILL_MINING)// ||
                //IsItemUsedBySkill(proto, SKILL_BLACKSMITHING) ||
#ifndef MANGOSBOT_ZERO
                //IsItemUsedBySkill(proto, SKILL_JEWELCRAFTING) ||
#endif
                //IsItemUsedBySkill(proto, SKILL_ENGINEERING)
                ))
            return true;
        if (ai->HasSkill(SKILL_SKINNING) &&
            (IsItemUsedBySkill(proto, SKILL_SKINNING)))// || IsItemUsedBySkill(proto, SKILL_LEATHERWORKING)))
            return true;
        if (ai->HasSkill(SKILL_HERBALISM) &&
            (IsItemUsedBySkill(proto, SKILL_HERBALISM)))// || IsItemUsedBySkill(proto, SKILL_ALCHEMY)))
            return true;
        break;
    }
    case ITEM_CLASS_RECIPE:
    {
        if (bot->HasSpell(GetRecipeSpell(proto)))
            break;

        switch (proto->SubClass)
        {
        case ITEM_SUBCLASS_LEATHERWORKING_PATTERN:
            return ai->HasSkill(SKILL_LEATHERWORKING);
        case ITEM_SUBCLASS_TAILORING_PATTERN:
            return ai->HasSkill(SKILL_TAILORING);
        case ITEM_SUBCLASS_ENGINEERING_SCHEMATIC:
            return ai->HasSkill(SKILL_ENGINEERING);
        case ITEM_SUBCLASS_BLACKSMITHING:
            return ai->HasSkill(SKILL_BLACKSMITHING);
        case ITEM_SUBCLASS_COOKING_RECIPE:
            return ai->HasSkill(SKILL_COOKING);
        case ITEM_SUBCLASS_ALCHEMY_RECIPE:
            return ai->HasSkill(SKILL_ALCHEMY);
        case ITEM_SUBCLASS_FIRST_AID_MANUAL:
            return ai->HasSkill(SKILL_FIRST_AID);
        case ITEM_SUBCLASS_ENCHANTING_FORMULA:
            return ai->HasSkill(SKILL_ENCHANTING);
        case ITEM_SUBCLASS_FISHING_MANUAL:
            return ai->HasSkill(SKILL_FISHING);
        }
    }
    }
    return false;
}

bool ItemUsageValue::IsItemNeededForUsefullCraft(ItemPrototype const* proto, bool checkAllReagents)
{
    std::vector<uint32> spellIds = AI_VALUE(std::vector<uint32>, "craft spells");

    for (uint32 spellId : spellIds)
    {
        const SpellEntry* pSpellInfo = sServerFacade.LookupSpellInfo(spellId);

        if (!pSpellInfo)
            continue;

        bool isReagentFor = false;
        bool hasOtherReagents = true;

        for (uint8 i = 0; i < MAX_SPELL_REAGENTS; i++)
        {
            if (!pSpellInfo->ReagentCount[i] || !pSpellInfo->Reagent[i])
                continue;

            if (pSpellInfo->Reagent[i] == proto->ItemId)
            {
                isReagentFor = true;
            }
            else if (checkAllReagents)
            {
                const ItemPrototype* reqProto = sObjectMgr.GetItemPrototype(pSpellInfo->Reagent[i]);

                uint32 count = AI_VALUE2(uint32, "item count", reqProto->Name1);

                if (count < pSpellInfo->ReagentCount[i])
                    hasOtherReagents = false;
            }
        }

        if (!isReagentFor || !hasOtherReagents)
            continue;

        if (!AI_VALUE2(bool, "should craft spell", spellId))
            continue;

        return true;
    }

    return false;
}

Item* ItemUsageValue::CurrentItem(ItemPrototype const* proto, Player* bot)
{
    PlayerbotAI* ai = bot->GetPlayerbotAI();
    AiObjectContext* context = ai->GetAiObjectContext();
    ChatHelper* chat = ai->GetChatHelper();
    Item* bestItem = nullptr;
    std::list<Item*> found = AI_VALUE2(std::list < Item*>, "inventory items", chat->formatItem(proto));

    for (auto item : found)
    {
        if (bestItem && item->GetUInt32Value(ITEM_FIELD_DURABILITY) < bestItem->GetUInt32Value(ITEM_FIELD_DURABILITY))
            continue;

        if (bestItem && item->GetCount() < bestItem->GetCount())
            continue;

        bestItem = item;
    }

    return bestItem;
}

Item* ItemUsageValue::CurrentItemInSlot(ItemPrototype const* proto, Player* bot)
{
    uint16 dest;

    InventoryResult result;
    result = RandomPlayerbotMgr::CanEquipUnseenItem(bot, NULL_SLOT, dest, proto->ItemId);

    if (result != EQUIP_ERR_OK)
        return nullptr;

    return bot->GetItemByPos(dest);    
}

float ItemUsageValue::CurrentStacks(PlayerbotAI* ai, ItemPrototype const* proto)
{
    uint32 maxStack = proto->GetMaxStackSize();

    AiObjectContext* context = ai->GetAiObjectContext();
    ChatHelper* chat = ai->GetChatHelper();

    std::list<Item*> found = AI_VALUE2(std::list<Item*>, "inventory items", chat->formatItem(proto));

    float itemCount = 0;

    for (auto stack : found)
    {
        itemCount += stack->GetCount();
    }

    return itemCount / maxStack;
}

float ItemUsageValue::BetterStacks(ItemPrototype const* proto, std::string itemType)
{
    std::list<Item*> items = AI_VALUE2(std::list<Item*>, "inventory items", itemType);

    float stacks = 0;

    for (auto& otherItem : items)
    {
        const ItemPrototype* otherProto = otherItem->GetProto();

        if (otherProto->Class != proto->Class || otherProto->SubClass != proto->SubClass)
            continue;

        if (otherProto->ItemLevel < proto->ItemLevel)
            continue;

        if (otherProto->ItemId == proto->ItemId)
            continue;

        stacks += CurrentStacks(ai, otherProto);
    }

    return stacks;
}


std::vector<uint32> ItemUsageValue::SpellsUsingItem(uint32 itemId, Player* bot)
{
    std::vector<uint32> retSpells;

    PlayerSpellMap const& spellMap = bot->GetSpellMap();

    for (auto& spell : spellMap)
    {
        uint32 spellId = spell.first;

        if (spell.second.state == PLAYERSPELL_REMOVED || spell.second.disabled || IsPassiveSpell(spellId))
            continue;

        const SpellEntry* pSpellInfo = sServerFacade.LookupSpellInfo(spellId);
        if (!pSpellInfo)
            continue;

        for (uint8 i = 0; i < MAX_SPELL_REAGENTS; i++)
            if (pSpellInfo->ReagentCount[i] > 0 && pSpellInfo->Reagent[i] == itemId)
                retSpells.push_back(spellId);
    }

    return retSpells;
}

bool ItemUsageValue::IsHpFoodOrDrink(ItemPrototype const* proto)
{
    if (proto->Class == ItemClass::ITEM_CLASS_CONSUMABLE
        && (proto->SubClass == ItemSubclassConsumable::ITEM_SUBCLASS_CONSUMABLE
            || proto->SubClass == ItemSubclassConsumable::ITEM_SUBCLASS_FOOD
            || proto->SubClass == ItemSubclassConsumable::ITEM_SUBCLASS_CONSUMABLE_OTHER))
    {
        for (auto spell : proto->Spells)
        {
            if (spell.SpellCategory == 11)
            {
                return true;
            }
        }
    }

    return false;
}

bool ItemUsageValue::IsManaFoodOrDrink(ItemPrototype const* proto)
{
    if (proto->Class == ItemClass::ITEM_CLASS_CONSUMABLE
        && (proto->SubClass == ItemSubclassConsumable::ITEM_SUBCLASS_CONSUMABLE
            || proto->SubClass == ItemSubclassConsumable::ITEM_SUBCLASS_FOOD
            || proto->SubClass == ItemSubclassConsumable::ITEM_SUBCLASS_CONSUMABLE_OTHER))
    {
        for (auto spell : proto->Spells)
        {
            if (spell.SpellCategory == 59)
            {
                return true;
            }
        }
    }

    return false;
}

bool ItemUsageValue::IsHealingPotion(ItemPrototype const* proto)
{
    if (proto->Class == ItemClass::ITEM_CLASS_CONSUMABLE &&
        (proto->SubClass == ItemSubclassConsumable::ITEM_SUBCLASS_CONSUMABLE
            || proto->SubClass == ItemSubclassConsumable::ITEM_SUBCLASS_POTION
            || proto->SubClass == ItemSubclassConsumable::ITEM_SUBCLASS_FLASK
            || proto->SubClass == ItemSubclassConsumable::ITEM_SUBCLASS_CONSUMABLE_OTHER))
    {
        for (int j = 0; j < MAX_ITEM_PROTO_SPELLS; j++)
        {
            const SpellEntry* const spellInfo = sServerFacade.LookupSpellInfo(proto->Spells[j].SpellId);
            if (spellInfo)
                for (int i = 0; i < 3; i++)
                {
                    if (spellInfo->Effect[i] == SPELL_EFFECT_HEAL)
                        return true;
                }
        }
    }

    return false;
}

bool ItemUsageValue::IsManaPotion(ItemPrototype const* proto)
{
    if (proto->Class == ItemClass::ITEM_CLASS_CONSUMABLE &&
        (proto->SubClass == ItemSubclassConsumable::ITEM_SUBCLASS_CONSUMABLE
            || proto->SubClass == ItemSubclassConsumable::ITEM_SUBCLASS_POTION
            || proto->SubClass == ItemSubclassConsumable::ITEM_SUBCLASS_FLASK
            || proto->SubClass == ItemSubclassConsumable::ITEM_SUBCLASS_CONSUMABLE_OTHER))
    {
        for (int j = 0; j < MAX_ITEM_PROTO_SPELLS; j++)
        {
            const SpellEntry* const spellInfo = sServerFacade.LookupSpellInfo(proto->Spells[j].SpellId);
            if (spellInfo)
                for (int i = 0; i < 3; i++)
                {
                    if (spellInfo->Effect[i] == SPELL_EFFECT_ENERGIZE && spellInfo->EffectMiscValue[i] == POWER_MANA)
                        return true;
                }
        }
    }

    return false;
}

bool ItemUsageValue::IsBandage(ItemPrototype const* proto)
{
    if (proto->Class == ItemClass::ITEM_CLASS_CONSUMABLE
        && proto->SubClass == ItemSubclassConsumable::ITEM_SUBCLASS_BANDAGE)
    {
        return true;
    }

    return false;
}

bool ItemUsageValue::IsAntiVenom(ItemPrototype const* proto)
{
    if (proto->Class == ItemClass::ITEM_CLASS_CONSUMABLE)
    {
        for (int j = 0; j < MAX_ITEM_PROTO_SPELLS; j++)
        {
            const SpellEntry* const spellInfo = sServerFacade.LookupSpellInfo(proto->Spells[j].SpellId);
            if (spellInfo)
            {
                for (int i = 0; i < 3; i++)
                {
                    if (spellInfo->Effect[i] == SPELL_EFFECT_DISPEL && spellInfo->EffectMiscValue[i] == DISPEL_POISON)
                        return true;
                }
            }
        }
    }

    return false;
}

uint32 ItemUsageValue::GetRecipeSpell(ItemPrototype const* proto)
{
#ifndef MANGOSBOT_ZERO
    if (proto->Spells[0].SpellId == SPELL_ID_GENERIC_LEARN && proto->Spells[1].SpellTrigger == ITEM_SPELLTRIGGER_LEARN_SPELL_ID)
        return proto->Spells[1].SpellId;
#endif

    if (proto->Spells[2].SpellId)
        return proto->Spells[2].SpellId;

    for (uint8 i = 0; i < 4; i++)
    {
        if (proto->Spells[i].SpellId)
        {
            const SpellEntry* pSpellInfo = sServerFacade.LookupSpellInfo(proto->Spells[i].SpellId);

            if (!pSpellInfo)
                return 0;

            for (int j = 0; j < 3; ++j)
            {
                if (pSpellInfo->Effect[j] == SPELL_EFFECT_LEARN_SPELL)
                {
                    if (pSpellInfo->EffectTriggerSpell[j])
                        return pSpellInfo->EffectTriggerSpell[j];
                }
            }
        }
    }
    return 0;
}

void ItemUsageValue::PopulateProfessionReagentIds()
{
    m_allReagentItemIdsForCraftingSkillsVector.clear();

    for (uint32 i = 0; i < sSkillLineStore.GetNumRows(); ++i)
    {
        SkillLineEntry const* skillInfo = sSkillLineStore.LookupEntry(i);
        if (!skillInfo)
            continue;

        if (skillInfo->categoryId == SKILL_CATEGORY_PROFESSION || skillInfo->categoryId == SKILL_CATEGORY_SECONDARY)
        {
            for (uint32 j = 0; j < sSkillLineAbilityStore.GetNumRows(); ++j)
            {
                SkillLineAbilityEntry const* skillLine = sSkillLineAbilityStore.LookupEntry(j);
                if (!skillLine)
                    continue;

                // wrong skill
                if (skillLine->skillId != skillInfo->id)
                    continue;

                SpellEntry const* spellInfo = sSpellTemplate.LookupEntry<SpellEntry>(skillLine->spellId);
                if (spellInfo)
                {
                    bool isReagentFor = false;

                    for (uint8 i = 0; i < MAX_SPELL_REAGENTS; i++)
                    {
                        if (!spellInfo->ReagentCount[i] || !spellInfo->Reagent[i])
                            continue;

                        m_reagentItemIdsForCraftingSkills[skillLine->skillId].insert(spellInfo->Reagent[i]);
                        m_allReagentItemIdsForCraftingSkills.insert(spellInfo->Reagent[i]);
                        m_allReagentItemIdsForCraftingSkillsVector.push_back(spellInfo->Reagent[i]);
                    }
                }
            }
        }
    }
}

void ItemUsageValue::PopulateReagentItemIdsForCraftableItemIds()
{
    m_craftingReagentItemIdsForCraftableItem.clear();
    for (uint32 j = 0; j < sSkillLineAbilityStore.GetNumRows(); ++j)
    {
        SkillLineAbilityEntry const* skillLine = sSkillLineAbilityStore.LookupEntry(j);
        if (!skillLine)
            continue;

        SpellEntry const* spellInfo = sSpellTemplate.LookupEntry<SpellEntry>(skillLine->spellId);
        if (spellInfo)
        {
            for (int i = 0; i < 3; ++i)
            {
                if (spellInfo->Effect[i] == SPELL_EFFECT_CREATE_ITEM)
                {
                    uint32 craftedItemId = spellInfo->EffectItemType[i];

                    if (craftedItemId)
                    {
                        for (uint32 x = 0; x < MAX_SPELL_REAGENTS; ++x)
                        {
                            if (spellInfo->Reagent[x] <= 0)
                            {
                                continue;
                            }

                            uint32 reagentItemId = spellInfo->Reagent[x];
                            uint32 reagentsRequiredCount = spellInfo->ReagentCount[x];
                            if (reagentItemId && ObjectMgr::GetItemPrototype(reagentItemId))
                            {
                                m_craftingReagentItemIdsForCraftableItem[craftedItemId].push_back({ reagentItemId , reagentsRequiredCount });
                            }
                        }
                    }
                }
            }
        }
    }
}

void ItemUsageValue::PopulateSoldByVendorItemIds()
{
    if (auto result = WorldDatabase.PQuery("%s", "SELECT distinct item FROM npc_vendor"))
    {
        BarGoLink bar(result->GetRowCount());
        do
        {
            bar.step();
            Field* fields = result->Fetch();
            uint32 entry = fields[0].GetUInt32();
            if (!entry)
                continue;

            if (!ObjectMgr::GetItemPrototype(entry))
                continue;

            m_allItemIdsSoldByAnyVendors.insert(fields[0].GetUInt32());
        } while (result->NextRow());
    }

    if (auto result = WorldDatabase.PQuery("%s", "SELECT distinct item FROM npc_vendor WHERE maxcount > 0"))
    {
        BarGoLink bar(result->GetRowCount());
        do
        {
            bar.step();
            Field* fields = result->Fetch();
            uint32 entry = fields[0].GetUInt32();
            if (!entry)
                continue;

            if (!ObjectMgr::GetItemPrototype(entry))
                continue;

            m_itemIdsSoldByAnyVendorsWithLimitedMaxCount.insert(fields[0].GetUInt32());
        } while (result->NextRow());
    }
}

std::vector<uint32> ItemUsageValue::GetAllReagentItemIdsForCraftingSkillsVector()
{
    return m_allReagentItemIdsForCraftingSkillsVector;
}

std::vector<std::pair<uint32, uint32>> ItemUsageValue::GetAllReagentItemIdsForCraftingItem(ItemPrototype const* proto)
{
    auto items = m_craftingReagentItemIdsForCraftableItem.find(proto->ItemId);

    if (items == m_craftingReagentItemIdsForCraftableItem.end())
        return {};

    return items->second;
}

bool ItemUsageValue::IsItemSoldByAnyVendor(ItemPrototype const* proto)
{
    return m_allItemIdsSoldByAnyVendors.count(proto->ItemId) > 0;
}

bool ItemUsageValue::MustEquipForQuest(ItemPrototype const* proto, Player* bot)
{
    PlayerbotAI* ai = bot->GetPlayerbotAI();
    AiObjectContext* context = ai->GetAiObjectContext();

    switch (proto->ItemId)
    {
    case 39371:
        return AI_VALUE2(bool, "need quest objective", 12720);
    }

    return false;
}

bool ItemUsageValue::IsItemSoldByAnyVendorButHasLimitedMaxCount(ItemPrototype const* proto)
{
    return m_itemIdsSoldByAnyVendorsWithLimitedMaxCount.count(proto->ItemId) > 0;
}

bool ItemUsageValue::IsItemUsedBySkill(ItemPrototype const* proto, SkillType skillType)
{
    return m_reagentItemIdsForCraftingSkills[skillType].count(proto->ItemId) > 0;
}

bool ItemUsageValue::IsItemUsedToCraftAnything(ItemPrototype const* proto)
{
    return m_allReagentItemIdsForCraftingSkills.count(proto->ItemId) > 0;
}

uint32 ItemUsageValue::GetAHMedianBuyoutPricePerItem(ItemPrototype const* proto)
{
    if (sPlayerbotAIConfig.shouldQueryAHListingsOutsideOfAH)
    {
        std::vector<float> prices;

        for (auto& auction : sRandomPlayerbotMgr.GetAhPrices(proto->ItemId))
        {
            prices.push_back((float)auction.buyout / (float)auction.itemCount);
        }

        if (prices.empty())
            return 0;

        size_t n = prices.size() / 2;
        std::nth_element(prices.begin(), prices.begin() + n, prices.end());
        return prices[n];
    }

    return 0;
}

uint32 ItemUsageValue::GetAHListingLowestBuyoutPricePerItem(ItemPrototype const* proto)
{
    if (sPlayerbotAIConfig.shouldQueryAHListingsOutsideOfAH)
    {
        float minPrice = 0;
        uint32 minBuyout = 0;

        for (auto& auction : sRandomPlayerbotMgr.GetAhPrices(proto->ItemId))
        {            
            if (!minBuyout || minBuyout > auction.buyout)
            {
                minBuyout = auction.buyout;
                minPrice = (float)auction.buyout / (float)auction.itemCount;
            }
        }
       
        return minBuyout;
        /*
        auto query = CharacterDatabase.PQuery(
            "SELECT buyoutprice / item_count"
            " FROM auction"
            " WHERE item_template = '%u'"
            " ORDER BY buyoutprice ASC"
            " LIMIT 1",
            proto->ItemId
        );
        if (query)
        {
            do
            {
                Field* fields = query->Fetch();

                uint32 lowestBuyoutPrice = (fields[0].GetUInt32());

                return lowestBuyoutPrice;
            } while (query->NextRow());
        }
        */
    }

    return 0;
}

bool ItemUsageValue::AreCurrentAHListingsTooCheap(ItemPrototype const* proto)
{
    uint32 lowestAhItemListingBuyoutPrice = GetAHListingLowestBuyoutPricePerItem(proto);
    uint32 lowestAcceptapleAhBuyoutPrice = GetBotAHSellMinPrice(proto);

    //check if AH listings are already at the bottom price (with a 1% margin for possible calculation errors and is generally better)
    if (lowestAhItemListingBuyoutPrice > 0 && lowestAhItemListingBuyoutPrice <= lowestAcceptapleAhBuyoutPrice + (lowestAcceptapleAhBuyoutPrice * 0.01f))
    {
        return true;
    }

    return false;
}

bool ItemUsageValue::IsMoreProfitableToSellToAHThanToVendor(ItemPrototype const* proto, Player* bot)
{
    if (SilvermoonSoldByVendor(proto->ItemId))
        return false; // Silvermoon patch: vendor goods are never auctioned

    // Silvermoon patch: only list what actually sells. Half of all listings expired unsold and
    // lost their deposit. Grey items and white items other than trade goods (cloth, ore, herbs,
    // leather, meat, ...) and recipes go straight to the vendor, and nothing is listed while its
    // faction's auction house already holds 3 or more unsold listings of the same item.
    if (proto->Quality == ITEM_QUALITY_POOR)
        return false;
    if (proto->Quality == ITEM_QUALITY_NORMAL && proto->Class != ITEM_CLASS_TRADE_GOODS && proto->Class != ITEM_CLASS_RECIPE)
        return false;
    if (AuctionHouseObject* house = sAuctionMgr.GetAuctionsMap(bot->GetTeam() == ALLIANCE ? AUCTION_HOUSE_ALLIANCE : AUCTION_HOUSE_HORDE))
    {
        uint32 sameItem = 0;
        for (auto const& entry : house->GetAuctions())
            if (entry.second && entry.second->itemTemplate == proto->ItemId && ++sameItem >= 3)
                return false;
    }

    if (proto->Bonding == ItemBondingType::BIND_WHEN_PICKED_UP)
    {
        return false;
    }

    if (AreCurrentAHListingsTooCheap(proto))
    {
        return false;
    }

    for (auto itemId : sPlayerbotAIConfig.ahOverVendorItemIds)
    {
        if (itemId == proto->ItemId)
        {
            return true;
        }
    }

    for (auto itemId : sPlayerbotAIConfig.vendorOverAHItemIds)
    {
        if (itemId == proto->ItemId)
        {
            return false;
        }
    }

    //exceptions
    //cool consumeables?
    if (proto->ItemId == 2662) //noggerfogger
        return true;

    if (proto->Class == ItemClass::ITEM_CLASS_QUEST)
    {
        return true;
    }

    if (IsItemUsedToCraftAnything(proto) && !IsItemSoldByAnyVendor(proto))
    {
        return true;
    }

    if (IsItemSoldByAnyVendorButHasLimitedMaxCount(proto) && !(proto->Class == ItemClass::ITEM_CLASS_CONSUMABLE && proto->SubClass == ItemSubclassConsumable::ITEM_SUBCLASS_SCROLL))
    {
        return true;
    }

    switch (proto->Quality)
    {
    case ItemQualities::ITEM_QUALITY_POOR:
    {
        //gray items usually are only worth as much as their vendor sell price
        return false;
    }
    case ItemQualities::ITEM_QUALITY_NORMAL:
    {
        if (proto->Class == ItemClass::ITEM_CLASS_WEAPON)
        {
            //white weapons is trash
            return false;
        }

        if (proto->Class == ItemClass::ITEM_CLASS_ARMOR)
        {
            //shirts are nice to AH (or other cosmetics something?), also avoid something super cheap like starter boots
            if (proto->SubClass == ItemSubclassArmor::ITEM_SUBCLASS_ARMOR_MISC && GetItemBaseValue(proto) > 10)
            {
                return true;
            }

            //white armor is trash
            return false;
        }

        if (proto->Class == ItemClass::ITEM_CLASS_PROJECTILE)
        {
            //white projectile class is trash
            return false;
        }

        if (proto->Class == ItemClass::ITEM_CLASS_REAGENT)
        {
            //most reagents are sold by vendors
            return !IsItemSoldByAnyVendor(proto);
        }

        if (proto->Class == ItemClass::ITEM_CLASS_CONSUMABLE)
        {
            if (proto->SubClass == ItemSubclassConsumable::ITEM_SUBCLASS_SCROLL)
            {
                //scrolls are trash
                return false;
            }

            //food & drinks
            if ((proto->SubClass == ItemSubclassConsumable::ITEM_SUBCLASS_CONSUMABLE || proto->SubClass == ItemSubclassConsumable::ITEM_SUBCLASS_FOOD))
            {

                return !IsItemSoldByAnyVendor(proto);
            }
        }

        return true;
    }
    //UNCOMMON+ are usually all worth at least the "buy from vendor" price
    case ItemQualities::ITEM_QUALITY_UNCOMMON:
    case ItemQualities::ITEM_QUALITY_RARE:
    case ItemQualities::ITEM_QUALITY_EPIC:
    case ItemQualities::ITEM_QUALITY_LEGENDARY:
    case ItemQualities::ITEM_QUALITY_ARTIFACT:
    {
        return true;
    }
    default:
        break;
    }

    return false;
}

bool ItemUsageValue::IsWorthBuyingFromVendorToResellAtAH(ItemPrototype const* proto, bool isLimitedSupply)
{
    if (proto->Bonding == ItemBondingType::BIND_WHEN_PICKED_UP)
    {
        return false;
    }

    if (AreCurrentAHListingsTooCheap(proto))
    {
        return false;
    }

    for (auto itemId : sPlayerbotAIConfig.vendorOverAHItemIds)
    {
        if (itemId == proto->ItemId)
        {
            return false;
        }
    }

    //exceptions
    //cool consumeables?
    if (proto->ItemId == 2662) //noggerfogger
        return true;

    //copper rod
    if (proto->ItemId == 6217)
        return false;

    //do not buy items that require reputation to use
    if (proto->RequiredReputationFaction > 0 || proto->RequiredReputationRank > 0)
    {
        return false;
    }

    //do not buy items that require honor to use
    if (proto->RequiredHonorRank > 0)
    {
        return false;
    }

    if (GetAHMedianBuyoutPricePerItem(proto) > static_cast<uint32>(proto->BuyPrice * 1.1f))
    {
        return true;
    }

    if (isLimitedSupply && !(proto->Class == ItemClass::ITEM_CLASS_CONSUMABLE && proto->SubClass == ItemSubclassConsumable::ITEM_SUBCLASS_SCROLL))
    {
        return true;
    }

    //do not buy items that require skill to use, unless limited supply or recipe (just in case)
    if (proto->RequiredSkill > 0 && !(proto->Class == ItemClass::ITEM_CLASS_RECIPE))
    {
        return false;
    }

    switch (proto->Quality)
    {
    case ItemQualities::ITEM_QUALITY_POOR:
    {
        return false;
    }
    case ItemQualities::ITEM_QUALITY_NORMAL:
    {
        //some white items may be worth it

        if (proto->Class == ItemClass::ITEM_CLASS_RECIPE)
        {
            if (proto->SubClass == ItemSubclassRecipe::ITEM_SUBCLASS_BOOK)
            {
                return true;
            }
        }

        return false;
    }
    //UNCOMMON+ are usually all worth it
    case ItemQualities::ITEM_QUALITY_UNCOMMON:
    case ItemQualities::ITEM_QUALITY_RARE:
    case ItemQualities::ITEM_QUALITY_EPIC:
    case ItemQualities::ITEM_QUALITY_LEGENDARY:
    case ItemQualities::ITEM_QUALITY_ARTIFACT:
    {
        return true;
    }
    default:
        break;
    }

    return false;
}

bool ItemUsageValue::IsWorthBuyingFromAhToResellAtAH(ItemPrototype const* proto, uint32 totalCost, uint32 itemCount)
{
    uint32 pricePerItem = totalCost / itemCount;

    //bottom half is probably always worth buying? That should reduce oversupply
    return pricePerItem <= GetBotAHSellMinPrice(proto) + ((GetBotAHSellMaxPrice(proto) - GetBotAHSellMinPrice(proto)) / 2);
}

double ItemUsageValue::GetRarityPriceMultiplier(ItemPrototype const* proto)
{
    float x = sRandomItemMgr.GetItemRarity(proto->ItemId);
    if (x < 0.001) return 1.0f;
    return 0.75 + exp((140 - x) / 50) / 6;
}

double ItemUsageValue::GetLevelPriceMultiplier(ItemPrototype const* proto)
{
    float x = 0.1f + proto->ItemLevel;
    return 0.5 + exp(x / 60) / 2;
}

// Silvermoon 1.8.21 (S: "nobody is posting enchanting materials to the AH"): dusts, essences and shards have no vendor
// price in 1.12, so every price rule here came out 0 and they were never posted - 1,294 Strange Dust, 184 Greater
// Magic Essence and the rest sat in bots' bags and banks. They get a fixed base price (copper, per item) instead.
uint32 SilvermoonEnchantMatPrice(uint32 itemId)
{
    switch (itemId)
    {
        case 10940: return 300;    // Strange Dust
        case 11083: return 1000;   // Soul Dust
        case 11137: return 2500;   // Vision Dust
        case 11176: return 5000;   // Dream Dust
        case 16204: return 8000;   // Illusion Dust
        case 10938: return 500;    // Lesser Magic Essence
        case 10939: return 1500;   // Greater Magic Essence
        case 10998: return 1500;   // Lesser Astral Essence
        case 11082: return 4000;   // Greater Astral Essence
        case 11134: return 4000;   // Lesser Mystic Essence
        case 11135: return 8000;   // Greater Mystic Essence
        case 11174: return 7000;   // Lesser Nether Essence
        case 11175: return 15000;  // Greater Nether Essence
        case 16202: return 12000;  // Lesser Eternal Essence
        case 16203: return 25000;  // Greater Eternal Essence
        case 10978: return 1500;   // Small Glimmering Shard
        case 11084: return 3000;   // Large Glimmering Shard
        case 11138: return 3000;   // Small Glowing Shard
        case 11139: return 5000;   // Large Glowing Shard
        case 11177: return 6000;   // Small Radiant Shard
        case 11178: return 10000;  // Large Radiant Shard
        case 14343: return 12000;  // Small Brilliant Shard
        case 14344: return 30000;  // Large Brilliant Shard
        default: return 0;
    }
}

uint32 ItemUsageValue::GetItemBaseValue(ItemPrototype const* proto, uint8 maxReagentLevel)
{
    if (!proto->SellPrice)
        if (uint32 fixed = SilvermoonEnchantMatPrice(proto->ItemId))
            return fixed;
    if (proto->Quality == ItemQualities::ITEM_QUALITY_POOR)
    {
        return proto->SellPrice;
    }

    if (IsItemSoldByAnyVendor(proto))
    {
        //if item is sold by a vendor - price can never be lower than BuyPrice, because bots may buy from vendor to resell
        return proto->BuyPrice;
    }

    //calculate total value of reagents if the item is craftable
    if (maxReagentLevel > 0 && GetAllReagentItemIdsForCraftingItem(proto).size() > 0)
    {
        maxReagentLevel--;
        uint32 totalReagentsValue = 0;

        for (auto idCountPair : GetAllReagentItemIdsForCraftingItem(proto))
        {
            ItemPrototype const* reagentProto = ObjectMgr::GetItemPrototype(idCountPair.first);
            totalReagentsValue += GetItemBaseValue(reagentProto, maxReagentLevel) * idCountPair.second;
        }

        if (totalReagentsValue > 0)
        {
            return totalReagentsValue;
        }
    }

    //some items, which are not sold by vendors, have very low or very high vendor buy price, can't rely on it, need to adjust SellPrice
    return static_cast<uint32>(proto->SellPrice * GetRarityPriceMultiplier(proto) * GetLevelPriceMultiplier(proto) * 1.5f);
}

uint32 ItemUsageValue::GetBotBuyPrice(ItemPrototype const* proto, Player* bot)
{
    return static_cast<uint32>(GetItemBaseValue(proto) * sRandomPlayerbotMgr.GetBuyMultiplier(bot));
}

uint32 ItemUsageValue::GetBotSellPrice(ItemPrototype const* proto, Player* bot)
{
    // Silvermoon 1.8.25 (S: "why aren't bots buying gear upgrades still" - level 20-29 gear on the AH averaged 56 silver
    // while bots of those levels held 22): random bots price green gear at 1.75x its vendor price and blue at 2.25x,
    // so the bots it's meant for can buy it
    if (bot && sRandomPlayerbotMgr.IsRandomBot(bot) && !SilvermoonIsOwn(bot) && proto->SellPrice &&
        (proto->Class == ITEM_CLASS_WEAPON || proto->Class == ITEM_CLASS_ARMOR) &&
        (proto->Quality == ITEM_QUALITY_UNCOMMON || proto->Quality == ITEM_QUALITY_RARE))
        return proto->SellPrice * (proto->Quality == ITEM_QUALITY_RARE ? 225 : 175) / 100;

    //should never sell for less than sell to vendor price
    return std::max(
        static_cast<uint32>((GetItemBaseValue(proto) + 1) * sRandomPlayerbotMgr.GetSellMultiplier(bot)),
        static_cast<uint32>(proto->SellPrice * 1.1f)
    );
}

uint32 ItemUsageValue::GetBotAHSellMinPrice(ItemPrototype const* proto)
{
    return static_cast<uint32>(GetItemBaseValue(proto) * 2.00f);
}

uint32 ItemUsageValue::GetBotAHSellMaxPrice(ItemPrototype const* proto)
{
    return static_cast<uint32>(GetItemBaseValue(proto) * 2.5f);
}

uint32 ItemUsageValue::GetCraftingFee(ItemPrototype const* proto)
{
    uint32 fixedMinCraftingFee = 100;
    uint32 level = std::max(proto->ItemLevel, proto->RequiredLevel);
    return fixedMinCraftingFee * level * level / 40;
}

uint32 ItemUsageValue::DesiredPricePerItem(Player* bot, const ItemPrototype* proto, uint32 count, uint32 priceModifier)
{
    AuctionEntry lowestPrice;

    lowestPrice.Id = 0;

    std::vector<AuctionEntry> auctions;

    for (auto& auction : sRandomPlayerbotMgr.GetAhPrices(proto->ItemId))
    {
        float pricePerItem = float(auction.buyout) / float(auction.itemCount);

        if (auction.itemCount != count)
            continue;

        if (lowestPrice.Id == 0 || pricePerItem < float(lowestPrice.buyout) / float(lowestPrice.itemCount))
            lowestPrice = auction;
    }

    uint32 lowestBuyoutItemPricePerItem = float(lowestPrice.buyout) / float(lowestPrice.itemCount);

    uint32 maxAhPrice = GetBotAHSellMaxPrice(proto);
    uint32 minAhPrice = GetBotAHSellMinPrice(proto);

    if (!maxAhPrice)
    {
        minAhPrice = lowestBuyoutItemPricePerItem;
        maxAhPrice = GetAHMedianBuyoutPricePerItem(proto) * 1.5f;
        if (!maxAhPrice)
            maxAhPrice = minAhPrice * 1.5f;
    }

    uint32 desiredPricePerItem = minAhPrice + static_cast<uint32>((maxAhPrice - minAhPrice) * priceModifier / 100);

    if (lowestBuyoutItemPricePerItem > 0 && lowestPrice.owner != bot->GetDbGuid())
    {
        uint32 undercutByMoney = std::max(static_cast<uint32>(1), static_cast<uint32>(lowestBuyoutItemPricePerItem * frand(0.0f, 0.1f)));

        if (undercutByMoney < lowestBuyoutItemPricePerItem)
        {
            desiredPricePerItem = lowestBuyoutItemPricePerItem - undercutByMoney;
        }
        else
        {
            desiredPricePerItem = lowestBuyoutItemPricePerItem - 1;
        }
    }

    desiredPricePerItem = std::max(minAhPrice, desiredPricePerItem);

    return desiredPricePerItem;
}

bool ItemUsageValue::IsItemUsefulForFutureEquip(ItemPrototype const* proto)
{
    if (proto->InventoryType == INVTYPE_NON_EQUIP)
        return false;

    if (proto->Quality < ITEM_QUALITY_UNCOMMON)
        return false;

    if (proto->Bonding == BIND_WHEN_PICKED_UP)
        return false;

    if (proto->RequiredLevel <= bot->GetLevel())
        return false;

    if (proto->RequiredLevel > bot->GetLevel() + 10)
        return false;

    if (bot->CanUseItem(proto) == EQUIP_ERR_OK)
        return false; // can already use, should be handled by equip logic

    // Check class restriction
    if (proto->AllowableClass && !(proto->AllowableClass & bot->getClassMask()))
        return false;

    // Check race restriction
    if (proto->AllowableRace && !(proto->AllowableRace & bot->getRaceMask()))
        return false;

    return true;
}

bool ItemUsageValue::IsItemUsefulForFutureCraft(ItemPrototype const* proto)
{
    if (proto->Class != ITEM_CLASS_TRADE_GOODS && proto->Class != ITEM_CLASS_MISC && proto->Class != ITEM_CLASS_REAGENT)
        return false;

    if (proto->Quality < ITEM_QUALITY_NORMAL)
        return false;

    if (IsItemNeededForUsefullCraft(proto, false))
        return false; // already needed now, handled by SKILL usage

    // Check if this is a crafting reagent for any recipe the bot's professions use
    if (!m_allReagentItemIdsForCraftingSkills.count(proto->ItemId))
        return false;

    // Check bot has a profession that uses this reagent
    for (auto& [skillId, reagentSet] : m_reagentItemIdsForCraftingSkills)
    {
        if (!reagentSet.count(proto->ItemId))
            continue;

        if (bot->HasSkill(skillId))
            return true;
    }

    return false;
}
