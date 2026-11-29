#include "playerbot/playerbot.h"
#include "QuestItems.h"
#include "playerbot/ServerFacade.h"
#include "playerbot/WorldPosition.h"
#include "playerbot/strategy/actions/UseItemAction.h"
#include "Grids/GridNotifiers.h"
#include "Grids/GridNotifiersImpl.h"
#include "Grids/CellImpl.h"
#include <cmath>
#include <ctime>
#include <algorithm>
#include <map>
#include <set>
#include <mutex>
#include <unordered_map>
#include <vector>

using namespace ai;

namespace
{
    struct UseInfo
    {
        uint32 spell = 0;
        uint32 focus = 0;                                   // RequiresSpellFocus
        std::vector<std::pair<uint32, uint32>> targets;     // (type: 0 object, 1 creature, 2 dead creature, entry)
        std::vector<uint32> focusObjects;                   // object entries that are this focus
        bool valid = false;
    };

    std::mutex infoLock;
    std::unordered_map<uint32, UseInfo> infoCache;          // item -> what it's used on

    UseInfo const& InfoFor(uint32 itemId)
    {
        std::lock_guard<std::mutex> guard(infoLock);
        auto it = infoCache.find(itemId);
        if (it != infoCache.end())
            return it->second;
        UseInfo& info = infoCache[itemId];
        ItemPrototype const* proto = sObjectMgr.GetItemPrototype(itemId);
        if (!proto)
            return info;
        for (int i = 0; i < MAX_ITEM_PROTO_SPELLS && !info.spell; ++i)
            if (proto->Spells[i].SpellId && proto->Spells[i].SpellTrigger == ITEM_SPELLTRIGGER_ON_USE)
                info.spell = proto->Spells[i].SpellId;
        SpellEntry const* spell = info.spell ? sServerFacade.LookupSpellInfo(info.spell) : nullptr;
        if (!spell)
            return info;
        info.focus = spell->RequiresSpellFocus;
        if (info.focus)
            if (auto r = WorldDatabase.PQuery("SELECT entry FROM gameobject_template WHERE type = %u AND data0 = %u", uint32(GAMEOBJECT_TYPE_SPELL_FOCUS), info.focus))
                do { info.focusObjects.push_back(r->Fetch()[0].GetUInt32()); } while (r->NextRow());
        if (auto r = WorldDatabase.PQuery("SELECT type, targetEntry FROM spell_script_target WHERE entry = %u", info.spell))
            do { info.targets.push_back({ r->Fetch()[0].GetUInt32(), r->Fetch()[1].GetUInt32() }); } while (r->NextRow());
        info.valid = !info.focusObjects.empty() || !info.targets.empty();
        return info;
    }

    // the quest-related items with a use spell: what the quest hands over or asks for as a source
    std::vector<uint32> QuestUseItems(Quest const* q)
    {
        std::vector<uint32> out;
        if (q->GetSrcItemId())
            out.push_back(q->GetSrcItemId());
        for (int i = 0; i < QUEST_SOURCE_ITEM_IDS_COUNT; ++i)
            if (q->ReqSourceId[i])
                out.push_back(q->ReqSourceId[i]);
        return out;
    }

    // a way into UseAction's item use (its cast handling, targets and checks)
    class QuestItemUse : public UseAction
    {
    public:
        QuestItemUse(PlayerbotAI* ai) : UseAction(ai, "silvermoon quest item") {}
        bool OnUnit(uint32 item, Unit* unit) { return UseItem(nullptr, item, unit); }
        bool OnObject(uint32 item, GameObject* go) { return UseItem(nullptr, item, go); }
    };

    struct Near
    {
        Unit* unit = nullptr;
        GameObject* go = nullptr;
        float dist = 0.0f;
    };

    Near FindTarget(Player* bot, UseInfo const& info, float range)
    {
        Near best;
        best.dist = range;
        if (!info.focusObjects.empty() || std::any_of(info.targets.begin(), info.targets.end(), [](auto const& t) { return t.first == 0; }))
        {
            std::set<uint32> entries(info.focusObjects.begin(), info.focusObjects.end());
            for (auto const& t : info.targets)
                if (t.first == 0)
                    entries.insert(t.second);
            std::list<GameObject*> gos;
            MaNGOS::AllGameObjectEntriesListInObjectRangeCheck check(*bot, entries, range);
            MaNGOS::GameObjectListSearcher<MaNGOS::AllGameObjectEntriesListInObjectRangeCheck> searcher(gos, check);
            Cell::VisitGridObjects(bot, searcher, range);
            for (GameObject* go : gos)
            {
                if (!go || !go->IsSpawned())
                    continue;
                bool wanted = std::find(info.focusObjects.begin(), info.focusObjects.end(), go->GetEntry()) != info.focusObjects.end();
                for (auto const& t : info.targets)
                    if (t.first == 0 && t.second == go->GetEntry())
                        wanted = true;
                float d = bot->GetDistance(go);
                if (wanted && d < best.dist)
                {
                    best.go = go;
                    best.unit = nullptr;
                    best.dist = d;
                }
            }
        }
        if (std::any_of(info.targets.begin(), info.targets.end(), [](auto const& t) { return t.first == 1 || t.first == 2; }))
        {
            std::list<Unit*> units;
            MaNGOS::AnyUnitInObjectRangeCheck check(bot, range);
            MaNGOS::UnitListSearcher<MaNGOS::AnyUnitInObjectRangeCheck> searcher(units, check);
            Cell::VisitAllObjects(bot, searcher, range);
            for (Unit* u : units)
            {
                if (!u || u->GetTypeId() != TYPEID_UNIT)
                    continue;
                bool wanted = false;
                for (auto const& t : info.targets)
                    if (t.second == u->GetEntry() && ((t.first == 1 && u->IsAlive()) || (t.first == 2 && !u->IsAlive())))
                        wanted = true;
                float d = bot->GetDistance(u);
                if (wanted && d < best.dist)
                {
                    best.unit = u;
                    best.go = nullptr;
                    best.dist = d;
                }
            }
        }
        return best;
    }
}

