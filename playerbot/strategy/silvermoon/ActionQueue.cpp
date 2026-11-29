#include "playerbot/playerbot.h"
#include "ActionQueue.h"
#include "Policies.h"
#include "Professions.h"
#include "playerbot/PlayerbotMgr.h"
#include "Groups/Group.h"
#include "playerbot/TravelNode.h"
#include "Globals/ObjectMgr.h"
#include "Server/SQLStorages.h"
#include "Server/DBCStores.h"
#include "Grids/GridNotifiers.h"
#include "Grids/GridNotifiersImpl.h"
#include "Grids/CellImpl.h"
#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <mutex>
#include <set>
#include <sstream>
#include <tuple>
#include <unordered_map>
#include <vector>

using namespace ai;
namespace ai { std::vector<std::tuple<std::string, uint32, uint32, uint32>> SilvermoonDungeonRefs(); }   // SilvermoonMgr.cpp

namespace
{
    struct AqStep
    {
        uint8 kind = AQ_NONE;
        uint32 a = 0, b = 0, c = 0;
        time_t started = 0;
        bool issued = false;      // a Go step's order was given
    };
    struct AqQueue
    {
        bool only = false;
        std::vector<AqStep> steps;
    };

    std::mutex queueLock;
    std::unordered_map<uint32, AqQueue> queues;
    std::unordered_map<uint32, bool> loaded;
    const time_t STEP_TIMEOUT = 2 * HOUR;
    const uint32 PUSH_MARK = 0xD0D0;          // a train/go step added by a dungeon Push
    std::unordered_map<uint32, time_t> pushAt; // guid -> last Push (queueLock)
    const size_t QUEUE_MAX = 20;
    const char* PLACES[] = { "inn", "flight", "ah", "bank", "vendor", "repair" };
    const char* PLACE_NAMES[] = { "the inn", "the flight master", "the auction house", "the bank", "a vendor", "a repair vendor" };

    std::string Lower(std::string s)
    {
        std::transform(s.begin(), s.end(), s.begin(), [](unsigned char ch) { return char(std::tolower(ch)); });
        return s;
    }

    std::string Clean(std::string s)
    {
        for (char& ch : s)
            if (ch == '|' || ch == '^' || ch == ';' || ch == '\t')
                ch = ' ';
        return s;
    }

    // with queueLock held
    AqQueue& Get(uint32 guid)
    {
        if (!loaded[guid])
        {
            loaded[guid] = true;
            static std::once_flag table;
            std::call_once(table, []()
            {
                CharacterDatabase.Execute("CREATE TABLE IF NOT EXISTS silvermoon_action_queue (guid INT UNSIGNED NOT NULL PRIMARY KEY, "
                    "only_queue TINYINT UNSIGNED NOT NULL DEFAULT 0, data TEXT NOT NULL, updated_at INT UNSIGNED NOT NULL DEFAULT 0)");
            });
            AqQueue q;
            if (auto r = CharacterDatabase.PQuery("SELECT only_queue, data FROM silvermoon_action_queue WHERE guid = %u", guid))
            {
                Field* f = r->Fetch();
                q.only = f[0].GetUInt32() != 0;
                std::stringstream ss(f[1].GetCppString());
                std::string part;
                while (std::getline(ss, part, ','))
                {
                    AqStep s;
                    unsigned k = 0, a = 0, b = 0, c = 0;
                    unsigned long st = 0;
                    unsigned is = 0;
                    if (sscanf(part.c_str(), "%u:%u:%u:%u:%lu:%u", &k, &a, &b, &c, &st, &is) >= 4 && k)
                    {
                        s.kind = uint8(k); s.a = a; s.b = b; s.c = c; s.started = time_t(st); s.issued = is != 0;
                        q.steps.push_back(s);
                    }
                }
            }
            queues[guid] = q;
        }
        return queues[guid];
    }

    void Save(uint32 guid, AqQueue const& q)
    {
        std::ostringstream out;
        bool first = true;
        for (AqStep const& s : q.steps)
        {
            out << (first ? "" : ",") << uint32(s.kind) << ":" << s.a << ":" << s.b << ":" << s.c << ":" << (unsigned long)s.started << ":" << (s.issued ? 1 : 0);
            first = false;
        }
        CharacterDatabase.PExecute("REPLACE INTO silvermoon_action_queue (guid, only_queue, data, updated_at) VALUES (%u, %u, '%s', UNIX_TIMESTAMP())",
            guid, q.only ? 1u : 0u, out.str().c_str());
    }

    std::string DungeonName(std::string const& key);
    std::string Label(AqStep const& s)
    {
        switch (s.kind)
        {
            case AQ_QUEST:
            {
                Quest const* q = sObjectMgr.GetQuestTemplate(s.a);
                return std::string("Quest: ") + (q ? q->GetTitle() : "#" + std::to_string(s.a)) + ((s.b & 1) ? " (whole chain)" : "") +
                    ((s.b >> 8) ? " - up to the dungeon" : "");
            }
            case AQ_GRIND:
            {
                CreatureInfo const* ci = ObjectMgr::GetCreatureTemplate(s.a);
                std::string t = std::string("Grind ") + (ci ? ci->Name : "#" + std::to_string(s.a));
                if (s.b)
                    t += " to level " + std::to_string(s.b);
                if (s.c)
                    t += std::string(s.b ? " or " : " for ") + std::to_string(s.c) + " min";
                if (!s.b && !s.c)
                    t += " for 30 min";
                return t;
            }
            case AQ_GO:
                return std::string("Go to ") + (s.a < 6 ? PLACE_NAMES[s.a] : "?");
            case AQ_TRAIN:
                return "Train at the class trainer";
            case AQ_WAIT:
                return "Wait " + std::to_string(s.a) + " min";
            case AQ_DUNGEON:
            {
                auto refs = SilvermoonDungeonRefs();
                return "Teleport the group into " + (s.a && s.a <= refs.size() ? DungeonName(std::get<0>(refs[s.a - 1])) : std::string("the dungeon"));
            }
        }
        return "?";
    }

