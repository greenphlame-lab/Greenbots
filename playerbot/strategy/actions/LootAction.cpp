
#include "playerbot/playerbot.h"
#include "LootAction.h"

#include "playerbot/LootObjectStack.h"
#include "playerbot/PlayerbotAIConfig.h"
#include "playerbot/RandomPlayerbotMgr.h"
#include "playerbot/ServerFacade.h"
#include "playerbot/strategy/values/LootStrategyValue.h"
#include "playerbot/strategy/values/ItemUsageValue.h"
#include "playerbot/ServerFacade.h"
#include "playerbot/strategy/values/SharedValueContext.h"
#include <mutex>
#include <map>

// Silvermoon 1.8.26 (S: "Chino traveling to Stormwind popped sprint but standing still" - he was swinging at one Copper
// Vein over and over, the loot refused each time, and never moved on): a 6th swing at the same node within 3 minutes (a vein takes 2-4)
// is not made - the node is dropped and left alone for 10 minutes
static std::mutex g_swingLock;
static std::map<std::pair<uint32, uint32>, std::pair<uint32, time_t>> g_swings;    // (bot, node) -> (swings, first)
static std::map<std::pair<uint32, uint32>, time_t> g_nodeBlocked;                  // (bot, node) -> until
bool SilvermoonNodeBlocked(uint32 bot, uint32 node)
{
    std::lock_guard<std::mutex> guard(g_swingLock);
    auto it = g_nodeBlocked.find({ bot, node });
    return it != g_nodeBlocked.end() && time(nullptr) < it->second;
}
static bool SilvermoonSwingAllowed(uint32 bot, uint32 node)
{
    std::lock_guard<std::mutex> guard(g_swingLock);
    time_t now = time(nullptr);
    {
        auto blocked = g_nodeBlocked.find({ bot, node });
        if (blocked != g_nodeBlocked.end() && now < blocked->second)
            return true;     // 1.8.26: already given up on - the caller below skips it without counting or logging again
    }
    auto& entry = g_swings[{ bot, node }];
    if (now - entry.second > 3 * MINUTE)
        entry = { 0, now };
    if (++entry.first <= 5)   // a copper vein takes 2-4 swings
        return true;
    g_nodeBlocked[{ bot, node }] = now + 10 * MINUTE;
    entry = { 0, now };
    if (g_nodeBlocked.size() > 5000)
        for (auto it = g_nodeBlocked.begin(); it != g_nodeBlocked.end();)
            it = it->second < now ? g_nodeBlocked.erase(it) : std::next(it);
    return false;
}


using namespace ai;
namespace ai { bool SilvermoonIsOwn(Player* bot); }

bool LootAction::Execute(Event& event)
{
    if (!AI_VALUE(bool, "has available loot"))
        return false;

    LootObject prevLoot = AI_VALUE(LootObject, "loot target");
    LootObject const& lootObject = AI_VALUE(LootObjectStack*, "available loot")->GetLoot(ai->GetRange("loot"));

    if (!prevLoot.IsEmpty() && prevLoot.guid != lootObject.guid)
    {
        WorldPacket packet(CMSG_LOOT_RELEASE, 8);
        packet << prevLoot.guid;
        bot->GetSession()->HandleLootReleaseOpcode(packet);
    }

    context->GetValue<LootObject>("loot target")->Set(lootObject);
    return true;
}

enum ProfessionSpells
{
    ALCHEMY                      = 2259,
    BLACKSMITHING                = 2018,
    COOKING                      = 2550,
    ENCHANTING                   = 7411,
    ENGINEERING                  = 49383,
    FIRST_AID                    = 3273,
    FISHING                      = 7620,
    HERB_GATHERING               = 2366,
    INSCRIPTION                  = 45357,
    JEWELCRAFTING                = 25229,
    MINING                       = 2575,
    SKINNING                     = 8613,
    TAILORING                    = 3908
};