void ai::SilvermoonUseQuestItems(Player* bot)
{
    PlayerbotAI* ai = bot ? bot->GetPlayerbotAI() : nullptr;
    if (!ai || !bot->IsAlive() || bot->IsInCombat() || bot->IsTaxiFlying() || bot->IsMounted() || bot->IsNonMeleeSpellCasted(true))
        return;
    static std::mutex lock;
    static std::unordered_map<uint32, time_t> next;
    {
        std::lock_guard<std::mutex> guard(lock);
        time_t& at = next[bot->GetGUIDLow()];
        if (time(nullptr) < at)
            return;
        at = time(nullptr) + 15;
    }
    for (auto const& [questId, status] : bot->getQuestStatusMap())
    {
        if (status.m_status != QUEST_STATUS_INCOMPLETE)
            continue;
        Quest const* q = sObjectMgr.GetQuestTemplate(questId);
        if (!q)
            continue;
        for (uint32 itemId : QuestUseItems(q))
        {
            if (!bot->HasItemCount(itemId, 1))
                continue;
            UseInfo const& info = InfoFor(itemId);
            if (!info.valid)
                continue;
            Near t = FindTarget(bot, info, 30.0f);
            if (!t.unit && !t.go)
                continue;
            // close in first: a focus works within a few yards, a target within the spell's range
            if (t.dist > 5.0f)
            {
                WorldObject* to = t.unit ? (WorldObject*)t.unit : (WorldObject*)t.go;
                if (!bot->IsMoving())
                    bot->GetMotionMaster()->MovePoint(0, to->GetPositionX(), to->GetPositionY(), to->GetPositionZ(), FORCED_MOVEMENT_RUN);
                std::lock_guard<std::mutex> guard(lock);
                next[bot->GetGUIDLow()] = time(nullptr) + 3;
                return;
            }
            ai->StopMoving();
            QuestItemUse use(ai);
            bool used = t.unit ? use.OnUnit(itemId, t.unit) : use.OnObject(itemId, t.go);
            ItemPrototype const* proto = sObjectMgr.GetItemPrototype(itemId);
            sLog.outBasic("Silvermoon: %s uses %s on %s for quest %u (%s)", bot->GetName(), proto ? proto->Name1 : "?",
                t.unit ? t.unit->GetName() : t.go->GetGOInfo()->name, questId, used ? "cast" : "couldn't");
            return;
        }
    }
}

bool ai::SilvermoonQuestItemSpot(Player* bot, uint32_t questId, WorldPosition& where, std::string& what)
{
    Quest const* q = sObjectMgr.GetQuestTemplate(questId);
    if (!q || !bot)
        return false;
    bool found = false;
    float best = 0.0f;
    for (uint32 itemId : QuestUseItems(q))
    {
        if (!bot->HasItemCount(itemId, 1))
            continue;
        UseInfo const& info = InfoFor(itemId);
        if (!info.valid)
            continue;
        std::vector<std::pair<bool, uint32>> spawns;        // (is object, entry)
        for (uint32 e : info.focusObjects)
            spawns.push_back({ true, e });
        for (auto const& t : info.targets)
            spawns.push_back({ t.first == 0, t.second });
        for (auto const& [isObject, entry] : spawns)
        {
            auto r = isObject ?
                WorldDatabase.PQuery("SELECT g.map, g.position_x, g.position_y, g.position_z, t.name FROM gameobject g JOIN gameobject_template t ON t.entry = g.id WHERE g.id = %u AND g.map = %u", entry, bot->GetMapId()) :
                WorldDatabase.PQuery("SELECT c.map, c.position_x, c.position_y, c.position_z, t.Name FROM creature c JOIN creature_template t ON t.entry = c.id WHERE c.id = %u AND c.map = %u", entry, bot->GetMapId());
            if (!r)
                continue;
            do
            {
                Field* f = r->Fetch();
                WorldPosition p(f[0].GetUInt32(), f[1].GetFloat(), f[2].GetFloat(), f[3].GetFloat());
                float d = p.fDist(WorldPosition(bot));
                if (!found || d < best)
                {
                    found = true;
                    best = d;
                    where = p;
                    what = f[4].GetCppString();
                }
            } while (r->NextRow());
        }
    }
    return found;
}