    // quests given on a continent (creature or object quest givers spawned there), and creatures
    // spawned there - cached per map (1.8.1: the queue lists start from these)
    std::set<uint32> const& QuestsOnMap(uint32 map)
    {
        static std::mutex lock;
        static std::unordered_map<uint32, std::set<uint32>> cache;
        std::lock_guard<std::mutex> guard(lock);
        auto it = cache.find(map);
        if (it != cache.end())
            return it->second;
        std::set<uint32>& out = cache[map];
        if (auto r = WorldDatabase.PQuery("SELECT DISTINCT qr.quest FROM creature_questrelation qr JOIN creature c ON c.id = qr.id WHERE c.map = %u "
            "UNION SELECT DISTINCT gr.quest FROM gameobject_questrelation gr JOIN gameobject g ON g.id = gr.id WHERE g.map = %u", map, map))
        {
            do { out.insert(r->Fetch()[0].GetUInt32()); } while (r->NextRow());
        }
        return out;
    }
    std::vector<uint32> const& MobsOnMap(uint32 map)
    {
        static std::mutex lock;
        static std::unordered_map<uint32, std::vector<uint32>> cache;
        std::lock_guard<std::mutex> guard(lock);
        auto it = cache.find(map);
        if (it != cache.end())
            return it->second;
        std::vector<uint32>& out = cache[map];
        if (auto r = WorldDatabase.PQuery("SELECT DISTINCT c.id FROM creature c JOIN creature_template t ON t.entry = c.id WHERE c.map = %u AND t.NpcFlags = 0", map))
        {
            do { out.push_back(r->Fetch()[0].GetUInt32()); } while (r->NextRow());
        }
        return out;
    }

    void Note(Player* bot, AqStep const& s, char const* how)
    {
        std::string text = std::string("AqQueue: ") + Label(s) + " - " + how;
        sLog.outBasic("Silvermoon: %s %s", bot->GetName(), text.c_str());
        SilvermoonAwayNote(bot, text);
    }

    // 1.8.12 push dungeon (S: "click push deadmines and my bot will work to gather all quests including
    // chains and prep for doing deadmines"). The dungeons are the ones bot parties run (SilvermoonMgr).
    std::string DungeonName(std::string const& key)
    {
        static const std::unordered_map<std::string, std::string> names = {
            { "rfc", "Ragefire Chasm" }, { "wc", "Wailing Caverns" }, { "dm", "The Deadmines" }, { "sfk", "Shadowfang Keep" },
            { "stocks", "The Stockade" }, { "bfd", "Blackfathom Deeps" }, { "gnomer", "Gnomeregan" }, { "rfk", "Razorfen Kraul" },
            { "smgy", "Scarlet Monastery: Graveyard" }, { "smlib", "Scarlet Monastery: Library" }, { "smarm", "Scarlet Monastery: Armory" },
            { "smcath", "Scarlet Monastery: Cathedral" }, { "rfd", "Razorfen Downs" }, { "ulda", "Uldaman" }, { "zf", "Zul'Farrak" },
            { "mara", "Maraudon" }, { "st", "Sunken Temple" }, { "brd", "Blackrock Depths" }, { "lbrs", "Lower Blackrock Spire" },
            { "scholo", "Scholomance" }, { "stratlive", "Stratholme: Live" }, { "stratud", "Stratholme: Undead" },
            { "dme", "Dire Maul: East" }, { "dmw", "Dire Maul: West" }, { "dmn", "Dire Maul: North" } };
        auto it = names.find(key);
        return it != names.end() ? it->second : key;
    }

    // quests for a dungeon: given for its zone, or asking for a creature spawned in it or a quest item
    // one of its creatures drops (cached per map)
    std::set<uint32> const& DungeonQuests(uint32 map)
    {
        static std::mutex lock;
        static std::unordered_map<uint32, std::set<uint32>> cache;
        std::lock_guard<std::mutex> guard(lock);
        auto it = cache.find(map);
        if (it != cache.end())
            return it->second;
        std::set<uint32>& out = cache[map];
        std::string zones;
        for (uint32 i = 0; i < sAreaStore.GetNumRows(); ++i)
            if (AreaTableEntry const* area = sAreaStore.LookupEntry(i))
                if (area->mapid == map && !area->zone)
                    zones += (zones.empty() ? "" : ",") + std::to_string(area->ID);
        if (zones.empty())
            zones = "0";
        if (auto r = WorldDatabase.PQuery(
            "SELECT q.entry FROM quest_template q WHERE q.ZoneOrSort IN (%s) "
            "UNION SELECT q.entry FROM quest_template q JOIN creature c ON c.id > 0 AND c.id IN (q.ReqCreatureOrGOId1, q.ReqCreatureOrGOId2, q.ReqCreatureOrGOId3, q.ReqCreatureOrGOId4) WHERE c.map = %u "
            "UNION SELECT q.entry FROM quest_template q JOIN creature_loot_template l ON l.item > 0 AND l.item IN (q.ReqItemId1, q.ReqItemId2, q.ReqItemId3, q.ReqItemId4) "
            "JOIN item_template i ON i.entry = l.item AND i.class = 12 JOIN creature_template t ON t.LootId = l.entry AND t.LootId > 0 JOIN creature c ON c.id = t.entry WHERE c.map = %u",
            zones.c_str(), map, map))
        {
            do { out.insert(r->Fetch()[0].GetUInt32()); } while (r->NextRow());
        }
        return out;
    }