bool OpenLootAction::Execute(Event& event)
{
    LootObject lootObject = AI_VALUE(LootObject, "loot target");
    bool result = DoLoot(lootObject);
    if (result)
    {
        AI_VALUE(LootObjectStack*, "available loot")->Remove(lootObject.guid);
        context->GetValue<LootObject>("loot target")->Set(LootObject());
    }
    return result;
}

bool OpenLootAction::DoLoot(LootObject& lootObject)
{
    if (lootObject.IsEmpty())
        return false;

    Creature* creature = ai->GetCreature(lootObject.guid);
    if (creature && sServerFacade.GetDistance2d(bot, creature) > INTERACTION_DISTANCE)
        return false;

    if (creature && creature->HasFlag(UNIT_DYNAMIC_FLAGS, UNIT_DYNFLAG_LOOTABLE) && !creature->HasFlag(UNIT_FIELD_FLAGS, UNIT_FLAG_SKINNABLE))
    {
        if (!lootObject.IsLootPossible(bot)) //Clear loot if bot can't loot it.
            return true;

        WorldPacket packet(CMSG_LOOT, 8);
        packet << lootObject.guid;
        bot->GetSession()->HandleLootOpcode(packet);
        SetDuration(sPlayerbotAIConfig.lootDelay);

        // Silvermoon 1.8.4 (S: Chino on Auto left his own solo kills unlooted; the server logged "have no
        // right to loot"): with you logged in, the loot window opens on your game client too, and it can
        // close it again before the bot's own pick-up step runs a moment later. So your character takes
        // the coins and items right here, while the loot is open.
        if (ai->IsRealPlayer() && bot->GetLootGuid() == lootObject.guid)
        {
            if (Loot* loot = sLootMgr.GetLoot(bot))
            {
                WorldPacket money(CMSG_LOOT_MONEY, 0);
                bot->GetSession()->HandleLootMoneyOpcode(money);
                for (uint8 slot = 0; slot < 16; ++slot)
                {
                    LootItem* item = loot->GetLootItemInSlot(slot);
                    if (!item || item->isBlocked || item->GetSlotTypeForSharedLoot(bot, loot) == MAX_LOOT_SLOT_TYPE)
                        continue;
                    WorldPacket take(CMSG_AUTOSTORE_LOOT_ITEM, 1);
                    take << slot;
                    bot->GetSession()->HandleAutostoreLootItemOpcode(take);
                }
            }
        }

        if (bot->isRealPlayer())
        {
            WorldPacket data(SMSG_EMOTE, 4 + 8);
            data << uint32(EMOTE_ONESHOT_LOOT);
            data << bot->GetObjectGuid();
            bot->GetSession()->SendPacket(data);
        }

        return true;
    }

    if (creature)
    {
        SkillType skill = creature->GetCreatureInfo()->GetRequiredLootSkill();
        if (!CanOpenLock(skill, lootObject.reqSkillValue))
            return false;

        switch (skill)
        {
        case SKILL_ENGINEERING:
            return ai->HasSkill(SKILL_ENGINEERING) ? ai->CastSpell(ENGINEERING, creature) : false;
        case SKILL_HERBALISM:
            return ai->HasSkill(SKILL_HERBALISM) ? ai->CastSpell(32605, creature) : false;
        case SKILL_MINING:
            return ai->HasSkill(SKILL_MINING) ? ai->CastSpell(32606, creature) : false;
        default:
            return ai->HasSkill(SKILL_SKINNING) ? ai->CastSpell(SKINNING, creature) : false;
        }
    }

    GameObject* go = ai->GetGameObject(lootObject.guid);
    if (go && sServerFacade.GetDistance2d(bot, go) > INTERACTION_DISTANCE)
        return false;

    if (go && (go->IsInUse() || go->GetGoState() == GO_STATE_ACTIVE))
        return false;

    if (lootObject.skillId == SKILL_MINING)
    {
        // Silvermoon 1.8.18 (S: "concerned he's not mining the node fully"): your characters log each swing -
        // the node, their skill, and the node's state - so a vein left half-mined or a swing without a skill-up
        // shows in the log
        if (go && SilvermoonNodeBlocked(bot->GetGUIDLow(), go->GetGUIDLow()))
        {
            AI_VALUE(LootObjectStack*, "available loot")->Remove(lootObject.guid);
            RESET_AI_VALUE(LootObject, "loot target");
            return false;
        }
        if (go && !SilvermoonSwingAllowed(bot->GetGUIDLow(), go->GetGUIDLow()))
        {
            sLog.outBasic("Silvermoon: %s gives up on %s after 5 swings (left alone for 10 minutes)", bot->GetName(), go->GetGOInfo()->name);
            AI_VALUE(LootObjectStack*, "available loot")->Remove(lootObject.guid);
            RESET_AI_VALUE(LootObject, "loot target");
            return false;
        }
        bool cast = ai->HasSkill(SKILL_MINING) ? ai->CastSpell(MINING, bot) : false;
        if (ai::SilvermoonIsOwn(bot) && go)
            sLog.outBasic("Silvermoon: %s swings at %s (Mining %u, node state %u, loot state %u): %s", bot->GetName(), go->GetGOInfo()->name,
                uint32(bot->GetSkillValue(SKILL_MINING)), uint32(go->GetGoState()), uint32(go->GetLootState()), cast ? "cast" : "couldn't cast");
        return cast;
    }

    if (lootObject.skillId == SKILL_HERBALISM)
    {
        // herb-like quest objects
        bool isForQuest = false;
        if (go && sObjectMgr.IsGameObjectForQuests(lootObject.guid.GetEntry()))
        {
            if (go->ActivateToQuest(bot))
            {
                std::list<uint32> lootItems = GAI_VALUE2(std::list<uint32>, "entry loot list", -1*int32(go->GetEntry()));
                isForQuest = !lootItems.empty() || go->GetLootState() != GO_READY;
            }
        }

        if (!isForQuest)
        {
            return ai->HasSkill(SKILL_HERBALISM) ? ai->CastSpell(HERB_GATHERING, bot) : false;
        }
    }

    uint32 spellId = GetOpeningSpell(lootObject);
    if (!spellId)
        return false;

    if (!lootObject.IsLootPossible(bot)) //Clear loot if bot can't loot it.
        return true;

    //Keys need to use the key 
    if (spellId == sPlayerbotAIConfig.openGoSpell && go && lootObject.reqItem && bot->HasItemCount(lootObject.reqItem,1,false))
    {
        return ai->DoSpecificAction("use", Event("do loot", chat->formatQItem(lootObject.reqItem) + " " + chat->formatGameobject(go)));
    }

    return ai->CastSpell(spellId, bot);
}

