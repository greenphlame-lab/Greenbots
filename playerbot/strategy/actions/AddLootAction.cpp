
#include "playerbot/playerbot.h"
#include "AddLootAction.h"
#include <algorithm>

#include "playerbot/LootObjectStack.h"
#include "playerbot/PlayerbotAIConfig.h"
#include "playerbot/ServerFacade.h"

#include "Grids/GridNotifiers.h"
#include "Grids/GridNotifiersImpl.h"
#include "Grids/CellImpl.h"

#include "playerbot/strategy/actions/DestroyItemAction.h"
#include "playerbot/strategy/values/ItemUsageValue.h"

using namespace ai;
using namespace MaNGOS;

namespace ai { float SilvermoonGatherOrderFactor(uint32 guid, uint32 skill); bool SilvermoonIsOwn(Player* bot); uint32 SilvermoonNodeGuard(Player* bot, float x, float y, float z); }
bool SilvermoonNodeBlocked(uint32 bot, uint32 node);   // LootAction.cpp (1.8.26)

using namespace ai;

namespace
{
    // Silvermoon patch: make room by value. Drops the cheapest grey or white item the bot would
    // only ever sell to a vendor (never quest items, trade goods, bags or anything it uses), so
    // ore, herbs and quest drops are not left on the ground for a 3-copper shirt.
    bool SilvermoonDropCheapest(PlayerbotAI* ai, Player* bot)
    {
        Item* cheapest = nullptr;
        uint32 cheapestValue = 0;
        auto consider = [&](Item* item)
        {
            if (!item)
                return;
            ItemPrototype const* proto = item->GetProto();
            if (!proto || proto->Quality > ITEM_QUALITY_NORMAL || proto->Class == ITEM_CLASS_TRADE_GOODS ||
                proto->Class == ITEM_CLASS_QUEST || proto->Class == ITEM_CLASS_CONTAINER || proto->StartQuest)
                return;
            ItemUsage usage = ai->GetAiObjectContext()->GetValue<ItemUsage>("item usage", proto->ItemId)->Get();
            if (usage != ItemUsage::ITEM_USAGE_NONE && usage != ItemUsage::ITEM_USAGE_VENDOR)
                return;
            uint32 value = proto->SellPrice * item->GetCount();
            if (!cheapest || value < cheapestValue)
            {
                cheapest = item;
                cheapestValue = value;
            }
        };
        for (uint8 slot = INVENTORY_SLOT_ITEM_START; slot < INVENTORY_SLOT_ITEM_END; ++slot)
            consider(bot->GetItemByPos(INVENTORY_SLOT_BAG_0, slot));
        for (uint8 bagSlot = INVENTORY_SLOT_BAG_START; bagSlot < INVENTORY_SLOT_BAG_END; ++bagSlot)
        {
            Item* bagItem = bot->GetItemByPos(INVENTORY_SLOT_BAG_0, bagSlot);
            if (!bagItem || !bagItem->IsBag())
                continue;
            Bag* bag = (Bag*)bagItem;
            for (uint32 j = 0; j < bag->GetBagSize(); ++j)
                consider(bag->GetItemByPos(j));
        }
        if (!cheapest)
            return false;
        bot->DestroyItem(cheapest->GetBagSlot(), cheapest->GetSlot(), true);
        return true;
    }
}

bool AddLootAction::Execute(Event& event)
{
    ObjectGuid guid = event.getObject();
    if (!guid)
        return false;

    return AI_VALUE(LootObjectStack*, "available loot")->Add(guid);
}

bool AddAllLootAction::Execute(Event& event)
{
    Player* requester = event.getOwner() ? event.getOwner() : GetMaster();
    bool added = false;

    std::string text = event.getParam();

    if (!text.empty())
    {
        std::list<ObjectGuid> objects = ChatHelper::parseGameobjects(text);

        for (auto& guid : objects)
            added |= AddLoot(requester, guid);
    }
    else
    {
        std::list<ObjectGuid> gos = context->GetValue<std::list<ObjectGuid>>("nearest game objects no los")->Get();
        for (std::list<ObjectGuid>::iterator i = gos.begin(); i != gos.end(); i++)
            added |= AddLoot(requester, *i);
        // 1.8.6 (S: Mommy had Silverleaf on her minimap and didn't go for it): the scan above stops at 60
        // yards, the minimap tracks further - herbalists and miners also look 100 yards out
        if (bot->HasSkill(SKILL_MINING) || bot->HasSkill(SKILL_HERBALISM))
        {
            std::list<ObjectGuid> nodes = context->GetValue<std::list<ObjectGuid>>("nearest gather nodes")->Get();
            for (ObjectGuid const& g : nodes)
                if (std::find(gos.begin(), gos.end(), g) == gos.end())
                    added |= AddLoot(requester, g);
        }

        std::list<ObjectGuid> corpses = context->GetValue<std::list<ObjectGuid>>("nearest corpses")->Get();
        for (std::list<ObjectGuid>::iterator i = corpses.begin(); i != corpses.end(); i++)
            added |= AddLoot(requester, *i);
    }

    return added;
}