    bool ForMe(Player* bot, Quest const* q)
    {
        return q && bot->SatisfyQuestRace(q, false) && bot->SatisfyQuestClass(q, false);
    }

    // the first quest of the chain leading to this one that the bot hasn't handed in yet
    uint32 ChainStart(Player* bot, uint32 id)
    {
        static std::once_flag once;
        static std::unordered_multimap<uint32, uint32> before;   // quest -> quests whose next in chain it is
        std::call_once(once, []()
        {
            for (auto const& [qid, qp] : sObjectMgr.GetQuestTemplates())
                if (qp && qp->GetNextQuestInChain())
                    before.insert({ qp->GetNextQuestInChain(), qid });
        });
        uint32 cur = id;
        for (int i = 0; i < 25; ++i)
        {
            Quest const* q = sObjectMgr.GetQuestTemplate(cur);
            if (!q)
                break;
            uint32 prev = 0;
            if (q->GetPrevQuestId() > 0)
                prev = uint32(q->GetPrevQuestId());
            else
            {
                auto range = before.equal_range(cur);
                for (auto it = range.first; it != range.second && !prev; ++it)
                    if (ForMe(bot, sObjectMgr.GetQuestTemplate(it->second)))
                        prev = it->second;
            }
            if (!prev || bot->GetQuestRewardStatus(prev) || !ForMe(bot, sObjectMgr.GetQuestTemplate(prev)))
                break;
            cur = prev;
        }
        return cur;
    }
}

namespace ai
{
    // SilvermoonMgr.cpp: the dungeons bot parties run - key, map, level range
    std::vector<std::tuple<std::string, uint32, uint32, uint32>> SilvermoonDungeonRefs();
    // the entrance inside the instance of dungeon n (1-based, the refs' order)
    bool SilvermoonDungeonEntrance(uint32 n, uint32& map, float& x, float& y, float& z, float& o);
}