static const time_t FETCH_TIMEOUT_SECONDS = 90;
static const time_t FETCH_PAUSE_SECONDS = 5;

void FetchObjectAction::UpdateClock()
{
    time_t now = time(0);
    time_t lastTick = AI_VALUE2(time_t, "manual time", "fetch tick");
    if (lastTick && now - lastTick > FETCH_PAUSE_SECONDS)
        SET_AI_VALUE2(time_t, "manual time", "fetch start", AI_VALUE2(time_t, "manual time", "fetch start") + (now - lastTick));

    SET_AI_VALUE2(time_t, "manual time", "fetch tick", now);
}

bool FetchObjectAction::IsTimedOut()
{
    return time(0) - AI_VALUE2(time_t, "manual time", "fetch start") > FETCH_TIMEOUT_SECONDS;
}

bool FetchObjectAction::IsMultiUseNode(GameObject* go)
{
    if (!go || go->GetGoType() != GAMEOBJECT_TYPE_CHEST || go->GetGOInfo()->chest.minSuccessOpens == 0)
        return false;

    LootObject loot(bot, go->GetObjectGuid());
    return loot.skillId == SKILL_MINING || loot.skillId == SKILL_HERBALISM;
}

Player* FetchObjectAction::GetRequester()
{
    ObjectGuid requesterGuid = AI_VALUE(ObjectGuid, "fetch requester");
    Player* requester = requesterGuid ? sObjectMgr.GetPlayer(requesterGuid) : nullptr;
    return requester ? requester : GetMaster();
}