bool AddLootAction::isUseful()
{
    return true;
}

bool AddAllLootAction::isUseful()
{
    return true;
}

bool AddAllLootAction::AddLoot(Player* requester, ObjectGuid guid)
{
    LootObject loot(bot, guid);

    if (ai->HasStrategy("debug loot", BotState::BOT_STATE_NON_COMBAT))
        loot.Refresh(bot, guid, true);

    WorldObject* wo = loot.GetWorldObject(bot);

    if (!wo)
    {
        wo = ai->GetWorldObject(guid);

        if (!wo)
            ai->TellDebug(requester, "Trying to add loot from " + std::to_string(guid) + " but it doesn't exists.", "debug loot");
        else
            ai->TellDebug(requester, "for trying to add loot from " + ChatHelper::formatWorldobject(wo), "debug loot");

        return false;
    }
    else
    {
        ai->TellDebug(requester, "Add loot from " + ChatHelper::formatWorldobject(wo), "debug loot");
    }

    if (loot.IsEmpty())
    {
        ai->TellDebug(requester, "Loot object is empty.", "debug loot");
        return false;
    }

    if (abs(wo->GetPositionZ() - bot->GetPositionZ()) > INTERACTION_DISTANCE)
    {
        ai->TellDebug(requester, "Object too high or low.", "debug loot");
        return false;
    }

    if (!loot.IsLootPossible(bot))
    {
        ai->TellDebug(requester, "Looting is not possible.", "debug loot");
        return false;
    }

    float lootDistanceToUse = sPlayerbotAIConfig.lootDistance;

    Group* group = bot->GetGroup();

    bool isInGroup = group ? true : false;
    bool isInDungeon = bot->GetMap()->IsDungeon();

    if (isInGroup)
    {
        //if is not master looter (and loot is set to MASTER_LOOT)
        //NOTE: They are !unable to loot quests items! too if so
        if (isInDungeon
            && group->GetLootMethod() == LootMethod::MASTER_LOOT
            && group->GetMasterLooterGuid()
            && group->GetMasterLooterGuid() != bot->GetObjectGuid())
        {
            ai->TellDebug(requester, "Not master looter.", "debug loot");
            return false;
        }

        if (ai->IsGroupLeader())
        {
            lootDistanceToUse = sPlayerbotAIConfig.lootDistance;
        }
        else
        {
            if (ai->HasActivePlayerMaster())
            {
                lootDistanceToUse = sPlayerbotAIConfig.groupMemberLootDistanceWithActiveMaster;
            }
            else
            {
                lootDistanceToUse = sPlayerbotAIConfig.groupMemberLootDistance;
            }
        }
    }
    else
    {
        lootDistanceToUse = sPlayerbotAIConfig.lootDistance;
    }

    float customLootDistance = AI_VALUE2(float, "range", "loot");
    if (customLootDistance >= 0.1f)
        lootDistanceToUse = customLootDistance;

    if (sServerFacade.IsDistanceGreaterThan(sServerFacade.GetDistance2d(requester, wo), lootDistanceToUse))
    {
        ai->TellDebug(requester, "Outside of loot range: " + std::to_string(lootDistanceToUse), "debug loot");
        return false;
    }

    //check hostile units after distance checks, to avoid unnecessary calculations

    if (isInGroup && !ai->IsGroupLeader())
    {
        float MOB_AGGRO_DISTANCE = 30.0f;
        std::list<Unit*> hostiles = ai->GetAllHostileNPCNonPetUnitsAroundWO(wo, MOB_AGGRO_DISTANCE);

        if (hostiles.size() > 0)
        {
            std::ostringstream out;
            out << hostiles.front()->GetName() << " is blocking " << wo->GetName() << ", need to kill it or I will not loot";
            ai->TellError(requester, out.str());
            return false;
        }
    }

    uint8 usedBagSpacePercent = AI_VALUE(uint8, "bag space");

    if (usedBagSpacePercent > 99 && !ai->CanLootSomethingFromWO(wo))
    {
        // Silvermoon patch: full bags - throw away grey junk first, whatever the loot is
        if (ai->DoSpecificAction("destroy all gray"))
            usedBagSpacePercent = AI_VALUE(uint8, "bag space");

        if (usedBagSpacePercent > 99 && ai->HasQuestItemsInWOLootList(wo))
        {
            if (usedBagSpacePercent > 99 && ai->DoSpecificAction("destroy all gray"))
            {
                usedBagSpacePercent = AI_VALUE(uint8, "bag space");
            }

            if (usedBagSpacePercent > 99 && SilvermoonDropCheapest(ai, bot))
            {
                usedBagSpacePercent = AI_VALUE(uint8, "bag space");
            }

            if (usedBagSpacePercent > 99 && ai->DoSpecificAction("smart destroy item"))
            {
                usedBagSpacePercent = AI_VALUE(uint8, "bag space");
            }

            if (usedBagSpacePercent > 99)
            {
                ai->TellPlayer(requester, "Can not loot quest item, my bags are full", PlayerbotSecurityLevel::PLAYERBOT_SECURITY_ALLOW_ALL, false);
                return false;
            }

        }

        if (usedBagSpacePercent > 99)
        {
            ai->TellError(requester, "There is some loot but I do not have free bag space, so not looting");
            return false;
        }
    }

    return AI_VALUE(LootObjectStack*, "available loot")->Add(guid);
}