bool ai::SilvermoonQueueCommand(Player* bot, std::string const& param, std::string& reply, std::vector<std::string>& messages)
{
    // param: everything after "aq "
    std::stringstream ss(param);
    std::string verb;
    ss >> verb;
    uint32 guid = bot->GetGUIDLow();

    if (verb == "find")
    {
        std::string what, text;
        ss >> what;
        std::getline(ss, text);
        while (!text.empty() && text[0] == ' ')
            text.erase(0, 1);
        text = Lower(text);
        // no text (1.8.1, S): the full list for this continent, best fits first; text narrows it
        int32 level = int32(bot->GetLevel());
        std::vector<std::pair<int32, std::string>> found;       // (distance from my level, "id|label")
        if (what == "quest")
        {
            std::set<uint32> const& here = QuestsOnMap(bot->GetMapId());
            for (auto const& [id, qp] : sObjectMgr.GetQuestTemplates())
            {
                Quest const* q = qp.get();
                if (!q || (!text.empty() && Lower(q->GetTitle()).find(text) == std::string::npos))
                    continue;
                // (1.8.11, S: Road to Salvation and Simple Subterfugin' still listed after hand-in: a handed-in
                // quest keeps the "complete" status, with the rewarded flag set)
                bool inLog = !bot->GetQuestRewardStatus(id) && (bot->GetQuestStatus(id) == QUEST_STATUS_INCOMPLETE || bot->GetQuestStatus(id) == QUEST_STATUS_COMPLETE);
                if (!inLog && (bot->GetQuestRewardStatus(id) || !bot->CanTakeQuest(q, false) || !here.count(id)))
                    continue;           // takeable, and given on this continent (or already in the log)
                if (!inLog && q->GetQuestLevel() > 0 && (int32(q->GetQuestLevel()) > level + 4 || int32(q->GetQuestLevel()) < level - 10))
                    continue;
                int32 ql = q->GetQuestLevel() > 0 ? int32(q->GetQuestLevel()) : level;
                found.push_back({ std::abs(ql - level) - (inLog ? 100 : 0),
                    std::to_string(id) + "|" + Clean(q->GetTitle()) + " (" + std::to_string(ql) + (inLog ? ", in your log)" : ")") });
            }
        }
        else if (what == "mob")
        {
            std::unordered_map<std::string, bool> seen;
            for (uint32 id : MobsOnMap(bot->GetMapId()))
            {
                CreatureInfo const* ci = sCreatureStorage.LookupEntry<CreatureInfo>(id);
                if (!ci || !ci->Name || ci->NpcFlags || (!text.empty() && Lower(ci->Name).find(text) == std::string::npos))
                    continue;
                if (int32(ci->MaxLevel) < level - 10 || int32(ci->MinLevel) > level + 4)
                    continue;
                if (seen[ci->Name])
                    continue;
                seen[ci->Name] = true;
                found.push_back({ std::abs(int32(ci->MinLevel + ci->MaxLevel) / 2 - level),
                    std::to_string(id) + "|" + Clean(ci->Name) + " (" + std::to_string(ci->MinLevel) +
                    (ci->MaxLevel != ci->MinLevel ? "-" + std::to_string(ci->MaxLevel) : "") + ")" });
            }
        }
        else if (what == "dungeon")
        {
            // dungeons near your level (5 under its range to 5 over), with the quests you could still do there
            auto refs = SilvermoonDungeonRefs();
            for (size_t i = 0; i < refs.size(); ++i)
            {
                auto const& [key, map, minL, maxL] = refs[i];
                if (level + 5 < int32(minL) || level > int32(maxL) + 5)
                    continue;
                uint32 quests = 0;
                for (uint32 id : DungeonQuests(map))
                {
                    Quest const* dq = sObjectMgr.GetQuestTemplate(id);
                    if (ForMe(bot, dq) && !bot->GetQuestRewardStatus(id))
                        ++quests;
                }
                found.push_back({ std::abs(int32(minL + maxL) / 2 - level), std::to_string(i + 1) + "|" + Clean(DungeonName(key)) + " (" +
                    std::to_string(minL) + "-" + std::to_string(maxL) + ", " + std::to_string(quests) + " quests)" });
            }
        }
        else
            return false;
        std::sort(found.begin(), found.end());
        // short lines: "SMAQF\t<kind>;R;..." starts the results, "SMAQF\t<kind>;+;..." adds to them
        std::string msg = "SMAQF\t" + what + ";R;";
        bool first = true;
        for (size_t i = 0; i < found.size() && i < 60; ++i)
        {
            std::string part = found[i].second.substr(0, 70);
            if (!first && msg.size() + part.size() > 200)
            {
                messages.push_back(msg);
                msg = "SMAQF\t" + what + ";+;";
                first = true;
            }
            msg += (first ? "" : "^") + part;
            first = false;
        }
        messages.push_back(msg);
        reply = found.empty() ? "Nothing found." : std::to_string(std::min<size_t>(found.size(), 60)) + " found.";
        return true;
    }

    std::lock_guard<std::mutex> guard(queueLock);
    AqQueue& q = Get(guid);
    if (verb == "add")
    {
        std::string kind;
        ss >> kind;
        AqStep s;
        if (kind == "quest")
        {
            s.kind = AQ_QUEST;
            ss >> s.a;
            if (!sObjectMgr.GetQuestTemplate(s.a))
                return false;
            std::string chain;
            ss >> chain;
            s.b = chain == "chain" ? 1 : 0;    // 1.8.2 (S): carry on through the quest's whole chain
        }
        else if (kind == "grind")
        {
            s.kind = AQ_GRIND;
            ss >> s.a >> s.b >> s.c;
            if (!ObjectMgr::GetCreatureTemplate(s.a))
                return false;
        }
        else if (kind == "go")
        {
            std::string place;
            ss >> place;
            s.kind = AQ_GO;
            s.a = 99;
            for (uint32 i = 0; i < 6; ++i)
                if (place == PLACES[i])
                    s.a = i;
            if (s.a == 99)
                return false;
        }
        else if (kind == "train")
            s.kind = AQ_TRAIN;
        else if (kind == "wait")
        {
            s.kind = AQ_WAIT;
            ss >> s.a;
            s.a = std::max<uint32>(1, std::min<uint32>(s.a, 240));
        }
        else
            return false;
        if (q.steps.size() >= QUEUE_MAX)
        {
            reply = "The queue is full (20 steps).";
            return true;
        }
        q.steps.push_back(s);
        reply = "Queued: " + Label(s) + " (step " + std::to_string(q.steps.size()) + ").";
    }
    else if (verb == "del" || verb == "up")
    {
        uint32 n = 0;
        ss >> n;
        if (!n || n > q.steps.size())
            return false;
        // 1.8.2 (S: "when task is moved up mid travel, bot should reassess"): the running step leaving
        // the top - a Go to step's trip is called off, so the new top step's goal is chosen at once
        // (the Go to order otherwise comes first and the bot kept walking there)
        if ((n == 1 || (verb == "up" && n == 2)) && q.steps[0].kind == AQ_GO && q.steps[0].issued)
        {
            std::string ignored;
            SilvermoonGoCommand(bot, "stop", ignored);
            q.steps[0].issued = false;
            q.steps[0].started = 0;
        }
        if (verb == "del")
        {
            reply = "Removed: " + Label(q.steps[n - 1]) + ".";
            q.steps.erase(q.steps.begin() + (n - 1));
        }
        else if (n > 1)
        {
            std::swap(q.steps[n - 1], q.steps[n - 2]);
            q.steps[0].started = 0;             // the new top step starts fresh
            q.steps[0].issued = false;
            reply = "Moved up.";
        }
    }
    else if (verb == "chain")
    {
        // 1.8.8 (S: "make the complete whole chain toggle be by quest"): "chain N" switches step N's
        // whole-chain setting on or off
        uint32 n = 0;
        ss >> n;
        if (!n || n > q.steps.size() || q.steps[n - 1].kind != AQ_QUEST)
            return false;
        q.steps[n - 1].b ^= 1;                 // (the "up to the dungeon" mark sits above bit 0)
        reply = Label(q.steps[n - 1]) + ((q.steps[n - 1].b & 1) ? ": whole chain on." : ": this quest only.");
    }
    else if (verb == "dungeon")
    {
        // 1.8.12 push dungeon: every quest for it this character can do, each from the first quest of its
        // chain not yet handed in, whole chain on, stopping once the dungeon's own quest is in the log -
        // then train, repair and a vendor stop
        uint32 n = 0;
        ss >> n;
        auto refs = SilvermoonDungeonRefs();
        if (!n || n > refs.size())
            return false;
        auto const& [key, map, minL, maxL] = refs[n - 1];
        std::set<uint32> queued;
        uint32 alreadyQueued = 0;          // (S: a second Push said "no quests" for quests already on the queue)
        for (AqStep const& st : q.steps)
            if (st.kind == AQ_QUEST)
            {
                queued.insert(st.a);
                if ((st.b >> 8) == map)
                    ++alreadyQueued;
            }
        std::set<uint32> const& onContinents = QuestsOnMap(0);
        std::set<uint32> const& onKalimdor = QuestsOnMap(1);
        std::vector<std::pair<uint32, uint32>> starts;       // (level, quest)
        std::vector<std::string> later;
        for (uint32 id : DungeonQuests(map))
        {
            Quest const* dq = sObjectMgr.GetQuestTemplate(id);
            if (!ForMe(bot, dq) || bot->GetQuestRewardStatus(id))
                continue;
            uint32 start = ChainStart(bot, id);
            Quest const* sq = sObjectMgr.GetQuestTemplate(start);
            if (!ForMe(bot, sq) || queued.count(start))
                continue;
            QuestStatus st = bot->GetQuestStatus(start);
            bool inLog = st == QUEST_STATUS_INCOMPLETE || st == QUEST_STATUS_COMPLETE;
            if (!inLog)
            {
                if (!onContinents.count(start) && !onKalimdor.count(start))
                    continue;                  // started from an item, not a quest giver
                if (!bot->CanTakeQuest(sq, false))
                {
                    if (sq->GetMinLevel() > bot->GetLevel())
                        later.push_back(std::string(sq->GetTitle()) + " (level " + std::to_string(sq->GetMinLevel()) + ")");
                    continue;
                }
            }
            queued.insert(start);
            starts.push_back({ sq->GetMinLevel(), start });
        }
        std::sort(starts.begin(), starts.end());
        size_t room = QUEUE_MAX > q.steps.size() + 4 ? QUEUE_MAX - q.steps.size() - 4 : 0;
        if (starts.size() > room)
            starts.resize(room);
        std::string titles;
        for (auto const& [lvl, start] : starts)
        {
            AqStep s;
            s.kind = AQ_QUEST;
            s.a = start;
            s.b = 1 | (map << 8);
            q.steps.push_back(s);
            Quest const* sq = sObjectMgr.GetQuestTemplate(start);
            titles += (titles.empty() ? "" : ", ") + std::string(sq ? sq->GetTitle() : "?");
        }
        if (!starts.empty() && q.steps.size() + 4 <= QUEUE_MAX)      // nothing new: no second train/repair/vendor
        {
            // c = PUSH_MARK: these came with a Push (1.8.13: switching Auto takes them off again)
            AqStep train; train.kind = AQ_TRAIN; train.c = PUSH_MARK; q.steps.push_back(train);
            AqStep repair; repair.kind = AQ_GO; repair.a = 5; repair.c = PUSH_MARK; q.steps.push_back(repair);
            AqStep vendor; vendor.kind = AQ_GO; vendor.a = 4; vendor.c = PUSH_MARK; q.steps.push_back(vendor);
            AqStep tele; tele.kind = AQ_DUNGEON; tele.a = n; tele.c = PUSH_MARK; q.steps.push_back(tele);   // 1.8.16
        }
        std::string name = DungeonName(key);
        if (starts.empty())
            reply = alreadyQueued ? name + ": its " + std::to_string(alreadyQueued) + " quest chain" + (alreadyQueued == 1 ? " is" : "s are") +
                " already on your action queue." : "No quests for " + name + " you can pick up right now.";
        else
            reply = "Pushed " + name + ": " + std::to_string(starts.size()) + " quest chain" + (starts.size() == 1 ? "" : "s") +
                " up to the dungeon (" + titles + "), then train, repair and a vendor stop.";
        if (!later.empty())
        {
            reply += " Not yet:";
            for (size_t i = 0; i < later.size() && i < 4; ++i)
                reply += (i ? ", " : " ") + later[i];
            reply += ".";
        }
        if (bot->GetLevel() < minL)
            reply += " The dungeon itself is level " + std::to_string(minL) + "-" + std::to_string(maxL) + ".";
        // 1.8.13 (S: "clicking push should toggle me over to using the action queue automatically"): a Push
        // with something on the queue turns "queue only" on - no wandering off to other quests meanwhile
        if (!starts.empty() || alreadyQueued)
        {
            if (!q.only)
                reply += " Queue only is on: I'll do just the queue now.";
            q.only = true;
            pushAt[guid] = time(nullptr);
            // 1.8.13 (S: "same thing for push as with gather"): you're playing it on Manual - Auto comes on
            if (!bot->GetPlayerbotAI() && bot->GetPlayerbotMgr())
            {
                bot->GetPlayerbotMgr()->HandlePlayerbotCommand("self", bot);
                reply += " Auto is on.";
            }
        }
        sLog.outBasic("Silvermoon: %s pushed dungeon %s: %u quest chains", bot->GetName(), name.c_str(), uint32(starts.size()));
    }
    else if (verb == "clear")
    {
        q.steps.clear();
        reply = "AqQueue cleared.";
    }
    else if (verb == "only")
    {
        std::string v;
        ss >> v;
        q.only = v == "on";
        reply = q.only ? "AqQueue only: I'll do just my queue, and wait when it's empty." : "AqQueue only off: I play on my own between queue steps.";
    }
    else
        return false;
    Save(guid, q);
    return true;
}