bool FetchObjectAction::isUseful()
{
    UpdateClock();

    if (bot->IsNonMeleeSpellCasted(true))
        return false;

    if (!AI_VALUE(ObjectGuid, "fetch target") || IsTimedOut())
        return true;

    if (bot->IsSitState() || bot->HasAuraType(SPELL_AURA_MOD_REGEN) || bot->HasAuraType(SPELL_AURA_MOD_POWER_REGEN))
        return false;

    return true;
}

bool FetchObjectAction::Execute(Event& event)
{
    if (ai->HasStrategy("follow", BotState::BOT_STATE_NON_COMBAT) ||
        ai->HasStrategy("stay", BotState::BOT_STATE_NON_COMBAT) ||
        ai->HasStrategy("guard", BotState::BOT_STATE_NON_COMBAT) ||
        ai->HasStrategy("wander", BotState::BOT_STATE_NON_COMBAT))
    {
        Finish(false);
        return false;
    }

    ObjectGuid guid = AI_VALUE(ObjectGuid, "fetch target");
    if (!guid)
    {
        Finish(true);
        return true;
    }

    bool lootWindowOpen = bot->GetLootGuid() == guid;

    if (IsTimedOut())
    {
        if (lootWindowOpen)
        {
            WorldPacket packet(CMSG_LOOT_RELEASE, 8);
            packet << guid;
            bot->GetSession()->HandleLootReleaseOpcode(packet);
        }

        if (GameObject* go = ai->GetGameObject(guid))
            ai->TellPlayer(GetRequester(), "I could not get " + chat->formatGameobject(go) + ", coming back.");

        Finish(true);
        return true;
    }

    if (lootWindowOpen)
    {
        SET_AI_VALUE2(bool, "manual bool", "fetch opened", true);
        return false;
    }

    GameObject* go = ai->GetGameObject(guid);
    if (AI_VALUE2(bool, "manual bool", "fetch opened") && !IsMultiUseNode(go))
    {
        Finish(true);
        return true;
    }

    LootObject loot(bot, guid);
    if (loot.IsEmpty() || !loot.IsLootPossible(bot))
    {
        Finish(true);
        return true;
    }

    SET_AI_VALUE(LootObject, "loot target", loot);

    WorldObject* wo = loot.GetWorldObject(bot);
    if (wo && sServerFacade.GetDistance2d(bot, wo) > INTERACTION_DISTANCE)
        return ai->DoSpecificAction("move to loot", event, true);

    return ai->DoSpecificAction("open loot", event, true);
}

void FetchObjectAction::Finish(bool restoreMode)
{
    std::string mode = AI_VALUE2(std::string, "manual string", "fetch mode");
    Player* requester = GetRequester();

    RESET_AI_VALUE(ObjectGuid, "fetch target");
    RESET_AI_VALUE(ObjectGuid, "fetch requester");
    SET_AI_VALUE2(std::string, "manual string", "fetch mode", "");
    SET_AI_VALUE2(bool, "manual bool", "fetch opened", false);
    SET_AI_VALUE2(time_t, "manual time", "fetch tick", 0);
    ai->ChangeStrategy("-fetch", BotState::BOT_STATE_NON_COMBAT);

    if (!restoreMode)
        return;

    if (mode == "stay" || mode == "guard" || mode == "wander")
        ai->ChangeStrategy("+" + mode, BotState::BOT_STATE_NON_COMBAT);
    else if (requester)
        ai->DoSpecificAction("follow chat shortcut", Event("fetch object", "", requester), true);
    else if (mode == "follow")
        ai->ChangeStrategy("+follow", BotState::BOT_STATE_NON_COMBAT);
}