bool AddGatheringLootAction::AddLoot(Player* requester, ObjectGuid guid)
{
    LootObject loot(bot, guid);

    WorldObject *wo = loot.GetWorldObject(bot);
    if (loot.IsEmpty() || !wo)
        return false;

    if (loot.skillId == SKILL_NONE)
        return false;

    // 1.8.11 (S: Chino still at Mining 1 - "nodes within 150-200 yards that are visible by the client"):
    // the minimap tracks herbs and ore through hills; only nodes in plain sight were taken. Herb and ore
    // nodes count without line of sight (the walk there finds the way); anything else still needs it
    if (loot.skillId != SKILL_MINING && loot.skillId != SKILL_HERBALISM && !sServerFacade.IsWithinLOSInMap(bot, wo))
        return false;

    if (!loot.IsLootPossible(bot))
        return false;

    float gatheringDistanceToUse = sPlayerbotAIConfig.gatheringDistance;

    Group* group = bot->GetGroup();

    bool isInGroup = group ? true : false;
    bool isInDungeon = bot->GetMap()->IsDungeon();

    if (isInGroup && !ai->IsGroupLeader())
    {
        if (ai->HasActivePlayerMaster())
        {
            gatheringDistanceToUse = sPlayerbotAIConfig.groupMemberGatheringDistanceWithActiveMaster;
        }
        else
        {
            gatheringDistanceToUse = sPlayerbotAIConfig.groupMemberGatheringDistance;
        }
    }
    else if (ai->IsGroupLeader())
    {
        gatheringDistanceToUse = sPlayerbotAIConfig.gatheringDistance;
    }
    else
    {
        gatheringDistanceToUse = sPlayerbotAIConfig.gatheringDistance;
    }

    // Silvermoon (S): with a Gather order on, your character looks 60 yards around for nodes of
    // that skill while it walks from spawn spot to spawn spot
    if (loot.skillId && SilvermoonGatherOrderFactor(bot->GetGUIDLow(), loot.skillId) > 1.0f)
        gatheringDistanceToUse = std::max(gatheringDistanceToUse, 60.0f);
    // 1.8.4 (S: "copper on Chino's minimap but when on another task no attention paid to it - when nodes
    // show, go grab them no matter where you're headed"): your characters pick any herb or ore node their
    // skill can gather within minimap tracking range (about 90 yards), whatever the current task
    if (loot.skillId && (loot.skillId == SKILL_MINING || loot.skillId == SKILL_HERBALISM))   // all bots (S: "not just my char")
        gatheringDistanceToUse = std::max(gatheringDistanceToUse, 180.0f);   // 1.8.11 (S: "150-200 yards, visible to the client")
    // Silvermoon 1.8.14 (S: "Chino still pathing inside caves on gather"): the node scan sees through rock,
    // so nodes deep in a mob den were picked up in passing - the same den check as the gather routes applies
    if (loot.skillId == SKILL_MINING && SilvermoonNodeBlocked(bot->GetGUIDLow(), wo->GetGUIDLow()))
        return false;   // 1.8.26: given up on after 5 swings
    if (loot.skillId && (loot.skillId == SKILL_MINING || loot.skillId == SKILL_HERBALISM) &&
        !bot->GetMap()->GetTerrain()->IsOutdoors(wo->GetPositionX(), wo->GetPositionY(), wo->GetPositionZ()) &&   // 1.8.25 (S: Chino walked past a visible copper vein): only nodes indoors (caves) get the den check; outdoors the live-mob check below decides
        SilvermoonNodeGuard(bot, wo->GetPositionX(), wo->GetPositionY(), wo->GetPositionZ()) >= 3)
        return false;

    if (sServerFacade.IsDistanceGreaterThan(sServerFacade.GetDistance2d(requester, wo), gatheringDistanceToUse))
    {
        return false;
    }

    //check hostile units after distance checks, to avoid unnecessary calculations

    float MOB_AGGRO_DISTANCE = 30.0f;
    std::list<Unit*> hostiles = ai->GetAllHostileNPCNonPetUnitsAroundWO(wo, MOB_AGGRO_DISTANCE);
    std::list<Unit*> strongHostiles;
    for (auto hostile : hostiles)
    {
        if (!(bot->GetLevel() > hostile->GetLevel() + 7))
        {
            strongHostiles.push_back(hostile);
        }
    }

    if (isInGroup && !ai->IsGroupLeader())
    {
        if (hostiles.size() > 0)
        {
            std::ostringstream out;
            out << hostiles.front()->GetName() << " is blocking " << wo->GetName() << ", need to kill it or I will not gather";
            ai->TellError(requester, out.str());
            return false;
        }
    }
    else
    {
        // Silvermoon 1.8.4 (S: Chino ran right past a Copper Vein on his Mining route): on a gather order or
        // catch-up session, two same-level troggs near a vein were enough to skip it, and in Dun Morogh
        // nearly every vein has some. There, only three or more mobs not well below the bot block a node;
        // the bot fights what comes
        size_t blockAt = (loot.skillId && SilvermoonGatherOrderFactor(bot->GetGUIDLow(), loot.skillId) > 1.0f) ? 3 : 2;
        if (strongHostiles.size() >= blockAt)
        {
            std::ostringstream out;
            out << strongHostiles.front()->GetName() << " is blocking " << wo->GetName() << ", need to kill it or I will not gather";
            ai->TellError(requester, out.str());
            return false;
        }
    }

    uint8 usedBagSpacePercent = AI_VALUE(uint8, "bag space");

    if (usedBagSpacePercent > 99 && !ai->CanLootSomethingFromWO(wo))
    {
        // Silvermoon patch: full bags at a node - gathered materials are worth more than grey
        // junk or cheap white vendor items, so make one slot for them
        if (ai->DoSpecificAction("destroy all gray"))
            usedBagSpacePercent = AI_VALUE(uint8, "bag space");
        if (usedBagSpacePercent > 99 && SilvermoonDropCheapest(ai, bot))
            usedBagSpacePercent = AI_VALUE(uint8, "bag space");

        if (usedBagSpacePercent > 99 && ai->HasQuestItemsInWOLootList(wo))
        {
            if (usedBagSpacePercent > 99 && ai->DoSpecificAction("destroy all gray"))
            {
                usedBagSpacePercent = AI_VALUE(uint8, "bag space");
            }

            if (usedBagSpacePercent > 99 && SilvermoonDropCheapest(ai, bot))
            {
                usedBagSpacePercent = AI_VALUE(uint8, "bag space");
            }

            if (usedBagSpacePercent > 99 && ai->DoSpecificAction("smart destroy item"))
            {
                usedBagSpacePercent = AI_VALUE(uint8, "bag space");
            }

            if (usedBagSpacePercent > 99)
            {
                ai->TellPlayer(requester, "Can not loot quest item, my bags are full", PlayerbotSecurityLevel::PLAYERBOT_SECURITY_ALLOW_ALL, false);
                return false;
            }

        }

        if (usedBagSpacePercent > 99)
        {
            ai->TellError(requester, "There is some loot but I do not have free bag space, so not looting");
            return false;
        }
    }

    return AddAllLootAction::AddLoot(requester, guid);
}