std::vector<std::string> ai::SilvermoonQueueText(Player* bot)
{
    std::lock_guard<std::mutex> guard(queueLock);
    AqQueue& q = Get(bot->GetGUIDLow());
    std::vector<std::string> out;
    std::string text = std::string("SMAQ\tR;") + (q.only ? "1" : "0") + ";";
    bool first = true;
    for (size_t i = 0; i < q.steps.size(); ++i)
    {
        std::string part = std::to_string(i + 1) + "|" + std::to_string(uint32(q.steps[i].kind)) + "|" + Clean(Label(q.steps[i])).substr(0, 60) + "|" +
            (i == 0 && q.steps[i].started ? "running" : "queued");
        if (!first && text.size() + part.size() > 200)
        {
            out.push_back(text);
            text = "SMAQ\t+;";
            first = true;
        }
        text += (first ? "" : "^") + part;
        first = false;
    }
    out.push_back(text);
    return out;
}

bool ai::SilvermoonQueueOnly(Player* bot)
{
    std::lock_guard<std::mutex> guard(queueLock);
    return Get(bot->GetGUIDLow()).only;
}

bool ai::SilvermoonQueueActive(Player* bot)
{
    if (!SilvermoonIsOwn(bot))
        return false;
    std::lock_guard<std::mutex> guard(queueLock);
    AqQueue& q = Get(bot->GetGUIDLow());
    return !q.steps.empty() && q.steps.front().started;
}