uint32 OpenLootAction::GetOpeningSpell(LootObject& lootObject)
{
    GameObject* go = ai->GetGameObject(lootObject.guid);
    if (go && sServerFacade.isSpawned(go))
        return GetOpeningSpell(lootObject, go);

    return 0;
}

uint32 OpenLootAction::GetOpeningSpell(LootObject& lootObject, GameObject* go)
{
    for (PlayerSpellMap::iterator itr = bot->GetSpellMap().begin(); itr != bot->GetSpellMap().end(); ++itr)
    {
        uint32 spellId = itr->first;

		if (itr->second.state == PLAYERSPELL_REMOVED || itr->second.disabled || IsPassiveSpell(spellId))
			continue;

		if (spellId == MINING || spellId == HERB_GATHERING)
			continue;

		const SpellEntry* pSpellInfo = sServerFacade.LookupSpellInfo(spellId);
		if (!pSpellInfo)
			continue;

        if (CanOpenLock(lootObject, pSpellInfo, go))
            return spellId;
    }

    for (uint32 spellId = 0; spellId < sServerFacade.GetSpellInfoRows(); spellId++)
    {
        if (spellId == MINING || spellId == HERB_GATHERING)
            continue;

		const SpellEntry* pSpellInfo = sServerFacade.LookupSpellInfo(spellId);
		if (!pSpellInfo)
            continue;

        if (CanOpenLock(lootObject, pSpellInfo, go))
            return spellId;
    }

    return sPlayerbotAIConfig.openGoSpell;
}

bool OpenLootAction::CanOpenLock(LootObject& lootObject, const SpellEntry* pSpellInfo, GameObject* go)
{
    for (int effIndex = 0; effIndex <= EFFECT_INDEX_2; effIndex++)
    {
        if (pSpellInfo->Effect[effIndex] != SPELL_EFFECT_OPEN_LOCK && pSpellInfo->Effect[effIndex] != SPELL_EFFECT_SKINNING)
            return false;

        uint32 lockId = go->GetGOInfo()->GetLockId();
        if (!lockId)
            return false;

        LockEntry const *lockInfo = sLockStore.LookupEntry(lockId);
        if (!lockInfo)
            return false;

        bool reqKey = false;                                    // some locks not have reqs

        for(int j = 0; j < 8; ++j)
        {
            switch(lockInfo->Type[j])
            {
            /*
            case LOCK_KEY_ITEM:
                return true;
            */
            case LOCK_KEY_SKILL:
                {
                    if(uint32(pSpellInfo->EffectMiscValue[effIndex]) != lockInfo->Index[j])
                        continue;

                    uint32 skillId = SkillByLockType(LockType(lockInfo->Index[j]));
                    if (skillId == SKILL_NONE)
                        return true;

                    if (CanOpenLock(skillId, lockInfo->Skill[j]))
                        return true;
                }
            }
        }
    }

    return false;
}

bool OpenLootAction::CanOpenLock(uint32 skillId, uint32 reqSkillValue)
{
    uint32 skillValue = bot->GetSkillValue(skillId);
    return skillValue >= reqSkillValue || !reqSkillValue;
}

bool StoreLootAction::Execute(Event& event)
{
    Player* requester = event.getOwner() ? event.getOwner() : GetMaster();
    WorldPacket p(event.getPacket()); // (8+1+4+1+1+4+4+4+4+4+1)
    ObjectGuid guid;
    uint8 loot_type;
    uint32 gold = 0;
    uint8 items = 0;

    p.rpos(0);
    p >> guid;      // 8 corpse guid
    p >> loot_type; // 1 loot type

    if (p.size() > 10)
    {
        p >> gold;      // 4 money on corpse
        p >> items;     // 1 number of items on corpse
    }

    bot->SetLootGuid(guid);

    Loot* loot = sLootMgr.GetLoot(bot);

    if (!loot)
        return false;

    if (gold > 0)
    {
        WorldPacket packet(CMSG_LOOT_MONEY, 0);
        bot->GetSession()->HandleLootMoneyOpcode(packet);
    }

    for (uint8 i = 0; i < items; ++i)
    {
        uint32 itemid;
        uint32 randomPropertyId;
        uint32 itemcount;
        uint8 lootslot_type;
        uint8 itemindex;
        bool grab = false;

        p >> itemindex;
        p >> itemid;
        p >> itemcount;
        p.read_skip<uint32>();  // display id
        p.read_skip<uint32>();  // randomSuffix
        p >> randomPropertyId;  // randomPropertyId
        p >> lootslot_type;     // 0 = can get, 1 = look only, 2 = master get

        ItemQualifier itemQualifier(itemid, ((int32)randomPropertyId));

		if (lootslot_type != LOOT_SLOT_NORMAL
#ifndef MANGOSBOT_ZERO
		        && lootslot_type != LOOT_SLOT_OWNER
#endif
            )
			continue;

        if (loot_type != LOOT_SKINNING && !IsLootAllowed(itemQualifier, ai))
            continue;

        if (AI_VALUE2(uint32, "stack space for item", itemid) < itemcount)
            continue;

        ItemPrototype const *proto = sItemStorage.LookupEntry<ItemPrototype>(itemid);
        if (!proto)
            continue;

        LootItem* lootItem = loot->GetLootItemInSlot(itemindex);

        if (!lootItem)
            continue;

        //have no right to loot
        if (lootItem->isBlocked || lootItem->GetSlotTypeForSharedLoot(bot, loot) == MAX_LOOT_SLOT_TYPE)
            continue;

        Player* master = ai->GetMaster();
        if (sRandomPlayerbotMgr.IsRandomBot(bot) && master)
        {
            uint32 price = itemcount * ItemUsageValue::GetBotBuyPrice(proto, bot) + gold;
            if (price)
                sRandomPlayerbotMgr.AddTradeDiscount(bot, master, price);
        }

        WorldPacket packet(CMSG_AUTOSTORE_LOOT_ITEM, 1);
        packet << itemindex;
        bot->GetSession()->HandleAutostoreLootItemOpcode(packet);

        if (proto->Quality > ITEM_QUALITY_NORMAL && !urand(0, 50) && ai->HasStrategy("emote", BotState::BOT_STATE_NON_COMBAT)) ai->PlayEmote(TEXTEMOTE_CHEER);
        if (proto->Quality >= ITEM_QUALITY_RARE && !urand(0, 1) && ai->HasStrategy("emote", BotState::BOT_STATE_NON_COMBAT)) ai->PlayEmote(TEXTEMOTE_CHEER);

        if (requester && (ai->HasStrategy("debug", BotState::BOT_STATE_NON_COMBAT) || (requester->GetMapId() != bot->GetMapId() || WorldPosition(requester).sqDistance2d(bot) > (sPlayerbotAIConfig.sightDistance * sPlayerbotAIConfig.sightDistance))))
        {
            std::map<std::string, std::string> args;
            args["%item"] = chat->formatItem(itemQualifier);
            ai->TellPlayerNoFacing(requester, BOT_TEXT2("loot_command", args), PlayerbotSecurityLevel::PLAYERBOT_SECURITY_ALLOW_ALL, false);
        }

        sPlayerbotAIConfig.logEvent(ai, "StoreLootAction", proto->Name1, std::to_string(proto->ItemId));

        BroadcastHelper::BroadcastLootingItem(ai, bot, proto, itemQualifier);
    }

    AI_VALUE(LootObjectStack*, "available loot")->Remove(guid);
    RESET_AI_VALUE(LootObject, "loot target");
    RESET_AI_VALUE2(bool, "should loot object", std::to_string(guid.GetRawValue()));

    // release loot
    WorldPacket packet(CMSG_LOOT_RELEASE, 8);
    packet << guid;
    bot->GetSession()->HandleLootReleaseOpcode(packet);

    ai->AccelerateRespawn(guid);

    return true;
}