uint32_t ai::SilvermoonQueueGrindEntry(Player* bot)
{
    if (!SilvermoonIsOwn(bot))
        return 0;
    std::lock_guard<std::mutex> guard(queueLock);
    AqQueue& q = Get(bot->GetGUIDLow());
    return !q.steps.empty() && q.steps.front().kind == AQ_GRIND ? q.steps.front().a : 0;
}

uint32_t ai::SilvermoonQueueFetchQuest(Player* bot)
{
    if (!SilvermoonIsOwn(bot))
        return 0;
    std::lock_guard<std::mutex> guard(queueLock);
    AqQueue& q = Get(bot->GetGUIDLow());
    return !q.steps.empty() && q.steps.front().kind == AQ_QUEST ? q.steps.front().a : 0;
}

int ai::SilvermoonQueueStep(Player* bot, uint8_t& kind, uint32_t& id)
{
    kind = AQ_NONE;
    id = 0;
    if (!SilvermoonIsOwn(bot))
        return 0;
    PlayerbotAI* ai = bot->GetPlayerbotAI();
    std::lock_guard<std::mutex> guard(queueLock);
    uint32 guid = bot->GetGUIDLow();
    AqQueue& q = Get(guid);
    time_t now = time(nullptr);
    bool changed = false;
    while (!q.steps.empty())
    {
        AqStep& s = q.steps.front();
        if (!s.started)
        {
            s.started = now;
            changed = true;
        }
        char const* end = nullptr;
        switch (s.kind)
        {
            case AQ_QUEST:
            {
                Quest const* quest = sObjectMgr.GetQuestTemplate(s.a);
                QuestStatus st = bot->GetQuestStatus(s.a);
                if (!quest)
                    end = "failed (no such quest)";
                else if (bot->GetQuestRewardStatus(s.a))
                {
                    end = "done";
                    // whole chain (1.8.2, S: "complete entire quest chain"): on to the chain's next
                    // quest, as the same step, until the chain ends or the next one can't be taken
                    if (s.b & 1)
                    {
                        uint32 next = quest->GetNextQuestInChain();
                        if (!next && quest->GetNextQuestId() > 0)
                            next = uint32(quest->GetNextQuestId());
                        // 1.8.16 (S: "push not working fully - she completed part of The Defias Brotherhood but not
                        // all"): many chains only link backwards - the next part names this one as its previous
                        // quest (The Defias Brotherhood 142 -> 155) - so the chain "ended" there. The quest that
                        // follows this one and this character can take comes next.
                        if (!next)
                        {
                            static std::once_flag once;
                            static std::unordered_multimap<uint32, uint32> after;      // quest -> quests requiring it
                            std::call_once(once, []()
                            {
                                for (auto const& [qid, qp] : sObjectMgr.GetQuestTemplates())
                                    if (qp && qp->GetPrevQuestId() > 0)
                                        after.insert({ uint32(qp->GetPrevQuestId()), qid });
                            });
                            auto range = after.equal_range(s.a);
                            for (auto it = range.first; it != range.second && !next; ++it)
                                if (Quest const* cand = sObjectMgr.GetQuestTemplate(it->second))
                                    if (ForMe(bot, cand) && !bot->GetQuestRewardStatus(it->second))
                                        next = it->second;
                        }
                        Quest const* nq = next ? sObjectMgr.GetQuestTemplate(next) : nullptr;
                        if (nq && !bot->GetQuestRewardStatus(next))
                        {
                            QuestStatus ns = bot->GetQuestStatus(next);
                            if (ns == QUEST_STATUS_INCOMPLETE || ns == QUEST_STATUS_COMPLETE || bot->CanTakeQuest(nq, false))
                            {
                                Note(bot, s, "done, on to the next quest in the chain");
                                s.a = next;
                                s.c = 0;
                                s.started = now;
                                s.issued = false;
                                changed = true;
                                end = nullptr;
                                continue;
                            }
                        }
                        end = "done (end of the chain)";
                    }
                }
                else if (st != QUEST_STATUS_INCOMPLETE && st != QUEST_STATUS_COMPLETE && !bot->CanTakeQuest(quest, false))
                    end = "failed (can't take it)";
                // pushed for a dungeon (1.8.12): a quest whose work is in the dungeon is ready once it's in the log
                else if ((s.b >> 8) && st == QUEST_STATUS_INCOMPLETE && DungeonQuests(s.b >> 8).count(s.a))
                    end = "ready (in the log for the dungeon)";
                break;
            }
            case AQ_GRIND:
            {
                uint32 minutes = s.c ? s.c : (s.b ? 0 : 30);
                if (s.b && bot->GetLevel() >= s.b)
                    end = "done (level reached)";
                else if (minutes && now - s.started >= time_t(minutes) * MINUTE)
                    end = "done (time up)";
                break;
            }
            case AQ_GO:
                if (s.issued && !SilvermoonGoActive(bot))
                    end = "done";
                break;
            case AQ_TRAIN:
                if (ai && !ai->GetAiObjectContext()->GetValue<bool>("should travel named", "trainer class")->Get())
                    end = "done (nothing more to learn)";
                break;
            case AQ_WAIT:
                if (now - s.started >= time_t(s.a) * MINUTE)
                    end = "done";
                break;
            case AQ_DUNGEON:
            {
                // 1.8.16 (S: "some way to tele the group to the dungeon they're doing once all quests have been
                // acquired"): the character and everyone in its group are put at the dungeon's entrance inside
                uint32 map = 0;
                float x = 0, y = 0, z = 0, o = 0;
                if (!SilvermoonDungeonEntrance(s.a, map, x, y, z, o))
                {
                    end = "failed (unknown dungeon)";
                    break;
                }
                if (bot->IsInCombat() || bot->IsTaxiFlying() || !bot->IsAlive())
                    break;                         // when it can
                std::vector<Player*> party = { bot };
                if (Group* grp = bot->GetGroup())
                    for (GroupReference* ref = grp->GetFirstMember(); ref; ref = ref->next())
                        if (Player* m = ref->getSource())
                            if (m != bot && m->IsInWorld() && m->IsAlive())
                                party.push_back(m);
                for (Player* m : party)
                    if (m->GetMapId() != map)
                        m->TeleportTo(map, x, y, z, o);
                end = "done (teleported into the dungeon)";
                break;
            }
            default:
                end = "dropped";
        }
        // 1.8.11 (S: came back to an empty queue - both quests "failed (2 hours without finishing)"): a quest
        // step's 2 hours count from its last progress (a kill or item for it), and a finished quest waiting
        // to be handed in never times out
        if (!end && s.kind == AQ_QUEST)
        {
            QuestStatus qs = bot->GetQuestStatus(s.a);
            uint32 progress = 0;
            if (qs == QUEST_STATUS_INCOMPLETE || qs == QUEST_STATUS_COMPLETE)
            {
                QuestStatusData const& d = bot->getQuestStatusMap()[s.a];
                for (int i = 0; i < QUEST_OBJECTIVES_COUNT; ++i)
                    progress += d.m_creatureOrGOcount[i] + d.m_itemcount[i];
            }
            if (progress != s.c)
            {
                s.c = progress;
                s.started = now;
                changed = true;
            }
            if (qs == QUEST_STATUS_COMPLETE)
                s.started = now;
        }
        if (!end && now - s.started > STEP_TIMEOUT)
            end = "failed (2 hours without finishing)";
        if (!end)
            break;
        Note(bot, s, end);
        q.steps.erase(q.steps.begin());
        changed = true;
    }
    int result = 0;
    if (q.steps.empty())
        result = q.only ? 1 : 0;           // queue only: nothing to do, wait
    else
    {
        AqStep& s = q.steps.front();
        switch (s.kind)
        {
            case AQ_GO:
                if (!s.issued)
                {
                    std::string reply;
                    if (SilvermoonGoCommand(bot, PLACES[s.a], reply))
                        s.issued = true;
                    changed = true;
                }
                result = 1;                // the Go to step takes it from here
                break;
            case AQ_WAIT:
                result = 1;
                break;
            case AQ_QUEST:
            case AQ_GRIND:
            case AQ_TRAIN:
                kind = s.kind;
                id = s.a;
                result = 2;
                break;
        }
    }
    if (changed)
        Save(guid, q);
    return result;
}

// 1.8.13 (S: "same thing for push as with gather" - switching Auto cancels it): a switch of Auto takes the
// pushed dungeon steps off the queue and turns "queue only" off, except the switch the Push itself made
void ai::SilvermoonQueueAutoToggled(uint32 guid)
{
    std::lock_guard<std::mutex> guard(queueLock);
    auto at = pushAt.find(guid);
    if (at != pushAt.end() && time(nullptr) - at->second < 30)
        return;
    AqQueue& q = Get(guid);
    size_t before = q.steps.size();
    bool pushed = false;
    for (AqStep const& s : q.steps)
        if ((s.kind == AQ_QUEST && (s.b >> 8)) || (s.kind != AQ_QUEST && s.c == PUSH_MARK))
            pushed = true;
    if (!pushed)
        return;
    q.steps.erase(std::remove_if(q.steps.begin(), q.steps.end(), [](AqStep const& s)
        { return (s.kind == AQ_QUEST && (s.b >> 8)) || (s.kind != AQ_QUEST && s.c == PUSH_MARK); }), q.steps.end());
    q.only = false;
    if (!q.steps.empty())
    {
        q.steps.front().started = 0;
        q.steps.front().issued = false;
    }
    Save(guid, q);
    sLog.outBasic("Silvermoon: character %u switched Auto, its dungeon push is cancelled (%u steps off the queue)", guid, uint32(before - q.steps.size()));
}