bool StoreLootAction::IsLootAllowed(ItemQualifier& itemQualifier, PlayerbotAI *ai)
{
    AiObjectContext *context = ai->GetAiObjectContext();
    
    ItemPrototype const* proto = sObjectMgr.GetItemPrototype(itemQualifier.GetId());
    if (!proto)
        return false;

    std::set<uint32>& lootItems = AI_VALUE(std::set<uint32>&, "always loot list");
    if (lootItems.find(itemQualifier.GetId()) != lootItems.end())
        return true;

    std::set<uint32>& skipItems = AI_VALUE(std::set<uint32>&, "skip loot list");
    if (skipItems.find(itemQualifier.GetId()) != skipItems.end())
        return false;

    uint32 max = proto->MaxCount;
    if (max > 0 && ai->GetBot()->HasItemCount(itemQualifier.GetId(), max, true))
        return false;

    if (proto->StartQuest)
    {
        if (ai->SilvermoonSyncQuests())
            return false; //Quest is autocomplete for the bot so no item needed.
        else
            return true;
    }

    for (uint8 slot = 0; slot < MAX_QUEST_LOG_SIZE; ++slot)
    {
        uint32 entry = ai->GetBot()->GetQuestSlotQuestId(slot);
        Quest const* quest = sObjectMgr.GetQuestTemplate(entry);
        if (!quest)
            continue;

        for (int i = 0; i < 4; i++)
        {
            if (quest->ReqItemId[i] == itemQualifier.GetId())
            {
                if (ai->SilvermoonSyncQuests())
                    return false; //Quest is autocomplete for the bot so no item needed.

                if (AI_VALUE2(uint32, "item count", proto->Name1) >= quest->ReqItemCount[i])
                    return false;
            }
        }
    }

    //if (proto->Bonding == BIND_QUEST_ITEM ||  //Still testing if it works ok without these lines.
    //    proto->Bonding == BIND_QUEST_ITEM1 || //Eventually this has to be removed.
    //    proto->Class == ITEM_CLASS_QUEST)
    //{

    bool canLoot = LootStrategyValue::CanLoot(itemQualifier, ai);

    //if (canLoot && proto->Bonding == BIND_WHEN_PICKED_UP && ai->HasActivePlayerMaster())
    //    canLoot = sPlayerbotAIConfig.IsInRandomAccountList(sObjectMgr.GetPlayerAccountIdByGUID(ai->GetBot()->GetObjectGuid()));

    return canLoot;
}

bool ReleaseLootAction::Execute(Event& event)
{
    std::list<ObjectGuid> gos = context->GetValue<std::list<ObjectGuid> >("nearest game objects no los")->Get();
    for (std::list<ObjectGuid>::iterator i = gos.begin(); i != gos.end(); i++)
    {
        WorldPacket packet(CMSG_LOOT_RELEASE, 8);
        packet << *i;
        bot->GetSession()->HandleLootReleaseOpcode(packet);
    }

    std::list<ObjectGuid> corpses = context->GetValue<std::list<ObjectGuid> >("nearest corpses")->Get();
    for (std::list<ObjectGuid>::iterator i = corpses.begin(); i != corpses.end(); i++)
    {
        WorldPacket packet(CMSG_LOOT_RELEASE, 8);
        packet << *i;
        bot->GetSession()->HandleLootReleaseOpcode(packet);
    }

    return true;
}