// 1.8.17: a straight walk to a queued quest's NPC (see ChooseGoalAction) - driven every few seconds by the
// quick tick with the game's pathing, until there (5 yards), in combat for a while, or 10 minutes pass
namespace
{
    struct DirectWalk { uint32 map; float x, y, z; time_t until; };
    std::mutex walkLock;
    std::unordered_map<uint32, DirectWalk> walks;
}

void ai::SilvermoonDirectWalk(Player* bot, uint32 map, float x, float y, float z)
{
    std::lock_guard<std::mutex> guard(walkLock);
    walks[bot->GetGUIDLow()] = { map, x, y, z, time(nullptr) + 10 * MINUTE };
}

void ai::SilvermoonDirectWalkTick(Player* bot)
{
    DirectWalk w;
    {
        std::lock_guard<std::mutex> guard(walkLock);
        auto it = walks.find(bot->GetGUIDLow());
        if (it == walks.end())
            return;
        if (time(nullptr) > it->second.until || it->second.map != bot->GetMapId() || !bot->IsAlive())
        {
            walks.erase(it);
            return;
        }
        w = it->second;
    }
    if (bot->IsInCombat() || bot->IsTaxiFlying())
        return;
    if (bot->GetDistance(w.x, w.y, w.z) < 5.0f)
    {
        std::lock_guard<std::mutex> guard(walkLock);
        walks.erase(bot->GetGUIDLow());
        return;
    }
    if (PlayerbotAI* ai = bot->GetPlayerbotAI())
        ai->GetAiObjectContext()->GetValue<int>("manual int", "silvermoon goal retry at")->Set(int(time(nullptr) + 20));
    bot->GetMotionMaster()->MovePoint(0, w.x, w.y, w.z, FORCED_MOVEMENT_RUN);
}

bool ai::SilvermoonQueueDefer(Player* bot)
{
    std::lock_guard<std::mutex> guard(queueLock);
    AqQueue& q = Get(bot->GetGUIDLow());
    if (q.steps.size() < 2 || q.steps.front().kind != AQ_QUEST)
        return false;
    size_t next = 0;
    for (size_t i = 1; i < q.steps.size() && !next; ++i)
        if (q.steps[i].kind == AQ_QUEST)
            next = i;
    if (!next)
        return false;
    AqStep s = q.steps.front();
    s.started = 0;
    s.issued = false;
    Note(bot, s, "nothing to do for it right now - trying the next quest first");
    q.steps.erase(q.steps.begin());
    q.steps.insert(q.steps.begin() + next, s);     // right after the quest that now leads
    Save(bot->GetGUIDLow(), q);
    return true;
}

void ai::SilvermoonQueueHandIn(Player* bot)
{
    if (!bot || !bot->IsAlive() || bot->IsInCombat() || bot->IsTaxiFlying() || !SilvermoonIsOwn(bot))
        return;
    PlayerbotAI* ai = bot->GetPlayerbotAI();
    uint32 questId = SilvermoonQueueFetchQuest(bot);
    if (!ai || !questId || bot->GetQuestStatus(questId) != QUEST_STATUS_COMPLETE)
        return;
    // 1.8.10 (S: "struggling to find the quest giver - can he not use the ? on his minimap"): the quest
    // ender is looked for within 80 yards (minimap range) of every creature around, not just the ones
    // the bot already noticed, and walked to wherever it stands
    Creature* ender = nullptr;
    float best = 80.0f;
    std::list<Creature*> around;
    MaNGOS::AnyUnitInObjectRangeCheck check(bot, 80.0f);
    std::list<Unit*> units;
    MaNGOS::UnitListSearcher<MaNGOS::AnyUnitInObjectRangeCheck> searcher(units, check);
    Cell::VisitAllObjects(bot, searcher, 80.0f);
    for (Unit* u : units)
        if (u->GetTypeId() == TYPEID_UNIT)
            around.push_back((Creature*)u);
    for (Creature* c : around)
    {
        if (!c || !c->IsAlive())
            continue;
        bool ends = false;
        auto bounds = sObjectMgr.GetCreatureQuestInvolvedRelationsMapBounds(c->GetEntry());
        for (auto it = bounds.first; it != bounds.second && !ends; ++it)
            ends = it->second == questId;
        if (ends && bot->GetDistance(c) < best)
        {
            ender = c;
            best = bot->GetDistance(c);
        }
    }
    if (!ender)
        return;
    if (best > INTERACTION_DISTANCE - 1.0f)
    {
        if (!bot->IsMoving())
            bot->GetMotionMaster()->MovePoint(0, ender->GetPositionX(), ender->GetPositionY(), ender->GetPositionZ(), FORCED_MOVEMENT_RUN);
        return;
    }
    sLog.outBasic("Silvermoon: %s hands in queued quest %u at %s", bot->GetName(), questId, ender->GetName());
    ai->DoSpecificAction("talk to quest giver", Event("silvermoon queue", ender->GetObjectGuid()), true);
}
