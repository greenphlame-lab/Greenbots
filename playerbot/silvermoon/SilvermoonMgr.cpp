// Silvermoon: the realm's own bot management (dungeon runs, guilds, crafting, watchdogs,
// telemetry, GM commands). Moved out of RandomPlayerbotMgr.cpp unchanged (brain Phase 1 step 1);
// the blocks below are RandomPlayerbotMgr member functions called from the same places as before.
#include "Config/Config.h"

#include "playerbot/playerbot.h"
#include "playerbot/TravelNode.h"
#include <atomic>
#include <array>
#include <deque>
#include <mutex>
#include <unordered_map>
#include <algorithm>
#include <functional>
#include "playerbot/PlayerbotAIConfig.h"
#include "playerbot/silvermoon/BrainTimer.h"
#include "playerbot/PlayerbotFactory.h"
#include "playerbot/RandomItemMgr.h"
#include "Tools/Formulas.h"
#include "playerbot/strategy/actions/GuildCreateActions.h"
#include "playerbot/RandomPlayerbotFactory.h"
#include "playerbot/strategy/values/ItemUsageValue.h"
#include "playerbot/strategy/values/CraftValues.h"
#include "Mails/Mail.h"
#include "AuctionHouse/AuctionHouseMgr.h"
#include "playerbot/strategy/values/LastMovementValue.h"
#include "Accounts/AccountMgr.h"
#include "Globals/ObjectMgr.h"
#include "Database/DatabaseEnv.h"
#include "playerbot/PlayerbotAI.h"
#include "Entities/Player.h"
#include "Entities/Pet.h"
#include "playerbot/AiFactory.h"
#include "playerbot/PlayerbotCommandServer.h"
#include "playerbot/MemoryMonitor.h"

#include "Grids/GridNotifiers.h"
#include "Maps/GridDefines.h"
#include "MotionGenerators/MoveMap.h"
#include "MotionGenerators/PathFinder.h"

#ifdef MANGOSBOT_TWO
#include "Vmap/VMapFactory.h"
#include "Vmap/VMapManager2.h"
#else
#include "vmap/VMapFactory.h"
#include "vmap/VMapManager2.h"
#endif

#include "Grids/GridNotifiersImpl.h"
#include "Grids/CellImpl.h"
#include "playerbot/FleeManager.h"
#include "playerbot/ServerFacade.h"

#include "BattleGround/BattleGround.h"
#include "BattleGround/BattleGroundMgr.h"

#ifdef GenerateBotTests
#include "playerbot/strategy/tests/TestRegistry.h"
#include "playerbot/strategy/tests/TravelProbe.h"
#endif
#include "Chat/ChannelMgr.h"
#include "Guilds/GuildMgr.h"
#include "World/WorldState.h"
#include "playerbot/PlayerbotLoginMgr.h"
#include "Entities/Transports.h"

#ifndef MANGOSBOT_ZERO
#ifdef CMANGOS
#include "Arena/ArenaTeam.h"
#endif
#ifdef MANGOS
#include "ArenaTeam.h"
#endif
#endif

#include "playerbot/TravelMgr.h"
#include "playerbot/silvermoon/Recovery.h"

// Silvermoon (S, 1.6.20): what a random bot may spend on upgrades, bags, Dual Wield, professions and
// training - its money above a full repair of its gear (the repair reserve); your characters keep
// their whole purse for these (their Policies decide)
static uint32 SilvermoonSpendMoney(Player* bot)
{
    return sRandomPlayerbotMgr.IsRandomBot(bot) ? ai::SilvermoonSpendable(bot) : bot->GetMoney();
}
#include <iomanip>
#include <float.h>

#if PLATFORM == PLATFORM_WINDOWS
#include "windows.h"
#include "psapi.h"
#endif

using namespace ai;
using namespace MaNGOS;
#include "playerbot/RandomPlayerbotMgr.h"
#include "playerbot/silvermoon/DecisionLog.h"
#include "playerbot/silvermoon/QuestIndex.h"
#include "playerbot/silvermoon/Hubs.h"
#include "Chat/Chat.h"
#include "playerbot/strategy/silvermoon/Policies.h"
#include "playerbot/strategy/silvermoon/Professions.h"
#include "playerbot/strategy/silvermoon/ActionQueue.h"
#include "playerbot/strategy/silvermoon/Mercenary.h"
#include "playerbot/strategy/silvermoon/QuestItems.h"
namespace ai { void SilvermoonTrail(Player* bot); }   // SurviveStrategy.cpp (1.8.14)
static void SilvermoonOwnQuickTick(Player* player);   // 1.8.14, below
bool SilvermoonSoldByVendor(uint32 itemId); // ItemUsageValue.cpp (1.8.11: craft pass buys vendor materials)
#include <tuple>
#include <set>
#include <cmath>
#include "playerbot/silvermoon/Crowd.h"
#include "playerbot/LootObjectStack.h"
#include "playerbot/strategy/silvermoon/ChooseGoalAction.h"
#include "playerbot/strategy/silvermoon/RelocateGoal.h"
#include "playerbot/strategy/values/LastMovementValue.h"

// Silvermoon patch: number of guilds with at least one member online, per faction
// (0 = Alliance, 1 = Horde). Counted once a minute in the world thread and read by
// BuyPetitionAction::canBuyPetition to decide how eagerly bots found new guilds.
std::atomic<uint32> g_silvermoonOnlineGuilds[2] = { {0}, {0} };

// Silvermoon patch: GM spectating. Maps a GM's guid to the player or bot it watches.
static std::map<ObjectGuid, ObjectGuid> g_silvermoonSpectate;
// defined in the core (LootMgr.cpp): GMs who get in-game loot messages for dungeon runs
extern std::map<uint32, uint32> g_silvermoonLootWatch;
extern std::mutex g_silvermoonLootWatchLock;

// Silvermoon patch: the highest-level random bot of each class on each faction. They are
// kept online (logout postponed, logged back in if they drop) so the realm's leaders
// keep progressing. Refreshed every 10 minutes.
std::set<uint32> g_silvermoonPriorityBots;

// Silvermoon patch: dungeons ".rndbot dungeon" can send a party into: level range, the
// entrance inside the instance and the final boss whose death ends the run.
struct SilvermoonDungeon { uint32 map, minLevel, maxLevel; float x, y, z, o; uint32 finalBoss; std::vector<uint32> bosses; };
static const std::map<std::string, SilvermoonDungeon> g_silvermoonDungeons = {
    // Ragefire Chasm: Oggleflint, Jergosh, Bazzalan, Taragaman (final)
    {"rfc", {389, 13, 18, 0.80f, -8.23f, -15.53f, 4.71f, 11520, {11517, 11518, 11519, 11520}}},
    // Wailing Caverns, in route order: Anacondra, Pythas, Cobrahn, Skum, Serpentis, Verdan (final;
    // Mutanus needs the escort event)
    {"wc",  {43, 17, 24, -158.44f, 131.60f, -74.26f, 5.85f, 5775, {3671, 3670, 3669, 3674, 3673, 5775}}},
    // Deadmines: Rhahk'Zor, Sneed's Shredder, Gilnid, Mr. Smite, Greenskin, Cookie, VanCleef (final)
    {"dm",  {36, 17, 26, -14.57f, -385.48f, 62.46f, 1.57f, 639, {644, 642, 1763, 646, 647, 645, 639}}},
    // Silvermoon patch: every other classic 5-player dungeon (entrances and boss spawns from the world database)
    // Shadowfang Keep: Rethilgore, Razorclaw the Butcher, Baron Silverlaine, Commander Springvale, Odo the Blindwatcher (not spawned: skipped on the route), Fenrus the Devourer, Wolf Master Nandos, Archmage Arugal; final: Archmage Arugal
    {"sfk", {33, 22, 30, -228.19f, 2111.41f, 76.89f, 1.22f, 4275, {3914, 3886, 3887, 4278, 4279, 4274, 3927, 4275}}},
    // The Stockade: Targorr the Dread, Kam Deepfury, Hamhock, Dextren Ward, Bazil Thredd; final: Bazil Thredd
    {"stocks", {34, 24, 32, 48.98f, 0.48f, -16.39f, 6.28f, 1716, {1696, 1666, 1717, 1663, 1716}}},
    // Blackfathom Deeps: Ghamoo-ra, Lady Sarevess, Gelihast, Lorgus Jett, Baron Aquanis (not spawned: skipped on the route), Twilight Lord Kelris, Old Serra'kis, Aku'mai; final: Aku'mai
    {"bfd", {48, 24, 32, -150.23f, 106.59f, -39.78f, 4.45f, 4829, {4887, 4831, 6243, 12902, 12876, 4832, 4830, 4829}}},
    // Gnomeregan: Grubbis (not spawned: skipped on the route), Viscous Fallout, Electrocutioner 6000, Crowd Pummeler 9-60, Mekgineer Thermaplugg; final: Mekgineer Thermaplugg
    {"gnomer", {90, 29, 38, -329.10f, -3.21f, -152.85f, 2.97f, 7800, {7361, 7079, 6235, 6229, 7800}}},
    // Razorfen Kraul: Roogug, Aggem Thorncurse, Death Speaker Jargba, Overlord Ramtusk, Agathelos the Raging, Charlga Razorflank; final: Charlga Razorflank
    {"rfk", {47, 29, 38, 1942.27f, 1544.23f, 83.31f, 1.31f, 4421, {6168, 4424, 4428, 4420, 4422, 4421}}},
    // Scarlet Monastery Graveyard: Interrogator Vishas, Bloodmage Thalnos; final: Bloodmage Thalnos
    {"smgy", {189, 28, 36, 1687.27f, 1050.09f, 18.68f, 1.57f, 4543, {3983, 4543}}},
    // Scarlet Monastery Library: Houndmaster Loksey, Arcanist Doan; final: Arcanist Doan
    {"smlib", {189, 31, 39, 253.67f, -206.62f, 18.68f, 4.71f, 6487, {3974, 6487}}},
    // Scarlet Monastery Armory: Herod; final: Herod
    {"smarm", {189, 33, 41, 1608.10f, -318.92f, 18.67f, 4.71f, 3975, {3975}}},
    // Scarlet Monastery Cathedral: High Inquisitor Fairbanks, Scarlet Commander Mograine, High Inquisitor Whitemane; final: High Inquisitor Whitemane
    {"smcath", {189, 36, 44, 853.18f, 1319.18f, 18.67f, 1.57f, 3977, {4542, 3976, 3977}}},
    // Razorfen Downs: Tuten'kash (not spawned: skipped on the route), Mordresh Fire Eye, Glutton, Amnennar the Coldbringer; final: Amnennar the Coldbringer
    {"rfd", {129, 37, 46, 2593.68f, 1111.23f, 50.95f, 4.71f, 7358, {7355, 7357, 8567, 7358}}},
    // Uldaman: Revelosh (not spawned: skipped on the route), Ironaya (not spawned: skipped on the route), Ancient Stone Keeper, Galgann Firehammer, Grimlok, Archaedas; final: Archaedas
    {"ulda", {70, 41, 51, -228.86f, 46.10f, -46.02f, 1.57f, 2748, {6910, 7228, 7206, 7291, 4854, 2748}}},
    // Zul'Farrak: Antu'sul, Witch Doctor Zum'rah, Hydromancer Velratha, Theka the Martyr, Nekrum Gutchewer (not spawned: skipped on the route), Shadowpriest Sezz'ziz (not spawned: skipped on the route), Chief Ukorz Sandscalp; final: Chief Ukorz Sandscalp
    {"zf", {209, 44, 54, 1212.67f, 842.04f, 8.93f, 6.28f, 7267, {8127, 7271, 7795, 7272, 7796, 7275, 7267}}},
    // Maraudon: Noxxion, Razorlash, Lord Vyletongue, Celebras the Cursed, Landslide, Tinkerer Gizlock, Rotgrip, Princess Theradras; final: Princess Theradras
    {"mara", {349, 46, 55, 1016.83f, -458.52f, -43.47f, 6.28f, 12201, {13282, 12258, 12236, 12225, 12203, 13601, 13596, 12201}}},
    // Sunken Temple: Dreamscythe (not spawned: skipped on the route), Weaver (not spawned: skipped on the route), Jammal'an the Prophet, Morphaz, Hazzas, Shade of Eranikus; final: Shade of Eranikus
    {"st", {109, 50, 60, -315.90f, 100.20f, -131.85f, 3.14f, 5709, {5721, 5720, 5710, 5719, 5722, 5709}}},
    // Blackrock Depths: Lord Roccor, High Interrogator Gerstahn, Houndmaster Grebmar, Pyromancer Loregrain, Lord Incendius, Fineous Darkvire, Bael'Gar, General Angerforge, Golem Lord Argelmach, Phalanx, Ambassador Flamelash, Magmus, Emperor Dagran Thaurissan; final: Emperor Dagran Thaurissan
    {"brd", {230, 52, 60, 456.93f, 34.09f, -68.09f, 4.71f, 9019, {9025, 9018, 9319, 9024, 9017, 9056, 9016, 9033, 8983, 9502, 9156, 9938, 9019}}},
    // Lower Blackrock Spire: Highlord Omokk, Shadow Hunter Vosh'gajin, War Master Voone, Mother Smolderweb, Quartermaster Zigris, Halycon, Gizrul the Slavener (not spawned: skipped on the route), Overlord Wyrmthalak; final: Overlord Wyrmthalak
    {"lbrs", {229, 55, 60, 78.35f, -226.84f, 49.77f, 4.71f, 9568, {9196, 9236, 9237, 10596, 9736, 10220, 10268, 9568}}},
    // Scholomance: Jandice Barov, Rattlegore, Marduk Blackpool, Vectus, Ras Frostwhisper, Instructor Malicia, Doctor Theolen Krastinov, Lorekeeper Polkelt, The Ravenian, Lord Alexei Barov, Lady Illucia Barov, Darkmaster Gandling (not spawned: skipped on the route); final: Darkmaster Gandling
    {"scholo", {289, 58, 60, 190.82f, 126.33f, 137.23f, 6.28f, 1853, {10503, 11622, 10433, 10432, 10508, 10505, 11261, 10901, 10507, 10504, 10502, 1853}}},
    // Stratholme (Live): The Unforgiven, Timmy the Cruel (not spawned: skipped on the route), Malor the Zealous, Cannon Master Willey, Archivist Galford, Grand Crusader Dathrohan, Balnazzar (not spawned: skipped on the route); final: Balnazzar
    {"stratlive", {329, 58, 60, 3392.84f, -3364.44f, 142.97f, 4.71f, 10813, {10516, 10808, 11032, 10997, 10811, 10812, 10813}}},
    // Stratholme (Undead): Magistrate Barthilas, Nerub'enkan, Baroness Anastari, Maleki the Pallid, Ramstein the Gorger (not spawned: skipped on the route), Baron Rivendare; final: Baron Rivendare
    {"stratud", {329, 58, 60, 3590.87f, -3643.22f, 138.49f, 5.50f, 10440, {10435, 10437, 10436, 10438, 10439, 10440}}},
    // Dire Maul East: Zevrim Thornhoof, Hydrospawn, Lethtendris, Alzzin the Wildshaper; final: Alzzin the Wildshaper
    {"dme", {429, 55, 60, 47.45f, -153.66f, -2.71f, 5.50f, 11492, {11490, 13280, 14327, 11492}}},
    // Dire Maul West: Tendris Warpwood, Illyanna Ravenoak, Magister Kalendris, Immol'thar, Prince Tortheldrin; final: Prince Tortheldrin
    {"dmw", {429, 57, 60, -65.66f, 159.56f, -3.46f, 2.36f, 11486, {11489, 11488, 11487, 11496, 11486}}},
    // Dire Maul North: Guard Mol'dar, Stomper Kreeg, Guard Fengus, Guard Slip'kik, Captain Kromcrush, King Gordok; final: King Gordok
    {"dmn", {429, 57, 60, 254.92f, -19.46f, -2.56f, 5.50f, 11501, {14326, 14322, 14321, 14323, 14325, 11501}}},
};

// 1.8.12: the action queue's "push dungeon" lists these
namespace ai
{
    std::vector<std::tuple<std::string, uint32, uint32, uint32>> SilvermoonDungeonRefs()
    {
        std::vector<std::tuple<std::string, uint32, uint32, uint32>> out;
        for (auto const& [key, d] : g_silvermoonDungeons)
            out.push_back({ key, d.map, d.minLevel, d.maxLevel });
        return out;
    }

    bool SilvermoonDungeonEntrance(uint32 n, uint32& map, float& x, float& y, float& z, float& o)
    {
        uint32 i = 0;
        for (auto const& [key, d] : g_silvermoonDungeons)
            if (++i == n)
            {
                map = d.map; x = d.x; y = d.y; z = d.z; o = d.o;
                return true;
            }
        return false;
    }
}

// Doors near a committed bot-only party are opened for them (the Deadmines' Iron Clad Door
// needs the cannon event, which bots cannot run).
class SilvermoonDoorCheck
{
public:
    SilvermoonDoorCheck(WorldObject const* obj, float range) : i_obj(obj), i_range(range) {}
    WorldObject const& GetFocusObject() const { return *i_obj; }
    bool operator()(GameObject* go)
    {
        return go && go->GetGoType() == GAMEOBJECT_TYPE_DOOR && go->GetGoState() == GO_STATE_READY &&
            i_obj->IsWithinDistInMap(go, i_range);
    }
private:
    WorldObject const* i_obj;
    float i_range;
};


// Silvermoon patch: level of each faction's 10th highest online random bot
// (0 = Alliance, 1 = Horde). Bots at or above it count as the faction's
// front-runners and get checked for a level-appropriate zone more often.
std::atomic<uint32> g_silvermoonTopLevel[2] = { {255}, {255} };

// Silvermoon patch: one-time gear help for random bots, limited to what a player could
// buy: white (common) items sold by some vendor, usable at the bot's level, in weapon
// types the bot has actually trained. A slot is only replaced when the vendor item is
// better. Unobtainable items (Gamemaster attire, test items) are removed first.
// Silvermoon patch: supplies for a dungeon run. Mana users without water spent 3-5 minutes
// after every pull regenerating. Each party member is given, free, level-appropriate water
// up to 10 (mana users) and food up to 5 - when the party forms and again whenever it runs
// low during the run.
static void SilvermoonStockUp(Player* bot)
{
    uint32 lvl = bot->GetLevel();
    uint32 water = lvl >= 25 ? 1708 : lvl >= 15 ? 1205 : lvl >= 5 ? 1179 : 159;   // Sweet Nectar, Melon Juice, Ice Cold Milk, Refreshing Spring Water
    uint32 food = lvl >= 25 ? 4544 : lvl >= 15 ? 4542 : lvl >= 5 ? 4541 : 4540;    // Mulgore Spice Bread, Moist Cornbread, Freshly Baked Bread, Tough Hunk of Bread
    std::vector<uint32> wanted = { food };
    if (bot->GetPowerType() == POWER_MANA)
        wanted.insert(wanted.begin(), water);
    for (uint32 itemId : wanted)
    {
        ItemPrototype const* proto = sObjectMgr.GetItemPrototype(itemId);
        if (!proto)
            continue;
        uint32 target = itemId == water ? 10 : 5;
        uint32 have = bot->GetItemCount(itemId);
        if (have >= target)
            continue;
        uint32 count = target - have;
        ItemPosCountVec dest;
        if (bot->CanStoreNewItem(NULL_BAG, NULL_SLOT, dest, itemId, count) != EQUIP_ERR_OK)
            continue;
        bot->StoreNewItem(dest, itemId, true); // free (S's call): dungeon supplies are on the house
        sLog.outBasic("Silvermoon: bot %s was given %u x %s for its dungeon run", bot->GetName(), count, proto->Name1);
    }
}

// Silvermoon patch: fell through the floor in any instance (dungeon or raid), for every bot -
// including ones grouped with a player and ones not on a dungeon run (those have their own
// check in the dungeon watchdog). Every 2 seconds: a living bot with no ground under it, or
// ground more than 15 yards below, is put back where it last stood on solid ground - or,
// without one, next to its group's leader or the instance entrance.
static void SilvermoonGroundGuard(Player* p, RandomPlayerbotMgr& mgr)
{
    static std::map<uint32, std::array<float, 4>> lastSolid; // guid -> x, y, z, map
    if (!p || !p->IsInWorld() || !p->GetPlayerbotAI() || !p->GetMap() || !p->GetMap()->Instanceable() ||
        p->IsBeingTeleported() || p->IsTaxiFlying() || mgr.SilvermoonDungeonOf(p->GetGUIDLow()))
        return;
    if (!p->IsAlive() || p->IsFalling())
        return;
    float ground = p->GetMap()->GetHeight(p->GetPositionX(), p->GetPositionY(), p->GetPositionZ() + 2.0f);
    bool solid = ground > INVALID_HEIGHT;
    uint32 guid = p->GetGUIDLow();
    if (solid)
    {
        lastSolid[guid] = { p->GetPositionX(), p->GetPositionY(), p->GetPositionZ(), float(p->GetMapId()) };
        return;
    }
    auto it = lastSolid.find(guid);
    if (it != lastSolid.end() && it->second[3] == float(p->GetMapId()))
    {
        sLog.outBasic("Silvermoon: bot %s fell through the floor of map %u, back to solid ground", p->GetName(), p->GetMapId());
        p->NearTeleportTo(it->second[0], it->second[1], it->second[2], p->GetOrientation());
        return;
    }
    if (Group* g = p->GetGroup())
        if (Player* leader = sObjectMgr.GetPlayer(g->GetLeaderGuid()))
            if (leader != p && leader->GetMap() == p->GetMap())
            {
                sLog.outBasic("Silvermoon: bot %s fell through the floor of map %u, back to %s", p->GetName(), p->GetMapId(), leader->GetName());
                p->NearTeleportTo(leader->GetPositionX(), leader->GetPositionY(), leader->GetPositionZ(), leader->GetOrientation());
                return;
            }
    if (auto result = WorldDatabase.PQuery("SELECT `target_position_x`, `target_position_y`, `target_position_z`, `target_orientation` FROM `areatrigger_teleport` WHERE `target_map` = '%u' LIMIT 1", p->GetMapId()))
    {
        Field* f = result->Fetch();
        sLog.outBasic("Silvermoon: bot %s fell through the floor of map %u, back to the entrance", p->GetName(), p->GetMapId());
        p->NearTeleportTo(f[0].GetFloat(), f[1].GetFloat(), f[2].GetFloat(), f[3].GetFloat());
    }
}

// Silvermoon patch: run from fights the bot cannot win (see the comment where it is called).
static void SilvermoonDisengage(Player* p, RandomPlayerbotMgr& mgr)
{
    if (!p || !p->IsInWorld() || !p->IsAlive() || !p->IsInCombat() || p->IsBeingTeleported() || !p->GetPlayerbotAI() ||
        !mgr.IsRandomBot(p) || p->GetPlayerbotAI()->HasRealPlayerMaster() || mgr.SilvermoonDungeonOf(p->GetGUIDLow()) || !p->GetMap() || !p->GetMap()->IsContinent())
        return;
    if (Group* g = p->GetGroup())
        if (g->GetMembersCount() > 1)
            return; // a party fights together
    uint32 attackers = 0;
    int32 topLevel = 0;
    for (Unit* u : p->getAttackers())
    {
        if (u && u->IsAlive())
        {
            ++attackers;
            topLevel = std::max(topLevel, int32(u->GetLevel()));
        }
    }
    float hp = p->GetHealthPercent();
    bool bad = attackers >= 3 || (attackers >= 2 && hp < 35.0f) || (topLevel >= int32(p->GetLevel()) + 4 && hp < 50.0f);
    if (!bad)
        return;
    static std::map<uint32, time_t> lastFlee;
    if (time(0) - lastFlee[p->GetGUIDLow()] < 6)
        return;
    lastFlee[p->GetGUIDLow()] = time(0);
    p->GetPlayerbotAI()->DoSpecificAction("flee", Event(), true);
}

// Silvermoon patch: profession pairs that make sense. A crafting profession that needs a
// gathering one (Blacksmithing or Engineering - Mining, Leatherworking - Skinning, Alchemy -
// Herbalism) without it is a dead end: both primary professions are dropped and the bot picks
// a fitting pair right away (it is in town), paying the 10 silver apprentice fee for each.
static void SilvermoonFixProfessions(Player* bot)
{
    enum { MIN = 186, HERB = 182, SKIN = 393, BS = 164, LW = 165, ALCH = 171, TAIL = 197, ENG = 202, ENCH = 333 };
    static const std::map<uint32, uint32> needs = { { BS, MIN }, { ENG, MIN }, { LW, SKIN }, { ALCH, HERB } };
    static const std::vector<uint32> primaries = { MIN, HERB, SKIN, BS, LW, ALCH, TAIL, ENG, ENCH };
    bool broken = false;
    for (auto const& n : needs)
        if (bot->HasSkill(n.first) && !bot->HasSkill(n.second))
            broken = true;
    if (!broken)
        return;
    // apprentice spells: profession skill -> spell that teaches it
    static const std::map<uint32, uint32> apprentice = { { MIN, 2575 }, { HERB, 2366 }, { SKIN, 8613 }, { BS, 2018 }, { LW, 2108 },
        { ALCH, 2259 }, { TAIL, 3908 }, { ENG, 4036 }, { ENCH, 7411 } };
    static const std::vector<std::pair<uint32, uint32>> pairs = { { BS, MIN }, { ENG, MIN }, { LW, SKIN }, { ALCH, HERB },
        { TAIL, ENCH }, { MIN, HERB }, { SKIN, HERB }, { MIN, SKIN } };
    if (SilvermoonSpendMoney(bot) < 2000)
        return; // try again when it can afford both apprentice fees
    std::string dropped;
    for (uint32 skill : primaries)
        if (bot->HasSkill(skill))
        {
            bot->SetSkill(skill, 0, 0);
            dropped += (dropped.empty() ? "" : ", ") + std::to_string(skill);
        }
    auto const& pick = pairs[urand(0, pairs.size() - 1)];
    for (uint32 skill : { pick.first, pick.second })
    {
        bot->learnSpell(apprentice.at(skill), false);
        bot->ModifyMoney(-1000);
    }
    sLog.outBasic("Silvermoon: bot %s dropped mismatched professions (%s) and learned %u + %u", bot->GetName(), dropped.c_str(), pick.first, pick.second);
}

// Silvermoon patch: gathering professions early. Bots reached level 10 with no profession at all
// (Fizzlewick, Grashnak), missing the easiest earned money. A random bot of level 5+ resting in
// town with a free profession slot learns a gathering one - Skinning first, then Mining or
// Herbalism - paying the 10 silver fee and the vendor price of the tool it needs.
// Silvermoon patch: dual wield (S: a level 10 rogue should train Dual Wield and get a second
// weapon first). In town, before professions and bags: a rogue from 10, or a warrior or hunter
// from 20, without Dual Wield pays the trainer fee and learns it; a bot with Dual Wield, a
// one-handed main hand and an empty off hand buys the best plain vendor one-hander it can use
// (dagger, sword, axe or mace by its weapon skills) for at most half its money.
// Silvermoon patch: the level-zone teleports (death-loop rescue, stuck spots, failed trips) went
// through the stock random teleport, which picks any zone with mobs of the bot's level - it sent
// Alliance 20s to Southshore (Hillsbrad: Horde-heavy, an Alliance 32-39 hub here) with Redridge
// quests still open. Now: the inn of the nearest own-faction hub the bot is 2+ levels into (same
// continent first). Returns false when none fits, and the caller falls back to the stock teleport.
static bool SilvermoonIsMasterCrafter(uint32 guid, uint32* skill);   // below (1.8.26)
static bool SilvermoonHubTeleport(Player* bot)
{
    // never your own characters (S: Mommy was teleported to Tirisfal and then Hillsbrad)
    if (sPlayerbotAIConfig.IsFreeAltBot(bot) || (bot->GetPlayerbotAI() && bot->GetPlayerbotAI()->IsRealPlayer()))
        return true;   // "handled": the caller doesn't fall back to a random teleport either
    bool alliance = bot->GetTeam() == ALLIANCE;
    // a struggling bot (S, 1.6.20) is fitted 4 levels down
    int32 level = int32(bot->GetLevel()) - SilvermoonStruggleLevelDrop(bot->GetGUIDLow());
    WorldPosition here(bot);
    silvermoon::Hub const* best = nullptr;
    float bestDist = 0.0f;
    // 1.8.26 (S: "fix Doorknob pathing" - her trips to Ironforge kept failing and each failure sent her back to a
    // Hillsbrad quest hub, 11 times in 5 hours): a master crafter's home is a capital - it goes to the inn of
    // Ironforge or Stormwind (Alliance, the nearer one) or Orgrimmar (Horde) instead of a questing hub
    if (SilvermoonIsMasterCrafter(bot->GetGUIDLow(), nullptr))
    {
        float cx, cy, cz;
        uint32 cmap;
        if (alliance)
        {
            bool ironforge = here.getMapId() == 0 && here.getY() < 0.0f && here.getX() > -6500.0f;   // closer to Dun Morogh
            cmap = 0;
            cx = ironforge ? -4840.67f : -8867.79f; cy = ironforge ? -857.09f : 673.67f; cz = ironforge ? 502.0f : 98.0f;
        }
        else
        {
            cmap = 1; cx = 1633.99f; cy = -4439.37f; cz = 15.52f;
        }
        sLog.outBasic("Silvermoon: master crafter %s (level %u) sent to its capital's inn", bot->GetName(), bot->GetLevel());
        return bot->TeleportTo(cmap, cx, cy, cz, bot->GetOrientation());
    }
    for (silvermoon::Hub const& h : silvermoon::Hubs::All())
    {
        if (!(h.side == 3 || h.side == (alliance ? 1 : 2)))
            continue;
        if (level < int32(h.minLevel) + 2 || level > int32(h.maxLevel) - 2)
            continue;
        float dist = h.map == here.getMapId() ? here.fDist(WorldPosition(h.map, h.x, h.y, h.z)) : 1000000.0f;
        // a safe hub (S, 1.6.20: the death-loop rescue sent Cavol, dying to players in Ashenvale, to
        // another Ashenvale hub): never the zone the bot is avoiding, nor (struggling) the zone it is
        // in; a zone where bots died to players 40+ times in the last hour only when no quieter one
        // fits (counted as far away)
        {
            uint32 zoneId = 0, areaId = 0;
            sTerrainMgr.GetZoneAndAreaId(zoneId, areaId, h.map, h.x, h.y, h.z);
            if (zoneId == SilvermoonAvoidedZone(bot->GetGUIDLow()) ||
                (SilvermoonStruggling(bot->GetGUIDLow()) && zoneId == bot->GetZoneId()))
                continue;
            if (!SilvermoonZoneSafeFor(bot->GetGUIDLow(), zoneId))
                dist += 5000000.0f;
        }
        if (!best || dist < bestDist)
        {
            best = &h;
            bestDist = dist;
        }
    }
    if (!best)
        return false;
    float x = best->innkeeper ? best->innX : best->x, y = best->innkeeper ? best->innY : best->y, z = best->innkeeper ? best->innZ : best->z;
    sLog.outBasic("Silvermoon: bot %s (level %u) moved to hub %s", bot->GetName(), bot->GetLevel(), best->name);
    return bot->TeleportTo(best->map, x, y, z, bot->GetOrientation());
}

// plain vendor one-handers: { item, weapon skill, required level }, best first
static const uint32 silvermoonVendorWeapons[][3] = {
    { 2526, 173, 29 }, { 2209, 173, 19 }, { 927, 44, 19 }, { 2028, 54, 16 }, { 2029, 44, 15 },
    { 2208, 173, 14 }, { 2027, 43, 14 }, { 2207, 173, 11 }, { 853, 44, 11 }, { 851, 43, 10 },
    { 852, 54, 9 }, { 2490, 44, 4 }, { 2488, 43, 4 }, { 2494, 173, 3 }, { 2492, 54, 2 } };

static float SilvermoonWeaponDps(ItemPrototype const* proto)
{
    if (!proto || !proto->Delay)
        return 0.0f;
    return (proto->Damage[0].DamageMin + proto->Damage[0].DamageMax) / 2.0f / (proto->Delay / 1000.0f);
}

// Silvermoon patch: main-hand upgrades (S: Guile had nearly 7 silver and still swung his level-1
// Worn Dagger, 0.9 dps, with a 3.3 dps Stiletto at 4 silver on the vendor). In town, a melee or
// hunter bot whose main hand is a one-hander (or empty) buys the best plain vendor one-hander it can
// use when that is at least 1.5x the damage per second, for at most 70% of its money. The old weapon
// goes to the bags and is sold on the next vendor visit. Runs before Dual Wield.
static void SilvermoonWeaponUpgrade(Player* bot)
{
    // (1.8.4: vendor weapons are white and bind to nobody, so "Ask before equipping" no longer stops this - S)
    uint8 cls = bot->getClass();
    if (cls != CLASS_ROGUE && cls != CLASS_WARRIOR && cls != CLASS_HUNTER && cls != CLASS_PALADIN && cls != CLASS_SHAMAN)
        return;
    Item* main = bot->GetItemByPos(INVENTORY_SLOT_BAG_0, EQUIPMENT_SLOT_MAINHAND);
    if (main && main->GetProto()->InventoryType == INVTYPE_2HWEAPON)
        return;                                      // two-handers are left to loot and quests
    // 1.8.15 (S: "bots buying white swords when their green weapons have stats"): a green-or-better weapon that
    // isn't broken stays - a plain vendor weapon only replaces plain or broken ones
    if (main && main->GetProto()->Quality >= ITEM_QUALITY_UNCOMMON &&
        !(main->GetUInt32Value(ITEM_FIELD_MAXDURABILITY) && !main->GetUInt32Value(ITEM_FIELD_DURABILITY)))
        return;
    float current = main ? SilvermoonWeaponDps(main->GetProto()) : 0.0f;
    uint32 level = bot->GetLevel();
    for (auto const& w : silvermoonVendorWeapons)
    {
        if (w[2] > level || !bot->HasSkill(w[1]) || (SilvermoonIsOwn(bot) && SilvermoonWeaponAvoided(bot->GetGUIDLow(), w[1])))
            continue;
        ItemPrototype const* proto = sObjectMgr.GetItemPrototype(w[0]);
        if (!proto || proto->BuyPrice > SilvermoonUpgradeBudget(bot, 70))
            continue;
        if (SilvermoonWeaponDps(proto) < current * 1.5f)
            continue;
        if (main)
        {
            ItemPosCountVec space;
            uint8 bagSlot = 0;
            if (bot->CanStoreItem(NULL_BAG, NULL_SLOT, space, main, bagSlot, false) != EQUIP_ERR_OK)
                return;                              // no room for the old weapon
            bot->RemoveItem(INVENTORY_SLOT_BAG_0, EQUIPMENT_SLOT_MAINHAND, true);
            bot->StoreItem(space, main, true);
        }
        uint16 dest;
        if (bot->CanEquipNewItem(EQUIPMENT_SLOT_MAINHAND, dest, w[0], false) != EQUIP_ERR_OK)
            return;
        bot->EquipNewItem(dest, w[0], true);
        bot->ModifyMoney(-int32(proto->BuyPrice));
        sLog.outBasic("Silvermoon: bot %s (level %u) bought a main-hand %s for %u copper (%.1f -> %.1f dps)",
            bot->GetName(), level, proto->Name1, proto->BuyPrice, current, SilvermoonWeaponDps(proto));
        return;
    }
}

// Silvermoon patch (S): quests a bot hasn't finished within 5 levels are abandoned - they clog the
// log and pull the bot back to low zones. Unfinished (not ready to hand in), not class quests. The
// level a quest was first seen in the log is remembered; without a record (after a restart) the
// quest's own level stands in for it.
// Silvermoon (S): your character on Auto never swaps gear, but an EMPTY main hand is filled from the
// bags with the best weapon it can use (it switched to Auto unarmed and fought with its fists)
// hearthstone (S: Mommy questing around Goldshire never moved her hearthstone off Northshire, not
// in Goldshire nor in Stormwind): your characters don't stop at innkeepers on their own (their
// role-play only visits goal NPCs), so the stock "bind when the bind is far" step never ran. Now,
// out of combat, within 30 yards of a friendly innkeeper while the hearthstone is bound
// 500+ yards away (or on another map) binds it there, like pressing "Make this inn your home".
static void SilvermoonInnBind(Player* bot)
{
    PlayerbotAI* ai = bot->GetPlayerbotAI();
    if (!ai || bot->IsInCombat() || !bot->IsAlive() || bot->IsTaxiFlying() || bot->GetLevel() >= DEFAULT_MAX_LEVEL)
        return;
    float hx = 0.0f, hy = 0.0f, hz = 0.0f;
    uint32 hmap = 0;
    bot->GetHomebindLocation(hx, hy, hz, hmap);
    if (hmap == bot->GetMapId() && bot->GetDistance(hx, hy, hz) < 500.0f)
        return;
    for (ObjectGuid const& guid : ai->GetAiObjectContext()->GetValue<std::list<ObjectGuid>>("nearest npcs")->Get())
    {
        Creature* npc = bot->GetMap()->GetCreature(guid);
        if (!npc || !npc->IsAlive() || !npc->HasFlag(UNIT_NPC_FLAGS, UNIT_NPC_FLAG_INNKEEPER) || npc->IsEnemy(bot) ||
            bot->GetDistance(npc) > 30.0f)
            continue;
        // not at an inn in a zone well above it (S: Mommy, level 10, bound in Southshore - a 20-30
        // zone - and kept hearthing back to Hillsbrad)
        uint32 zoneId = 0, areaId = 0;
        npc->GetZoneAndAreaId(zoneId, areaId);
        AreaTableEntry const* zone = zoneId ? GetAreaEntryByAreaID(zoneId) : nullptr;
        if (zone && zone->area_level > 0 && int32(bot->GetLevel()) + 5 < zone->area_level)
            continue;
        if (!silvermoon::Hubs::InnFits(npc->GetMapId(), npc->GetPositionX(), npc->GetPositionY(), bot->GetTeam() == ALLIANCE, int(bot->GetLevel())))
            continue;
        npc->CastSpell(bot, 3286, TRIGGERED_OLD_TRIGGERED);    // "Bind", what the innkeeper's gossip does
        sLog.outBasic("Silvermoon: %s set its hearthstone at %s", bot->GetName(), npc->GetName());
        return;
    }
}

// hearthstone at a hub that doesn't fit the character (level or faction): moved to the inn of the
// nearest hub that does (S: Alliance level 20s bound in Southshore kept hearthing back to Hillsbrad;
// Mommy, level 10, too). Random bots every 30 minutes; your own characters as well.
static void SilvermoonFixMisfitBind(Player* player)
{
    if (!player->IsInWorld() || !player->IsAlive() || player->IsInCombat() || player->GetGroup())
        return;
        float hx = 0.0f, hy = 0.0f, hz = 0.0f;
        uint32 hmap = 0;
        player->GetHomebindLocation(hx, hy, hz, hmap);
        WorldPosition bind(hmap, hx, hy, hz);
        bool alliance = player->GetTeam() == ALLIANCE;
        int32 level = int32(player->GetLevel());
        silvermoon::Hub const* at = nullptr;
        for (silvermoon::Hub const& h : silvermoon::Hubs::All())
            if (h.map == hmap && bind.fDist(WorldPosition(h.map, h.innkeeper ? h.innX : h.x, h.innkeeper ? h.innY : h.y, h.innkeeper ? h.innZ : h.z)) < 150.0f)
                at = &h;
        bool misfit = at && ((at->side != 3 && at->side != (alliance ? 1 : 2)) || level + 2 < int32(at->minLevel) || level > int32(at->maxLevel) + 2);   // +2 (was +5): Guile, 15, stayed bound in Brill (7-11)
        if (misfit)
        {
            WorldPosition here(player);
            silvermoon::Hub const* best = nullptr;
            float bestDist = 0.0f;
            for (silvermoon::Hub const& h : silvermoon::Hubs::All())
            {
                if (!h.innkeeper || !(h.side == 3 || h.side == (alliance ? 1 : 2)))
                    continue;
                if (level < int32(h.minLevel) || level > int32(h.maxLevel))
                    continue;
                float dist = h.map == here.getMapId() ? here.fDist(WorldPosition(h.map, h.innX, h.innY, h.innZ)) : 1000000.0f;
                if (!best || dist < bestDist)
                {
                    best = &h;
                    bestDist = dist;
                }
            }
            if (best)
            {
                uint32 zoneId = 0, areaId = 0;
                sTerrainMgr.GetZoneAndAreaId(zoneId, areaId, best->map, best->innX, best->innY, best->innZ);
                WorldLocation home(best->map, best->innX, best->innY, best->innZ, 0.0f);
                player->SetHomebindToLocation(home, areaId ? areaId : zoneId);
                sLog.outBasic("Silvermoon: bot %s (level %u) hearthstone moved from %s to %s (didn't fit its level)",
                    player->GetName(), player->GetLevel(), at->name, best->name);
            }
        }
}

// "While you were away" log (S): what your characters did while playing on their own - level-ups,
// quests handed in, gear equipped or broken, profession skill steps, an hourly money line (deaths
// come from silvermoon_deaths). Stored in characters.silvermoon_awaylog; the panel's log window
// asks for it with ".bot pol log" and gets addon messages "SMLOG".
namespace
{
    struct AwayState
    {
        bool init = false;
        uint32 level = 0, money = 0, moneyLogged = 0;
        time_t moneyAt = 0;
        std::set<uint32> rewarded;
        uint32 equip[EQUIPMENT_SLOT_END] = {};
        bool broken[EQUIPMENT_SLOT_END] = {};
        std::map<uint32, uint32> skills;
    };
    std::mutex awayLock;
    std::unordered_map<uint32, AwayState> awayStates;

    void AwayWrite(Player* bot, std::string text)
    {
        static std::once_flag table;
        std::call_once(table, []()
        {
            CharacterDatabase.Execute("CREATE TABLE IF NOT EXISTS silvermoon_awaylog (id INT UNSIGNED NOT NULL AUTO_INCREMENT PRIMARY KEY, "
                "guid INT UNSIGNED NOT NULL, ts INT UNSIGNED NOT NULL, text VARCHAR(200) NOT NULL, KEY guid_ts (guid, ts))");
        });
        if (text.size() > 190)
            text = text.substr(0, 190);
        CharacterDatabase.escape_string(text);
        CharacterDatabase.PExecute("INSERT INTO silvermoon_awaylog (guid, ts, text) VALUES (%u, %u, '%s')", bot->GetGUIDLow(), uint32(time(nullptr)), text.c_str());
    }
}

void SilvermoonAwayNote(Player* bot, std::string const& text)
{
    AwayWrite(bot, text);
}

std::string SilvermoonMoneyText(uint32 copper)
{
    return std::to_string(copper / 10000) + "g " + std::to_string((copper / 100) % 100) + "s " + std::to_string(copper % 100) + "c";
}

static void SilvermoonAwayTick(Player* bot)
{
    static const uint32 profSkills[] = { 129, 164, 165, 171, 182, 185, 186, 197, 202, 333, 356, 393 };
    std::vector<std::string> lines;
    {
        std::lock_guard<std::mutex> guard(awayLock);
        AwayState& st = awayStates[bot->GetGUIDLow()];
        bool first = !st.init;
        st.init = true;
        time_t now = time(nullptr);
        // level
        if (!first && bot->GetLevel() > st.level)
            lines.push_back("Reached level " + std::to_string(bot->GetLevel()));
        st.level = bot->GetLevel();
        // quests handed in
        for (auto const& [questId, status] : bot->getQuestStatusMap())
        {
            if (!status.m_rewarded || st.rewarded.count(questId))
                continue;
            st.rewarded.insert(questId);
            if (!first)
                if (Quest const* quest = sObjectMgr.GetQuestTemplate(questId))
                    lines.push_back("Completed quest: " + quest->GetTitle());
        }
        // gear
        for (uint8 slot = EQUIPMENT_SLOT_START; slot < EQUIPMENT_SLOT_END; ++slot)
        {
            Item* item = bot->GetItemByPos(INVENTORY_SLOT_BAG_0, slot);
            uint32 entry = item ? item->GetEntry() : 0;
            if (!first && entry && entry != st.equip[slot])
            {
                ItemPrototype const* now_ = item->GetProto();
                ItemPrototype const* old = st.equip[slot] ? sObjectMgr.GetItemPrototype(st.equip[slot]) : nullptr;
                lines.push_back(std::string("Equipped ") + now_->Name1 + (old ? std::string(" (was ") + old->Name1 + ")" : ""));
            }
            st.equip[slot] = entry;
            bool isBroken = item && item->GetUInt32Value(ITEM_FIELD_MAXDURABILITY) && !item->GetUInt32Value(ITEM_FIELD_DURABILITY);
            if (!first && isBroken && !st.broken[slot])
                lines.push_back(std::string(item->GetProto()->Name1) + " broke");
            st.broken[slot] = isBroken;
        }
        // profession skill, every 5 points
        for (uint32 skill : profSkills)
        {
            if (!bot->HasSkill(skill))
                continue;
            uint32 value = bot->GetSkillValue(skill);
            auto it = st.skills.find(skill);
            if (it == st.skills.end() || first)
            {
                st.skills[skill] = value;
                continue;
            }
            if (value >= it->second + 5 || (value > it->second && value == bot->GetSkillMax(skill)))
            {
                SkillLineEntry const* line = sSkillLineStore.LookupEntry(skill);
                lines.push_back(std::string(line ? line->name[0] : "Skill") + " " + std::to_string(it->second) + " -> " + std::to_string(value));
                it->second = value;
            }
        }
        // money, hourly
        if (first || !st.moneyAt)
        {
            st.moneyAt = now;
            st.moneyLogged = bot->GetMoney();
        }
        else if (now - st.moneyAt >= HOUR)
        {
            int64 delta = int64(bot->GetMoney()) - int64(st.moneyLogged);
            if (delta)
            {
                uint32 m = bot->GetMoney();
                std::ostringstream out;
                out << "Money: " << m / 10000 << "g " << (m / 100) % 100 << "s " << m % 100 << "c (" << (delta > 0 ? "+" : "-");
                uint64 d = uint64(delta > 0 ? delta : -delta);
                out << d / 10000 << "g " << (d / 100) % 100 << "s " << d % 100 << "c in the last hour)";
                lines.push_back(out.str());
            }
            st.moneyAt = now;
            st.moneyLogged = bot->GetMoney();
        }
    }
    for (std::string const& line : lines)
        AwayWrite(bot, line);
}

// the panel's Market window (S, Nov 26): your auctions now up ("P"), and the last 30 days' sold, won
// and expired ones ("H", from characters.silvermoon_auction_history, which the website's auction
// tracker fills). Addon messages "SMMKT".
std::vector<std::string> SilvermoonMarketMessages(Player* bot)
{
    auto clean = [](std::string t)
    {
        for (char& ch : t)
            if (ch == '^' || ch == '|' || ch == '\t' || ch == '\n')
                ch = ' ';
        return t;
    };
    std::vector<std::string> out;
    out.push_back("SMMKT\tBEGIN");
    uint32 now = uint32(time(nullptr));
    if (auto r = CharacterDatabase.PQuery("SELECT item_template, item_count, buyoutprice, lastbid, startbid, time FROM auction WHERE itemowner = %u ORDER BY time LIMIT 30", bot->GetGUIDLow()))
    {
        do
        {
            Field* f = r->Fetch();
            ItemPrototype const* proto = sObjectMgr.GetItemPrototype(f[0].GetUInt32());
            uint32 bid = f[3].GetUInt32() ? f[3].GetUInt32() : f[4].GetUInt32();
            uint32 left = f[5].GetUInt32() > now ? f[5].GetUInt32() - now : 0;
            out.push_back("SMMKT\tP^" + clean(proto ? proto->Name1 : "item") + "^" + std::to_string(f[1].GetUInt32()) + "^" +
                std::to_string(f[2].GetUInt32()) + "^" + std::to_string(bid) + "^" + std::to_string(left) + "^" + std::to_string(proto ? proto->Quality : 1));
        } while (r->NextRow());
    }
    if (auto r = CharacterDatabase.PQuery("SELECT ts, item_name, count, price, status, seller, buyer, item FROM silvermoon_auction_history "
        "WHERE seller = %u OR buyer = %u ORDER BY ts DESC LIMIT 40", bot->GetGUIDLow(), bot->GetGUIDLow()))
    {
        do
        {
            Field* f = r->Fetch();
            std::string status = f[4].GetCppString();
            uint32 seller = f[5].GetUInt32(), buyer = f[6].GetUInt32();
            char kind = status == "expired" ? 'E' : (buyer == bot->GetGUIDLow() ? 'W' : 'S');
            std::string other;
            uint32 otherGuid = kind == 'W' ? seller : buyer;
            if (otherGuid)
                sObjectMgr.GetPlayerNameByGUID(ObjectGuid(HIGHGUID_PLAYER, otherGuid), other);
            ItemPrototype const* proto = sObjectMgr.GetItemPrototype(f[7].GetUInt32());
            out.push_back("SMMKT\tH^" + std::to_string(f[0].GetUInt32()) + "^" + std::string(1, kind) + "^" + clean(f[1].GetCppString()) + "^" +
                std::to_string(f[2].GetUInt32()) + "^" + std::to_string(f[3].GetUInt32()) + "^" + clean(other) + "^" + std::to_string(proto ? proto->Quality : 1));
        } while (r->NextRow());
    }
    out.push_back("SMMKT\tEND");
    return out;
}

// the log window's contents: the newest 40 lines and deaths of the last day, newest first
std::vector<std::string> SilvermoonAwayLogMessages(Player* bot)
{
    std::vector<std::pair<uint32, std::string>> rows;
    if (auto r = CharacterDatabase.PQuery("SELECT ts, text FROM silvermoon_awaylog WHERE guid = %u ORDER BY ts DESC LIMIT 40", bot->GetGUIDLow()))
    {
        do { Field* f = r->Fetch(); rows.push_back({ f[0].GetUInt32(), f[1].GetCppString() }); } while (r->NextRow());
    }
    if (auto r = CharacterDatabase.PQuery("SELECT ts, zone, killer_entry, killer_is_player FROM silvermoon_deaths WHERE guid = %u AND ts > UNIX_TIMESTAMP() - 86400 ORDER BY ts DESC LIMIT 20", bot->GetGUIDLow()))
    {
        do
        {
            Field* f = r->Fetch();
            AreaTableEntry const* zone = GetAreaEntryByAreaID(f[1].GetUInt32());
            CreatureInfo const* killer = f[2].GetUInt32() ? ObjectMgr::GetCreatureTemplate(f[2].GetUInt32()) : nullptr;
            std::string text = std::string("Died") + (zone ? std::string(" in ") + zone->area_name[0] : "") +
                (killer ? std::string(" to ") + killer->Name : (f[3].GetUInt32() ? " to a player" : ""));
            rows.push_back({ f[0].GetUInt32(), text });
        } while (r->NextRow());
    }
    std::sort(rows.begin(), rows.end(), [](auto const& a, auto const& b) { return a.first > b.first; });
    if (rows.size() > 40)
        rows.resize(40);
    std::vector<std::string> out;
    out.push_back("SMLOG\tBEGIN");
    for (auto const& [ts, text] : rows)
    {
        std::string clean = text;
        for (char& c : clean)
            if (c == '^' || c == '|' || c == '\t' || c == '\n')
                c = ' ';
        out.push_back("SMLOG\t" + std::to_string(ts) + "^" + clean);
    }
    out.push_back("SMLOG\tEND");
    return out;
}

// corpse out of reach (S: Guile's ghost stood on Lordamere Lake right above his body at the bottom -
// ghosts walk on water and can't get within reviving range; Mommy's corpse fell under the ground): a
// ghost that has been within 40 yards (on the map) of its corpse for 2 minutes without reviving, or
// dead 15+ minutes in all, is revived where it stands. For your characters (and any bot calling it).
static void SilvermoonGhostRescue(Player* bot)
{
    static std::mutex lock;
    static std::unordered_map<uint32, std::pair<time_t, time_t>> seen;   // guid -> (dead since, near corpse since)
    uint32 guid = bot->GetGUIDLow();
    std::lock_guard<std::mutex> guard(lock);
    if (bot->IsAlive() || !bot->IsInWorld() || bot->IsBeingTeleported() || bot->InBattleGround())
    {
        seen.erase(guid);
        return;
    }
    time_t now = time(nullptr);
    auto& st = seen[guid];
    if (!st.first)
        st.first = now;
    Corpse* corpse = bot->GetCorpse();
    bool near = corpse && corpse->GetMapId() == bot->GetMapId() && bot->GetDistance2d(corpse->GetPositionX(), corpse->GetPositionY()) < 40.0f;
    if (near && !st.second)
        st.second = now;
    else if (!near)
        st.second = 0;
    if ((st.second && now - st.second >= 2 * MINUTE) || now - st.first >= 15 * MINUTE)
    {
        sLog.outBasic("Silvermoon: %s couldn't reach its corpse (%s), revived where it stands", bot->GetName(),
            st.second ? "right above it" : "dead 15 minutes");
        bot->ResurrectPlayer(0.5f);
        bot->SpawnCorpseBones();
        if (PlayerbotAI* ai = bot->GetPlayerbotAI())
            if (TravelTarget* target = ai->GetAiObjectContext()->GetValue<TravelTarget*>("travel target")->Get())
                target->SetStatus(TravelStatus::TRAVEL_STATUS_EXPIRED);
        seen.erase(guid);
    }
}

// hunter pets get a name made from two syllable lists - "Snarlfang", "Mistpaw", ... - when they
// still carry their species' name (random bots every 10 minutes; your characters too - S: Kojimbo's
// pet kept its species name). The bots' pets come pre-marked as renamed, so the flag can't be used.
static void SilvermoonNamePet(Player* p)
{
    static const std::vector<std::string> first = { "Ash", "Bris", "Cin", "Dusk", "Ember", "Fen", "Gar", "Grim", "Hal", "Iron", "Jax", "Kip",
        "Lu", "Mist", "Nib", "Ol", "Pip", "Quill", "Rus", "Snarl", "Thorn", "Umb", "Vex", "Whis", "Yip", "Zar", "Bram", "Chomp", "Dax", "Fizz",
        "Gnash", "Hob", "Moss", "Nox", "Pounce", "Rumble", "Scruff", "Tuft", "Waggle", "Biscuit" };
    static const std::vector<std::string> last = { "", "", "", "fang", "paw", "claw", "tail", "ears", "bit", "y", "ie", "o", "kin", "le",
        "nose", "tooth", "whisker", "hide", "mane", "stripe" };
    if (!p || !p->IsInWorld() || p->getClass() != CLASS_HUNTER)
        return;
    Pet* pet = p->GetPet();
    if (!pet || pet->getPetType() != HUNTER_PET || !pet->GetCharmInfo() || !pet->GetCreatureInfo() ||
        std::string(pet->GetName()) != pet->GetCreatureInfo()->Name)
        return;
    std::string name = first[urand(0, first.size() - 1)] + last[urand(0, last.size() - 1)];
    if (name.size() < 3 || name.size() > 12)
        return;
    std::string old = pet->GetName();
    pet->SetName(name);
    pet->RemoveFlag(UNIT_FIELD_FLAGS, UNIT_FLAG_PET_RENAME);
    pet->SetUInt32Value(UNIT_FIELD_PET_NAME_TIMESTAMP, uint32(time(nullptr)));
    CharacterDatabase.PExecute("UPDATE character_pet SET name = '%s', renamed = '1' WHERE owner = '%u' AND id = '%u'",
        name.c_str(), p->GetGUIDLow(), pet->GetCharmInfo()->GetPetNumber());
    sLog.outBasic("Silvermoon: hunter %s named its pet (%s) %s", p->GetName(), old.c_str(), name.c_str());
}

static void SilvermoonFillEmptyWeapon(Player* bot)
{
    if (bot->IsInCombat() || bot->GetItemByPos(INVENTORY_SLOT_BAG_0, EQUIPMENT_SLOT_MAINHAND))
        return;
    Item* best = nullptr;
    float bestDps = 0.0f;
    auto consider = [&](Item* item)
    {
        if (!item)
            return;
        ItemPrototype const* proto = item->GetProto();
        if (proto->Class != ITEM_CLASS_WEAPON || (proto->InventoryType != INVTYPE_WEAPON && proto->InventoryType != INVTYPE_WEAPONMAINHAND &&
            proto->InventoryType != INVTYPE_2HWEAPON) || bot->CanUseItem(proto) != EQUIP_ERR_OK)
            return;
        if (item->GetUInt32Value(ITEM_FIELD_MAXDURABILITY) && !item->GetUInt32Value(ITEM_FIELD_DURABILITY))
            return;
        float dps = SilvermoonWeaponDps(proto);
        if (!best || dps > bestDps)
        {
            best = item;
            bestDps = dps;
        }
    };
    for (uint8 slot = INVENTORY_SLOT_ITEM_START; slot < INVENTORY_SLOT_ITEM_END; ++slot)
        consider(bot->GetItemByPos(INVENTORY_SLOT_BAG_0, slot));
    for (uint8 bagSlot = INVENTORY_SLOT_BAG_START; bagSlot < INVENTORY_SLOT_BAG_END; ++bagSlot)
        if (Bag* bag = (Bag*)bot->GetItemByPos(INVENTORY_SLOT_BAG_0, bagSlot))
            for (uint32 j = 0; j < bag->GetBagSize(); ++j)
                consider(bag->GetItemByPos(j));
    if (!best)
        return;
    uint16 dest;
    if (bot->CanEquipItem(EQUIPMENT_SLOT_MAINHAND, dest, best, true) != EQUIP_ERR_OK)
        return;
    bot->SwapItem(uint16((best->GetBagSlot() << 8) | best->GetSlot()), uint16((INVENTORY_SLOT_BAG_0 << 8) | EQUIPMENT_SLOT_MAINHAND));
    sLog.outBasic("Silvermoon: %s on Auto had no weapon, equipped %s from its bags", bot->GetName(), best->GetProto()->Name1);
}

// quests a bot gave up on (S: Guile picked up the grey "A Putrid Task", dropped it, and came back
// for it again and again): never taken again while the server runs
static std::mutex droppedLock;
static std::unordered_map<uint32, std::set<uint32>> droppedQuests;
void SilvermoonNoteDroppedQuest(uint32 guid, uint32 questId)
{
    std::lock_guard<std::mutex> guard(droppedLock);
    droppedQuests[guid].insert(questId);
}
bool SilvermoonQuestDropped(uint32 guid, uint32 questId)
{
    // never taken (1.8.3 quest stall review): Blueleaf Tubers needs a Snufflenose Gopher to dig up the
    // tubers - 279 bots held it with nothing found, and the ones inside Razorfen Kraul paced the tuber
    // area for up to an hour (S); CLUCK! is an emote quest bots can't do
    if (questId == 1221 || questId == 3861)
        return true;
    std::lock_guard<std::mutex> guard(droppedLock);
    auto it = droppedQuests.find(guid);
    return it != droppedQuests.end() && it->second.count(questId) > 0;
}

static void SilvermoonDropStaleQuests(Player* bot)
{
    static std::mutex lock;
    static std::unordered_map<uint32, std::unordered_map<uint32, uint32>> seenAt;   // guid -> quest -> level
    // 1.8.3 (S: "comprehensive review of quest stalls"): guid -> quest -> (progress, since). A random bot's
    // quest with no progress for 4 hours is given up - elite "Wanted" bounties it can't solo, turn-ins on
    // the other continent, objectives bots can't work out. It frees the log and stops the walks there.
    static std::unordered_map<uint32, std::unordered_map<uint32, std::pair<uint32, time_t>>> progressAt;
    uint32 level = bot->GetLevel();
    std::lock_guard<std::mutex> guard(lock);
    auto& seen = seenAt[bot->GetGUIDLow()];
    auto& prog = progressAt[bot->GetGUIDLow()];
    bool own = SilvermoonIsOwn(bot);
    for (uint8 slot = 0; slot < MAX_QUEST_LOG_SIZE; ++slot)
    {
        uint32 questId = bot->GetQuestSlotQuestId(slot);
        Quest const* quest = questId ? sObjectMgr.GetQuestTemplate(questId) : nullptr;
        if (!quest)
            continue;
        auto it = seen.find(questId);
        if (it == seen.end())
            it = seen.emplace(questId, level).first;
        QuestStatus qs = bot->GetQuestStatus(questId);
        bool stalled = false;
        if (!own && (qs == QUEST_STATUS_INCOMPLETE || qs == QUEST_STATUS_COMPLETE))
        {
            QuestStatusData const& d = bot->getQuestStatusMap()[questId];
            uint32 progress = qs == QUEST_STATUS_COMPLETE ? 1000000u : 0u;
            for (int i = 0; i < QUEST_OBJECTIVES_COUNT; ++i)
                progress += d.m_creatureOrGOcount[i] + d.m_itemcount[i];
            auto pit = prog.find(questId);
            if (pit == prog.end() || pit->second.first != progress)
                prog[questId] = { progress, time(nullptr) };
            else if (time(nullptr) - pit->second.second >= 4 * HOUR)
                stalled = true;
        }
        if (stalled)
        {
            bot->SetQuestSlot(slot, 0);
            bot->TakeQuestSourceItem(questId, false);
            bot->SetQuestStatus(questId, QUEST_STATUS_NONE);
            bot->getQuestStatusMap()[questId].m_rewarded = false;
            seen.erase(it);
            prog.erase(questId);
            SilvermoonNoteDroppedQuest(bot->GetGUIDLow(), questId);
            sLog.outBasic("Silvermoon: bot %s (level %u) abandoned quest %u \"%s\" (no progress for 4 hours)",
                bot->GetName(), level, questId, quest->GetTitle().c_str());
            continue;
        }
        if (qs != QUEST_STATUS_INCOMPLETE || quest->GetRequiredClasses())
            continue;
        int32 questLevel = quest->GetQuestLevel() > 0 ? quest->GetQuestLevel() : int32(level);
        bool stale = int32(level) >= int32(it->second) + 5 || int32(level) >= questLevel + 5;
        if (!stale)
            continue;
        bot->SetQuestSlot(slot, 0);
        bot->TakeQuestSourceItem(questId, false);
        bot->SetQuestStatus(questId, QUEST_STATUS_NONE);
        bot->getQuestStatusMap()[questId].m_rewarded = false;
        seen.erase(it);
        SilvermoonNoteDroppedQuest(bot->GetGUIDLow(), questId);
        sLog.outBasic("Silvermoon: bot %s (level %u) abandoned quest %u \"%s\" (level %d, unfinished for 5 levels)",
            bot->GetName(), level, questId, quest->GetTitle().c_str(), questLevel);
    }
}

static void SilvermoonDualWield(Player* bot)
{
    // (1.8.4: vendor weapons are white and bind to nobody, so "Ask before equipping" no longer stops this - S)
    uint8 cls = bot->getClass();
    uint32 level = bot->GetLevel();
    uint32 fee = cls == CLASS_ROGUE ? 300 : 2200;
    if (!((cls == CLASS_ROGUE && level >= 10) || ((cls == CLASS_WARRIOR || cls == CLASS_HUNTER) && level >= 20)))
        return;
    if (!bot->HasSpell(674))
    {
        if (SilvermoonSpendMoney(bot) < fee)
            return;
        bot->learnSpell(674, false);
        bot->ModifyMoney(-int32(fee));
        sLog.outBasic("Silvermoon: bot %s (level %u) learned Dual Wield for %u copper", bot->GetName(), level, fee);
    }
    if (bot->GetItemByPos(INVENTORY_SLOT_BAG_0, EQUIPMENT_SLOT_OFFHAND))
        return;
    Item* main = bot->GetItemByPos(INVENTORY_SLOT_BAG_0, EQUIPMENT_SLOT_MAINHAND);
    if (!main || main->GetProto()->InventoryType == INVTYPE_2HWEAPON)
        return;
    for (auto const& w : silvermoonVendorWeapons)
    {
        if (w[2] > level || !bot->HasSkill(w[1]) || (SilvermoonIsOwn(bot) && SilvermoonWeaponAvoided(bot->GetGUIDLow(), w[1])))
            continue;
        ItemPrototype const* proto = sObjectMgr.GetItemPrototype(w[0]);
        if (!proto || proto->BuyPrice > SilvermoonUpgradeBudget(bot, 50))
            continue;
        uint16 dest;
        if (bot->CanEquipNewItem(EQUIPMENT_SLOT_OFFHAND, dest, w[0], false) != EQUIP_ERR_OK)
            continue;
        bot->EquipNewItem(dest, w[0], true);
        bot->ModifyMoney(-int32(proto->BuyPrice));
        sLog.outBasic("Silvermoon: bot %s bought an off-hand %s for %u copper", bot->GetName(), proto->Name1, proto->BuyPrice);
        return;
    }
}

static void SilvermoonLearnGathering(Player* bot)
{
    enum { MIN = 186, HERB = 182, SKIN = 393, BS = 164, LW = 165, ALCH = 171, TAIL = 197, ENG = 202, ENCH = 333 };
    // a gatherer without its tool gathers nothing: 155 of 215 online miners had no Mining Pick and
    // 164 of 218 skinners no Skinning Knife (professions given by older code came without them)
    for (auto const& need : { std::make_pair(uint32(MIN), 2901u), std::make_pair(uint32(SKIN), 7005u) })
        if (bot->HasSkill(need.first) && !bot->HasItemCount(need.second, 1))
            if (ItemPrototype const* proto = sObjectMgr.GetItemPrototype(need.second))
                if (SilvermoonSpendMoney(bot) >= proto->BuyPrice * 2)
                {
                    ItemPosCountVec dest;
                    if (bot->CanStoreNewItem(NULL_BAG, NULL_SLOT, dest, need.second, 1) == EQUIP_ERR_OK)
                    {
                        bot->StoreNewItem(dest, need.second, true);
                        bot->ModifyMoney(-int32(proto->BuyPrice));
                        sLog.outBasic("Silvermoon: bot %s bought a %s for %u copper", bot->GetName(), proto->Name1, proto->BuyPrice);
                    }
                }
    if (bot->GetLevel() < 5)
        return;
    uint32 primaries = 0;
    for (uint32 skill : { MIN, HERB, SKIN, BS, LW, ALCH, TAIL, ENG, ENCH })
        if (bot->HasSkill(skill))
            ++primaries;
    // a profession learned this session may not show as a skill yet (Achris learned Skinning,
    // Herbalism and Mining within a minute): count the apprentice spells too
    for (auto const& known : { std::make_pair(uint32(SKIN), 8613u), std::make_pair(uint32(MIN), 2575u), std::make_pair(uint32(HERB), 2366u) })
        if (!bot->HasSkill(known.first) && bot->HasSpell(known.second))
            ++primaries;
    if (primaries >= 2)
        return;
    struct Gathering { uint32 skill, spell, tool; };
    std::vector<Gathering> options;
    if (!bot->HasSkill(SKIN) && !bot->HasSpell(8613))
        options.push_back({ SKIN, 8613, 7005 });     // Skinning + Skinning Knife
    if (!bot->HasSkill(MIN) && !bot->HasSkill(HERB) && !bot->HasSpell(2575) && !bot->HasSpell(2366))
    {
        if (urand(0, 1))
            options.push_back({ MIN, 2575, 2901 });  // Mining + Mining Pick
        else
            options.push_back({ HERB, 2366, 0 });    // Herbalism
    }
    if (options.empty())
        return;
    Gathering const& g = options.front();
    uint32 toolPrice = 0;
    if (g.tool && !bot->HasItemCount(g.tool, 1))
        if (ItemPrototype const* proto = sObjectMgr.GetItemPrototype(g.tool))
            toolPrice = proto->BuyPrice;
    // the trainers' real apprentice fee is 10 copper (was charged as 10 silver, which kept most
    // broke bots from ever learning a way to earn without fighting)
    uint32 cost = 10 + toolPrice;
    if (SilvermoonSpendMoney(bot) < cost + 50)
        return;
    if (toolPrice)
    {
        ItemPosCountVec dest;
        if (bot->CanStoreNewItem(NULL_BAG, NULL_SLOT, dest, g.tool, 1) != EQUIP_ERR_OK)
            return;
        bot->StoreNewItem(dest, g.tool, true);
    }
    bot->learnSpell(g.spell, false);
    bot->ModifyMoney(-int32(cost));
    sLog.outBasic("Silvermoon: bot %s (level %u) learned gathering skill %u for %u copper (fee and tool)", bot->GetName(), bot->GetLevel(), g.skill, cost);
}

// Silvermoon patch: bags. Full bags leave loot on corpses and force extra vendor trips.
// "Buy bigger bags" (S, 1.6.21; your characters can turn it off in Policies, random bots always):
// the biggest plain vendor bag (10, 8 or 6 slots) the bot can afford with half its spending money
// (never the repair fund) that beats an empty bag slot or its smallest bag. It is bought from a
// vendor that sells it within 30 yards, at the vendor price; the old bag is sold to the vendor and
// its contents moved to the other bags first. With no such vendor in reach, the brain sends the bot
// to one (SilvermoonBagWanted, at most one trip an hour).
static const uint32 silvermoonBags[] = { 4497, 4498, 4496 };   // Heavy Brown Bag 10, Brown Leather Satchel 8, Small Brown Pouch 6

uint32 SilvermoonBagWanted(Player* bot)
{
    uint8 rules = SilvermoonIsOwn(bot) ? SilvermoonPolicyFor(bot->GetGUIDLow()).bags : 0;
    if (rules & 1)
        return 0;
    uint32 smallestSize = 0;
    bool freeSlot = false;
    for (uint8 slot = INVENTORY_SLOT_BAG_START; slot < INVENTORY_SLOT_BAG_END; ++slot)
    {
        Item* item = bot->GetItemByPos(INVENTORY_SLOT_BAG_0, slot);
        if (!item)
        {
            freeSlot = true;
            continue;
        }
        Bag* bag = dynamic_cast<Bag*>(item);
        if (!bag || bag->GetProto()->Class != ITEM_CLASS_CONTAINER || bag->GetProto()->SubClass != ITEM_SUBCLASS_CONTAINER)
            continue;
        if (!smallestSize || bag->GetBagSize() < smallestSize)
            smallestSize = bag->GetBagSize();
    }
    uint32 budget = SilvermoonUpgradeBudget(bot, 50);
    for (uint32 entry : silvermoonBags)
    {
        ItemPrototype const* proto = sObjectMgr.GetItemPrototype(entry);
        if (!proto || proto->BuyPrice > budget)
            continue;
        if (freeSlot || proto->ContainerSlots > smallestSize)
            return entry;
    }
    return 0;
}

static Creature* SilvermoonVendorSelling(Player* bot, uint32 itemId, float range)
{
    std::list<Unit*> near;
    MaNGOS::AnyUnitInObjectRangeCheck check(bot, range);
    MaNGOS::UnitListSearcher<MaNGOS::AnyUnitInObjectRangeCheck> searcher(near, check);
    Cell::VisitAllObjects(bot, searcher, range);
    for (Unit* u : near)
    {
        if (u->GetTypeId() != TYPEID_UNIT || !u->IsAlive() || !u->HasFlag(UNIT_NPC_FLAGS, UNIT_NPC_FLAG_VENDOR) || bot->CanAttack(u))
            continue;
        Creature* c = (Creature*)u;
        VendorItemData const* a = c->GetVendorItems();
        VendorItemData const* b = c->GetVendorTemplateItems();
        if ((a && a->FindItem(itemId)) || (b && b->FindItem(itemId)))
            return c;
    }
    return nullptr;
}

bool SilvermoonBuyBag(Player* bot)
{
    uint32 entry = SilvermoonBagWanted(bot);
    if (!entry)
        return false;
    ItemPrototype const* proto = sObjectMgr.GetItemPrototype(entry);
    Creature* vendor = proto ? SilvermoonVendorSelling(bot, entry, 30.0f) : nullptr;
    if (!vendor)
        return false;
    uint32 price = std::max<uint32>(1, uint32(proto->BuyPrice * bot->GetReputationPriceDiscount(vendor)));
    if (bot->GetMoney() < price)
        return false;
    // an empty bag slot first
    for (uint8 slot = INVENTORY_SLOT_BAG_START; slot < INVENTORY_SLOT_BAG_END; ++slot)
        if (!bot->GetItemByPos(INVENTORY_SLOT_BAG_0, slot))
        {
            uint16 dest;
            if (bot->CanEquipNewItem(slot, dest, entry, false) != EQUIP_ERR_OK)
                return false;
            bot->EquipNewItem(dest, entry, true);
            bot->ModifyMoney(-int32(price));
            sLog.outBasic("Silvermoon: bot %s bought a %s from %s for %u copper", bot->GetName(), proto->Name1, vendor->GetName(), price);
            return true;
        }
    // otherwise replace the smallest bag: its contents go to free slots in the backpack and the
    // other bags, then it is sold to the vendor
    Bag* smallest = nullptr;
    uint8 smallSlot = 0;
    for (uint8 slot = INVENTORY_SLOT_BAG_START; slot < INVENTORY_SLOT_BAG_END; ++slot)
        if (Bag* bag = dynamic_cast<Bag*>(bot->GetItemByPos(INVENTORY_SLOT_BAG_0, slot)))
            if (bag->GetProto()->Class == ITEM_CLASS_CONTAINER && bag->GetProto()->SubClass == ITEM_SUBCLASS_CONTAINER &&
                (!smallest || bag->GetBagSize() < smallest->GetBagSize()))
            {
                smallest = bag;
                smallSlot = slot;
            }
    if (!smallest || proto->ContainerSlots <= smallest->GetBagSize())
        return false;
    std::vector<uint16> freePos;
    for (uint8 slot = INVENTORY_SLOT_ITEM_START; slot < INVENTORY_SLOT_ITEM_END; ++slot)
        if (!bot->GetItemByPos(INVENTORY_SLOT_BAG_0, slot))
            freePos.push_back((INVENTORY_SLOT_BAG_0 << 8) | slot);
    for (uint8 slot = INVENTORY_SLOT_BAG_START; slot < INVENTORY_SLOT_BAG_END; ++slot)
    {
        if (slot == smallSlot)
            continue;
        if (Bag* bag = dynamic_cast<Bag*>(bot->GetItemByPos(INVENTORY_SLOT_BAG_0, slot)))
            if (bag->GetProto()->SubClass == ITEM_SUBCLASS_CONTAINER)
                for (uint32 i = 0; i < bag->GetBagSize(); ++i)
                    if (!bag->GetItemByPos(uint8(i)))
                        freePos.push_back((uint16(slot) << 8) | uint16(i));
    }
    std::vector<uint16> items;
    for (uint32 i = 0; i < smallest->GetBagSize(); ++i)
        if (smallest->GetItemByPos(uint8(i)))
            items.push_back((uint16(smallSlot) << 8) | uint16(i));
    if (items.size() > freePos.size())
        return false;                                   // nowhere to put what's in it
    for (size_t i = 0; i < items.size(); ++i)
        bot->SwapItem(items[i], freePos[i]);
    if (!smallest->IsEmpty())
        return false;
    uint32 refund = smallest->GetProto()->SellPrice;
    std::string old = smallest->GetProto()->Name1;
    bot->DestroyItem(INVENTORY_SLOT_BAG_0, smallSlot, true);
    uint16 dest;
    if (bot->CanEquipNewItem(smallSlot, dest, entry, false) != EQUIP_ERR_OK)
        return false;
    bot->EquipNewItem(dest, entry, true);
    bot->ModifyMoney(int32(refund) - int32(price));
    sLog.outBasic("Silvermoon: bot %s replaced a %s with a %s from %s (%u copper)", bot->GetName(), old.c_str(), proto->Name1, vendor->GetName(), price);
    return true;
}

// Silvermoon patch: repairs. 42 online bots had gear at 0 durability (useless) although most
// could afford a repair; the trip to a repair npc is where they got lost. A bot resting in a
// town repairs at any friendly repair npc within 60 yards, paying the normal price (weapons
// first, then the rest, as far as its money goes). Returns true when it repaired something.
// AH traders (1.8.11, S: "flag a couple of bots who do resale buy or try to game the market, and monitor
// their gold earned over time"). Two random bots, one per faction - every other bot keeps the "no buying
// to resell" rule. At an auction house a trader buys listings priced at 60% or less of the item's median
// buyout (3+ listings, other sellers'), with up to 40% of its money and at most 5 buys a visit, and posts
// what it bought at 95% of the median (never under 110% of what it paid). It goes to the auction house
// once an hour. Its gold is logged hourly (silvermoon_trader_gold) to see what flipping earns.
static const std::set<uint32> g_silvermoonTraders = { 2165 /* Clumsyradish, Alliance */, 1940 /* Scattershot, Horde */ };
static std::mutex g_traderLock;
static std::map<uint32, std::map<uint32, uint32>> g_traderBought;   // guid -> item -> unit price paid

// 1.8.20 (S: "if an item doesn't sell once, have the bot scoop from mailbox and tag it to be vendored instead"):
// items taken from an expired-auction letter, per bot, for 12 hours
static std::mutex g_unsoldLock;
static std::map<std::pair<uint32, uint32>, time_t> g_unsold;
void SilvermoonTagUnsold(uint32 guid, uint32 itemId)
{
    std::lock_guard<std::mutex> guard(g_unsoldLock);
    g_unsold[{ guid, itemId }] = time(nullptr) + 12 * HOUR;
    if (g_unsold.size() > 20000)
        for (auto it = g_unsold.begin(); it != g_unsold.end();)
            it = it->second < time(nullptr) ? g_unsold.erase(it) : std::next(it);
}
bool SilvermoonUnsoldTagged(uint32 guid, uint32 itemId)
{
    std::lock_guard<std::mutex> guard(g_unsoldLock);
    auto it = g_unsold.find({ guid, itemId });
    return it != g_unsold.end() && it->second >= time(nullptr);
}

bool SilvermoonTraderHolds(uint32 guid, uint32 itemId)
{
    if (!g_silvermoonTraders.count(guid))
        return false;
    std::lock_guard<std::mutex> guard(g_traderLock);
    auto it = g_traderBought.find(guid);
    return it != g_traderBought.end() && it->second.count(itemId) > 0;
}

// Master crafters (1.8.14, S: "flag each of the furthest along crafters in each crafting (non gathering)
// profession on each faction - consistently logged in, their primary goal always levelling the profession").
// Every hour: the random bot with the highest skill in Blacksmithing, Leatherworking, Alchemy, Tailoring,
// Engineering, Enchanting, Cooking and First Aid, per faction. They're kept in the world (never rotated out)
// and carry a standing "Level it" order for that profession: each pass crafts what still gives skill, buys
// vendor materials and walks to a vendor for what's missing; the town craft pass buys the rest on the AH.
static std::mutex g_masterLock;
static std::map<uint32, uint32> g_masterCrafters;     // guid -> skill
static time_t g_masterAt = 0;

static bool SilvermoonIsMasterCrafter(uint32 guid, uint32* skill = nullptr)
{
    std::lock_guard<std::mutex> guard(g_masterLock);
    auto it = g_masterCrafters.find(guid);
    if (it == g_masterCrafters.end())
        return false;
    if (skill)
        *skill = it->second;
    return true;
}

// 1.8.26: for Recovery.cpp (master crafters skip gather catch-up sessions)
bool SilvermoonMasterCrafterGuid(uint32 guid) { return SilvermoonIsMasterCrafter(guid); }

static bool SilvermoonRefreshMasterCrafters()
{
    {
        std::lock_guard<std::mutex> guard(g_masterLock);
        if (time(nullptr) < g_masterAt)
            return false;
        g_masterAt = time(nullptr) + HOUR;
    }
    static const uint32 crafts[] = { 164, 165, 171, 197, 202, 333, 185, 129 };
    std::map<uint32, uint32> picked;
    std::string names;
    for (uint32 skill : crafts)
        for (int side = 0; side < 2; ++side)
        {
            auto r = CharacterDatabase.PQuery("SELECT c.guid, c.name, c.account, s.value FROM character_skills s JOIN characters c ON c.guid = s.guid "
                "WHERE s.skill = %u AND c.race IN (%s) ORDER BY s.value DESC, c.level DESC LIMIT 40", skill, side ? "2,5,6,8" : "1,3,4,7");
            if (!r)
                continue;
            do
            {
                Field* f = r->Fetch();
                uint32 guid = f[0].GetUInt32();
                if (!sPlayerbotAIConfig.IsInRandomAccountList(f[2].GetUInt32()) || picked.count(guid))
                    continue;                       // random bots only, one profession each
                picked[guid] = skill;
                names += std::string(names.empty() ? "" : ", ") + f[1].GetCppString() + " (" + std::to_string(skill) + " at " + std::to_string(f[3].GetUInt32()) + ")";
                break;
            } while (r->NextRow());
        }
    {
        std::lock_guard<std::mutex> guard(g_masterLock);
        g_masterCrafters = picked;
    }
    for (auto const& [guid, skill] : picked)
        ai::SilvermoonSetLevelOrder(guid, skill);
    sLog.outBasic("Silvermoon: master crafters: %s", names.c_str());
    return true;
}

static void SilvermoonTraderTick(Player* bot)
{
    uint32 guid = bot->GetGUIDLow();
    if (!g_silvermoonTraders.count(guid) || !bot->IsAlive() || bot->IsInCombat() || bot->IsTaxiFlying() || !bot->GetPlayerbotAI())
        return;
    time_t now = time(nullptr);
    static std::unordered_map<uint32, time_t> nextVisit, nextGold, nextTrade;
    {
        std::lock_guard<std::mutex> guard(g_traderLock);
        if (now >= nextGold[guid])
        {
            nextGold[guid] = now + HOUR;
            CharacterDatabase.Execute("CREATE TABLE IF NOT EXISTS silvermoon_trader_gold (guid INT UNSIGNED NOT NULL, ts INT UNSIGNED NOT NULL, money INT UNSIGNED NOT NULL, PRIMARY KEY (guid, ts))");
            CharacterDatabase.PExecute("INSERT IGNORE INTO silvermoon_trader_gold (guid, ts, money) VALUES (%u, %u, %u)", guid, uint32(now), bot->GetMoney());
            sLog.outBasic("Silvermoon: trader %s has %u copper", bot->GetName(), bot->GetMoney());
        }
    }
    // an auctioneer in reach?
    Creature* auctioneer = nullptr;
    for (ObjectGuid const& g : bot->GetPlayerbotAI()->GetAiObjectContext()->GetValue<std::list<ObjectGuid>>("nearest npcs")->Get())
        if (Creature* c = bot->GetMap()->GetCreature(g))
            if (c->IsAlive() && c->HasFlag(UNIT_NPC_FLAGS, UNIT_NPC_FLAG_AUCTIONEER) && bot->GetDistance(c) < 15.0f)
                auctioneer = c;
    if (!auctioneer)
    {
        std::lock_guard<std::mutex> guard(g_traderLock);
        if (now >= nextVisit[guid])
        {
            nextVisit[guid] = now + HOUR;
            if (ai::SilvermoonBrainGoOrder(bot, UNIT_NPC_FLAG_AUCTIONEER, "the auction house (trading)"))
                sLog.outBasic("Silvermoon: trader %s heads to the auction house", bot->GetName());
        }
        return;
    }
    {
        std::lock_guard<std::mutex> guard(g_traderLock);
        if (now < nextTrade[guid])
            return;
        nextTrade[guid] = now + 10 * MINUTE;
    }
    AuctionHouseEntry const* houseEntry = bot->GetSession()->GetCheckedAuctionHouseForAuctioneer(auctioneer->GetObjectGuid());
    AuctionHouseObject* house = houseEntry ? sAuctionMgr.GetAuctionsMap(houseEntry) : nullptr;
    if (!house)
        return;
    // per-unit buyouts by item (other sellers)
    std::map<uint32, std::vector<std::pair<uint32, AuctionEntry*>>> byItem;
    for (auto const& entry : house->GetAuctions())
    {
        AuctionEntry* a = entry.second;
        if (a && a->buyout && a->itemCount && a->owner != guid)
            byItem[a->itemTemplate].push_back({ a->buyout / a->itemCount, a });
    }
    std::map<uint32, uint32> median;
    for (auto& entry : byItem)
    {
        if (entry.second.size() < 3)
            continue;
        std::vector<uint32> prices;
        for (auto const& p : entry.second)
            prices.push_back(p.first);
        std::sort(prices.begin(), prices.end());
        median[entry.first] = prices[prices.size() / 2];
    }
    // buy: only real bargains (60% of the median or less), and never vendor fodder
    uint32 budget = bot->GetMoney() * 40 / 100, spent = 0, buys = 0;
    for (auto& entry : byItem)
    {
        uint32 item = entry.first;
        if (buys >= 5 || !median.count(item))
            continue;
        ItemPrototype const* proto = sObjectMgr.GetItemPrototype(item);
        if (!proto || proto->Bonding == BIND_WHEN_PICKED_UP || proto->Class == ITEM_CLASS_QUEST)
            continue;
        for (auto const& offer : entry.second)
        {
            uint32 unit = offer.first;
            AuctionEntry* a = offer.second;
            if (unit * 10 > median[item] * 6 || unit <= proto->SellPrice)
                continue;
            if (spent + a->buyout > budget)
                continue;
            ItemPosCountVec dest;
            if (bot->CanStoreNewItem(NULL_BAG, NULL_SLOT, dest, item, a->itemCount) != EQUIP_ERR_OK)
                continue;
            uint32 cost = a->buyout, count = a->itemCount;
            a->UpdateBid(a->buyout, bot);   // bought out; the entry is gone afterwards
            spent += cost;
            ++buys;
            {
                std::lock_guard<std::mutex> guard(g_traderLock);
                uint32& paid = g_traderBought[guid][item];
                paid = std::max(paid, cost / std::max(1u, count));
            }
            sLog.outBasic("Silvermoon: trader %s bought %u x %s for %u copper (median %u each)", bot->GetName(), count, proto->Name1, cost, median[item]);
            break;   // one lot per item per visit
        }
    }
    // post what it holds from earlier buys
    std::map<uint32, uint32> holding;
    {
        std::lock_guard<std::mutex> guard(g_traderLock);
        holding = g_traderBought[guid];
    }
    std::vector<ObjectGuid> toPost;
    for (uint8 slot = INVENTORY_SLOT_ITEM_START; slot < INVENTORY_SLOT_ITEM_END; ++slot)
        if (Item* it = bot->GetItemByPos(INVENTORY_SLOT_BAG_0, slot))
            if (holding.count(it->GetEntry()))
                toPost.push_back(it->GetObjectGuid());
    for (uint8 b = INVENTORY_SLOT_BAG_START; b < INVENTORY_SLOT_BAG_END; ++b)
        if (Bag* bag = (Bag*)bot->GetItemByPos(INVENTORY_SLOT_BAG_0, b))
            for (uint32 j = 0; j < bag->GetBagSize(); ++j)
                if (Item* it = bag->GetItemByPos(j))
                    if (holding.count(it->GetEntry()))
                        toPost.push_back(it->GetObjectGuid());
    for (ObjectGuid const& itemGuid : toPost)
    {
        Item* it = bot->GetItemByGuid(itemGuid);
        if (!it)
            continue;
        uint32 item = it->GetEntry();
        uint32 unit = median.count(item) ? median[item] * 95 / 100 : holding[item] * 13 / 10;
        unit = std::max(unit, holding[item] * 11 / 10);
        uint32 count = it->GetCount();
        uint32 price = unit * count;
        if (!price)
            continue;
        std::string name = it->GetProto()->Name1;
        WorldPacket packet;
        packet << auctioneer->GetObjectGuid();
        packet << itemGuid;
        packet << uint32(uint64(price) * 95 / 100);
        packet << price;
        packet << uint32(8 * HOUR / MINUTE);
        bot->GetSession()->HandleAuctionSellItem(packet);
        if (!bot->GetItemByGuid(itemGuid))
            sLog.outBasic("Silvermoon: trader %s listed %u x %s for %u copper", bot->GetName(), count, name.c_str(), price);
    }
    // forget items it no longer holds
    {
        std::lock_guard<std::mutex> guard(g_traderLock);
        auto& held = g_traderBought[guid];
        for (auto it = held.begin(); it != held.end();)
            it = bot->HasItemCount(it->first, 1) ? std::next(it) : held.erase(it);
    }
}

bool SilvermoonRepairNearby(Player* bot)
{
    bool damaged = false;
    for (uint8 slot = EQUIPMENT_SLOT_START; slot < EQUIPMENT_SLOT_END && !damaged; ++slot)
        if (Item* item = bot->GetItemByPos(INVENTORY_SLOT_BAG_0, slot))
            if (item->GetUInt32Value(ITEM_FIELD_MAXDURABILITY) && item->GetUInt32Value(ITEM_FIELD_DURABILITY) < item->GetUInt32Value(ITEM_FIELD_MAXDURABILITY))
                damaged = true;
    if (!damaged || !bot->GetMoney())
        return false;
    std::list<Unit*> near;
    MaNGOS::AnyUnitInObjectRangeCheck check(bot, 60.0f);
    MaNGOS::UnitListSearcher<MaNGOS::AnyUnitInObjectRangeCheck> searcher(near, check);
    Cell::VisitAllObjects(bot, searcher, 60.0f);
    for (Unit* u : near)
    {
        if (u->GetTypeId() != TYPEID_UNIT || !u->IsAlive() || !u->HasFlag(UNIT_NPC_FLAGS, UNIT_NPC_FLAG_REPAIR) || bot->CanAttack(u))
            continue;
        float discount = bot->GetReputationPriceDiscount((Creature*)u);
        // 1.8.24 (S: "sell all greys, not delete - vend all greys before they repair"): every repairer is a vendor too;
        // the bot's grey items are sold to it first, in reach, so the repair has that money behind it
        if (u->HasFlag(UNIT_NPC_FLAGS, UNIT_NPC_FLAG_VENDOR) && bot->GetDistance(u) <= INTERACTION_DISTANCE && bot->GetPlayerbotAI())
        {
            uint32 m0 = bot->GetMoney(), n = 0;
            for (Item* item : bot->GetPlayerbotAI()->InventoryParseItems("all", IterateItemsMask::ITERATE_ITEMS_IN_BAGS))
                if (item && item->GetProto() && item->GetProto()->Quality == ITEM_QUALITY_POOR && item->GetProto()->SellPrice)
                {
                    WorldPacket p;
                    p << u->GetObjectGuid() << item->GetObjectGuid() << uint32(item->GetCount());
                    bot->GetSession()->HandleSellItemOpcode(p);
                    ++n;
                }
            if (bot->GetMoney() > m0)
            {
                silvermoon::Ledger(silvermoon::LG_SELL) += bot->GetMoney() - m0;
                sLog.outBasic("Silvermoon: bot %s sold %u grey items to %s before repairing (%u copper)", bot->GetName(), n, u->GetName(), bot->GetMoney() - m0);
            }
        }
        uint32 before = bot->GetMoney();
        // weapons, then (S, 1.6.20) chest, legs, head, shoulders, hands and feet: a partial repair
        // when it can't pay for everything
        for (uint8 slot : { uint8(EQUIPMENT_SLOT_MAINHAND), uint8(EQUIPMENT_SLOT_RANGED), uint8(EQUIPMENT_SLOT_OFFHAND),
                            uint8(EQUIPMENT_SLOT_CHEST), uint8(EQUIPMENT_SLOT_LEGS), uint8(EQUIPMENT_SLOT_HEAD),
                            uint8(EQUIPMENT_SLOT_SHOULDERS), uint8(EQUIPMENT_SLOT_HANDS), uint8(EQUIPMENT_SLOT_FEET) })
            bot->DurabilityRepair((INVENTORY_SLOT_BAG_0 << 8) | slot, true, discount);
        bot->DurabilityRepairAll(true, discount);
        if (bot->GetMoney() < before)
        {
            sLog.outBasic("Silvermoon: bot %s repaired its gear at %s for %u copper", bot->GetName(), u->GetName(), before - bot->GetMoney());
            return true;
        }
        return false;
    }
    return false;
}

// Silvermoon patch: class training in passing. A bot resting in a town with its class trainer
// within 60 yards learns what it can afford right there (damage spells first, see
// TrainerAction), instead of relying only on a dedicated trip to the trainer.
static void SilvermoonTrainNearby(Player* bot)
{
    if (!bot->GetPlayerbotAI() || !bot->GetMoney())
        return;
    std::list<Unit*> near;
    MaNGOS::AnyUnitInObjectRangeCheck check(bot, 60.0f);
    MaNGOS::UnitListSearcher<MaNGOS::AnyUnitInObjectRangeCheck> searcher(near, check);
    Cell::VisitAllObjects(bot, searcher, 60.0f);
    for (Unit* u : near)
    {
        if (u->GetTypeId() != TYPEID_UNIT || !u->IsAlive() || bot->CanAttack(u))
            continue;
        Creature* c = (Creature*)u;
        if (!c->isTrainer() || !c->GetCreatureInfo() || c->GetCreatureInfo()->TrainerType != TRAINER_TYPE_CLASS || !c->IsTrainerOf(bot, false))
            continue;
        Event event("rpg action", c->GetObjectGuid());
        bot->GetPlayerbotAI()->DoSpecificAction("trainer", event, true);
        return;
    }
}

// Cross-profession orders (1.8.12, S: "ensure profs are crafting things other profs need, like
// blacksmiths crafting rods for enchanters"). Items one profession makes that another profession's
// recipes use - Silver Rods for an enchanter's Runed Silver Rod, bars for a blacksmith, bolts of cloth
// for a leatherworker... - are tracked as wants: every 10 minutes, each random bot with a recipe that
// still gives it skill and lacks such a material counts as a buyer. A bot that can make one crafts it in
// its craft pass (from its own materials, or buying them like a skill-up) and mails it to a buyer, who
// pays twice the item's vendor price (at least 10 copper each) - only a buyer that can spare it (10% of
// its money at most). Money moves between the two; nothing is made out of nothing.
namespace
{
    struct CrossData
    {
        std::unordered_map<uint32, uint32> madeBy;                                   // item -> skill that makes it
        std::unordered_map<uint32, std::vector<std::pair<uint32, uint32>>> needs;   // recipe spell -> (item, count) made by another skill
    };
    CrossData const& Cross()
    {
        static CrossData data;
        static std::once_flag once;
        std::call_once(once, []()
        {
            static const std::set<uint32> crafts = { 164, 165, 171, 185, 186, 197, 202, 333, 129 };
            std::unordered_map<uint32, uint32> spellSkill;
            for (uint32 j = 0; j < sSkillLineAbilityStore.GetNumRows(); ++j)
                if (SkillLineAbilityEntry const* line = sSkillLineAbilityStore.LookupEntry(j))
                    if (crafts.count(line->skillId))
                        spellSkill[line->spellId] = line->skillId;
            for (auto const& [spellId, skill] : spellSkill)
                if (SpellEntry const* spell = sServerFacade.LookupSpellInfo(spellId))
                    for (int i = 0; i < 3; ++i)
                        if (spell->Effect[i] == SPELL_EFFECT_CREATE_ITEM && spell->EffectItemType[i] && !data.madeBy.count(spell->EffectItemType[i]))
                            data.madeBy[spell->EffectItemType[i]] = skill;
            for (auto const& [spellId, skill] : spellSkill)
            {
                SpellEntry const* spell = sServerFacade.LookupSpellInfo(spellId);
                if (!spell)
                    continue;
                auto add = [&](uint32 item, uint32 count)
                {
                    auto made = data.madeBy.find(item);
                    if (item && made != data.madeBy.end() && made->second != skill)
                        data.needs[spellId].push_back({ item, count });
                };
                for (uint8 i = 0; i < MAX_SPELL_REAGENTS; ++i)
                    if (spell->Reagent[i] > 0 && spell->ReagentCount[i])
                        add(uint32(spell->Reagent[i]), spell->ReagentCount[i]);
                for (uint8 i = 0; i < MAX_SPELL_TOTEMS; ++i)
                    if (spell->Totem[i])
                        add(spell->Totem[i], 1);                                     // a tool (rod): one is enough
            }
            sLog.outBasic("Silvermoon: cross-profession orders: %u recipes use %u items another profession makes",
                uint32(data.needs.size()), uint32(data.madeBy.size()));
        });
        return data;
    }

    struct CrossWant { uint32 buyer; uint32 count; };
    std::mutex g_crossLock;
    std::map<std::pair<uint32, uint32>, std::vector<CrossWant>> g_crossWants;   // (team, item) -> buyers
    time_t g_crossAt = 0;

    uint32 CrossPrice(ItemPrototype const* proto)
    {
        return std::max<uint32>(10, proto->SellPrice * 2);
    }

    // with g_crossLock held
    void RefreshCrossWants()
    {
        time_t now = time(nullptr);
        if (now < g_crossAt)
            return;
        g_crossAt = now + 10 * MINUTE;
        g_crossWants.clear();
        CrossData const& data = Cross();
        uint32 buyers = 0;
        for (auto const& entry : sRandomPlayerbotMgr.GetAllBots())
        {
            Player* p = entry.second;
            if (!p || !p->IsInWorld() || !p->GetPlayerbotAI())
                continue;
            std::map<uint32, uint32> want;
            for (auto const& [spellId, items] : data.needs)
            {
                if (!p->HasSpell(spellId) || !ShouldCraftSpellValue::SpellGivesSkillUp(spellId, p))
                    continue;
                for (auto const& [item, count] : items)
                {
                    uint32 have = p->GetItemCount(item);
                    if (have < count)
                        want[item] = std::max(want[item], std::min<uint32>(count - have, 20));
                }
            }
            for (auto const& [item, count] : want)
                g_crossWants[{ uint32(p->GetTeam()), item }].push_back({ p->GetGUIDLow(), count });
            if (!want.empty())
                ++buyers;
        }
        sLog.outBasic("Silvermoon: cross-profession orders: %u bots want %u kinds of material from other professions", buyers, uint32(g_crossWants.size()));
    }

    // 1.8.21 (S: "blacksmiths should always actively make and supply things like this to the AH, as should other
    // professions"): items one profession makes that another profession's recipes use (Silver Rods, bars, bolts of
    // cloth, leather...), kept in stock on the bot's own auction house: a bot with the recipe, in a capital, makes
    // one when fewer than 2 are listed there and it holds none itself - and posts it (the item rules call it AH)
    bool CrossSupply(Player* bot, uint32 itemId)
    {
        static std::once_flag once;
        static std::set<uint32> used;
        std::call_once(once, []()
        {
            for (auto const& entry : Cross().needs)
                for (auto const& item : entry.second)
                    used.insert(item.first);
        });
        if (!used.count(itemId) || SilvermoonSoldByVendor(itemId) || bot->GetItemCount(itemId) > 0 || !sRandomPlayerbotMgr.IsRandomBot(bot))
            return false;
        AuctionHouseEntry const* houseEntry = AuctionHouseMgr::GetAuctionHouseEntry(bot);
        AuctionHouseObject* house = houseEntry ? sAuctionMgr.GetAuctionsMap(houseEntry) : nullptr;
        if (!house)
            return false;
        uint32 listed = 0;
        for (auto const& entry : house->GetAuctions())
            if (entry.second && entry.second->itemTemplate == itemId && ++listed >= 2)
                return false;
        return true;
    }

    // another bot of its faction wants what this recipe makes (and this bot isn't one of the buyers)
    bool CrossWanted(Player* bot, uint32 itemId)
    {
        std::lock_guard<std::mutex> guard(g_crossLock);
        RefreshCrossWants();
        auto it = g_crossWants.find({ uint32(bot->GetTeam()), itemId });
        if (it == g_crossWants.end() || it->second.empty())
            return false;
        for (CrossWant const& w : it->second)
            if (w.buyer == bot->GetGUIDLow())
                return false;                                                       // it needs it itself
        return true;
    }

    // mail what it holds of this item to the buyers who can pay
    void CrossDeliver(Player* bot, uint32 itemId)
    {
        ItemPrototype const* proto = sObjectMgr.GetItemPrototype(itemId);
        if (!proto)
            return;
        std::lock_guard<std::mutex> guard(g_crossLock);
        auto it = g_crossWants.find({ uint32(bot->GetTeam()), itemId });
        if (it == g_crossWants.end())
            return;
        uint32 price = CrossPrice(proto);
        for (auto w = it->second.begin(); w != it->second.end();)
        {
            uint32 have = bot->GetItemCount(itemId);
            if (!have)
                break;
            Player* buyer = sObjectMgr.GetPlayer(ObjectGuid(HIGHGUID_PLAYER, w->buyer));
            uint32 count = std::min(have, w->count);
            if (!buyer || !buyer->IsInWorld() || buyer == bot)
            {
                w = it->second.erase(w);
                continue;
            }
            // what it can spare: 10% of its money at most
            while (count && uint64(price) * count * 10 > buyer->GetMoney())
                --count;
            if (!count)
            {
                ++w;
                continue;
            }
            Item* sent = Item::CreateItem(itemId, count);
            if (!sent)
                break;
            bot->DestroyItemCount(itemId, count, true);
            buyer->ModifyMoney(-int32(price * count));
            bot->ModifyMoney(int32(price * count));
            MailDraft draft(std::string(proto->Name1), std::string("Made for your trade by ") + bot->GetName() + ".");
            draft.AddItem(sent);
            draft.SendMailTo(MailReceiver(ObjectGuid(HIGHGUID_PLAYER, w->buyer)), MailSender(bot));
            sLog.outBasic("Silvermoon: bot %s sent %u x %s to %s (another profession's material) for %u copper",
                bot->GetName(), count, proto->Name1, buyer->GetName(), price * count);
            w->count -= count;
            if (!w->count)
                w = it->second.erase(w);
            else
                ++w;
        }
    }
}

// 1.8.14 (S: "they should be doing all of this in a major city - Craft: check if it has the hammer, if so path to
// a nearby anvil and begin crafting; if not, buy the hammer, then path to the anvil"): the objects that are a
// recipe's spell focus (anvil, forge, cooking fire...), by focus id
static std::vector<uint32> const& SilvermoonFocusObjects(uint32 focus)
{
    static std::mutex lock;
    static std::map<uint32, std::vector<uint32>> cache;
    std::lock_guard<std::mutex> guard(lock);
    auto it = cache.find(focus);
    if (it != cache.end())
        return it->second;
    std::vector<uint32>& out = cache[focus];
    if (auto r = WorldDatabase.PQuery("SELECT entry FROM gameobject_template WHERE type = %u AND data0 = %u", uint32(GAMEOBJECT_TYPE_SPELL_FOCUS), focus))
        do { out.push_back(r->Fetch()[0].GetUInt32()); } while (r->NextRow());
    return out;
}

// a craft pass due sooner than the usual 8-15 minutes (walked to a station)
static std::mutex g_craftSoonLock;
static std::unordered_map<uint32, time_t> g_craftSoon;
static bool SilvermoonCraftSoonDue(uint32 guid)
{
    std::lock_guard<std::mutex> guard(g_craftSoonLock);
    auto it = g_craftSoon.find(guid);
    if (it == g_craftSoon.end() || time(nullptr) < it->second)
        return false;
    g_craftSoon.erase(it);
    return true;
}

// the nearest object of that focus within range, or null
static GameObject* SilvermoonNearestFocus(Player* bot, uint32 focus, float range)
{
    std::vector<uint32> const& list = SilvermoonFocusObjects(focus);
    if (list.empty())
        return nullptr;
    std::set<uint32> entries(list.begin(), list.end());
    std::list<GameObject*> gos;
    MaNGOS::AllGameObjectEntriesListInObjectRangeCheck check(*bot, entries, range);
    MaNGOS::GameObjectListSearcher<MaNGOS::AllGameObjectEntriesListInObjectRangeCheck> searcher(gos, check);
    Cell::VisitGridObjects(bot, searcher, range);
    GameObject* best = nullptr;
    for (GameObject* go : gos)
        if (go && go->IsSpawned() && (!best || bot->GetDistance(go) < bot->GetDistance(best)))
            best = go;
    return best;
}

// Silvermoon patch: professions without economy creep. Called for a bot that is resting in a
// town or city. For every recipe it knows that would still raise its skill, or that makes
// gear it would equip:
//  - with the materials already in its bags it crafts (the materials are used up), a few
//    items per visit;
//  - otherwise, in a capital city, it may buy the missing materials on the auction house, but
//    only when they are cheap for it: at most 3% of its money for a skill-up, at most 20% for
//    an item it would wear. The materials arrive by mail and are used on a later visit.
// Returns true when it bought something (so the caller can make it wait before buying again).
static bool SilvermoonCraftPass(Player* bot, bool allowBuying)
{
    PlayerbotAI* ai = bot->GetPlayerbotAI();
    if (!ai)
        return false;
    AiObjectContext* context = ai->GetAiObjectContext();
    std::vector<uint32> spells = context->GetValue<std::vector<uint32>>("craft spells")->Get();
    static const std::set<uint32> capitals = { 1519, 1537, 1657, 1637, 1638, 1497 };
    bool inCapital = capitals.count(bot->GetZoneId()) > 0;
    uint32 crafted = 0;
    bool bought = false;
    uint32 wantFocus = 0;                 // 1.8.14: a recipe it could make at an anvil/forge/fire not in reach

    // New recipes and profession ranks from the trainer, in a capital city: only for professions
    // the bot already has, only what its skill and level allow, and only when one costs less
    // than 5% of the money it has right now. At most 3 per visit; the bot pays the full price.
    // Silvermoon (S): profession ranks (Journeyman, Expert, ...) are trained as soon as the skill
    // reaches the rank's requirement, wherever the bot rests, for up to half its money - the craft
    // pass then keeps skilling up. New recipes stay capital-only at the 5% rule below.
    {
        struct TradeSpell { uint32 skill, skillValue, level, cost, spell; bool rank; };
        static std::vector<TradeSpell> tradeSpells;
        static bool tradeSpellsLoaded = false;
        if (!tradeSpellsLoaded)
        {
            tradeSpellsLoaded = true;
            std::map<uint32, TradeSpell> bySpell;
            for (uint32 id = 0; id < sCreatureStorage.GetMaxEntry(); ++id)
            {
                CreatureInfo const* co = sCreatureStorage.LookupEntry<CreatureInfo>(id);
                if (!co || co->TrainerType != TRAINER_TYPE_TRADESKILLS)
                    continue;
                uint32 trainerId = co->TrainerTemplateId ? co->TrainerTemplateId : co->Entry;
                TrainerSpellData const* trainerSpells = sObjectMgr.GetNpcTrainerTemplateSpells(trainerId);
                if (!trainerSpells)
                    trainerSpells = sObjectMgr.GetNpcTrainerSpells(trainerId);
                if (!trainerSpells)
                    continue;
                for (auto const& itr : trainerSpells->spellList)
                {
                    TrainerSpell const& tSpell = itr.second;
                    if (!tSpell.reqSkill || !tSpell.reqSkillValue)
                        continue; // learning a profession from scratch is not done here
                    uint32 learned = tSpell.learnedSpell;
                    if (SpellEntry const* teach = sServerFacade.LookupSpellInfo(tSpell.spell))
                        for (int j = 0; j < 3; ++j)
                            if (teach->Effect[j] == SPELL_EFFECT_LEARN_SPELL && teach->EffectTriggerSpell[j])
                                learned = teach->EffectTriggerSpell[j];
                    if (!learned)
                        continue;
                    auto found = bySpell.find(learned);
                    bool rank = false;
                    if (SpellEntry const* learnedInfo = sServerFacade.LookupSpellInfo(learned))
                        for (int j = 0; j < 3; ++j)
                            if (learnedInfo->Effect[j] == SPELL_EFFECT_SKILL_STEP)
                                rank = true;
                    if (found == bySpell.end() || tSpell.spellCost < found->second.cost)
                        bySpell[learned] = { tSpell.reqSkill, tSpell.reqSkillValue, tSpell.reqLevel, tSpell.spellCost, learned, rank };
                }
            }
            for (auto const& entry : bySpell)
                tradeSpells.push_back(entry.second);
            std::sort(tradeSpells.begin(), tradeSpells.end(), [](TradeSpell const& a, TradeSpell const& b) { return a.skillValue < b.skillValue; });
        }
        uint32 learnedNow = 0;
        for (TradeSpell const& t : tradeSpells)
        {
            if (learnedNow >= 3)
                break;
            if (!bot->HasSkill(t.skill) || bot->GetSkillValuePure(t.skill) < t.skillValue || bot->GetLevel() < t.level || bot->HasSpell(t.spell))
                continue;
            // 1.8.21 (S: Doorknob at Enchanting 100 needs the Runed Silver Rod recipe): a master crafter's recipes - its
            // whole job - may take up to half its spending money
            uint64 recipeShare = SilvermoonIsMasterCrafter(bot->GetGUIDLow()) ? 2 : 20;
            if (t.rank ? uint64(t.cost) > SilvermoonSpendMoney(bot) : (!inCapital || uint64(t.cost) * recipeShare >= SilvermoonSpendMoney(bot)))
                continue; // rank (1.6.21): any spending money above the repair fund; recipe: in a capital, under 5% of its money
            bot->ModifyMoney(-int32(t.cost));
            bot->learnSpell(t.spell, false);
            ++learnedNow;
            SpellEntry const* info = sServerFacade.LookupSpellInfo(t.spell);
            sLog.outBasic("Silvermoon: bot %s learned %s from a profession trainer for %u copper", bot->GetName(), info ? info->SpellName[0] : "a recipe", t.cost);
        }
        if (learnedNow)
            spells = context->GetValue<std::vector<uint32>>("craft spells")->Get();
    }

    for (uint32 spellId : spells)
    {
        if (crafted >= 20)
            break;
        SpellEntry const* spell = sServerFacade.LookupSpellInfo(spellId);
        if (!spell || spell->Effect[0] != SPELL_EFFECT_CREATE_ITEM || !spell->EffectItemType[0])
            continue;
        uint32 itemId = spell->EffectItemType[0];
        ItemPrototype const* proto = sObjectMgr.GetItemPrototype(itemId);
        if (!proto)
            continue;
        bool skillUp = ShouldCraftSpellValue::SpellGivesSkillUp(spellId, bot);
        bool upgrade = proto->InventoryType != INVTYPE_NON_EQUIP && !bot->HasItemCount(itemId, 1) &&
            context->GetValue<ItemUsage>("item usage", std::to_string(itemId))->Get() == ItemUsage::ITEM_USAGE_EQUIP;
        bool forSale = RandomPlayerbotMgr::SilvermoonIsCrafter(bot->GetGUIDLow()) && proto->Quality >= ITEM_QUALITY_UNCOMMON &&
            proto->InventoryType != INVTYPE_NON_EQUIP && bot->GetItemCount(itemId) < 2;
        bool forOthers = CrossWanted(bot, itemId);   // 1.8.12: another profession needs it
        // 1.8.21 (S: Doorknob needs a Runed Silver Rod): a tool its own recipes need and it can make itself - made first
        bool ownTool = false;
        if (!bot->HasItemCount(itemId, 1))
            for (uint32 other : spells)
                if (SpellEntry const* os = sServerFacade.LookupSpellInfo(other))
                    for (uint8 i = 0; i < MAX_SPELL_TOTEMS && !ownTool; ++i)
                        if (os->Totem[i] == itemId)
                            ownTool = true;
        bool forSupply = !skillUp && !upgrade && !forSale && !forOthers && !ownTool && inCapital && CrossSupply(bot, itemId);
        if (!skillUp && !upgrade && !forSale && !forOthers && !ownTool && !forSupply)
            continue;

        // 1.8.14 (S: "are bots like Doorknob smart enough to know they need rods made by blacksmiths? I'm guessing
        // they got to 97 through the bugged version"): yes, they were - this pass made the item straight from
        // the reagents and never asked for the recipe's tool. A tool (a runed rod for an enchant, a blacksmith
        // hammer, a mining pick for smelting...) must now be in the bags; without it the recipe waits (and
        // the tool is a want for the cross-profession orders when another profession makes it)
        bool toolMissing = false;
        for (uint8 i = 0; i < MAX_SPELL_TOTEMS; ++i)
            if (spell->Totem[i] && !bot->HasItemCount(spell->Totem[i], 1))
            {
                // in a city: a tool the trade vendors sell (hammer, pick, copper rod...) is bought there
                ItemPrototype const* tool = sObjectMgr.GetItemPrototype(spell->Totem[i]);
                ItemPosCountVec toolDest;
                if (inCapital && tool && SilvermoonSoldByVendor(tool->ItemId) && tool->BuyPrice && bot->GetMoney() >= tool->BuyPrice + 100 &&
                    bot->CanStoreNewItem(NULL_BAG, NULL_SLOT, toolDest, tool->ItemId, 1) == EQUIP_ERR_OK)
                {
                    bot->ModifyMoney(-int32(tool->BuyPrice));
                    bot->StoreNewItem(toolDest, tool->ItemId, true);
                    sLog.outBasic("Silvermoon: bot %s bought a %s for %u copper (a tool its recipes need)", bot->GetName(), tool->Name1, tool->BuyPrice);
                }
                else
                    toolMissing = true;
            }
        if (toolMissing)
            continue;
        // ...and the station: an anvil, forge or cooking fire in reach, or the recipe waits while the bot walks
        // to the nearest one (in a city; in the field it just waits)
        GameObject* station = spell->RequiresSpellFocus ? SilvermoonNearestFocus(bot, spell->RequiresSpellFocus, 30.0f) : nullptr;
        // 1.8.14b (log: bots walked to a campfire 6 times and stopped 10-26 yards short - a fire can't be stood
        // in, and 8 yards was tighter than a station's own reach): in reach = within the station's radius
        if (spell->RequiresSpellFocus && (!station ||
            bot->GetDistance(station) > std::max(5.0f, float(station->GetGOInfo()->spellFocus.dist) - 1.0f)))
        {
            if (!wantFocus)
                wantFocus = spell->RequiresSpellFocus;
            continue;
        }

        std::map<uint32, uint32> missing; // reagent -> count still needed
        bool hasReagents = false;
        for (uint8 i = 0; i < MAX_SPELL_REAGENTS; ++i)
        {
            if (spell->Reagent[i] <= 0 || !spell->ReagentCount[i])
                continue;
            hasReagents = true;
            uint32 have = bot->GetItemCount(uint32(spell->Reagent[i]));
            if (have < spell->ReagentCount[i])
                missing[uint32(spell->Reagent[i])] = spell->ReagentCount[i] - have;
        }
        if (!hasReagents)
            continue;

        if (missing.empty())
        {
            int32 made = spell->CalculateSimpleValue(EFFECT_INDEX_0);
            uint32 count = uint32(std::max(1, std::min(made, 20)));
            ItemPosCountVec dest;
            if (bot->CanStoreNewItem(NULL_BAG, NULL_SLOT, dest, itemId, count) != EQUIP_ERR_OK)
                continue;
            for (uint8 i = 0; i < MAX_SPELL_REAGENTS; ++i)
                if (spell->Reagent[i] > 0 && spell->ReagentCount[i])
                    bot->DestroyItemCount(uint32(spell->Reagent[i]), spell->ReagentCount[i], true);
            bot->StoreNewItem(dest, itemId, true, Item::GenerateItemRandomPropertyId(itemId));
            bot->UpdateCraftSkill(spellId);
            ++crafted;
            sLog.outBasic("Silvermoon: bot %s crafted %s (%s)", bot->GetName(), proto->Name1, upgrade ? "gear for itself" : skillUp ? "skill-up" : forOthers ? "for another profession" : forSupply ? "to stock the AH for other professions" : "to sell");
            // the same recipe again while it still gives skill-ups and the materials last (S: stacks
            // of Linen Cloth become bandages until they stop skilling First Aid)
            while (skillUp && crafted < 20 && ShouldCraftSpellValue::SpellGivesSkillUp(spellId, bot))
            {
                bool enough = true;
                for (uint8 i = 0; i < MAX_SPELL_REAGENTS; ++i)
                    if (spell->Reagent[i] > 0 && spell->ReagentCount[i] && bot->GetItemCount(uint32(spell->Reagent[i])) < spell->ReagentCount[i])
                        enough = false;
                ItemPosCountVec again;
                if (!enough || bot->CanStoreNewItem(NULL_BAG, NULL_SLOT, again, itemId, count) != EQUIP_ERR_OK)
                    break;
                for (uint8 i = 0; i < MAX_SPELL_REAGENTS; ++i)
                    if (spell->Reagent[i] > 0 && spell->ReagentCount[i])
                        bot->DestroyItemCount(uint32(spell->Reagent[i]), spell->ReagentCount[i], true);
                bot->StoreNewItem(again, itemId, true, Item::GenerateItemRandomPropertyId(itemId));
                bot->UpdateCraftSkill(spellId);
                ++crafted;
            }
            if (forOthers)
                CrossDeliver(bot, itemId);
            continue;
        }

        if (!allowBuying || !inCapital || bought)
            continue;
        AuctionHouseEntry const* houseEntry = AuctionHouseMgr::GetAuctionHouseEntry(bot);
        AuctionHouseObject* house = houseEntry ? sAuctionMgr.GetAuctionsMap(houseEntry) : nullptr;
        if (!house)
            continue;
        // (1.8.11, S: "for alchemy give bots a nudge to check the AH - should be a lot of cheap herbs"):
        // skill-ups may spend 10% (was 3%)
        // 1.8.21 (S: "master crafters should look on the AH IF they need the item to craft other items, e.g. a rod they
        // have to buy from a blacksmith"): the materials for a tool its own recipes need (the Silver Rod, dust, essences
        // and Shadowgem of a Runed Silver Rod) may take up to half a master crafter's spending money
        uint32 budget = uint32(SilvermoonSpendMoney(bot) * (ownTool && SilvermoonIsMasterCrafter(bot->GetGUIDLow()) ? 0.50f : (upgrade ? 0.20f : 0.10f)));
        if (!budget)
            continue;
        // cheapest buyouts first, per missing material
        std::vector<AuctionEntry*> picks;
        uint32 total = 0;
        bool covered = true;
        std::vector<std::pair<uint32, uint32>> fromVendor;      // item, lots - vendor goods aren't auctioned
        for (auto const& need : missing)
        {
            // 1.8.11: vendor materials (Empty Vials for every Alchemy recipe, thread, flux...) are bought from
            // the city's trade vendor at its price - Alchemy sat at 4 because the vials never showed up on the AH
            if (SilvermoonSoldByVendor(need.first))
            {
                ItemPrototype const* vp = sObjectMgr.GetItemPrototype(need.first);
                uint32 per = vp && vp->BuyCount ? vp->BuyCount : 1;
                uint32 lots = (need.second + per - 1) / per;
                if (!vp || !vp->BuyPrice)
                {
                    covered = false;
                    continue;
                }
                fromVendor.push_back({ need.first, lots });
                total += vp->BuyPrice * lots;
                continue;
            }
            std::vector<AuctionEntry*> offers;
            for (auto const& entry : house->GetAuctions())
            {
                AuctionEntry* a = entry.second;
                if (a && a->itemTemplate == need.first && a->buyout && a->itemCount && a->owner != bot->GetGUIDLow() && a->bidder != bot->GetGUIDLow())
                    offers.push_back(a);
            }
            std::sort(offers.begin(), offers.end(), [](AuctionEntry* x, AuctionEntry* y)
            {
                return uint64(x->buyout) * y->itemCount < uint64(y->buyout) * x->itemCount;
            });
            uint32 got = 0;
            for (AuctionEntry* a : offers)
            {
                if (got >= need.second)
                    break;
                picks.push_back(a);
                total += a->buyout;
                got += a->itemCount;
            }
            if (got < need.second)
                covered = false;
        }
        // 1.8.23 (S: "why hasn't Doorknob bought my rod yet"): a tool's materials are bought piece by piece - her
        // side's AH had the Silver Rods but no Greater Magic Essence, and "all or nothing" bought none of it
        if (ownTool && (!covered || total > budget || total > SilvermoonSpendMoney(bot)))
        {
            uint32 cap = std::min<uint32>(budget, SilvermoonSpendMoney(bot)), kept = 0;
            std::vector<AuctionEntry*> fit;
            for (AuctionEntry* a : picks)
                if (kept + a->buyout <= cap)
                {
                    fit.push_back(a);
                    kept += a->buyout;
                }
            std::vector<std::pair<uint32, uint32>> vendorFit;
            for (auto const& v : fromVendor)
                if (ItemPrototype const* vp = sObjectMgr.GetItemPrototype(v.first))
                    if (kept + vp->BuyPrice * v.second <= cap)
                    {
                        vendorFit.push_back(v);
                        kept += vp->BuyPrice * v.second;
                    }
            picks = fit;
            fromVendor = vendorFit;
            total = kept;
            if (picks.empty() && fromVendor.empty())
                continue;
        }
        else if (!covered || total > budget || total > SilvermoonSpendMoney(bot))
            continue;
        for (auto const& [item, lots] : fromVendor)
        {
            ItemPrototype const* vp = sObjectMgr.GetItemPrototype(item);
            uint32 per = vp->BuyCount ? vp->BuyCount : 1;
            ItemPosCountVec dest;
            if (bot->CanStoreNewItem(NULL_BAG, NULL_SLOT, dest, item, lots * per) != EQUIP_ERR_OK)
                continue;
            bot->ModifyMoney(-int32(vp->BuyPrice * lots));
            bot->StoreNewItem(dest, item, true);
        }
        for (AuctionEntry* a : picks)
            a->UpdateBid(a->buyout, bot); // buys it out; the auction entry is gone afterwards
        bought = true;
        sLog.outBasic("Silvermoon: bot %s bought materials for %s on the auction house for %u copper (%s, budget %u)",
            bot->GetName(), proto->Name1, total, upgrade ? "gear for itself" : skillUp ? "skill-up" : forOthers ? "for another profession" : "to sell", budget);
    }
    // nothing made and a station missing: in a city, walk to the nearest anvil/forge/fire and craft there on
    // the next pass, in 40 seconds
    if (!crafted && wantFocus && inCapital && !bot->IsInCombat())
    {
        if (GameObject* station = SilvermoonNearestFocus(bot, wantFocus, 250.0f))
        {
            // to a spot 3 yards from it on the bot's side (the fire or anvil itself can't be walked into), and
            // stopped there: nothing else moves it for the next 40 seconds while the next pass comes
            float angle = station->GetAngle(bot);
            float tx = station->GetPositionX() + std::cos(angle) * 3.0f, ty = station->GetPositionY() + std::sin(angle) * 3.0f;
            float tz = station->GetPositionZ();
            bot->UpdateAllowedPositionZ(tx, ty, tz);
            if (PlayerbotAI* sai = bot->GetPlayerbotAI())
                sai->GetAiObjectContext()->GetValue<int>("manual int", "silvermoon goal retry at")->Set(int(time(nullptr) + 45));
            bot->GetMotionMaster()->MovePoint(0, tx, ty, tz, FORCED_MOVEMENT_RUN);
            {
                std::lock_guard<std::mutex> guard(g_craftSoonLock);
                g_craftSoon[bot->GetGUIDLow()] = time(nullptr) + 40;   // the next pass, at the station
            }
            sLog.outBasic("Silvermoon: bot %s walks to %s to craft (%u yards)", bot->GetName(), station->GetGOInfo()->name, uint32(bot->GetDistance(station)));
        }
    }
    return bought;
}

static void SilvermoonVendorGear(Player* bot)
{
    static std::vector<uint32> vendorItems;
    static bool loaded = false;
    if (!loaded)
    {
        loaded = true;
        auto result = WorldDatabase.Query("SELECT DISTINCT `item` FROM `npc_vendor` UNION SELECT DISTINCT `item` FROM `npc_vendor_template`");
        if (result)
        {
            do
            {
                uint32 id = result->Fetch()[0].GetUInt32();
                ItemPrototype const* proto = sObjectMgr.GetItemPrototype(id);
                if (proto && proto->Quality == ITEM_QUALITY_NORMAL && proto->InventoryType != INVTYPE_NON_EQUIP &&
                    proto->InventoryType != INVTYPE_BAG && proto->InventoryType != INVTYPE_AMMO && proto->InventoryType != INVTYPE_QUIVER)
                    vendorItems.push_back(id);
            } while (result->NextRow());
        }
        sLog.outBasic("Silvermoon: %u white vendor items available for bot gear", uint32(vendorItems.size()));
    }

    static const std::set<uint32> unobtainable = { 2586, 11508, 12064, 5417, 5418, 19160 };
    for (uint8 slot = 0; slot < INVENTORY_SLOT_ITEM_END; ++slot)
        if (Item* item = bot->GetItemByPos(INVENTORY_SLOT_BAG_0, slot))
            if (unobtainable.count(item->GetEntry()))
                bot->DestroyItem(INVENTORY_SLOT_BAG_0, slot, true);
    for (uint8 bagSlot = INVENTORY_SLOT_BAG_START; bagSlot < INVENTORY_SLOT_BAG_END; ++bagSlot)
        if (Bag* bag = (Bag*)bot->GetItemByPos(INVENTORY_SLOT_BAG_0, bagSlot))
            for (uint32 j = 0; j < bag->GetBagSize(); ++j)
                if (Item* item = bag->GetItemByPos(j))
                    if (unobtainable.count(item->GetEntry()))
                        bot->DestroyItem(bagSlot, j, true);

    static const std::map<uint32, uint32> weaponSkill = {
        {0, 44}, {1, 172}, {2, 45}, {3, 46}, {4, 54}, {5, 160}, {6, 229}, {7, 43}, {8, 55},
        {10, 136}, {13, 473}, {15, 173}, {16, 176}, {18, 226}, {19, 228} };

    // warriors and rogues: an orb/tome/lantern in the off hand is unequipped (moved to the bags,
    // or destroyed if the bags are full) so a weapon or shield can take the slot
    if (bot->getClass() == CLASS_WARRIOR || bot->getClass() == CLASS_ROGUE)
    {
        Item* off = bot->GetItemByPos(INVENTORY_SLOT_BAG_0, EQUIPMENT_SLOT_OFFHAND);
        if (off && off->GetProto()->InventoryType == INVTYPE_HOLDABLE)
        {
            ItemPosCountVec dest;
            uint8 bagSlot = 0;
            if (bot->CanStoreItem(NULL_BAG, NULL_SLOT, dest, off, bagSlot, false) == EQUIP_ERR_OK)
            {
                bot->RemoveItem(INVENTORY_SLOT_BAG_0, EQUIPMENT_SLOT_OFFHAND, true);
                bot->StoreItem(dest, off, true);
            }
            else
                bot->DestroyItem(INVENTORY_SLOT_BAG_0, EQUIPMENT_SLOT_OFFHAND, true);
        }
    }

    uint32 specId = sRandomItemMgr.GetPlayerSpecId(bot);
    for (uint8 slot = 0; slot < EQUIPMENT_SLOT_END; ++slot)
    {
        if (slot == EQUIPMENT_SLOT_BODY || slot == EQUIPMENT_SLOT_TABARD || slot == EQUIPMENT_SLOT_TRINKET1 || slot == EQUIPMENT_SLOT_TRINKET2)
            continue;
        Item* oldItem = bot->GetItemByPos(INVENTORY_SLOT_BAG_0, slot);
        uint32 bestWeight = oldItem ? sRandomItemMgr.GetLiveStatWeight(bot, oldItem->GetEntry(), specId) : 0;
        uint32 bestItem = 0;
        uint16 bestDest = 0;
        for (uint32 id : vendorItems)
        {
            ItemPrototype const* proto = sObjectMgr.GetItemPrototype(id);
            if (!proto || proto->RequiredLevel > bot->GetLevel() || (oldItem && oldItem->GetEntry() == id))
                continue;
            if (bot->CanUseItem(proto) != EQUIP_ERR_OK)
                continue;
            if (proto->InventoryType == INVTYPE_HOLDABLE && (bot->getClass() == CLASS_WARRIOR || bot->getClass() == CLASS_ROGUE))
                continue;
            if (proto->Class == ITEM_CLASS_WEAPON)
            {
                auto skill = weaponSkill.find(proto->SubClass);
                if (skill == weaponSkill.end() || bot->GetSkillValue(skill->second) * 2 < bot->GetSkillMax(skill->second) || bot->GetSkillValue(skill->second) <= 1)
                    continue;
            }
            uint32 weight = sRandomItemMgr.GetLiveStatWeight(bot, id, specId);
            if (weight <= bestWeight)
                continue;
            uint16 dest;
            if (RandomPlayerbotMgr::CanEquipUnseenItem(bot, slot, dest, id) != EQUIP_ERR_OK)
                continue;
            bestWeight = weight;
            bestItem = id;
            bestDest = dest;
        }
        if (bestItem)
        {
            if (oldItem)
                bot->DestroyItem(oldItem->GetBagSlot(), oldItem->GetSlot(), true);
            bot->EquipNewItem(bestDest, bestItem, true);
        }
    }
}


// Called from RandomPlayerbotMgr::UpdateAIInternal, right after the autologin/party-bot checks.
// Idle watchdog (S, 1.7.2: Mommy stood still for minutes on her trip to the herbalism trainer until
// Auto was switched off and on): your own character on Auto that has somewhere to go (a Go to trip
// or any active travel target) but hasn't moved 3 yards in 2 minutes - out of combat, not casting,
// sitting, flying or dead - gets what the Auto toggle did: its AI reset and its trip planned afresh.
// Called every 30 seconds per character.
static void SilvermoonOwnIdleWatch(Player* me)
{
    // 1.7.3 (S: Mommy stood still again and the 1.7.2 watchdog never fired - it skipped anything that
    // looked "busy" or had no trip on record): standing still 2 minutes with a trip due, or 5 minutes
    // sitting or with nothing planned, resets the AI - unless dead, flying, grouped, resurrection-sick,
    // fighting something or casting. A combat flag with nobody attacking no longer counts as fighting
    // (it froze the AI); the reset clears it. Waiting checks past 2 minutes are logged once a minute.
    static std::mutex lock;
    static std::unordered_map<uint32, std::tuple<uint32, float, float, time_t>> last;   // map, x, y, since
    static std::unordered_map<uint32, time_t> lastNote;
    PlayerbotAI* ai = me ? me->GetPlayerbotAI() : nullptr;
    if (!ai)
        return;
    uint32 guid = me->GetGUIDLow();
    TravelTarget* target = ai->GetAiObjectContext()->GetValue<TravelTarget*>("travel target")->Get();
    bool goTrip = SilvermoonGoActive(me);
    bool wantsToGo = goTrip || (target && target->IsActive() &&
        (target->GetStatus() == TravelStatus::TRAVEL_STATUS_TRAVEL || target->GetStatus() == TravelStatus::TRAVEL_STATUS_READY ||
         target->GetStatus() == TravelStatus::TRAVEL_STATUS_PREPARE));
    uint32 attackers = 0;
    for (ObjectGuid const& g : ai->GetAiObjectContext()->GetValue<std::list<ObjectGuid>>("attackers")->Get())
        if (Unit* u = ai->GetUnit(g))
            if (u->IsAlive())
                ++attackers;
    // never: dead, flying, grouped, resurrection-sick, fighting something, casting (fishing stands
    // still for long stretches)
    // ...or riding a boat or zeppelin, or waiting at its dock (1.7.6: boats are ridden now)
    bool atDock = false;
    {
        LastMovement& lastMove = ai->GetAiObjectContext()->GetValue<LastMovement&>("last movement")->Get();
        if (!lastMove.lastPath.empty() && lastMove.lastPath.getPath().size() > 1)
        {
            PathNodePoint const& next = *std::next(lastMove.lastPath.getPath().begin());
            atDock = next.type == PathNodeType::NODE_TRANSPORT && next.point.getMapId() == me->GetMapId() &&
                next.point.distance(WorldPosition(me)) < 40.0f;
        }
    }
    bool never = !me->IsAlive() || me->IsTaxiFlying() || me->GetGroup() || me->HasAura(15007) ||
        (me->IsInCombat() && attackers) || me->IsNonMeleeSpellCasted(true) || me->GetTransport() || atDock;
    // waits up to 5 minutes: sitting (eating, drinking), or nowhere to go
    const char* wait = nullptr;
    if (me->getStandState() != UNIT_STAND_STATE_STAND)
        wait = "sitting";
    else if (!wantsToGo)
        wait = "no trip planned";
    std::lock_guard<std::mutex> guard(lock);
    auto it = last.find(guid);
    time_t now = time(nullptr);
    if (it == last.end() || std::get<0>(it->second) != me->GetMapId() ||
        std::hypot(me->GetPositionX() - std::get<1>(it->second), me->GetPositionY() - std::get<2>(it->second)) > 3.0f)
    {
        last[guid] = std::make_tuple(me->GetMapId(), me->GetPositionX(), me->GetPositionY(), now);
        return;
    }
    time_t still = now - std::get<3>(it->second);
    if (never)
    {
        // 1.7.8 (S: Mommy stood 2+ minutes and nothing was logged): say why it leaves her alone
        if (still >= 2 * MINUTE && now - lastNote[guid] >= MINUTE)
        {
            lastNote[guid] = now;
            sLog.outBasic("Silvermoon: %s still for %u s, left alone: alive %d, flying %d, grouped %d, res-sick %d, fighting %d (%u attackers), casting %d, on transport %d, at dock %d; trip status %u",
                me->GetName(), uint32(still), me->IsAlive() ? 1 : 0, me->IsTaxiFlying() ? 1 : 0, me->GetGroup() ? 1 : 0, me->HasAura(15007) ? 1 : 0,
                me->IsInCombat() ? 1 : 0, attackers, me->IsNonMeleeSpellCasted(true) ? 1 : 0, me->GetTransport() ? 1 : 0, atDock ? 1 : 0,
                target ? uint32(target->GetStatus()) : 99u);
        }
        return;
    }
    if (still < 2 * MINUTE || (wait && still < 5 * MINUTE))
    {
        if (wait && still >= 2 * MINUTE && now - lastNote[guid] >= MINUTE)
        {
            lastNote[guid] = now;
            sLog.outBasic("Silvermoon: %s still for %u s with somewhere to go, waiting (%s); trip status %u, retry in %d s, purpose %s, last action %s", me->GetName(), uint32(still), wait, target ? uint32(target->GetStatus()) : 99u, ai->GetAiObjectContext()->GetValue<int>("manual int", "silvermoon goal retry at")->Get() - int(time(nullptr)), ai->GetAiObjectContext()->GetValue<std::string>("manual string", "future travel purpose")->Get().c_str(), ai->GetLastAction(BotState::BOT_STATE_NON_COMBAT).substr(0, 600).c_str());
        }
        return;
    }
    sLog.outBasic("Silvermoon: %s stood still for %u s with somewhere to go (%s%s), resetting its AI", me->GetName(), uint32(still),
        target && target->GetDestination() ? target->GetDestination()->GetTitle().c_str() : "a Go to trip",
        me->IsInCombat() && !attackers ? "; in combat with no attackers" : "");
    if (me->IsInCombat() && !attackers)
        me->CombatStop();
    if (target)
        target->SetStatus(TravelStatus::TRAVEL_STATUS_EXPIRED);
    ai->GetAiObjectContext()->GetValue<int>("manual int", "silvermoon goal retry at")->Set(0);
    if (me->getStandState() != UNIT_STAND_STATE_STAND)
        me->SetStandState(UNIT_STAND_STATE_STAND);
    ai->StopMoving();
    ai->Reset(true);
    last[guid] = std::make_tuple(me->GetMapId(), me->GetPositionX(), me->GetPositionY(), now);
}

void RandomPlayerbotMgr::SilvermoonUpdate(uint32 elapsed)
{
    silvermoon::DecisionLog::FlushIfDue(); // brain decisions, batched every 30 seconds
    if (sPlayerbotAIConfig.silvermoonSpread)
        silvermoon::Crowd::Recount();      // Phase 2a crowding, every 60 seconds
    silvermoon::QuestIndex::Load();
    // Silvermoon: characters S asked for (silvermoon_new_chars, custom SQL 55), created once on a
    // random bot account and kept in the world as ordinary random bots, so their whole life can be
    // followed ("tracked characters")
    {
        static bool silvermoonNewCharsDone = false;
        if (!silvermoonNewCharsDone)
        {
            silvermoonNewCharsDone = true;
            auto pending = CharacterDatabase.Query("SELECT name, race, class, gender FROM silvermoon_new_chars WHERE guid = 0");
            if (pending)
            {
                do
                {
                    Field* f = pending->Fetch();
                    std::string name = f[0].GetCppString();
                    uint8 race = f[1].GetUInt8(), cls = f[2].GetUInt8(), gender = f[3].GetUInt8();
                    if (sObjectMgr.GetPlayerGuidByName(name))
                    {
                        sLog.outError("Silvermoon: tracked character name %s is taken", name.c_str());
                        continue;
                    }
                    // character counts per account, read once and kept in memory: saves are
                    // asynchronous, so a COUNT right after creating one still missed it and both
                    // tracked characters landed on an account that already had 9
                    static std::map<uint32, uint32> accountChars;
                    if (accountChars.empty())
                        for (uint32 acc : sPlayerbotAIConfig.randomBotAccounts)
                        {
                            auto count = CharacterDatabase.PQuery("SELECT COUNT(*) FROM characters WHERE account = '%u'", acc);
                            accountChars[acc] = count ? count->Fetch()[0].GetUInt32() : 10;
                        }
                    uint32 accountId = 0;
                    for (uint32 acc : sPlayerbotAIConfig.randomBotAccounts)
                        if (accountChars[acc] < 10)
                        {
                            accountId = acc;
                            ++accountChars[acc];
                            break;
                        }
                    if (!accountId)
                    {
                        sLog.outError("Silvermoon: no random bot account has room for %s", name.c_str());
                        continue;
                    }
                    // same session setup as RandomPlayerbotFactory::CreateRandomBot; the session is
                    // left alive like there (deleting a socketless session logs a player out)
                    WorldSession* session = new WorldSession(accountId, NULL, SEC_PLAYER,
#ifdef MANGOSBOT_ZERO
                        0, LOCALE_enUS, "", 0);
#else
                        2, 0, LOCALE_enUS, "", 0, 0, false);
#endif
                    session->SetNoAnticheat();
                    Player* player = new Player(session);
                    if (!player->Create(sObjectMgr.GeneratePlayerLowGuid(), name, race, cls, gender, 0, 0, 0, 0, 0, 0))
                    {
                        sLog.outError("Silvermoon: could not create tracked character %s", name.c_str());
                        delete player;
                        continue;
                    }
                    player->setCinematic(2);
                    player->SetAtLoginFlag(AT_LOGIN_NONE);
                    player->SaveToDB();
                    uint32 guid = player->GetGUIDLow();
                    delete player;
                    CharacterDatabase.escape_string(name);
                    CharacterDatabase.PExecute("UPDATE silvermoon_new_chars SET guid = '%u', account = '%u', created = UNIX_TIMESTAMP() WHERE name = '%s'", guid, accountId, name.c_str());
                    // in the random bot set for a year, so it is never rotated out
                    SetEventValue(guid, "add", 1, 365 * DAY); currentBots.push_back(guid); // the bot list is read from the database only at startup
                    sLog.outBasic("Silvermoon: created tracked character %s (guid %u, account %u)", name.c_str(), guid, accountId);
                } while (pending->NextRow());
            }
        }
    }
    silvermoon::Hubs::Load();              // Phase 2b quest hubs and visited memory, once
    silvermoon::Hubs::SaveIfDue();         // visited hubs, batched every 10 minutes
    {
        static time_t lastFast = 0;
        time_t nowFast = time(nullptr);
        static time_t ledgerStart = nowFast;
        // always-online alts: every 5 minutes an ungrouped alt with travel but no brain gets it
        // (Guile kept stock travel only although AiFactory should have given it the brain)
        static time_t lastAutoLoad = 0;
        if (nowFast - lastAutoLoad >= 10)   // panel updates every 10 s (was 30)
        {
            lastAutoLoad = nowFast;
            SilvermoonLoadAuto();
            // Always on (S: "a connection that maintains even when I'm logged out"). Every character
            // with auto on (characters.silvermoon_auto) stays in the world: when you aren't playing it -
            // logged out, disconnected, after a server restart - it is logged in as a bot with the brain
            // and keeps playing. Switching your character to Auto turns this on for it, Manual turns it
            // off. When you log back in on a character that is on Auto, Auto resumes.
            // new characters on your own accounts (not the random-bot accounts) start always on (S,
            // 2026-11-24, "for now"): checked once a minute for characters created since the start
            {
                static uint32 checkedUpTo = 0;
                static time_t lastNewCharCheck = 0;
                if (!checkedUpTo)
                {
                    if (auto r = CharacterDatabase.Query("SELECT MAX(guid) FROM characters"))
                        checkedUpTo = r->Fetch()[0].GetUInt32();
                    lastNewCharCheck = nowFast;
                }
                else if (nowFast - lastNewCharCheck >= 60)
                {
                    lastNewCharCheck = nowFast;
                    std::set<uint32> botAccounts(sPlayerbotAIConfig.randomBotAccounts.begin(), sPlayerbotAIConfig.randomBotAccounts.end());
                    if (auto r = CharacterDatabase.PQuery("SELECT guid, account, name FROM characters WHERE guid > %u ORDER BY guid", checkedUpTo))
                    {
                        do
                        {
                            Field* f = r->Fetch();
                            uint32 g = f[0].GetUInt32();
                            checkedUpTo = std::max(checkedUpTo, g);
                            if (botAccounts.count(f[1].GetUInt32()))
                                continue;
                            SilvermoonSetAuto(g, true);
                            sLog.outBasic("Silvermoon: new character %s on a player account starts always on (auto)", f[2].GetString());
                        } while (r->NextRow());
                    }
                }
            }
            static std::unordered_map<uint32, char> lastSeen;        // guid -> 'A' you, on Auto / 'M' you, Manual
            std::set<uint32> realNow;
            for (auto& i : sRandomPlayerbotMgr.GetPlayers())
                if (Player* me = i.second)
                    if (me->IsInWorld() && me->GetSession())
                    {
                        uint32 g = me->GetGUIDLow();
                        realNow.insert(g);
                        char before = lastSeen.count(g) ? lastSeen[g] : 0;
                        if (me->GetPlayerbotAI())
                        {
                            if (!SilvermoonAutoOn(g))
                                SilvermoonSetAuto(g, true);              // you switched to Auto
                            lastSeen[g] = 'A';
                        }
                        else if (SilvermoonAutoOn(g) && before != 'A' && before != 'M' && me->GetPlayerbotMgr())
                        {
                            me->GetPlayerbotMgr()->HandlePlayerbotCommand("self", me);   // just logged in on an Auto character
                            sLog.outBasic("Silvermoon: %s logged in on Auto, Auto resumed", me->GetName());
                            lastSeen[g] = 'A';
                        }
                        else
                        {
                            if (before == 'A' && SilvermoonAutoOn(g))
                                SilvermoonSetAuto(g, false);             // you switched to Manual
                            lastSeen[g] = 'M';
                        }
                        ai::SilvermoonGatherAutoCheck(g, me->GetPlayerbotAI() != nullptr);   // 1.8.26
                    }
            for (auto it = lastSeen.begin(); it != lastSeen.end();)
                if (!realNow.count(it->first))
                    it = lastSeen.erase(it);                             // you left that character
                else
                    ++it;
            // 1.8.3 (S: Guile showed "gone offline" though set to always online): always-online characters
            // were only logged in at startup; now, like Auto ones, whenever nobody is playing them
            std::vector<uint32> wanted = SilvermoonAutoGuids();
            for (auto const& alt : sPlayerbotAIConfig.freeAltBots)
                if (sRandomPlayerbotMgr.GetValue(alt.second, "always") == uint32(BotAlwaysOnline::ACTIVE) &&
                    std::find(wanted.begin(), wanted.end(), alt.second) == wanted.end())
                    wanted.push_back(alt.second);
            for (uint32 g : wanted)
            {
                if (realNow.count(g))
                    continue;
                ObjectGuid guid(HIGHGUID_PLAYER, g);
                if (sObjectMgr.GetPlayer(guid, false))
                    continue;                                            // in the world (bot, or logging out)
                uint32 account = sObjectMgr.GetPlayerAccountIdByGUID(guid);
                if (!account)
                    continue;
                if (!sPlayerbotAIConfig.IsFreeAltBot(g))
                    sPlayerbotAIConfig.freeAltBots.push_back(std::make_pair(account, g));
                sRandomPlayerbotMgr.AddPlayerBot(g, account);
                sLog.outBasic("Silvermoon: character %u is on Auto or always online and nobody is playing it, logging it in as a bot", g);
            }
            // 1.8.14 master crafters: picked hourly, kept in the world (their "add" stay renewed, never logged out)
            {
                bool fresh = SilvermoonRefreshMasterCrafters();
                std::map<uint32, uint32> masters;
                {
                    std::lock_guard<std::mutex> guard(g_masterLock);
                    masters = g_masterCrafters;
                }
                for (auto const& entry : masters)
                {
                    uint32 g = entry.first;
                    if (fresh || !GetEventValue(g, "add"))
                        SetEventValue(g, "add", 1, 2 * HOUR);
                    if (GetEventValue(g, "logout"))
                        SetEventValue(g, "logout", 0, 0);
                    if (std::find(currentBots.begin(), currentBots.end(), g) == currentBots.end())
                        currentBots.push_back(g);
                }
            }
            // 1.8.12 mercenaries: joins, hourly pay, leaving
            ai::SilvermoonMercTick();
            // the in-game panel: every logged-in player gets its own character's state
            for (auto& i : sRandomPlayerbotMgr.GetPlayers())
                if (Player* me = i.second)
                    if (me->IsInWorld() && me->GetSession())
                    {
                        // your character on Auto always runs the brain (S: Mommy sat on "starting up" and
                        // ground mobs with the stock logic - the brain wasn't added when Auto came on)
                        if (me->GetPlayerbotAI() && !me->GetGroup() && !me->InBattleGround() &&
                            !me->GetPlayerbotAI()->HasStrategy("silvermoon brain", BotState::BOT_STATE_NON_COMBAT))
                        {
                            me->GetPlayerbotAI()->ChangeStrategy("+travel,+rpg,+grind,+silvermoon brain", BotState::BOT_STATE_NON_COMBAT);
                            sLog.outBasic("Silvermoon: %s on Auto had no brain, added it", me->GetName());
                        }
                        // S (Nov 26): "AH this" item rules never listed anything - posting at the
                        // auctioneer lives in the "rpg vendor" strategy, which characters on Auto lacked
                        // (Kojimbo went to the AH 10 times and posted nothing). Buying there stays off.
                        if (me->GetPlayerbotAI() && !me->GetGroup() &&
                            me->GetPlayerbotAI()->HasStrategy("silvermoon brain", BotState::BOT_STATE_NON_COMBAT) &&
                            !me->GetPlayerbotAI()->HasStrategy("rpg vendor", BotState::BOT_STATE_NON_COMBAT))
                            me->GetPlayerbotAI()->ChangeStrategy("+rpg vendor", BotState::BOT_STATE_NON_COMBAT);
                        // 1.8.12 (S: "Kojimbo fully broken w money to repair but hasnt" - 37s on him, 14s to fix
                        // everything): "can repair" needs the "rpg maintenance" strategy, which characters on Auto
                        // lacked like "rpg vendor" above, so a character with the money counted as broke - it ground
                        // green mobs for gold and a repair trip never repaired. Added the same way.
                        if (me->GetPlayerbotAI() && !me->GetGroup() &&
                            me->GetPlayerbotAI()->HasStrategy("silvermoon brain", BotState::BOT_STATE_NON_COMBAT) &&
                            !me->GetPlayerbotAI()->HasStrategy("rpg maintenance", BotState::BOT_STATE_NON_COMBAT))
                            me->GetPlayerbotAI()->ChangeStrategy("+rpg maintenance", BotState::BOT_STATE_NON_COMBAT);
                        // 1.8.12 (S: "brain fishing and properly pathing"): casting at a fishing spot lives in
                        // "tfish" (fish while on a fishing trip), which characters on Auto lacked - a Fishing
                        // Gather order walked them to the shore and they stood there. It only acts on a
                        // fishing trip, which the brain picks only with that order on.
                        if (me->GetPlayerbotAI() && !me->GetGroup() &&
                            me->GetPlayerbotAI()->HasStrategy("silvermoon brain", BotState::BOT_STATE_NON_COMBAT) &&
                            !me->GetPlayerbotAI()->HasStrategy("tfish", BotState::BOT_STATE_NON_COMBAT))
                            me->GetPlayerbotAI()->ChangeStrategy("+tfish", BotState::BOT_STATE_NON_COMBAT);
                        // 1.8.1 (S: Mommy healed herself in a pull of 4 with "flee at 2 mobs" set, and no flee or
                        // lifesaver was ever logged for her): the survive step (flee rules, lifesavers, potion,
                        // rotation, walking past mobs) wasn't on her combat strategies - it's added when the AI
                        // is built, before the server knows it's your character on Auto. Checked every 30 s.
                        // 1.8.4 (S: nodes on the minimap ignored on other tasks): your characters with Mining or
                        // Herbalism always have the gathering step (it picks nodes in tracking range, see AddLootAction)
                        if (me->GetPlayerbotAI() && (me->HasSkill(SKILL_MINING) || me->HasSkill(SKILL_HERBALISM)) &&
                            !me->GetPlayerbotAI()->HasStrategy("gather", BotState::BOT_STATE_NON_COMBAT))
                            me->GetPlayerbotAI()->ChangeStrategy("+gather,+loot", BotState::BOT_STATE_NON_COMBAT);
                        // 1.8.4 (S: Chino kept killing mobs he couldn't loot): no helping with other players' tagged
                        // mobs - no loot and no XP for them
                        if (me->GetPlayerbotAI() && me->GetPlayerbotAI()->HasStrategy("attack tagged", BotState::BOT_STATE_NON_COMBAT))
                            me->GetPlayerbotAI()->ChangeStrategy("-attack tagged", BotState::BOT_STATE_NON_COMBAT);
                        if (me->GetPlayerbotAI() && !me->GetPlayerbotAI()->HasStrategy("silvermoon survive", BotState::BOT_STATE_COMBAT))
                        {
                            me->GetPlayerbotAI()->ChangeStrategy("+silvermoon survive", BotState::BOT_STATE_COMBAT);
                            sLog.outBasic("Silvermoon: %s on Auto had no survive step in combat, added it", me->GetName());
                        }
                        if (me->GetPlayerbotAI() && !me->GetPlayerbotAI()->HasStrategy("silvermoon survive", BotState::BOT_STATE_NON_COMBAT))
                            me->GetPlayerbotAI()->ChangeStrategy("+silvermoon survive", BotState::BOT_STATE_NON_COMBAT);
                        if (me->GetPlayerbotAI())
                            SilvermoonGhostRescue(me);
                        // relocation trips end here for your characters too (S: Guile reached the
                        // Crossroads, set his hearthstone and stood in the inn - the arrival check only
                        // ran for random bots, so the trip never ended)
                        if (me->GetPlayerbotAI() && me->GetMap() && me->GetMap()->IsContinent())
                            SilvermoonRelocateTick(me, me->GetPlayerbotAI());
                        if (me->GetPlayerbotAI() && me->IsAlive())
                        {
                            SilvermoonFillEmptyWeapon(me);
                            SilvermoonNamePet(me);
                            SilvermoonFixMisfitBind(me);
                            SilvermoonAwayTick(me);
                            SilvermoonInnBind(me);
                            SilvermoonLevelPass(me);   // "Level it" orders (Professions window)
                            SilvermoonOwnQuickTick(me);   // 1.8.14: trail, queued hand-in, mail in passing, quest items
                            SilvermoonOwnIdleWatch(me);   // stood still with somewhere to go (1.7.2)
                            SilvermoonRoguePoisons(me);   // 1.8.1: your rogues too
                            SilvermoonBagVendorTrip(me);  // 1.8.3: "vendor when N bag slots free" policy
                            // a Gather order needs the gathering step (it finds and loots the nodes)
                            if ((SilvermoonGatherOrderFactor(me->GetGUIDLow(), 182) > 1.0f || SilvermoonGatherOrderFactor(me->GetGUIDLow(), 186) > 1.0f ||
                                 SilvermoonGatherOrderFactor(me->GetGUIDLow(), 356) > 1.0f) &&
                                !me->GetPlayerbotAI()->HasStrategy("gather", BotState::BOT_STATE_NON_COMBAT))
                                me->GetPlayerbotAI()->ChangeStrategy("+gather,+loot", BotState::BOT_STATE_NON_COMBAT);
                            // policy (S): disenchant green gear it won't wear, one item per pass
                            if (!me->IsInCombat() && me->HasSkill(333) && SilvermoonPolicyFor(me->GetGUIDLow()).disenchant)
                                me->GetPlayerbotAI()->DoSpecificAction("disenchant random item", Event("silvermoon policy"), true);
                            SilvermoonApplyItemRules(me);
                            SilvermoonProfBuyTools(me);
                            SilvermoonWeaponTraining(me);
                            if (me->HasFlag(PLAYER_FLAGS, PLAYER_FLAGS_RESTING) && !me->IsInCombat())
                                SilvermoonBuyBag(me);
                            // upgrades already sitting in the bags (S): checked every 30 s out of combat
                            if (!me->IsInCombat())
                                me->GetPlayerbotAI()->DoSpecificAction("equip upgrades", Event("silvermoon auto"), true);
                        }
                        SilvermoonPushBrainPanel(me, me);
                        SilvermoonSendPolicyPanel(me, me);   // the Policies window (in pieces, 1.8)
                    }
            for (auto const& alt : sPlayerbotAIConfig.freeAltBots)
            {
                Player* p = sObjectMgr.GetPlayer(ObjectGuid(HIGHGUID_PLAYER, alt.second));
                if (!p || !p->IsInWorld() || !p->GetPlayerbotAI())
                    continue;
                // the "while you were away" log follows your alts everywhere, not just in town (S:
                // Guile's day left nothing in the log - it only ran while he rested in a town)
                if (p->IsAlive())
                {
                    SilvermoonAwayTick(p);
                    SilvermoonNamePet(p);
                }
                SilvermoonGhostRescue(p);
                if (p->GetMap() && p->GetMap()->IsContinent())
                    SilvermoonRelocateTick(p, p->GetPlayerbotAI());   // trip arrival for alts (Guile)
                if (SilvermoonAltAuto(alt.second) && !p->GetGroup() &&
                    !p->GetPlayerbotAI()->HasStrategy("rpg vendor", BotState::BOT_STATE_NON_COMBAT))
                    p->GetPlayerbotAI()->ChangeStrategy("+rpg vendor", BotState::BOT_STATE_NON_COMBAT);   // AH posting (see above)
                if (p->GetPlayerbotAI()->HasStrategy("attack tagged", BotState::BOT_STATE_NON_COMBAT))
                    p->GetPlayerbotAI()->ChangeStrategy("-attack tagged", BotState::BOT_STATE_NON_COMBAT);   // 1.8.4: nothing to loot or learn from
                if (SilvermoonAltAuto(alt.second) && !p->GetPlayerbotAI()->HasStrategy("silvermoon survive", BotState::BOT_STATE_COMBAT))
                    p->GetPlayerbotAI()->ChangeStrategy("+silvermoon survive", BotState::BOT_STATE_COMBAT);   // flee rules etc. (1.8.1, above)
                if (SilvermoonAltAuto(alt.second) && p->IsAlive() && !p->IsInCombat() && p->HasFlag(PLAYER_FLAGS, PLAYER_FLAGS_RESTING) &&
                    !GetEventValue(alt.second, "silvermoon_alt_shop"))
                {
                    SetEventValue(alt.second, "silvermoon_alt_shop", 1, 10 * MINUTE);
                    uint32 before = p->GetMoney();
                    SilvermoonDropStaleQuests(p);
                    SilvermoonFixMisfitBind(p);
                    SilvermoonInnBind(p);
                    if (p->HasSkill(333) && SilvermoonPolicyFor(p->GetGUIDLow()).disenchant)
                        p->GetPlayerbotAI()->DoSpecificAction("disenchant random item", Event("silvermoon policy"), true);
                    SilvermoonApplyItemRules(p);
                    SilvermoonProfBuyTools(p);
                    SilvermoonWeaponTraining(p);
                    SilvermoonWeaponUpgrade(p);
                    SilvermoonBuyBag(p);
                    SilvermoonDualWield(p);
                    if (before > p->GetMoney())
                        silvermoon::Ledger(silvermoon::LG_GEAR) += before - p->GetMoney();
                }
                Player* owner = p->GetPlayerbotAI()->GetMaster();
                if (owner && owner->GetSession() && owner->GetSession()->GetAccountId() == p->GetSession()->GetAccountId() &&
                    owner->isRealPlayer())
                    SilvermoonPushBrainPanel(p, owner);
            }
            // auto off: an alt that still runs the brain drops it (and its current goal)
            for (auto const& alt : sPlayerbotAIConfig.freeAltBots)
            {
                Player* p = sObjectMgr.GetPlayer(ObjectGuid(HIGHGUID_PLAYER, alt.second));
                if (!p || !p->IsInWorld() || !p->GetPlayerbotAI() || SilvermoonAltAuto(alt.second))
                    continue;
                // not while you are playing it yourself (S: Mommy, logged in on Auto, lost the brain
                // every 30 s here - its alt switch was off - and went back to stock questing,
                // ignoring the profession you queued)
                if (p->GetPlayerbotAI()->IsRealPlayer())
                    continue;
                PlayerbotAI* pai = p->GetPlayerbotAI();
                if (pai->HasStrategy("silvermoon brain", BotState::BOT_STATE_NON_COMBAT))
                {
                    pai->ChangeStrategy("-silvermoon brain", BotState::BOT_STATE_NON_COMBAT);
                    if (TravelTarget* target = pai->GetAiObjectContext()->GetValue<TravelTarget*>("travel target")->Get())
                        target->SetStatus(TravelStatus::TRAVEL_STATUS_EXPIRED);
                    sLog.outBasic("Silvermoon: auto off for %s, brain removed", p->GetName());
                }
            }
        }
        static time_t lastAltCheck = 0;
        if (sPlayerbotAIConfig.silvermoonBrain && nowFast - lastAltCheck >= 30)
        {
            lastAltCheck = nowFast;
            for (auto const& alt : sPlayerbotAIConfig.freeAltBots)
            {
                Player* p = sObjectMgr.GetPlayer(ObjectGuid(HIGHGUID_PLAYER, alt.second));
                if (!p || !p->IsInWorld() || p->GetGroup() || p->InBattleGround() || !p->GetPlayerbotAI() || !SilvermoonAltAuto(alt.second))
                    continue;
                PlayerbotAI* pai = p->GetPlayerbotAI();
                if (!pai->HasStrategy("travel", BotState::BOT_STATE_NON_COMBAT))
                    pai->ChangeStrategy("+travel,+rpg,+grind", BotState::BOT_STATE_NON_COMBAT);
                if (!pai->HasStrategy("silvermoon brain", BotState::BOT_STATE_NON_COMBAT))
                {
                    pai->ChangeStrategy("+silvermoon brain", BotState::BOT_STATE_NON_COMBAT);
                    sLog.outBasic("Silvermoon: always-online alt %s had no brain, added it", p->GetName());
                }
            }
        }
        static time_t lastClusterCheck = nowFast;
        if (nowFast - lastClusterCheck >= 10 * MINUTE)
        {
            lastClusterCheck = nowFast;
            static std::map<uint64, std::set<uint32>> previous;   // cell -> bots seen there last check
            static std::set<uint32> nudged;                       // bots whose goal was ended last check
            std::map<uint64, std::vector<Player*>> cells;
            ForEachPlayerbot([&](Player* p)
            {
                if (!p || !p->IsInWorld() || !p->IsAlive() || p->IsInCombat() || p->IsTaxiFlying() || p->IsBeingTeleported() ||
                    !IsRandomBot(p) || !p->GetMap() || !p->GetMap()->IsContinent() || p->HasFlag(PLAYER_FLAGS, PLAYER_FLAGS_RESTING) ||
                    p->GetGroup() || SilvermoonDungeonOf(p->GetGUIDLow()))
                    return;
                uint64 key = (uint64(p->GetMapId()) << 48) | (uint64(int64(p->GetPositionX() / 10.0f) + 100000) << 24) | uint64(int64(p->GetPositionY() / 10.0f) + 100000);
                cells[key].push_back(p);
            });
            std::map<uint64, std::set<uint32>> current;
            std::set<uint32> nudgedNow;
            for (auto const& [key, bots] : cells)
            {
                if (bots.size() < 3)
                    continue;
                std::set<uint32> ids;
                for (Player* p : bots)
                    ids.insert(p->GetGUIDLow());
                current[key] = ids;
                auto prev = previous.find(key);
                if (prev == previous.end())
                    continue;
                std::vector<Player*> stayed;
                for (Player* p : bots)
                    if (prev->second.count(p->GetGUIDLow()))
                        stayed.push_back(p);
                if (stayed.size() < 3)
                    continue;
                sLog.outBasic("Silvermoon: stuck spot: %u bots at map %u (%.0f, %.0f) for 10+ minutes", uint32(stayed.size()),
                    stayed.front()->GetMapId(), stayed.front()->GetPositionX(), stayed.front()->GetPositionY());
                for (Player* p : stayed)
                {
                    if (nudged.count(p->GetGUIDLow()))
                    {
                        ++silvermoon::Tp(silvermoon::TP_STUCK);
                        if (!SilvermoonHubTeleport(p)) RandomTeleportForLevel(p, false);
                        continue;
                    }
                    if (TravelTarget* target = p->GetPlayerbotAI()->GetAiObjectContext()->GetValue<TravelTarget*>("travel target")->Get())
                        target->SetStatus(TravelStatus::TRAVEL_STATUS_EXPIRED);
                    nudgedNow.insert(p->GetGUIDLow());
                }
            }
            previous = std::move(current);
            nudged = std::move(nudgedNow);
        }
        if (nowFast - ledgerStart >= HOUR)
        {
            uint64 v[silvermoon::LG_COUNT];
            for (int i = 0; i < silvermoon::LG_COUNT; ++i)
                v[i] = silvermoon::Ledger(silvermoon::LedgerKind(i)).exchange(0);
            CharacterDatabase.PExecute("INSERT INTO silvermoon_ledger (ts, seconds, gain, loss, repair, train, sell, gear, deaths, buy) VALUES (%u, %u, %llu, %llu, %llu, %llu, %llu, %llu, %llu, %llu)",
                uint32(nowFast), uint32(nowFast - ledgerStart), (unsigned long long)v[0], (unsigned long long)v[1], (unsigned long long)v[2],
                (unsigned long long)v[3], (unsigned long long)v[4], (unsigned long long)v[5], (unsigned long long)v[6], (unsigned long long)v[7]);
            sLog.outBasic("Silvermoon: ledger last hour (copper): gained %llu, lost %llu, repairs %llu, training %llu, vendor sales %llu, bags and tools %llu, deaths %llu",
                (unsigned long long)v[0], (unsigned long long)v[1], (unsigned long long)v[2], (unsigned long long)v[3], (unsigned long long)v[4], (unsigned long long)v[5], (unsigned long long)v[6]);
            ledgerStart = nowFast;
        }
        if (nowFast - lastFast >= 10)
        {
            lastFast = nowFast;
            ForEachPlayerbot([&](Player* p)
            {
                if (p && p->IsInWorld() && !p->IsBeingTeleported() && p->GetPlayerbotAI() && IsRandomBot(p))
                    SilvermoonFastProcessBot(p, p->GetPlayerbotAI(), p->GetGUIDLow());
                else if (p && p->IsInWorld() && !p->IsBeingTeleported() && p->GetPlayerbotAI())
                    SilvermoonOwnQuickTick(p);         // 1.8.14: your always-online alts
            });
        }
    }        // Phase 2a quest index, once (always loaded, used only with SilvermoonSpread = 1)

    // Silvermoon patch: bots sent into a dungeon with ".rndbot dungeon" commit to it for up to
    // 2.5 hours. Inside, travel/rpg/gathering/fishing are off (those walked them straight back
    // out) and they fight their way through. After a wipe they are brought back in to try
    // again instead of wandering off. The run ends when the dungeon's final boss is dead (or
    // the time is up): then their normal strategies return and the party breaks up.
    {
        static uint32 silvermoonDungeonTimer = 0;
        static uint32 silvermoonBossCheck = 0;
        static std::set<uint32> committed;
        static std::map<uint32, std::array<float, 4>> silvermoonLastGood; // last safe spot inside: x, y, z, map
        static std::map<uint32, time_t> silvermoonDeadSince;
        static std::set<uint32> silvermoonAbandoned; // party ids that gave up
        static std::map<uint32, std::deque<time_t>> silvermoonPartyDeaths; // party id -> recent deaths
        static std::map<uint32, std::array<float, 4>> silvermoonLastCalm; // last out-of-combat spot inside
        static std::map<uint32, std::deque<std::array<float, 4>>> silvermoonCalmTrail; // recent out-of-combat spots, newest last
        static std::map<uint32, std::array<float, 4>> silvermoonEngageSpot; // where it stood, calm, right before its latest fight
        static std::set<uint32> silvermoonFighting;                          // bots seen in combat at the last check
        silvermoonDungeonTimer += elapsed;
        silvermoonBossCheck += elapsed;
        if (silvermoonDungeonTimer >= 2000)
        {
            silvermoonDungeonTimer = 0;
            bool checkBoss = silvermoonBossCheck >= 20000;
            if (checkBoss)
                silvermoonBossCheck = 0;
            std::set<uint32> finishedMaps; // instance ids whose final boss is dead
            std::vector<Player*> toRelease;
            ForEachPlayerbot([&](Player* p) { SilvermoonDisengage(p, *this); SilvermoonGroundGuard(p, *this); });
            // A committed bot that lost its group (and so would land in a copy of its own) is put
            // back into its party's group first, so the return teleport lands in the party's copy.
            auto rejoinParty = [&](Player* p)
            {
                uint32 partyId = GetEventValue(p->GetGUIDLow(), "silvermoon_dungeon_party");
                uint32 map = GetEventValue(p->GetGUIDLow(), "silvermoon_dungeon");
                if (!partyId || !map)
                    return;
                Group* target = nullptr;
                ForEachPlayerbot([&](Player* q)
                {
                    if (target || !q || q == p || !q->IsInWorld() || !q->GetGroup() || q->GetGroup()->IsRaidGroup() || q->GetGroup()->IsFull())
                        return;
                    if (GetEventValue(q->GetGUIDLow(), "silvermoon_dungeon_party") == partyId && GetEventValue(q->GetGUIDLow(), "silvermoon_dungeon") == map)
                        target = q->GetGroup();
                });
                if (!target || p->GetGroup() == target)
                    return;
                if (Group* old = p->GetGroup())
                    old->RemoveMember(p->GetObjectGuid(), 0);
                if (p->GetMapId() != map)
                    p->UnbindInstance(map);
                if (target->AddMember(p->GetObjectGuid(), p->GetName()))
                    sLog.outBasic("Silvermoon: bot %s is back in its dungeon party (map %u)", p->GetName(), map);
            };
            ForEachPlayerbot([&](Player* p)
            {
                if (!p || !p->IsInWorld() || !p->GetPlayerbotAI() || p->IsBeingTeleported())
                    return;
                PlayerbotAI* pai = p->GetPlayerbotAI();
                uint32 guid = p->GetGUIDLow();
                uint32 dungeonMap = GetEventValue(guid, "silvermoon_dungeon");
                if (!dungeonMap)
                {
                    silvermoonLastGood.erase(guid);
                    silvermoonLastCalm.erase(guid);
                    silvermoonCalmTrail.erase(guid);
                    silvermoonEngageSpot.erase(guid);
                    silvermoonFighting.erase(guid);
                    silvermoonDeadSince.erase(guid);
                    if (committed.erase(guid))
                        toRelease.push_back(p);
                    return;
                }
                if (uint32 partyId = GetEventValue(guid, "silvermoon_dungeon_party"))
                    if (silvermoonAbandoned.count(partyId))
                    {
                        sLog.outBasic("Silvermoon: bot %s leaves dungeon map %u with its party", p->GetName(), dungeonMap);
                        if (!p->IsAlive())
                        {
                            p->ResurrectPlayer(0.5f);
                            p->SpawnCorpseBones();
                        }
                        SetEventValue(guid, "silvermoon_dungeon", 0, 0);
                        SetEventValue(guid, "silvermoon_dungeon_wipes", 0, 0);
                        silvermoonLastGood.erase(guid);
                        if (committed.erase(guid))
                            toRelease.push_back(p);
                        return;
                    }
                SilvermoonDungeon const* d = nullptr;
                for (auto const& entry : g_silvermoonDungeons)
                    if (entry.second.map == dungeonMap)
                        d = &entry.second;
                if (!d)
                    return;
                // level cap (1.8.3, S: "lvl 38 Dotmatrix should not end up in Deadmines groups"): a bot more
                // than 3 levels over the dungeon's range (an old commitment, or one that out-levelled the
                // run) is let go instead of being brought back to the party
                if (p->GetLevel() > d->maxLevel + 3)
                {
                    sLog.outBasic("Silvermoon: bot %s (level %u) is over the level range of dungeon map %u, released", p->GetName(), p->GetLevel(), dungeonMap);
                    if (!p->IsAlive())
                    {
                        p->ResurrectPlayer(0.5f);
                        p->SpawnCorpseBones();
                    }
                    SetEventValue(guid, "silvermoon_dungeon", 0, 0);
                    SetEventValue(guid, "silvermoon_dungeon_party", 0, 0);
                    SetEventValue(guid, "silvermoon_dungeon_wipes", 0, 0);
                    silvermoonLastGood.erase(guid);
                    if (Group* g = p->GetGroup())
                        g->RemoveMember(p->GetObjectGuid(), 0);
                    if (committed.erase(guid))
                        toRelease.push_back(p);
                    return;
                }
                // Deaths and getting back in. While alive inside the dungeon (and within its area) the
                // bot's position is remembered every 2 seconds. A dead bot - body or ghost, inside or
                // released outside - waits until no living party member is still fighting (and at
                // least 15 seconds), then is revived at the spot where it was last alive inside, in
                // its party's copy of the dungeon. Only a death with no living party member left
                // counts as a wipe; after more than 5 wipes the party gives up.
                {
                    static std::map<uint32, std::array<float, 4>> bounds; // map -> min x, max x, min y, max y
                    static std::map<uint32, float> floorOf;                 // map -> lowest creature z - 40
                    if (!floorOf.count(dungeonMap))
                    {
                        floorOf[dungeonMap] = -100000.0f;
                        if (auto result = WorldDatabase.PQuery("SELECT MIN(`position_z`) FROM `creature` WHERE `map` = '%u'", dungeonMap))
                            floorOf[dungeonMap] = result->Fetch()[0].GetFloat() - 40.0f;
                    }
                    if (!bounds.count(dungeonMap))
                    {
                        std::array<float, 4> b = { -100000.0f, 100000.0f, -100000.0f, 100000.0f };
                        if (auto result = WorldDatabase.PQuery("SELECT MIN(`position_x`), MAX(`position_x`), MIN(`position_y`), MAX(`position_y`) FROM `creature` WHERE `map` = '%u'", dungeonMap))
                        {
                            Field* f = result->Fetch();
                            b = { f[0].GetFloat() - 150.0f, f[1].GetFloat() + 150.0f, f[2].GetFloat() - 150.0f, f[3].GetFloat() + 150.0f };
                        }
                        bounds[dungeonMap] = b;
                    }
                    std::array<float, 4> const& b = bounds[dungeonMap];
                    bool inside = p->GetMapId() == dungeonMap;
                    bool inBounds = inside && p->GetPositionX() >= b[0] && p->GetPositionX() <= b[1] && p->GetPositionY() >= b[2] && p->GetPositionY() <= b[3] &&
                        p->GetPositionZ() >= floorOf[dungeonMap]; // below every spawn: fell through the floor
                    // Under the floor of a multi-level dungeon (the Deadmines): no ground anywhere
                    // below the bot (a ship deck or bridge over a drop still has ground). Only checked for a bot
                    // that is alive and not falling or flying through a jump.
                    if (inBounds && p->IsAlive() && !p->IsFalling())
                    {
                        float ground = p->GetMap()->GetHeight(p->GetPositionX(), p->GetPositionY(), p->GetPositionZ() + 2.0f);
                        if (ground <= INVALID_HEIGHT)
                            inBounds = false;
                    }
                    auto returnSpot = [&]() -> std::array<float, 4>
                    {
                        // Just before the fight it died in: the spot where the party leader (or the
                        // bot itself) stood, out of combat, right before that fight began - ground the
                        // party had already cleared, e.g. just short of Mr. Smite if Smite killed them.
                        {
                            uint32 leaderGuid = guid;
                            if (Group* g = p->GetGroup())
                                leaderGuid = g->GetLeaderGuid().GetCounter();
                            for (uint32 who : { leaderGuid, guid })
                            {
                                auto engage = silvermoonEngageSpot.find(who);
                                if (engage != silvermoonEngageSpot.end() && engage->second[3] == float(dungeonMap))
                                    return { engage->second[0], engage->second[1], engage->second[2], p->GetOrientation() };
                            }
                        }
                        // Otherwise back along the way it came: the newest out-of-combat spot that is at
                        // least 40 yards from where it was last alive, then the oldest one it has, then
                        // the entrance.
                        auto it = silvermoonLastGood.find(guid);
                        if (it != silvermoonLastGood.end() && it->second[3] == float(dungeonMap))
                        {
                            auto trail = silvermoonCalmTrail.find(guid);
                            if (trail != silvermoonCalmTrail.end() && !trail->second.empty())
                            {
                                for (auto r = trail->second.rbegin(); r != trail->second.rend(); ++r)
                                {
                                    float dx = (*r)[0] - it->second[0], dy = (*r)[1] - it->second[1];
                                    if ((*r)[3] == float(dungeonMap) && dx * dx + dy * dy >= 40.0f * 40.0f)
                                        return { (*r)[0], (*r)[1], (*r)[2], p->GetOrientation() };
                                }
                                auto const& oldest = trail->second.front();
                                if (oldest[3] == float(dungeonMap))
                                    return { oldest[0], oldest[1], oldest[2], p->GetOrientation() };
                            }
                        }
                        return { d->x, d->y, d->z, d->o };
                    };

                    if (!p->IsAlive())
                    {
                        auto ds = silvermoonDeadSince.find(guid);
                        if (ds == silvermoonDeadSince.end())
                        {
                            silvermoonDeadSince[guid] = time(0);
                            sLog.outBasic("Silvermoon: bot %s died in dungeon map %u", p->GetName(), dungeonMap);
                            // a party that keeps dying (members revived one by one while the others
                            // fight on, so it never counts as a wipe) calls the run off after 15
                            // deaths in 15 minutes: Arcele died every 20-30 seconds on the Deadmines ship
                            if (uint32 partyId = GetEventValue(guid, "silvermoon_dungeon_party"))
                            {
                                std::deque<time_t>& deaths = silvermoonPartyDeaths[partyId];
                                time_t nowDeath = time(0);
                                deaths.push_back(nowDeath);
                                while (!deaths.empty() && nowDeath - deaths.front() > 15 * MINUTE)
                                    deaths.pop_front();
                                if (deaths.size() >= 15 && !silvermoonAbandoned.count(partyId))
                                {
                                    sLog.outBasic("Silvermoon: dungeon party of %s gives up on map %u after %u deaths in 15 minutes", p->GetName(), dungeonMap, uint32(deaths.size()));
                                    silvermoonAbandoned.insert(partyId);
                                    silvermoonPartyDeaths.erase(partyId);
                                }
                            }
                            return;
                        }
                        bool partyAlive = false, partyFighting = false;
                        if (Group* g = p->GetGroup())
                            for (GroupReference* ref = g->GetFirstMember(); ref; ref = ref->next())
                                if (Player* m = ref->getSource())
                                    if (m != p && m->IsAlive() && m->GetMapId() == dungeonMap)
                                    {
                                        partyAlive = true;
                                        if (m->IsInCombat())
                                            partyFighting = true;
                                    }
                        // after a wipe, give the mobs time to walk home and reset
                        if (partyFighting || time(0) - ds->second < (partyAlive ? 15 : 45))
                            return;
                        silvermoonDeadSince.erase(ds);
                        if (!partyAlive)
                        {
                            uint32 wipes = GetEventValue(guid, "silvermoon_dungeon_wipes") + 1;
                            SetEventValue(guid, "silvermoon_dungeon_wipes", wipes, 150 * MINUTE);
                            if (wipes > 3) // was 8: a party that wipes 3 times is not going to make it
                            {
                                sLog.outBasic("Silvermoon: bot %s gives up on dungeon map %u after %u wipes", p->GetName(), dungeonMap, wipes);
                                if (uint32 partyId = GetEventValue(guid, "silvermoon_dungeon_party"))
                                    silvermoonAbandoned.insert(partyId); // the whole party calls it, not one member at a time
                                SetEventValue(guid, "silvermoon_dungeon", 0, 0);
                                SetEventValue(guid, "silvermoon_dungeon_wipes", 0, 0);
                                silvermoonLastGood.erase(guid);
                                p->ResurrectPlayer(0.5f);
                                p->SpawnCorpseBones();
                                if (committed.erase(guid))
                                    toRelease.push_back(p);
                                return;
                            }
                        }
                        std::array<float, 4> spot = returnSpot();
                        p->ResurrectPlayer(1.0f); // full health and mana: no half-drunk re-pull
                        p->SpawnCorpseBones();
                        sLog.outBasic("Silvermoon: bot %s revived in dungeon map %u at (%.0f, %.0f, %.0f)", p->GetName(), dungeonMap, spot[0], spot[1], spot[2]);
                        if (inside)
                            p->NearTeleportTo(spot[0], spot[1], spot[2], spot[3]);
                        else
                        {
                            rejoinParty(p);
                            p->TeleportTo(dungeonMap, spot[0], spot[1], spot[2], spot[3]);
                        }
                        return;
                    }
                    silvermoonDeadSince.erase(guid);

                    if (inside && checkBoss && (!p->GetGroup() || p->GetGroup()->GetMembersCount() < 2) && GetEventValue(guid, "silvermoon_dungeon_party"))
                    {
                        // alone in a copy of its own (it lost its group, e.g. across a restart): back
                        // into its party's group, and out and in again so it lands in their copy
                        rejoinParty(p);
                        if (Group* g = p->GetGroup())
                            if (g->GetMembersCount() > 1)
                                if (Player* leader = sObjectMgr.GetPlayer(g->GetLeaderGuid()))
                                    if (leader != p && leader->GetMapId() == dungeonMap && leader->GetInstanceId() != p->GetInstanceId())
                                    {
                                        sLog.outBasic("Silvermoon: bot %s was alone in its own copy of dungeon map %u, rejoining its party", p->GetName(), dungeonMap);
                                        p->TeleportToHomebind(); // the outside handler brings it back, into the party's copy
                                        return;
                                    }
                    }
                    if (!inside || !inBounds)
                    {
                        // wandered (or was put) outside: back to where it was, at most every 10 seconds
                        static std::map<uint32, time_t> lastPull;
                        if (time(0) - lastPull[guid] < 10)
                            return;
                        lastPull[guid] = time(0);
                        std::array<float, 4> spot = returnSpot();
                        sLog.outBasic("Silvermoon: bot %s was outside dungeon map %u (map %u, %.0f, %.0f), back to (%.0f, %.0f)", p->GetName(), dungeonMap, p->GetMapId(), p->GetPositionX(), p->GetPositionY(), spot[0], spot[1]);
                        if (inside)
                            p->NearTeleportTo(spot[0], spot[1], spot[2], spot[3]);
                        else
                        {
                            rejoinParty(p);
                            p->TeleportTo(dungeonMap, spot[0], spot[1], spot[2], spot[3]);
                        }
                        return;
                    }
                    // heading for a spot outside the dungeon's area (the void): stop
                    {
                        float mx, my, mz;
                        if (p->GetMotionMaster()->GetDestination(mx, my, mz) && (mx < b[0] || mx > b[1] || my < b[2] || my > b[3]))
                        {
                            sLog.outBasic("Silvermoon: bot %s was heading out of dungeon map %u to (%.0f, %.0f), stopped", p->GetName(), dungeonMap, mx, my);
                            p->GetMotionMaster()->Clear();
                            p->StopMoving();
                        }
                    }
                    silvermoonLastGood[guid] = { p->GetPositionX(), p->GetPositionY(), p->GetPositionZ(), float(dungeonMap) };
                    // pets don't start fights in a dungeon: passive while the owner is out of combat
                    // (they ran ahead and pulled before the tank), defensive once it fights
                    if (Pet* pet = p->GetPet())
                        if (pet->AI())
                            pet->AI()->SetReactState(p->IsInCombat() ? REACT_DEFENSIVE : REACT_PASSIVE);
                    if (p->IsInCombat())
                    {
                        // the fight just started: remember where it stood right before it
                        if (silvermoonFighting.insert(guid).second)
                        {
                            auto calm = silvermoonLastCalm.find(guid);
                            if (calm != silvermoonLastCalm.end() && calm->second[3] == float(dungeonMap))
                                silvermoonEngageSpot[guid] = calm->second;
                        }
                    }
                    else
                        silvermoonFighting.erase(guid);
                    if (!p->IsInCombat())
                    {
                        silvermoonLastCalm[guid] = { p->GetPositionX(), p->GetPositionY(), p->GetPositionZ(), float(dungeonMap) };
                        auto& trail = silvermoonCalmTrail[guid];
                        if (trail.empty() || std::abs(trail.back()[0] - p->GetPositionX()) + std::abs(trail.back()[1] - p->GetPositionY()) > 4.0f)
                            trail.push_back({ p->GetPositionX(), p->GetPositionY(), p->GetPositionZ(), float(dungeonMap) });
                        while (trail.size() > 90)
                            trail.pop_front();
                    }
                }

                // (re)apply on commit, and again whenever a reset - e.g. after being revived - put
                // the wandering strategies back. Grinding is off too: bots don't pick fights on their
                // own in a dungeon, the leader pulls (below) and the party fights what comes.
                if (committed.insert(guid).second || pai->HasStrategy("travel", BotState::BOT_STATE_NON_COMBAT) || pai->HasStrategy("grind", BotState::BOT_STATE_NON_COMBAT) || pai->HasStrategy("emote", BotState::BOT_STATE_NON_COMBAT))
                {
                    // no emotes, jumping or combat chatter during a run: downtime is for eating and
                    // drinking only (normal behaviour comes back when the run ends)
                    pai->ChangeStrategy("-travel,-rpg,-tfish,-gather,-explore,-grind,-emote,-rpg jump,-silvermoon brain,+dungeon", BotState::BOT_STATE_NON_COMBAT);
                    pai->ChangeStrategy("+cc,-aoe,-emote,-custom::say", BotState::BOT_STATE_COMBAT);
                    // Roles, the way ".bot co" sets them by hand. Tank: tank spec, and "tank assist"
                    // (it goes for whatever is hitting a party member - the healer first - to take
                    // it back). Healer: healing spec, still helping on the tank's target when free.
                    // Damage: assist the tank's target and watch their threat ("threat" makes them
                    // ease off before they pull a mob off the tank).
                    switch (GetEventValue(guid, "silvermoon_dungeon_role"))
                    {
                    case 1:
                        pai->ChangeStrategy("-arms,-fury,-retribution,-cat,-balance,-dps feral,-dps assist,+tank,+tank assist,-threat", BotState::BOT_STATE_COMBAT);
                        pai->ChangeStrategy("+tank assist", BotState::BOT_STATE_NON_COMBAT);
                        break;
                    case 2:
                        pai->ChangeStrategy("-shadow,-enhancement,-elemental,-retribution,-cat,-balance,+heal,+dps assist,+threat", BotState::BOT_STATE_COMBAT);
                        break;
                    default:
                        pai->ChangeStrategy("+dps assist,+threat", BotState::BOT_STATE_COMBAT);
                        break;
                    }
                    sLog.outBasic("Silvermoon: bot %s committed to dungeon map %u", p->GetName(), dungeonMap);
                }
                if (TravelTarget* t = pai->GetAiObjectContext()->GetValue<TravelTarget*>("travel target")->Get())
                    if (t->GetStatus() != TravelStatus::TRAVEL_STATUS_EXPIRED && t->GetStatus() != TravelStatus::TRAVEL_STATUS_NONE)
                        t->SetStatus(TravelStatus::TRAVEL_STATUS_EXPIRED);
                // Keep two bag slots free during a run so a dropped upgrade (or a won roll) always
                // fits: when fewer are free, the cheapest junk goes - gray items first, then the
                // lowest vendor value. Quest items, bags, gear the bot could equip and trade goods
                // it can use are kept.
                if (checkBoss && !p->IsInCombat())
                {
                    uint32 freeSlots = 0;
                    std::vector<Item*> candidates;
                    auto consider = [&](Item* item)
                    {
                        if (!item)
                        {
                            ++freeSlots;
                            return;
                        }
                        ItemPrototype const* proto = item->GetProto();
                        if (!proto || proto->Class == ITEM_CLASS_QUEST || proto->Class == ITEM_CLASS_CONTAINER || proto->StartQuest)
                            return;
                        ItemUsage usage = pai->GetAiObjectContext()->GetValue<ItemUsage>("item usage", ItemQualifier(item).GetQualifier())->Get();
                        if (usage == ItemUsage::ITEM_USAGE_EQUIP || usage == ItemUsage::ITEM_USAGE_QUEST || usage == ItemUsage::ITEM_USAGE_SKILL ||
                            usage == ItemUsage::ITEM_USAGE_USE || usage == ItemUsage::ITEM_USAGE_AMMO || usage == ItemUsage::ITEM_USAGE_FORCE_NEED)
                            return;
                        candidates.push_back(item);
                    };
                    for (uint8 slot = INVENTORY_SLOT_ITEM_START; slot < INVENTORY_SLOT_ITEM_END; ++slot)
                        consider(p->GetItemByPos(INVENTORY_SLOT_BAG_0, slot));
                    for (uint8 bagSlot = INVENTORY_SLOT_BAG_START; bagSlot < INVENTORY_SLOT_BAG_END; ++bagSlot)
                        if (Bag* bag = (Bag*)p->GetItemByPos(INVENTORY_SLOT_BAG_0, bagSlot))
                            for (uint32 j = 0; j < bag->GetBagSize(); ++j)
                                consider(bag->GetItemByPos(j));
                    if (freeSlots < 3 && !candidates.empty()) // two for loot, one for food and water
                    {
                        std::sort(candidates.begin(), candidates.end(), [](Item* a, Item* b)
                        {
                            uint32 qa = a->GetProto()->Quality, qb = b->GetProto()->Quality;
                            if (qa != qb)
                                return qa < qb;
                            return a->GetProto()->SellPrice * a->GetCount() < b->GetProto()->SellPrice * b->GetCount();
                        });
                        for (uint32 i = 0; i < candidates.size() && freeSlots < 3; ++i, ++freeSlots)
                        {
                            sLog.outBasic("Silvermoon: bot %s makes bag room in the dungeon, destroying %s", p->GetName(), candidates[i]->GetProto()->Name1);
                            p->DestroyItem(candidates[i]->GetBagSlot(), candidates[i]->GetSlot(), true);
                        }
                    }
                    // food and water all through the run: whenever it is below 10 water (mana users) or 5
                    // food - bags were full when the party formed, or it ate and drank them - it buys
                    // more for free (only from a third free slot on, so
                    // two stay free for loot)
                    if (freeSlots >= 3)
                        SilvermoonStockUp(p);
                }
                // open doors in the party's way
                {
                    std::list<GameObject*> doors;
                    SilvermoonDoorCheck doorCheck(p, 30.0f);
                    MaNGOS::GameObjectListSearcher<SilvermoonDoorCheck> doorSearcher(doors, doorCheck);
                    Cell::VisitGridObjects(p, doorSearcher, 30.0f);
                    for (GameObject* door : doors)
                    {
                        sLog.outBasic("Silvermoon: opening %s for bot party in map %u", door->GetGOInfo()->name, dungeonMap);
                        door->UseDoorOrButton(0, false);
                    }
                }
                // Point-to-point route: the party leader walks (navmesh pathing) to the spawn point of
                // the next boss in dungeon order that is not done yet, whenever it is out of combat.
                // Spawn points come from the world database, so this works even when that part of
                // the dungeon is not loaded yet. A boss counts as done once the leader stands at its
                // spawn and it is not there alive. No progress for 3 minutes: moved up to the spot.
                if (checkBoss && p->GetGroup() && !p->GetGroup()->IsLeader(p->GetObjectGuid()) && GetEventValue(guid, "silvermoon_dungeon_role") == 1 &&
                    p->IsAlive() && !p->IsInCombat())
                {
                    // the tank leads (and pulls); leadership moved when a leader left or relogged
                    sLog.outBasic("Silvermoon: bot %s takes the lead of its dungeon party again", p->GetName());
                    p->GetGroup()->ChangeLeader(p->GetObjectGuid());
                }
                if (p->IsAlive() && !p->IsInCombat() && p->GetGroup() && p->GetGroup()->IsLeader(p->GetObjectGuid()))
                {
                    static std::map<uint32, std::pair<float, uint32>> progress;        // leader -> (best distance, stuck checks)
                    static std::map<uint32, std::set<uint32>> bossesDone;              // instance -> boss entries done
                    static std::map<uint32, std::unique_ptr<WorldLocation>> spawnOf;   // boss entry -> spawn point
                    std::set<uint32>& done = bossesDone[p->GetInstanceId()];
                    for (uint32 entry : d->bosses)
                    {
                        if (done.count(entry))
                            continue;
                        if (!spawnOf.count(entry))
                        {
                            spawnOf[entry].reset();
                            if (auto result = WorldDatabase.PQuery("SELECT `position_x`, `position_y`, `position_z` FROM `creature` WHERE `id` = '%u' AND `map` = '%u' LIMIT 1", entry, dungeonMap))
                            {
                                Field* f = result->Fetch();
                                spawnOf[entry].reset(new WorldLocation(dungeonMap, f[0].GetFloat(), f[1].GetFloat(), f[2].GetFloat(), 0.0f));
                            }
                        }
                        WorldLocation* spot = spawnOf[entry].get();
                        if (!spot)
                        {
                            done.insert(entry); // no fixed spawn (summoned boss): skip it
                            continue;
                        }
                        float dist = p->GetDistance(spot->coord_x, spot->coord_y, spot->coord_z);
                        if (dist < 50.0f)
                        {
                            std::list<Creature*> found;
                            MaNGOS::AllCreaturesOfEntryInRangeCheck bossCheck(p, entry, 80.0f);
                            MaNGOS::CreatureListSearcher<MaNGOS::AllCreaturesOfEntryInRangeCheck> bossSearcher(found, bossCheck);
                            Cell::VisitGridObjects(p, bossSearcher, 80.0f);
                            bool alive = false;
                            for (Creature* c : found)
                                if (c->IsAlive())
                                    alive = true;
                            if (!alive)
                            {
                                done.insert(entry);
                                sLog.outBasic("Silvermoon: dungeon map %u instance %u: boss %u done", dungeonMap, p->GetInstanceId(), entry);
                                continue;
                            }
                        }
                        auto& prog = progress[guid];
                        if (prog.first == 0.0f || dist < prog.first - 5.0f)
                            prog = std::make_pair(dist, 0u);
                        else
                            ++prog.second;
                        if (prog.second >= 90 && dist > 30.0f) // about 3 minutes without progress
                        {
                            sLog.outBasic("Silvermoon: bot %s stuck on the way to boss %u, moving it closer", p->GetName(), entry);
                            p->NearTeleportTo(spot->coord_x, spot->coord_y, spot->coord_z, p->GetOrientation());
                            prog = std::make_pair(0.0f, 0u);
                        }
                        else if (dist > 15.0f)
                        {
                            // Pull, don't charge. The leader waits while anyone in the party is dead,
                            // fighting, hurt (under 70% health), low on mana (under 60%) or lagging
                            // behind. When ready, the nearest hostile mob within 40 yards (in line of
                            // sight) is pulled back to the party - its pack comes with it - instead of
                            // the party running into the room and waking several packs at once.
                            // Something is already fighting a party member or a pet (a pet ran ahead, a
                            // patrol wandered in) while the tank stands idle: the tank takes it - the mob
                            // turns on the tank, like a taunt - so the whole party joins in instead of
                            // standing around waiting.
                            {
                                Unit* loose = nullptr;
                                for (GroupReference* ref = p->GetGroup()->GetFirstMember(); ref && !loose; ref = ref->next())
                                {
                                    Player* m = ref->getSource();
                                    if (!m || m == p || m->GetMapId() != p->GetMapId())
                                        continue;
                                    for (Unit* who : { (Unit*)m, (Unit*)m->GetPet() })
                                        if (who && !loose)
                                            for (Unit* u : who->getAttackers())
                                                if (u && u->IsAlive() && u->GetTypeId() == TYPEID_UNIT && p->GetDistance(u) < 60.0f)
                                                {
                                                    loose = u;
                                                    break;
                                                }
                                }
                                if (loose && loose->AI())
                                {
                                    loose->AI()->AttackStart(p);
                                    sLog.outBasic("Silvermoon: bot %s takes %s off the party on dungeon map %u", p->GetName(), loose->GetName(), dungeonMap);
                                    prog = std::make_pair(0.0f, 0u);
                                    break;
                                }
                            }
                            bool ready = true;
                            for (GroupReference* ref = p->GetGroup()->GetFirstMember(); ref; ref = ref->next())
                            {
                                Player* m = ref->getSource();
                                if (!m || m == p || m->GetMapId() != p->GetMapId())
                                    continue;
                                // a living, calm member far away in the same copy (revived elsewhere, or
                                // stuck) is brought to the leader instead of the leader waiting forever
                                if (m->IsAlive() && !m->IsInCombat() && m->GetMap() == p->GetMap() && m->GetDistance(p) > 45.0f && !m->IsBeingTeleported())
                                {
                                    sLog.outBasic("Silvermoon: bot %s was %.0f yards from its party leader %s, brought over", m->GetName(), m->GetDistance(p), p->GetName());
                                    m->NearTeleportTo(p->GetPositionX(), p->GetPositionY(), p->GetPositionZ(), p->GetOrientation());
                                }
                                if (!m->IsAlive() || m->IsInCombat() || m->GetHealthPercent() < 60.0f || m->GetDistance(p) > 45.0f ||
                                    (m->GetPowerType() == POWER_MANA && m->GetMaxPower(POWER_MANA) > 0 && m->GetPower(POWER_MANA) * 100 < m->GetMaxPower(POWER_MANA) * 45))
                                    ready = false;
                            }
                            if (p->GetHealthPercent() < 60.0f || (p->GetPowerType() == POWER_MANA && p->GetMaxPower(POWER_MANA) > 0 && p->GetPower(POWER_MANA) * 100 < p->GetMaxPower(POWER_MANA) * 45))
                                ready = false;
                            if (!ready)
                            {
                                if (p->GetMotionMaster()->GetCurrentMovementGeneratorType() == POINT_MOTION_TYPE)
                                {
                                    p->GetMotionMaster()->Clear();
                                    p->StopMoving();
                                }
                                prog = std::make_pair(0.0f, 0u); // waiting is not being stuck
                                break;
                            }
                            Creature* pull = nullptr;
                            {
                                std::list<Unit*> near;
                                // Silvermoon patch (refined): 25 yards at most (a mob across the lava 40
                                // yards away coming for the party looked like aggro from nowhere), on
                                // about the same level, and with a walkable path no longer than 1.5x the
                                // straight line - not across a chasm or lava.
                                MaNGOS::AnyUnfriendlyUnitInObjectRangeCheck nearCheck(p, 25.0f);
                                MaNGOS::UnitListSearcher<MaNGOS::AnyUnfriendlyUnitInObjectRangeCheck> nearSearcher(near, nearCheck);
                                Cell::VisitAllObjects(p, nearSearcher, 25.0f);
                                float best = 26.0f;
                                for (Unit* u : near)
                                {
                                    if (u->GetTypeId() != TYPEID_UNIT || !u->IsAlive() || u->IsInCombat() || ((Creature*)u)->IsPet() || ((Creature*)u)->IsTotem())
                                        continue;
                                    if (!u->CanAttackOnSight(p) || !p->IsWithinLOSInMap(u) || std::abs(u->GetPositionZ() - p->GetPositionZ()) > 6.0f)
                                        continue;
                                    float dd = p->GetDistance(u);
                                    if (dd >= best)
                                        continue;
                                    {
                                        PathFinder path(u);
                                        path.calculate(p->GetPositionX(), p->GetPositionY(), p->GetPositionZ(), false);
                                        if ((path.getPathType() & (PATHFIND_NOPATH | PATHFIND_INCOMPLETE)) != 0)
                                            continue;
                                        float length = 0.0f;
                                        PointsArray const& points = path.getPath();
                                        for (size_t i = 1; i < points.size(); ++i)
                                            length += (points[i] - points[i - 1]).length();
                                        if (length > dd * 1.5f + 3.0f)
                                            continue;
                                    }
                                    if (dd < best)
                                    {
                                        best = dd;
                                        pull = (Creature*)u;
                                    }
                                }
                            }
                            if (pull && pull->AI())
                            {
                                if (p->GetMotionMaster()->GetCurrentMovementGeneratorType() == POINT_MOTION_TYPE)
                                {
                                    p->GetMotionMaster()->Clear();
                                    p->StopMoving();
                                }
                                p->SetFacingToObject(pull);
                                pull->AI()->AttackStart(p);
                                sLog.outBasic("Silvermoon: bot %s pulls %s (%.0f yards) on dungeon map %u", p->GetName(), pull->GetName(), p->GetDistance(pull), dungeonMap);
                                prog = std::make_pair(0.0f, 0u);
                                break;
                            }
                            if (p->GetMotionMaster()->GetCurrentMovementGeneratorType() != POINT_MOTION_TYPE)
                            {
                                // no complete walking path to the boss (the Deadmines ship, a ledge):
                                // the leader is moved up to it instead of wandering up the nearest hill,
                                // and the party is gathered to the leader by the check above
                                PathFinder path(p);
                                path.calculate(spot->coord_x, spot->coord_y, spot->coord_z, false);
                                if ((path.getPathType() & (PATHFIND_NOPATH | PATHFIND_INCOMPLETE)) != 0 && dist > 30.0f)
                                {
                                    sLog.outBasic("Silvermoon: bot %s has no walking path to boss %u on dungeon map %u, moving it there", p->GetName(), entry, dungeonMap);
                                    // 1.8.3 (S: "SFK runs not making it past Fenrus"; Fenrus and his Lupine Horrors killed
                                    // 234 bots in 6 hours): not onto the boss - that pulled him and everything around him
                                    // at once. 30 yards short, on the bot's side, in sight of the boss; then the pull rule
                                    // above starts the fight
                                    float tx = spot->coord_x, ty = spot->coord_y, tz = spot->coord_z;
                                    float dx = p->GetPositionX() - spot->coord_x, dy = p->GetPositionY() - spot->coord_y;
                                    float len = std::sqrt(dx * dx + dy * dy);
                                    if (len > 1.0f)
                                        for (float back : { 30.0f, 25.0f, 20.0f, 15.0f })
                                        {
                                            float x = spot->coord_x + dx / len * back, y = spot->coord_y + dy / len * back;
                                            float z = p->GetMap()->GetHeight(x, y, spot->coord_z + 10.0f);
                                            if (z > INVALID_HEIGHT + 1.0f && std::fabs(z - spot->coord_z) < 12.0f &&
                                                p->GetMap()->IsInLineOfSight(x, y, z + 2.0f, spot->coord_x, spot->coord_y, spot->coord_z + 2.0f, true))
                                            {
                                                tx = x; ty = y; tz = z;
                                                break;
                                            }
                                        }
                                    p->NearTeleportTo(tx, ty, tz, p->GetOrientation());
                                    prog = std::make_pair(0.0f, 0u);
                                }
                                else
                                    p->GetMotionMaster()->MovePoint(0, spot->coord_x, spot->coord_y, spot->coord_z, FORCED_MOVEMENT_RUN);
                            }
                        }
                        break;
                    }
                    if (done.count(d->finalBoss))
                        finishedMaps.insert(p->GetInstanceId());
                }
                if (checkBoss && !finishedMaps.count(p->GetInstanceId()))
                {
                    std::list<Creature*> bosses;
                    MaNGOS::AllCreaturesOfEntryInRangeCheck check(p, d->finalBoss, 2000.0f);
                    MaNGOS::CreatureListSearcher<MaNGOS::AllCreaturesOfEntryInRangeCheck> searcher(bosses, check);
                    Cell::VisitGridObjects(p, searcher, 2000.0f);
                    for (Creature* boss : bosses)
                        if (!boss->IsAlive())
                            finishedMaps.insert(p->GetInstanceId());
                }
            });
            // Keep each dungeon party together: every 20 seconds, committed bots in the same copy
            // of a dungeon that are not in one group (after a relog, a restart or a bot leaving)
            // are put back into the group most of them are in (or a new one).
            if (checkBoss)
            {
                std::map<uint32, std::vector<Player*>> byInstance;
                ForEachPlayerbot([&](Player* p)
                {
                    if (p && p->IsInWorld() && !p->IsBeingTeleported() && committed.count(p->GetGUIDLow()) && p->GetMapId() == GetEventValue(p->GetGUIDLow(), "silvermoon_dungeon"))
                        byInstance[p->GetInstanceId()].push_back(p);
                });
                for (auto& [instance, members] : byInstance)
                {
                    if (members.size() < 2)
                        continue;
                    std::map<Group*, uint32> counts;
                    for (Player* p : members)
                        if (Group* g = p->GetGroup())
                            if (!g->IsRaidGroup())
                                ++counts[g];
                    Group* target = nullptr;
                    uint32 best = 0;
                    for (auto const& [g, n] : counts)
                        if (n > best)
                        {
                            best = n;
                            target = g;
                        }
                    if (target && best == members.size())
                        continue;
                    if (!target)
                    {
                        Player* leader = members.front();
                        if (Group* old = leader->GetGroup())
                            old->RemoveMember(leader->GetObjectGuid(), 0);
                        target = new Group;
                        if (!target->Create(leader->GetObjectGuid(), leader->GetName()))
                        {
                            delete target;
                            continue;
                        }
                        sObjectMgr.AddGroup(target);
                    }
                    for (Player* p : members)
                    {
                        if (p->GetGroup() == target || target->IsFull())
                            continue;
                        if (Group* old = p->GetGroup())
                            old->RemoveMember(p->GetObjectGuid(), 0);
                        if (target->AddMember(p->GetObjectGuid(), p->GetName()))
                            sLog.outBasic("Silvermoon: bot %s rejoined its dungeon party on map %u", p->GetName(), p->GetMapId());
                    }
                }
            }
            if (!finishedMaps.empty())
            {
                ForEachPlayerbot([&](Player* p)
                {
                    if (p && p->IsInWorld() && committed.count(p->GetGUIDLow()) && finishedMaps.count(p->GetInstanceId()))
                    {
                        sLog.outBasic("Silvermoon: bot %s cleared dungeon map %u", p->GetName(), p->GetMapId());
                        SetEventValue(p->GetGUIDLow(), "silvermoon_dungeon", 0, 0);
                        committed.erase(p->GetGUIDLow());
                        toRelease.push_back(p);
                    }
                });
            }
            for (Player* p : toRelease)
            {
                p->GetPlayerbotAI()->ResetStrategies();
                if (Group* group = p->GetGroup())
                    if (group->IsLeader(p->GetObjectGuid()))
                        group->Disband(true);
                sLog.outBasic("Silvermoon: bot %s finished its dungeon run", p->GetName());
            }
        }
    }

    // Silvermoon patch: keep spectating GMs next to their target, once a second.
    {
        static uint32 silvermoonSpectateTimer = 0;
        silvermoonSpectateTimer += elapsed;
        if (silvermoonSpectateTimer >= 1000 && !g_silvermoonSpectate.empty())
        {
            silvermoonSpectateTimer = 0;
            for (auto it = g_silvermoonSpectate.begin(); it != g_silvermoonSpectate.end();)
            {
                Player* gm = sObjectMgr.GetPlayer(it->first);
                Player* target = sObjectMgr.GetPlayer(it->second);
                if (!gm || !target || !gm->IsInWorld())
                {
                    it = g_silvermoonSpectate.erase(it);
                    continue;
                }
                // Rate limit: after any jump, give the client 6 seconds to load the area (jumping
                // every second while it was still loading left the GM in the void or disconnected).
                // A failed dungeon join is retried at most every 30 seconds, 3 times.
                static std::map<ObjectGuid, time_t> lastJump;
                static std::map<ObjectGuid, uint32> dungeonTries;
                time_t nowJump = time(nullptr);
                bool sameInstance = gm->GetMap() == target->GetMap();
                if (sameInstance)
                    dungeonTries.erase(it->first);
                // A spectated bot that died in a dungeon: stay where it fell (by its corpse) until
                // it is revived, instead of following its ghost out to the graveyard and back in.
                if (!target->IsAlive() && gm->GetMap() && gm->GetMap()->IsDungeon() &&
                    (target->GetMapId() != gm->GetMapId() || target->GetMap() == gm->GetMap()))
                {
                    ++it;
                    continue;
                }
                if (target->IsInWorld() && !target->IsBeingTeleported() && !gm->IsBeingTeleported() &&
                    nowJump - lastJump[it->first] >= 6 &&
                    (gm->GetMapId() != target->GetMapId() || gm->GetDistance(target) > 25.0f))
                {
                    lastJump[it->first] = nowJump;
                    // (no unbinding first: running ".instance unbind" while standing in an
                    // instance threw the GM out to their graveyard)
                    if (target->GetMap() && target->GetMap()->Instanceable() && gm->GetMap() != target->GetMap())
                    {
                        // dungeons: a plain teleport would open the GM's own copy of the
                        // instance; .appear joins the target's instance instead
                        uint32& tries = dungeonTries[it->first];
                        if (tries >= 3)
                        {
                            ChatHandler(gm->GetSession()).SendSysMessage("Spectate: could not join that dungeon copy after 3 tries; stopping. Try .appear by hand.");
                            dungeonTries.erase(it->first);
                            it = g_silvermoonSpectate.erase(it);
                            continue;
                        }
                        ++tries;
                        lastJump[it->first] = nowJump + 24; // next dungeon attempt in 30 seconds at the earliest
                        // bind the GM to the target's own copy of the dungeon, then teleport to the
                        // target's position in it (".appear" could leave the GM at a stale spot
                        // outside the dungeon's geometry)
                        if (target->GetMap()->IsDungeon())
                        {
                            DungeonMap* dungeon = (DungeonMap*)target->GetMap();
                            gm->UnbindInstance(target->GetMapId());
                            gm->BindToInstance(dungeon->GetPersistanceState(), false);
                        }
                        float o = target->GetOrientation();
                        gm->TeleportTo(target->GetMapId(), target->GetPositionX() - 4.0f * cos(o),
                            target->GetPositionY() - 4.0f * sin(o), target->GetPositionZ() + 2.0f, o);
                    }
                    else
                    {
                        float o = target->GetOrientation();
                        gm->TeleportTo(target->GetMapId(), target->GetPositionX() - 8.0f * cos(o),
                            target->GetPositionY() - 8.0f * sin(o), target->GetPositionZ() + 3.0f, o);
                    }
                }
                ++it;
            }
        }
    }

    // Silvermoon patch: bots only answer a group invite from their out-of-combat
    // strategy, and an invite that arrives mid-fight can be lost. The invite then
    // hangs, and inviting again says "already in a group". Accept any invite from a
    // real player that has been pending for a few seconds.
    {
        static time_t silvermoonLastInviteCheck = 0;
        static std::map<uint32, time_t> silvermoonInviteSeen;
        time_t nowTime = time(nullptr);
        if (nowTime - silvermoonLastInviteCheck >= 2)
        {
            silvermoonLastInviteCheck = nowTime;
            std::set<uint32> pending;
            ForEachPlayerbot([&](Player* p)
            {
                if (!p || !p->IsInWorld() || !p->GetPlayerbotAI())
                    return;
                Group* invite = p->GetGroupInvite();
                if (!invite)
                    return;
                Player* inviter = sObjectMgr.GetPlayer(invite->GetLeaderGuid());
                if (!inviter || (inviter->GetPlayerbotAI() && !inviter->GetPlayerbotAI()->IsRealPlayer()))
                    return;
                uint32 guid = p->GetGUIDLow();
                pending.insert(guid);
                auto seen = silvermoonInviteSeen.find(guid);
                if (seen == silvermoonInviteSeen.end())
                {
                    silvermoonInviteSeen[guid] = nowTime;
                    return;
                }
                if (nowTime < seen->second + 3)
                    return;
                sLog.outBasic("Silvermoon: bot %s left %s's group invite unanswered, accepting it", p->GetName(), inviter->GetName());
                p->GetPlayerbotAI()->DoSpecificAction("accept invitation", Event(), true);
                if (p->GetGroupInvite())
                    seen->second = nowTime + 20; // still pending (refused?), try again later
            });
            // Same for guild invites: accept one from a guild with a real player online
            // once it has been pending a few seconds; drop any other invite left
            // hanging for over a minute so it can't block new ones.
            ForEachPlayerbot([&](Player* p)
            {
                if (!p || !p->IsInWorld() || !p->GetPlayerbotAI())
                    return;
                uint32 guildId = p->GetGuildIdInvited();
                if (!guildId)
                    return;
                uint32 key = p->GetGUIDLow() | 0x80000000;
                pending.insert(key);
                auto seen = silvermoonInviteSeen.find(key);
                if (seen == silvermoonInviteSeen.end())
                {
                    silvermoonInviteSeen[key] = nowTime;
                    return;
                }
                bool realPlayerGuild = false;
                for (auto& i : GetPlayers())
                    if (i.second && i.second->IsInWorld() && i.second->GetGuildId() == guildId)
                        realPlayerGuild = true;
                WorldPacket empty;
                if (realPlayerGuild && !p->GetGuildId() && nowTime >= seen->second + 3)
                {
                    sLog.outBasic("Silvermoon: bot %s left a guild invite unanswered, accepting it", p->GetName());
                    p->GetSession()->HandleGuildAcceptOpcode(empty);
                }
                else if (nowTime >= seen->second + 60)
                {
                    sLog.outBasic("Silvermoon: bot %s left a guild invite unanswered for a minute, declining it", p->GetName());
                    p->GetSession()->HandleGuildDeclineOpcode(empty);
                }
            });
            // Trades: when a real player has accepted and the bot has not answered for a
            // few seconds, run the bot's normal trade logic again (it still checks
            // prices and may refuse). Quest shares: clear a share left pending, which
            // otherwise makes every later share fail with "<bot> is busy".
            ForEachPlayerbot([&](Player* p)
            {
                if (!p || !p->IsInWorld() || !p->GetPlayerbotAI())
                    return;
                Player* trader = p->GetTrader();
                if (trader && p->GetTradeData() && trader->GetTradeData() && trader->GetTradeData()->IsAccepted() &&
                    !p->GetTradeData()->IsAccepted() && (!trader->GetPlayerbotAI() || trader->GetPlayerbotAI()->IsRealPlayer()))
                {
                    uint32 key = p->GetGUIDLow() | 0x40000000;
                    pending.insert(key);
                    auto seen = silvermoonInviteSeen.find(key);
                    if (seen == silvermoonInviteSeen.end())
                        silvermoonInviteSeen[key] = nowTime;
                    else if (nowTime >= seen->second + 4)
                    {
                        sLog.outBasic("Silvermoon: bot %s left %s's trade unanswered, answering it", p->GetName(), trader->GetName());
                        WorldPacket status(SMSG_TRADE_STATUS, 4);
                        status << uint32(TRADE_STATUS_TRADE_ACCEPT);
                        Event tradeEvent("trade status", status, trader);
                        p->GetPlayerbotAI()->DoSpecificAction("accept trade", tradeEvent, true);
                        seen->second = nowTime + 15;
                    }
                }
                if (!p->GetDividerGuid().IsEmpty())
                {
                    uint32 key = p->GetGUIDLow() | 0x20000000;
                    pending.insert(key);
                    auto seen = silvermoonInviteSeen.find(key);
                    if (seen == silvermoonInviteSeen.end())
                        silvermoonInviteSeen[key] = nowTime;
                    else if (nowTime >= seen->second + 8)
                    {
                        sLog.outBasic("Silvermoon: bot %s left a quest share pending, clearing it", p->GetName());
                        p->SetDividerGuid(ObjectGuid());
                    }
                }
            });
            for (auto it = silvermoonInviteSeen.begin(); it != silvermoonInviteSeen.end();)
            {
                if (pending.count(it->first))
                    ++it;
                else
                    it = silvermoonInviteSeen.erase(it);
            }
        }
    }

    {
        static time_t silvermoonLastGuildCount = 0;
        time_t nowTime = time(nullptr);
        if (nowTime - silvermoonLastGuildCount >= 60)
        {
            silvermoonLastGuildCount = nowTime;
            std::set<uint32> allianceGuilds, hordeGuilds;
            auto countGuild = [&](Player* p)
            {
                if (p && p->IsInWorld() && p->GetGuildId())
                    (p->GetTeam() == ALLIANCE ? allianceGuilds : hordeGuilds).insert(p->GetGuildId());
            };
            ForEachPlayerbot(countGuild);
            for (auto i : GetPlayers())
                countGuild(i.second);

            std::vector<uint32> allianceLevels, hordeLevels;
            ForEachPlayerbot([&](Player* p)
            {
                if (p && p->IsInWorld() && IsRandomBot(p))
                    (p->GetTeam() == ALLIANCE ? allianceLevels : hordeLevels).push_back(p->GetLevel());
            });
            auto topLevel = [](std::vector<uint32>& levels) -> uint32
            {
                if (levels.empty())
                    return 255;
                std::sort(levels.begin(), levels.end(), std::greater<uint32>());
                return std::max(uint32(6), levels[std::min<size_t>(9, levels.size() - 1)]);
            };
            g_silvermoonTopLevel[0] = topLevel(allianceLevels);
            g_silvermoonTopLevel[1] = topLevel(hordeLevels);

            // Silvermoon patch: pick and log in the priority bots (see g_silvermoonPriorityBots)
            {
                static time_t lastPriority = 0;
                if (nowTime - lastPriority >= 600)
                {
                    lastPriority = nowTime;
                    std::map<std::pair<bool, uint32>, std::pair<uint32, uint32>> best; // (alliance, class) -> (level, guid)
                    if (auto result = CharacterDatabase.Query("SELECT `guid`, `account`, `race`, `class`, `level` FROM `characters`"))
                    {
                        do
                        {
                            Field* f = result->Fetch();
                            uint32 guid = f[0].GetUInt32(), account = f[1].GetUInt32();
                            uint32 race = f[2].GetUInt32(), cls = f[3].GetUInt32(), level = f[4].GetUInt32();
                            if (!sPlayerbotAIConfig.IsInRandomAccountList(account))
                                continue;
                            auto& slot = best[std::make_pair(IsAlliance(race), cls)];
                            if (level > slot.first)
                                slot = std::make_pair(level, guid);
                        } while (result->NextRow());
                    }
                    g_silvermoonPriorityBots.clear();
                    for (auto& entry : best)
                        if (entry.second.second)
                            g_silvermoonPriorityBots.insert(entry.second.second);
                }
                if (!players.empty() || !sPlayerbotAIConfig.randomBotLoginWithPlayer)
                {
                    for (uint32 guid : g_silvermoonPriorityBots)
                    {
                        if (GetPlayerBot(guid) || GetEventValue(guid, "login"))
                            continue;
                        sLog.outBasic("Silvermoon: logging in priority bot #%u (top of its class)", guid);
                        SetEventValue(guid, "add", 1, urand(sPlayerbotAIConfig.minRandomBotInWorldTime, sPlayerbotAIConfig.maxRandomBotInWorldTime));
                        SetEventValue(guid, "logout", 0, 0);
                        if (std::find(currentBots.begin(), currentBots.end(), guid) == currentBots.end())
                            currentBots.push_back(guid);
                        AddPlayerBot(guid, 0);
                        SetEventValue(guid, "login", 1, -1);
                    }
                }
            }

            // Silvermoon patch: most bots never paid a trainer (they are nearly broke), so
            // they fought with level 1 abilities. Once per bot per server run, teach it
            // every class spell for its level and spend its talent points. New levels are
            // covered by AiPlayerbot.AutoLearnTrainerSpells = 1. 40 bots a minute at most.
            {
                static std::set<uint32> silvermoonSpellsDone;
                uint32 budget = 40;
                ForEachPlayerbot([&](Player* p)
                {
                    if (!budget || !p || !p->IsInWorld() || !IsRandomBot(p) || p->IsInCombat() || !p->GetPlayerbotAI())
                        return;
                    if (!silvermoonSpellsDone.insert(p->GetGUIDLow()).second)
                        return;
                    --budget;
                    // Free spell catch-up is off again (S, 2026-11-15): bots pay trainers like
                    // players do. Set to true to re-enable the one-time catch-up.
                    static const bool silvermoonFreeSpells = false;
                    if (silvermoonFreeSpells)
                    {
                        p->learnDefaultSpells();
                        p->learnClassLevelSpells(true);
                    }

                    // Every spell the bot's class trainers teach up to its level (Dual Wield,
                    // weapon skills, new ranks, ...), taught directly. The list of trainer
                    // spells per class is built once.
                    static std::map<uint8, std::vector<std::pair<uint32, uint32>>> classTrainerSpells;
                    std::vector<std::pair<uint32, uint32>>& trainerList = classTrainerSpells[p->getClass()];
                    if (trainerList.empty())
                    {
                        for (uint32 id = 0; id < sCreatureStorage.GetMaxEntry(); ++id)
                        {
                            CreatureInfo const* co = sCreatureStorage.LookupEntry<CreatureInfo>(id);
                            if (!co || co->TrainerType != TRAINER_TYPE_CLASS || co->TrainerClass != p->getClass())
                                continue;
                            uint32 trainerId = co->TrainerTemplateId ? co->TrainerTemplateId : co->Entry;
                            TrainerSpellData const* trainerSpells = sObjectMgr.GetNpcTrainerTemplateSpells(trainerId);
                            if (!trainerSpells)
                                trainerSpells = sObjectMgr.GetNpcTrainerSpells(trainerId);
                            if (!trainerSpells)
                                continue;
                            for (auto const& itr : trainerSpells->spellList)
                            {
                                TrainerSpell const& tSpell = itr.second;
                                SpellEntry const* teach = sServerFacade.LookupSpellInfo(tSpell.spell);
                                if (!teach)
                                    continue;
                                for (int j = 0; j < 3; ++j)
                                    if (teach->Effect[j] == SPELL_EFFECT_LEARN_SPELL && teach->EffectTriggerSpell[j])
                                        trainerList.push_back(std::make_pair(tSpell.reqLevel, teach->EffectTriggerSpell[j]));
                            }
                        }
                        if (trainerList.empty())
                            trainerList.push_back(std::make_pair(255u, 0u));
                    }
                    uint32 learned = 0;
                    for (auto const& entry : trainerList)
                    {
                        if (silvermoonFreeSpells && entry.second && entry.first <= p->GetLevel() && !p->HasSpell(entry.second))
                        {
                            p->learnSpell(entry.second, false);
                            ++learned;
                        }
                    }

                    // a one-time gear upgrade with white (common) items only: slots are only
                    // replaced when the white item is better than what the bot wears
                    uint32 before[EQUIPMENT_SLOT_END];
                    for (uint8 slot = 0; slot < EQUIPMENT_SLOT_END; ++slot)
                    {
                        Item* item = p->GetItemByPos(INVENTORY_SLOT_BAG_0, slot);
                        before[slot] = item ? item->GetEntry() : 0;
                    }
                    SilvermoonVendorGear(p);
                    uint32 changed = 0;
                    for (uint8 slot = 0; slot < EQUIPMENT_SLOT_END; ++slot)
                    {
                        Item* item = p->GetItemByPos(INVENTORY_SLOT_BAG_0, slot);
                        if ((item ? item->GetEntry() : 0) != before[slot])
                            ++changed;
                    }
                    p->GetPlayerbotAI()->DoSpecificAction("auto talents", Event(), true);
                    sLog.outBasic("Silvermoon: backfill %s (level %u): learned %u trainer spells, %u gear slots upgraded",
                        p->GetName(), p->GetLevel(), learned, changed);
                    p->SaveToDB();
                });
            }

            // Silvermoon patch: break up all-bot raid groups out in the open world (left
            // over from before the 5-member cap): they get almost no XP or quest credit.
            {
                std::vector<Group*> toDisband;
                ForEachPlayerbot([&](Player* p)
                {
                    Group* group = p ? p->GetGroup() : nullptr;
                    if (!group || !group->IsRaidGroup() || group->GetLeaderGuid() != p->GetObjectGuid() || !IsRandomBot(p))
                        return;
                    if (p->InBattleGround() || (p->GetMap() && p->GetMap()->IsRaid()))
                        return;
                    for (GroupReference* ref = group->GetFirstMember(); ref; ref = ref->next())
                    {
                        Player* member = ref->getSource();
                        if (member && (!member->GetPlayerbotAI() || member->GetPlayerbotAI()->IsRealPlayer()))
                            return;
                    }
                    toDisband.push_back(group);
                });
                for (Group* group : toDisband)
                {
                    sLog.outBasic("Silvermoon: disbanding an all-bot open-world raid group of %u", group->GetMembersCount());
                    group->Disband(true);
                }
            }

            // Silvermoon patch: bots found guilds directly, without a charter, for a flat 10
            // silver. Every 10 minutes each guildless random bot of level 10+ may decide to
            // found one; the chance grows with level, is higher when its faction has few guilds
            // online, and triples for bots whose diary says they want a guild (the website
            // records those in silvermoon_guild_wish).
            {
                static time_t lastFounding = 0;
                if (nowTime - lastFounding >= 600)
                {
                    lastFounding = nowTime;
                    std::set<uint32> wishes;
                    if (auto result = CharacterDatabase.Query("SELECT `guid` FROM `silvermoon_guild_wish`"))
                    {
                        do
                            wishes.insert(result->Fetch()[0].GetUInt32());
                        while (result->NextRow());
                    }
                    // Recruiting first. The leader of a young guild (fewer than 10 members) takes in
                    // up to two guildless random bots of its faction that are in the same zone, every
                    // 10 minutes. (The bots' own invite logic refuses guilds much smaller than a bot
                    // likes, so a freshly founded one-member guild never grew.)
                    uint32 youngGuilds[2] = { 0, 0 }; // per faction: guilds still under 10 members
                    {
                        std::set<uint32> seenGuilds;
                        std::vector<Player*> leaders;
                        ForEachPlayerbot([&](Player* p)
                        {
                            if (!p || !p->IsInWorld() || !p->GetGuildId())
                                return;
                            Guild* guild = sGuildMgr.GetGuildById(p->GetGuildId());
                            if (!guild || guild->GetMemberSize() >= 10)
                                return;
                            if (seenGuilds.insert(p->GetGuildId()).second)
                                ++youngGuilds[p->GetTeam() == ALLIANCE ? 0 : 1];
                            if (guild->GetLeaderGuid() == p->GetObjectGuid() && IsRandomBot(p))
                                leaders.push_back(p);
                        });
                        for (Player* leader : leaders)
                        {
                            Guild* guild = sGuildMgr.GetGuildById(leader->GetGuildId());
                            if (!guild)
                                continue;
                            uint32 taken = 0;
                            ForEachPlayerbot([&](Player* q)
                            {
                                if (taken >= 2 || guild->GetMemberSize() >= 10 || !q || q == leader || !q->IsInWorld() || !IsRandomBot(q) ||
                                    q->GetGuildId() || q->GetGuildIdInvited() || q->GetLevel() < 5 || q->GetTeam() != leader->GetTeam() ||
                                    q->GetMapId() != leader->GetMapId() || q->GetZoneId() != leader->GetZoneId() ||
                                    !q->GetPlayerbotAI() || q->GetPlayerbotAI()->HasRealPlayerMaster() ||
                                    q->GetPlayerbotAI()->GetGuilderType() == GuilderType::SOLO)
                                    return;
                                if (guild->AddMember(q->GetObjectGuid(), guild->GetLowestRank()))
                                {
                                    ++taken;
                                    sLog.outBasic("Silvermoon: bot %s joined the guild <%s> of %s (%u members)", q->GetName(), guild->GetName().c_str(), leader->GetName(), guild->GetMemberSize());
                                }
                            });
                        }
                    }
                    // Founding: none while the faction already has 3 or more young guilds still
                    // looking for members, and at most one new guild per faction per round.
                    std::vector<Player*> founders;
                    uint32 foundersOf[2] = { 0, 0 };
                    ForEachPlayerbot([&](Player* p)
                    {
                        if (p && (youngGuilds[p->GetTeam() == ALLIANCE ? 0 : 1] >= 3 || foundersOf[p->GetTeam() == ALLIANCE ? 0 : 1] >= 1))
                            return;
                        if (!p || !p->IsInWorld() || !IsRandomBot(p) || p->GetGuildId() || p->GetGuildIdInvited() ||
                            p->GetLevel() < 10 || p->GetMoney() < 1000 || !p->GetPlayerbotAI() || p->GetPlayerbotAI()->HasRealPlayerMaster())
                            return;
                        // per-check chance in tenths of a percent: 0.5% at 10-14, 1% at 15-19,
                        // 2% at 20-29, 3% at 30+
                        uint32 chance = p->GetLevel() >= 30 ? 30 : p->GetLevel() >= 20 ? 20 : p->GetLevel() >= 15 ? 10 : 5;
                        uint32 online = g_silvermoonOnlineGuilds[p->GetTeam() == ALLIANCE ? 0 : 1];
                        if (online == 0)
                            chance *= 3;
                        else if (online < 3)
                            chance *= 2;
                        if (wishes.count(p->GetGUIDLow()))
                            chance *= 3;
                        if (urand(1, 1000) <= chance)
                        {
                            founders.push_back(p);
                            ++foundersOf[p->GetTeam() == ALLIANCE ? 0 : 1];
                        }
                    });
                    for (Player* p : founders)
                    {
                        std::string guildName = RandomPlayerbotFactory::CreateRandomGuildName();
                        if (guildName.empty() || p->GetGuildId())
                            continue;
                        Guild* guild = new Guild();
                        if (!guild->Create(p, guildName))
                        {
                            delete guild;
                            continue;
                        }
                        sGuildMgr.AddGuild(guild);
                        guild->SetEmblem(urand(0, 180), urand(0, 17), urand(0, 7), urand(0, 17), urand(0, 51));
                        p->ModifyMoney(-1000);
                        CharacterDatabase.PExecute("DELETE FROM `silvermoon_guild_wish` WHERE `guid` = '%u'", p->GetGUIDLow());
                        sLog.outBasic("Silvermoon: bot %s (level %u) founded the guild <%s>", p->GetName(), p->GetLevel(), guildName.c_str());
                    }
                }
            }

            // Silvermoon patch: get out of fights it cannot win. A random bot that is not with a
            // real player and not on a dungeon run runs away (the "flee" action) when it is
            // fighting 3 or more mobs, or 2 or more below 35% health, or anything 4+ levels above
            // it below 50% health. Checked here once a minute and in the fast loop below.
            // (see SilvermoonDisengage)

            // Silvermoon patch: bot-only groups with a wide level spread. A level 21 bot in a
            // group with level 11-13 bots follows them around low zones for hours (and the
            // level-zone teleport leaves grouped bots alone). Every 10 minutes, in a group with
            // no real player and not on a dungeon run, every bot more than 5 levels above the
            // group's lowest member leaves it.
            {
                static time_t lastSpread = 0;
                if (nowTime - lastSpread >= 600)
                {
                    lastSpread = nowTime;
                    std::vector<std::pair<Group*, Player*>> leavers;
                    std::set<Group*> seen;
                    ForEachPlayerbot([&](Player* p)
                    {
                        Group* g = p && p->IsInWorld() ? p->GetGroup() : nullptr;
                        if (!g || g->IsRaidGroup() || !seen.insert(g).second)
                            return;
                        uint32 lowest = 255;
                        std::vector<Player*> members;
                        for (GroupReference* ref = g->GetFirstMember(); ref; ref = ref->next())
                        {
                            Player* m = ref->getSource();
                            if (!m)
                                continue;
                            if (!m->GetPlayerbotAI() || !IsRandomBot(m) || m->GetPlayerbotAI()->HasRealPlayerMaster() || GetEventValue(m->GetGUIDLow(), "silvermoon_dungeon"))
                                return; // a real player (or a dungeon run) is involved: leave it alone
                            lowest = std::min(lowest, uint32(m->GetLevel()));
                            members.push_back(m);
                        }
                        for (Player* m : members)
                            if (m->GetLevel() > lowest + 5)
                            {
                                leavers.push_back({ g, m }); // one per group per round: removing can disband it
                                break;
                            }
                    });
                    for (auto const& [g, m] : leavers)
                    {
                        sLog.outBasic("Silvermoon: bot %s (level %u) left a group of much lower-level bots", m->GetName(), m->GetLevel());
                        g->RemoveMember(m->GetObjectGuid(), 0);
                        SetEventValue(m->GetGUIDLow(), "silvermoon_level_zone", 0, 0); // re-check its zone soon
                    }
                }
            }

            // Silvermoon patch: server load, for the bot ramp and the website. Every 5 minutes the
            // world update time (average and worst, in ms) and the number of bots online go into
            // characters.silvermoon_perf.
            {
                static time_t lastPerf = 0;
                if (nowTime - lastPerf >= 300)
                {
                    lastPerf = nowTime;
                    uint32 online = 0;
                    ForEachPlayerbot([&](Player* p) { if (p && p->IsInWorld()) ++online; });
                    // brain CPU time over the last 5 minutes: on the bot-update threads, and in the
                    // background destination fetches (ms, summed over all bots)
                    uint32 brainMs = uint32(silvermoon::BrainMicros().exchange(0) / 1000);
                    uint32 brainAsyncMs = uint32(silvermoon::BrainAsyncMicros().exchange(0) / 1000);
                    uint32 liftSkips = silvermoon::LiftSkips().exchange(0);
                    uint32 tp[silvermoon::TP_COUNT];
                    for (int k = 0; k < silvermoon::TP_COUNT; ++k)
                        tp[k] = silvermoon::Tp(silvermoon::TpKind(k)).exchange(0);
                    // load guard tracking (S, 1.7.6): busy or not, and re-checks held back in these 5 minutes
                    sLog.outBasic("Silvermoon: load guard: %s, world update average %u ms, %u goal re-checks held back in 5 minutes",
                        SilvermoonLoadOk() ? "ok" : "busy", uint32(sWorld.GetAverageDiff()), SilvermoonLoadHeldBack(true));
                    CharacterDatabase.PExecute("INSERT INTO silvermoon_perf (ts, bots, players, avg_diff, max_diff, brain_ms, brain_async_ms, tp_lift, "
                        "tp_level_zone, tp_too_dangerous, tp_enemy_zone, tp_city, tp_goldshire, tp_fallback, tp_stuck) "
                        "VALUES (UNIX_TIMESTAMP(), %u, %u, %u, %u, %u, %u, %u, %u, %u, %u, %u, %u, %u, %u)",
                        online, uint32(GetPlayers().size()), uint32(sWorld.GetAverageDiff()), uint32(sWorld.GetMaxDiff()), brainMs, brainAsyncMs, liftSkips,
                        tp[silvermoon::TP_LEVEL_ZONE], tp[silvermoon::TP_TOO_DANGEROUS], tp[silvermoon::TP_ENEMY_ZONE], tp[silvermoon::TP_CITY],
                        tp[silvermoon::TP_GOLDSHIRE], tp[silvermoon::TP_FALLBACK], tp[silvermoon::TP_STUCK]);
                }
            }

            // Silvermoon patch: where the time goes. Every 5 minutes, every random bot of level 15+
            // that is not with a real player or on a dungeon run is put in one bucket (dead,
            // fighting, flying, sitting to eat/drink, in a city, or travelling - by the purpose of
            // its travel target - or idle) and the counts go into characters.silvermoon_activity.
            {
                static time_t lastActivity = 0;
                if (nowTime - lastActivity >= 300)
                {
                    lastActivity = nowTime;
                    std::map<std::string, uint32> buckets;
                    ForEachPlayerbot([&](Player* p)
                    {
                        if (!p || !p->IsInWorld() || p->GetLevel() < 15 || !IsRandomBot(p) || !p->GetPlayerbotAI() ||
                            p->GetPlayerbotAI()->HasRealPlayerMaster() || GetEventValue(p->GetGUIDLow(), "silvermoon_dungeon"))
                            return;
                        std::string b;
                        if (!p->IsAlive())
                            b = "dead";
                        else if (p->IsInCombat())
                            b = "combat";
                        else if (p->IsTaxiFlying())
                            b = "flying";
                        else if (p->IsSitState())
                            b = "eat_drink";
                        else if (p->GetPlayerbotAI()->IsInCapitalCity())
                            b = "city";
                        else
                        {
                            b = "idle";
                            if (TravelTarget* t = p->GetPlayerbotAI()->GetAiObjectContext()->GetValue<TravelTarget*>("travel target")->Get())
                                if (t->GetDestination() && t->GetStatus() != TravelStatus::TRAVEL_STATUS_EXPIRED && t->GetStatus() != TravelStatus::TRAVEL_STATUS_NONE)
                                    b = "travel_" + std::to_string(uint32(t->GetDestination()->GetPurpose()));
                            if (b == "idle" && p->IsMoving())
                                b = "moving";
                        }
                        ++buckets[b];
                    });
                    for (auto const& [name, n] : buckets)
                        CharacterDatabase.PExecute("INSERT INTO silvermoon_activity (ts, bucket, bots) VALUES (UNIX_TIMESTAMP(), '%s', %u)", name.c_str(), n);
                }
            }

            // Silvermoon patch: hunter bots name their pets, like players do. Every 10 minutes,
            // a random bot hunter whose pet still carries its species' name gives it a name made
            // from two syllable lists - "Snarlfang", "Mistpaw", ...
            {
                static time_t lastPetNames = 0;
                if (nowTime - lastPetNames >= 600)
                {
                    lastPetNames = nowTime;
                    ForEachPlayerbot([&](Player* p)
                    {
                        if (p && p->IsInWorld() && IsRandomBot(p))
                            SilvermoonNamePet(p);
                    });
                }
            }

            // Silvermoon patch: broken gear for 20 minutes or more (two checks in a row) while it
            // has money: the repair trip has failed (bad path, unreachable vendor). The bot goes
            // home to its inn - every inn town has a repair npc - where the resting pass repairs it.
            {
                static time_t lastBroken = 0;
                if (nowTime - lastBroken >= 600)
                {
                    lastBroken = nowTime;
                    ForEachPlayerbot([&](Player* p)
                    {
                        if (!p || !p->IsInWorld() || !p->IsAlive() || p->IsInCombat() || p->IsTaxiFlying() || p->IsBeingTeleported() ||
                            !IsRandomBot(p) || !p->GetPlayerbotAI() || p->GetPlayerbotAI()->HasRealPlayerMaster() ||
                            GetEventValue(p->GetGUIDLow(), "silvermoon_dungeon") || !p->GetMap() || !p->GetMap()->IsContinent())
                            return;
                        uint32 broken = 0;
                        for (uint8 slot = EQUIPMENT_SLOT_START; slot < EQUIPMENT_SLOT_END; ++slot)
                            if (Item* item = p->GetItemByPos(INVENTORY_SLOT_BAG_0, slot))
                                if (item->IsBroken())
                                    ++broken;
                        uint32 guid = p->GetGUIDLow();
                        if (!broken)
                        {
                            SetEventValue(guid, "silvermoon_broken", 0, 0);
                            return;
                        }
                        if (!GetEventValue(guid, "silvermoon_broken"))
                        {
                            SetEventValue(guid, "silvermoon_broken", 1, HOUR);
                            return;
                        }
                        SetEventValue(guid, "silvermoon_broken", 0, 0);
                        if (p->HasFlag(PLAYER_FLAGS, PLAYER_FLAGS_RESTING) && SilvermoonRepairNearby(p))
                            return;
                        // ...but only when it can pay for the repair and home is safe (S, Nov 26: Cavol,
                        // 2 silver, was sent home to Splintertree Post again and again - in Ashenvale,
                        // where players and guards killed him 153 times a day). Otherwise it goes looking
                        // for a quieter zone (relocation weighs recent PvP deaths).
                        {
                            float hx = 0, hy = 0, hz = 0;
                            uint32 hmap = 0;
                            p->GetHomebindLocation(hx, hy, hz, hmap);
                            uint32 homeZone = sTerrainMgr.GetZoneId(hmap, hx, hy, hz);
                            uint32 lvl = p->GetLevel();
                            // 1.8.20 (S: "check why bots dying" - 26% of worn gear was broken, and level 25s died to
                            // level 15 gnolls): what its bags would fetch at the inn's vendor counts towards the repair -
                            // it sells up there (sell in passing) and repairs - instead of wandering off still broken
                            uint32 repairCost = std::min<uint32>(SilvermoonRepairReserve(p), 25u * lvl * lvl);
                            bool canPay = p->GetMoney() + SilvermoonBagSellValue(p) >= repairCost;
                            bool homeSafe = SilvermoonZonePvpDeaths(homeZone) < 40 && homeZone != SilvermoonAvoidedZone(guid);
                            if (!canPay || !homeSafe)
                            {
                                sLog.outBasic("Silvermoon: bot %s has %u broken items but %s - looking for a quieter zone instead of going home",
                                    p->GetName(), broken, !canPay ? "can't pay for a repair" : "home is a PvP hotspot");
                                SilvermoonWantRelocate(guid);
                                return;
                            }
                        }
                        sLog.outBasic("Silvermoon: bot %s has had %u broken items for 20 minutes, going home to repair", p->GetName(), broken);
                        if (TravelTarget* t = p->GetPlayerbotAI()->GetAiObjectContext()->GetValue<TravelTarget*>("travel target")->Get())
                            t->SetStatus(TravelStatus::TRAVEL_STATUS_EXPIRED);
                        p->TeleportToHomebind();
                        SetEventValue(guid, "silvermoon_craft", 0, 0); // let the resting pass (repairs) run right away
                    });
                }
            }

            // Silvermoon patch: Goldshire. Every 10 minutes, when there are noticeably more
            // Alliance bots of level 5-10 in Dun Morogh than in Elwynn Forest, a few of the
            // Dun Morogh ones (not grouped, not in combat, no player nearby) are moved to
            // Goldshire and bound there.
            {
                static time_t lastBalance = 0;
                // Phase 2a crowding spreads bots out instead, so the sweep is off with SilvermoonSpread = 1
                if (!sPlayerbotAIConfig.silvermoonSpread && nowTime - lastBalance >= 600)
                {
                    lastBalance = nowTime;
                    std::vector<Player*> dunMorogh;
                    uint32 elwynn = 0;
                    ForEachPlayerbot([&](Player* p)
                    {
                        if (!p || !p->IsInWorld() || !IsRandomBot(p) || p->GetTeam() != ALLIANCE || p->GetLevel() < 5 || p->GetLevel() > 10)
                            return;
                        if (p->GetZoneId() == 12)
                            ++elwynn;
                        else if (p->GetZoneId() == 1 && p->IsAlive() && !p->IsInCombat() && !p->GetGroup() && !p->IsTaxiFlying() &&
                            p->GetPlayerbotAI() && !p->GetPlayerbotAI()->HasRealPlayerMaster() && !p->GetPlayerbotAI()->HasPlayerNearby())
                            dunMorogh.push_back(p);
                    });
                    uint32 moved = 0;
                    while (!dunMorogh.empty() && dunMorogh.size() > elwynn + 2 && moved < 6)
                    {
                        Player* p = dunMorogh.back();
                        dunMorogh.pop_back();
                        if (TravelTarget* t = p->GetPlayerbotAI()->GetAiObjectContext()->GetValue<TravelTarget*>("travel target")->Get())
                            t->SetStatus(TravelStatus::TRAVEL_STATUS_EXPIRED);
                        ++silvermoon::Tp(silvermoon::TP_GOLDSHIRE);
                        p->TeleportTo(0, -9464.0f + frand(-25.0f, 25.0f), 62.0f + frand(-25.0f, 25.0f), 56.0f, frand(0.0f, 6.28f));
                        SetEventValue(p->GetGUIDLow(), "silvermoon_bind_home", 1, 10 * MINUTE);
                        ++elwynn;
                        ++moved;
                    }
                    if (moved)
                        sLog.outBasic("Silvermoon: moved %u level 5-10 Alliance bots from Dun Morogh to Goldshire", moved);
                }
            }

            // Silvermoon patch: professions. A random bot resting in a town or city (and not on
            // a dungeon run) gets a crafting pass at most every 15 minutes; after buying
            // materials it does not buy again for 2 hours. See SilvermoonCraftPass.
            ForEachPlayerbot([&](Player* p)
            {
                if (!p || !p->IsInWorld() || !p->IsAlive() || p->IsInCombat() || p->IsBeingTeleported() || !IsRandomBot(p) || !p->GetPlayerbotAI())
                    return;
                if (!p->HasFlag(PLAYER_FLAGS, PLAYER_FLAGS_RESTING) || p->IsTaxiFlying())
                    return;
                uint32 guid = p->GetGUIDLow();
                if (GetEventValue(guid, "silvermoon_dungeon") || (GetEventValue(guid, "silvermoon_craft") && !SilvermoonCraftSoonDue(guid)))
                    return;
                SetEventValue(guid, "silvermoon_craft", 1, (SilvermoonIsCrafter(guid) ? 8 : 15) * MINUTE);
                SilvermoonFixProfessions(p);
                uint32 m0 = p->GetMoney();
                SilvermoonRepairNearby(p);
                uint32 m1 = p->GetMoney();
                SilvermoonDropStaleQuests(p);
                SilvermoonWeaponUpgrade(p);
                SilvermoonBuyBag(p);            // S: bags before Dual Wield and professions
                SilvermoonDualWield(p);
                SilvermoonLearnGathering(p);
                uint32 m2 = p->GetMoney();
                SilvermoonTrainNearby(p);
                uint32 m3 = p->GetMoney();
                if (m0 > m1) silvermoon::Ledger(silvermoon::LG_REPAIR) += m0 - m1;
                if (m1 > m2) silvermoon::Ledger(silvermoon::LG_GEAR) += m1 - m2;
                if (m2 > m3) silvermoon::Ledger(silvermoon::LG_TRAIN) += m2 - m3;
                if (SilvermoonCraftPass(p, !GetEventValue(guid, "silvermoon_craft_buy")))
                    SetEventValue(guid, "silvermoon_craft_buy", 1, 2 * HOUR);
            });

            // Silvermoon patch: bots following a player have no maintenance strategy, so
            // they never opened pouches, clams or lockboxes that clog their bags.
            ForEachPlayerbot([&](Player* p)
            {
                if (p && p->IsInWorld() && IsRandomBot(p) && p->GetPlayerbotAI() && p->GetPlayerbotAI()->HasActivePlayerMaster() &&
                    !p->IsInCombat() && !p->IsMoving())
                    p->GetPlayerbotAI()->DoSpecificAction("open random item", Event(), true);
            });

            // Silvermoon patch: a random bot grouped with a real player but without a
            // real-player master (for example, the bot invited you instead of the other
            // way round) ignores your follow, quest shares and other group commands.
            // Make the first real player in its group its master.
            ForEachPlayerbot([&](Player* p)
            {
                if (!p || !p->IsInWorld() || !IsRandomBot(p) || !p->GetGroup())
                    return;
                PlayerbotAI* pai = p->GetPlayerbotAI();
                if (!pai || pai->HasRealPlayerMaster())
                    return;
                for (GroupReference* ref = p->GetGroup()->GetFirstMember(); ref; ref = ref->next())
                {
                    Player* member = ref->getSource();
                    if (!member || member == p || !member->IsInWorld())
                        continue;
                    if (member->GetPlayerbotAI() && !member->GetPlayerbotAI()->IsRealPlayer())
                        continue;
                    sLog.outBasic("Silvermoon: bot %s is grouped with %s, making them its master", p->GetName(), member->GetName());
                    pai->SetMaster(member);
                    pai->ChangeStrategy("+" + pai->GetDefaultMovementStrategy(), BotState::BOT_STATE_NON_COMBAT);
                    pai->ResetStrategies();
                    pai->ChangeStrategy("-lfg,-bg", BotState::BOT_STATE_NON_COMBAT);
                    break;
                }
            });
            g_silvermoonOnlineGuilds[0] = allianceGuilds.size();
            g_silvermoonOnlineGuilds[1] = hordeGuilds.size();
        }
    }
}

// Called from RandomPlayerbotMgr::ProcessBot(uint32) for a bot that is due an update.
// Silvermoon: checks that need to run often. SilvermoonProcessBot only runs when the stock
// "update" event comes round, every 1 to 25 minutes per bot, far too slow for stuck recovery
// (3 checks 30 seconds apart) - it gave up on 1 stuck bot in an hour. SilvermoonUpdate calls this
// for every bot every 10 seconds; each check keeps its own timer.
// 1.8.14: your characters' quick checks, every 10 s - run for random bots in the fast pass and for your own
// characters (always-online alts and the one you play on Auto) from the loops that cover them; the fast pass
// alone skipped them (S: Guile "receive mail from mailbox" but didn't)
// 1.8.20 (S: "how were they not selling before? obviously they should hit the vendor when bags are full or in
// rotation in town"): bots carried 392 gold of vendor value in their bags against 290 gold of cash. They did sell -
// about 100 gold an hour at vendors - but only what the item rules called "vendor": anything marked for the auction
// house waited for a deposit a broke bot couldn't pay, and gear and materials marked "for later" sat in the bags.
// A random bot within 30 yards of a vendor, checked every 2 minutes, now walks over and sells: grey items; what the
// rules already say to vendor; auction-house items whose deposit it can't pay; and, when it's short of money or its
// bags are 75% full, white and green items held "for later" or of no use to it. Blues and better, quest items, tools,
// bags, soul shards, what it will equip, and materials its professions use are kept.
static bool SilvermoonSellInPassing(Player* player)
{
    PlayerbotAI* ai = player ? player->GetPlayerbotAI() : nullptr;
    if (!ai || ai->IsRealPlayer() || ai::SilvermoonIsOwn(player) || !sRandomPlayerbotMgr.IsRandomBot(player) || ai->HasActivePlayerMaster())
        return false;
    static std::mutex sellLock;
    static std::unordered_map<uint32, time_t> sellAt;
    {
        std::lock_guard<std::mutex> guard(sellLock);
        time_t& at = sellAt[player->GetGUIDLow()];
        if (time(nullptr) < at)
            return false;
        // 1.8.25: on a trip (to a vendor, say) every 15 seconds, so it sells in the 45 seconds it waits there
        at = time(nullptr) + (ai::SilvermoonGoActive(player) ? 15 : 2 * MINUTE);
    }
    if (!player->IsAlive() || player->IsInCombat() || player->IsTaxiFlying() || player->GetGroup() ||
        sRandomPlayerbotMgr.SilvermoonDungeonOf(player->GetGUIDLow()))
        return false;
    AiObjectContext* context = ai->GetAiObjectContext();
    uint32 level = player->GetLevel();
    bool broke = player->GetMoney() < level * level * 20;
    uint32 freeSlots = 0, slots = 0;
    for (uint8 slot = INVENTORY_SLOT_ITEM_START; slot < INVENTORY_SLOT_ITEM_END; ++slot, ++slots)
        if (!player->GetItemByPos(INVENTORY_SLOT_BAG_0, slot))
            ++freeSlots;
    for (uint8 b = INVENTORY_SLOT_BAG_START; b < INVENTORY_SLOT_BAG_END; ++b)
        if (Bag* bag = (Bag*)player->GetItemByPos(INVENTORY_SLOT_BAG_0, b))
            if (!bag->GetProto() || bag->GetProto()->BagFamily == 0)
            {
                freeSlots += bag->GetFreeSlots();
                slots += bag->GetBagSize();
            }
    bool full = freeSlots * 4 < slots;
    bool tight = broke || full;
    // 1.8.24 (S: "yes" to vendor trips): short of money or bags 75% full, a bot walks to a vendor up to 150 yards away
    // (was only one it passed within 30)
    float range = tight ? 150.0f : 30.0f;
    Creature* vendor = nullptr;
    float best = range;
    {
        std::list<Unit*> near;
        MaNGOS::AnyUnitInObjectRangeCheck check(player, range);
        MaNGOS::UnitListSearcher<MaNGOS::AnyUnitInObjectRangeCheck> searcher(near, check);
        Cell::VisitAllObjects(player, searcher, range);
        for (Unit* u : near)
            if (u->GetTypeId() == TYPEID_UNIT && u->IsAlive() && u->HasFlag(UNIT_NPC_FLAGS, UNIT_NPC_FLAG_VENDOR) && !u->IsEnemy(player) &&
                !player->CanAttack(u) && player->GetDistance(u) < best)
            {
                vendor = (Creature*)u;
                best = player->GetDistance(u);
            }
    }
    if (!vendor)
    {
        // 1.8.25 (S: "analyze the grey selling logic and vendor trips again - more robust fix"): overnight, 4,024 sales
        // came only from bots that happened to be within 150 yards of a vendor; the 394 bots out questing carried 31
        // gold of greys between them (Twege 1.65 gold, 10 greys, in Thousand Needles). Now a bot whose greys are worth
        // a real sum for its level, or whose bags are 75% full, is sent to the nearest vendor anywhere (a go order,
        // like a material trip) at most every 30 minutes; once it's within reach the pass above sells everything due
        uint32 greyValue = 0, greyCount = 0;
        for (Item* item : ai->InventoryParseItems("all", IterateItemsMask::ITERATE_ITEMS_IN_BAGS))
            if (item && item->GetProto() && item->GetProto()->Quality == ITEM_QUALITY_POOR && item->GetProto()->SellPrice)
            {
                greyValue += item->GetProto()->SellPrice * item->GetCount();
                ++greyCount;
            }
        bool worthTrip = full || greyCount >= 8 || greyValue >= std::max<uint32>(2000, level * level * 5) || (broke && greyCount >= 3);
        if (worthTrip && !player->IsTaxiFlying())
        {
            static std::mutex tripLock;
            static std::unordered_map<uint32, time_t> tripAt;
            bool go = false;
            {
                std::lock_guard<std::mutex> guard(tripLock);
                time_t& t = tripAt[player->GetGUIDLow()];
                if (time(nullptr) - t >= 30 * MINUTE)
                {
                    t = time(nullptr);
                    go = true;
                }
            }
            if (go && ai::SilvermoonBrainGoOrder(player, UNIT_NPC_FLAG_VENDOR, "a vendor (to sell its junk)"))
                sLog.outBasic("Silvermoon: %s heads to a vendor to sell (%u greys worth %u copper, bags %s, %s)", player->GetName(), greyCount,
                    greyValue, full ? "nearly full" : "fine", broke ? "short of money" : "money fine");
        }
        return false;
    }
    std::vector<Item*> toSell;
    for (Item* item : ai->InventoryParseItems("all", IterateItemsMask::ITERATE_ITEMS_IN_BAGS))
    {
        ItemPrototype const* proto = item ? item->GetProto() : nullptr;
        if (!proto || !proto->SellPrice || proto->Class == ITEM_CLASS_QUEST || proto->Bonding == BIND_QUEST_ITEM ||
            proto->Class == ITEM_CLASS_CONTAINER || proto->Quality >= ITEM_QUALITY_RARE)
            continue;
        uint32 id = proto->ItemId;
        if (id == 6948 || id == 2901 || id == 7005 || id == 5956 || id == 6219 || id == 6218 || id == 6265 ||
            (proto->Class == ITEM_CLASS_WEAPON && proto->SubClass == ITEM_SUBCLASS_WEAPON_FISHING_POLE))
            continue;
        if (proto->Quality == ITEM_QUALITY_POOR)
        {
            toSell.push_back(item);
            continue;
        }
        ItemUsage usage = context->GetValue<ItemUsage>("item usage", ItemQualifier(item).GetQualifier())->Get();
        bool sell = usage == ItemUsage::ITEM_USAGE_VENDOR;
        if ((usage == ItemUsage::ITEM_USAGE_AH || usage == ItemUsage::ITEM_USAGE_BROKEN_AH) &&
            ItemUsageValue::GetAhDepositCost(proto, item->GetCount()) > player->GetMoney())
            sell = true;
        if (tight && proto->Quality <= ITEM_QUALITY_UNCOMMON &&
            (usage == ItemUsage::ITEM_USAGE_BANK || usage == ItemUsage::ITEM_USAGE_NONE || usage == ItemUsage::ITEM_USAGE_BAD_EQUIP))
            sell = true;
        if (sell)
            toSell.push_back(item);
    }
    if (toSell.empty())
        return false;
    if (best > INTERACTION_DISTANCE - 1.0f)
    {
        player->GetMotionMaster()->MovePoint(0, vendor->GetPositionX(), vendor->GetPositionY(), vendor->GetPositionZ(), FORCED_MOVEMENT_RUN);
        std::lock_guard<std::mutex> guard(sellLock);
        sellAt[player->GetGUIDLow()] = time(nullptr) + 8;    // sell once it's there
        return true;
    }
    uint32 before = player->GetMoney();
    uint32 sold = 0;
    for (Item* item : toSell)
    {
        WorldPacket p;
        p << vendor->GetObjectGuid() << item->GetObjectGuid() << uint32(item->GetCount());
        player->GetSession()->HandleSellItemOpcode(p);
        ++sold;
    }
    if (player->GetMoney() > before)
    {
        silvermoon::Ledger(silvermoon::LG_SELL) += player->GetMoney() - before;
        sLog.outBasic("Silvermoon: %s sold %u items in passing at %s for %u copper (%s)", player->GetName(), sold, vendor->GetName(),
            player->GetMoney() - before, broke ? "short of money" : (full ? "bags nearly full" : "junk"));
    }
    return true;
}

static void SilvermoonMailInPassing(Player* player)
{
    PlayerbotAI* ai = player ? player->GetPlayerbotAI() : nullptr;
    if (!ai)
        return;
    uint32 bot = player->GetGUIDLow();
    if (SilvermoonSellInPassing(player))
        return;                          // walking to (or just sold at) a vendor: the mailbox waits for the next check
    // mail in passing (1.8.13, S: "how have we not ironed out mailbox logic"): 183 characters had returned
    // auctions or sale money waiting, and a letter is only taken standing at a mailbox - which bots seldom
    // chose to walk to. Any bot with such mail that comes within 40 yards of a mailbox (every auction house
    // has one nearby) walks over and takes it. Checked once a minute.
    {
        static std::mutex mailLock;
        static std::unordered_map<uint32, time_t> mailAt;
        bool due = false;
        {
            std::lock_guard<std::mutex> guard(mailLock);
            time_t& at = mailAt[bot];
            if (time(nullptr) >= at)
            {
                at = time(nullptr) + MINUTE;
                due = true;
            }
        }
        if (due && ai && player->IsAlive() && !player->IsInCombat() && !player->IsTaxiFlying() && player->GetMailSize() &&
            !sRandomPlayerbotMgr.SilvermoonDungeonOf(bot) && ai::SilvermoonHasPlayerMail(player))
        {
            GameObject* box = nullptr;
            float best = 40.0f;
            for (ObjectGuid const& g : ai->GetAiObjectContext()->GetValue<std::list<ObjectGuid>>("nearest game objects no los")->Get())
                if (GameObject* go = ai->GetGameObject(g))
                    if (go->GetGoType() == GAMEOBJECT_TYPE_MAILBOX && player->GetDistance(go) < best)
                    {
                        box = go;
                        best = player->GetDistance(go);
                    }
            if (box)
            {
                if (best > INTERACTION_DISTANCE - 1.0f)
                {
                    player->GetMotionMaster()->MovePoint(0, box->GetPositionX(), box->GetPositionY(), box->GetPositionZ(), FORCED_MOVEMENT_RUN);
                    std::lock_guard<std::mutex> guard(mailLock);
                    mailAt[bot] = time(nullptr) + 8;          // check again once it's there
                }
                else
                {
                    uint32 before = player->GetMailSize();
                    // 1.8.14 (S: "add a spot to clean their inventory before hitting the mailbox"): mail is only taken
                    // with room in the bags. Grey junk goes first - cheapest first - until the letters' items fit;
                    // if they still don't, the bot is sent to a vendor to sell up and comes back for the rest
                    {
                        uint32 incoming = 0;
                        time_t mailNow = time(nullptr);
                        for (PlayerMails::iterator itr = player->GetMailBegin(); itr != player->GetMailEnd(); ++itr)
                            if ((*itr)->state != MAIL_STATE_DELETED && mailNow >= (*itr)->deliver_time && (*itr)->has_items)
                                incoming += uint32((*itr)->items.size());
                        auto freeSlots = [&]()
                        {
                            uint32 free = 0;
                            for (uint8 slot = INVENTORY_SLOT_ITEM_START; slot < INVENTORY_SLOT_ITEM_END; ++slot)
                                if (!player->GetItemByPos(INVENTORY_SLOT_BAG_0, slot))
                                    ++free;
                            for (uint8 b = INVENTORY_SLOT_BAG_START; b < INVENTORY_SLOT_BAG_END; ++b)
                                if (Bag* bag = (Bag*)player->GetItemByPos(INVENTORY_SLOT_BAG_0, b))
                                    if (!bag->GetProto() || bag->GetProto()->BagFamily == 0)   // ordinary bags only
                                        free += bag->GetFreeSlots();
                            return free;
                        };
                        uint32 room = freeSlots();
                        // 1.8.20 (S: how were they not selling): grey items used to be destroyed here to make room -
                        // money thrown away. Now the bot goes to a vendor to sell up, and comes back for the rest.
                        if (incoming > room)
                            ai::SilvermoonBrainGoOrder(player, UNIT_NPC_FLAG_VENDOR, "a vendor (to make room for its mail)");
                    }
                    ai->DoSpecificAction("mail", Event("rpg action", "take"), true);
                    sLog.outBasic("Silvermoon: %s took its mail at a mailbox in passing (%u letters, %u left)", player->GetName(), before, uint32(player->GetMailSize()));
                }
            }
        }
    }
}

static void SilvermoonOwnQuickTick(Player* player)
{
    if (!player || !player->IsInWorld() || !player->GetPlayerbotAI() || !ai::SilvermoonIsOwn(player))
        return;
    // 1.8.14 (S: "Chino is mining, completing the animation but not looting it"): with you logged in, a node's
    // loot opens on your client, and the bot's own pick-up step then had no right to it ("trying to open a loot
    // without credential"). While a node's (or chest's) loot is open, your character takes it here - as it
    // already did for its own kills since 1.8.4.
    // 1.8.26 (S: "Chino mining a node but not getting anything from it" - 10 swings at one Copper Vein, each loot window
    // left open on your client, his own pick-up refused "without credential", and Lianne locked out of the vein too):
    // back on. It was switched off in 1.8.19 as a suspect for the bag-save crashes, but the same crash came back at
    // 7:32 PM without it, so it wasn't the cause.
    if (player->GetPlayerbotAI()->IsRealPlayer() && player->GetLootGuid().IsGameObject())
        if (Loot* loot = sLootMgr.GetLoot(player))
        {
            WorldPacket money(CMSG_LOOT_MONEY, 0);
            player->GetSession()->HandleLootMoneyOpcode(money);
            for (uint8 slot = 0; slot < 16; ++slot)
            {
                LootItem* item = loot->GetLootItemInSlot(slot);
                if (!item || item->isBlocked || item->GetSlotTypeForSharedLoot(player, loot) == MAX_LOOT_SLOT_TYPE)
                    continue;
                WorldPacket take(CMSG_AUTOSTORE_LOOT_ITEM, 1);
                take << slot;
                player->GetSession()->HandleAutostoreLootItemOpcode(take);
            }
        }
    static std::mutex quickLock;
    static std::unordered_map<uint32, time_t> quickAt;
    {
        std::lock_guard<std::mutex> guard(quickLock);
        time_t& at = quickAt[player->GetGUIDLow()];
        if (time(nullptr) < at + 3)
            return;
        at = time(nullptr);
    }
    ai::SilvermoonTrail(player);
    ai::SilvermoonDirectWalkTick(player);   // 1.8.17
    SilvermoonQueueHandIn(player);
    SilvermoonMailInPassing(player);
    if (!sRandomPlayerbotMgr.SilvermoonDungeonOf(player->GetGUIDLow()))
        ai::SilvermoonUseQuestItems(player);
}

void RandomPlayerbotMgr::SilvermoonFastProcessBot(Player* player, PlayerbotAI* ai, uint32 bot)
{
    // in-memory timers: event values write to the database on every set, too much at this rate
    static std::mutex fastLock;
    static std::unordered_map<uint32, std::pair<time_t, time_t>> nextCheck;   // stuck, progress
    time_t fastNow = time(nullptr);
    bool stuckDue = false, progressDue = false;
    // recovery (S, 1.6.20): cash-out and struggling flags, the safe way out (Recovery.cpp)
    SilvermoonRecoveryTick(player);
    SilvermoonRoguePoisons(player);     // 1.8.1: rogues learn, make and carry poisons
    SilvermoonBagVendorTrip(player);    // 1.8.3: your always-online alts' "vendor when N slots free"
    SilvermoonQueueHandIn(player);      // 1.8.8: queued quest done and its ender in reach - hand it in
    if (ai::SilvermoonIsOwn(player))
    {
        static std::mutex trailLock;
        static std::unordered_map<uint32, time_t> trailAt;
        bool due = false;
        {
            std::lock_guard<std::mutex> guard(trailLock);
            time_t& at = trailAt[bot];
            if (time(nullptr) >= at + 3)
            {
                at = time(nullptr);
                due = true;
            }
        }
        if (due)
            ai::SilvermoonTrail(player);   // 1.8.14: the way back, for fleeing
    }
    if (!GetEventValue(bot, "silvermoon_dungeon"))
        ai::SilvermoonUseQuestItems(player);   // 1.8.14: quest items used on their objects and creatures
    SilvermoonTraderTick(player);       // 1.8.11: the two AH traders flip bargains; gold logged hourly
    // 1.8.14: master crafters level their profession first - a "Level it" pass every 15 seconds
    if (SilvermoonIsMasterCrafter(player->GetGUIDLow()) && !GetEventValue(bot, "silvermoon_dungeon"))
    {
        static std::mutex passLock;
        static std::unordered_map<uint32, time_t> passAt;
        bool due = false;
        {
            std::lock_guard<std::mutex> guard(passLock);
            time_t& at = passAt[bot];
            if (time(nullptr) >= at)
            {
                at = time(nullptr) + 15;
                due = true;
            }
        }
        if (due)
            ai::SilvermoonLevelPass(player);
    }
    if (!GetEventValue(bot, "silvermoon_dungeon"))
        SilvermoonAlchemyShoppingTrip(player);   // 1.8.11: alchemists well behind shop for herbs
    // 1.8.23 (S: "why hasn't Doorknob bought my rod yet" - she was questing in Hillsbrad, and a master crafter only shops
    // the AH and learns recipes in a capital): every 2 hours, out of a capital, a master crafter heads to its faction's
    // auction house, where the craft pass then buys materials and the trainer pass teaches recipes
    if (!GetEventValue(bot, "silvermoon_dungeon") && SilvermoonIsMasterCrafter(bot) && player->IsAlive() && !player->IsInCombat() &&
        !player->GetGroup() && !player->HasFlag(PLAYER_FLAGS, PLAYER_FLAGS_RESTING))
    {
        static std::mutex mcLock;
        static std::unordered_map<uint32, time_t> mcTrip;
        bool go = false;
        {
            std::lock_guard<std::mutex> guard(mcLock);
            time_t& t = mcTrip[bot];
            if (time(nullptr) - t >= 2 * HOUR)
            {
                t = time(nullptr);
                go = true;
            }
        }
        if (go && ai::SilvermoonBrainGoOrder(player, UNIT_NPC_FLAG_AUCTIONEER, "the auction house (materials and recipes for its profession)"))
            sLog.outBasic("Silvermoon: master crafter %s heads to the auction house for materials and recipes", player->GetName());
    }
    // crafting in the field (1.8.4, S: "give me something measurable" - craft skills barely moved: Alchemy
    // averaged 4 across 245 bots, 17 crafts by 12 bots in 3 hours): the craft pass only ran while resting
    // in a town, and random bots rarely rest there. Now also every 20 minutes anywhere, out of combat,
    // with what's in the bags (no buying)
    if (IsRandomBot(player) && ai && player->IsAlive() && !player->IsInCombat() && !player->IsTaxiFlying() && !player->IsBeingTeleported() &&
        !player->HasFlag(PLAYER_FLAGS, PLAYER_FLAGS_RESTING) && !GetEventValue(bot, "silvermoon_dungeon") && !GetEventValue(bot, "silvermoon_fieldcraft"))
    {
        SetEventValue(bot, "silvermoon_fieldcraft", 1, 20 * MINUTE);
        SilvermoonCraftPass(player, false);
    }
    // repair where it sells (1.8.6, S: "sell their loot first then repair"): 317 bots wore 1,770 broken
    // green+ items; repairs only ran while resting in a town, so a broke bot that sold its loot at a
    // vendor walked off unrepaired. Any bot with broken gear and some money next to a repairer now
    // repairs (partly when it can't pay for all: weapon first), checked at most once a minute
    static std::mutex fieldRepairLock;
    static std::unordered_map<uint32, time_t> fieldRepairAt;     // in memory: no database write each minute
    bool repairDue = false;
    {
        std::lock_guard<std::mutex> guard(fieldRepairLock);
        time_t& at = fieldRepairAt[bot];
        if (time(nullptr) >= at)
        {
            at = time(nullptr) + MINUTE;
            repairDue = true;
        }
    }
    if (repairDue && player->IsAlive() && !player->IsInCombat() && player->GetMoney() && !player->HasFlag(PLAYER_FLAGS, PLAYER_FLAGS_RESTING))
    {
        bool broken = false;
        for (uint8 slot = EQUIPMENT_SLOT_START; slot < EQUIPMENT_SLOT_END && !broken; ++slot)
            if (Item* item = player->GetItemByPos(INVENTORY_SLOT_BAG_0, slot))
                if (item->GetUInt32Value(ITEM_FIELD_MAXDURABILITY) && !item->GetUInt32Value(ITEM_FIELD_DURABILITY))
                    broken = true;
        if (broken)
        {
            SilvermoonRepairNearby(player);
        }
    }
    // 1.8.28 (S: "analyze melee users and get them on a path to earning gold and succeeding at questing"): melee
    // bots were the poorest (21 silver against 40) and finished the fewest quests; 31% of their worn gear was broken
    // against 16% for the rest, and 28% of online warriors and 27% of rogues had a broken main hand - no weapon
    // damage, so half their deaths were to mobs 3+ levels below them (level 25s to Redridge gnolls). The broken-gear
    // trip only came after 20 minutes. A warrior, rogue, paladin or shaman whose main hand is broken or under 15%
    // now heads straight to the nearest repairer (selling junk on the way when it's short), at most every 30 minutes
    if (repairDue && IsRandomBot(player) && player->IsAlive() && !player->IsInCombat() && !player->GetGroup() && !SilvermoonDungeonOf(bot) &&
        (player->getClass() == CLASS_WARRIOR || player->getClass() == CLASS_ROGUE || player->getClass() == CLASS_PALADIN || player->getClass() == CLASS_SHAMAN))
        if (Item* weapon = player->GetItemByPos(INVENTORY_SLOT_BAG_0, EQUIPMENT_SLOT_MAINHAND))
        {
            uint32 maxDur = weapon->GetUInt32Value(ITEM_FIELD_MAXDURABILITY), dur = weapon->GetUInt32Value(ITEM_FIELD_DURABILITY);
            // a repairer within 60 yards (in town too, where the field repair above doesn't run): repair right here
            if (maxDur && dur * 100 < maxDur * 15 && player->GetMoney() && SilvermoonRepairNearby(player))
                dur = weapon->GetUInt32Value(ITEM_FIELD_DURABILITY);
            if (maxDur && dur * 100 < maxDur * 15 && player->GetMoney() + SilvermoonBagSellValue(player) >= 100)
            {
                static std::mutex weaponLock;
                static std::unordered_map<uint32, time_t> weaponTrip;
                bool go = false;
                {
                    std::lock_guard<std::mutex> guard(weaponLock);
                    time_t& t = weaponTrip[bot];
                    if (time(nullptr) - t >= 30 * MINUTE)
                    {
                        t = time(nullptr);
                        go = true;
                    }
                }
                if (go && ai::SilvermoonBrainGoOrder(player, UNIT_NPC_FLAG_REPAIR, "a repairer (its weapon is broken)"))
                    sLog.outBasic("Silvermoon: %s (level %u, class %u) heads to a repairer: its weapon is at %u of %u", player->GetName(),
                        player->GetLevel(), player->getClass(), dur, maxDur);
            }
        }
    SilvermoonMailInPassing(player);   // 1.8.13 (moved into its own function in 1.8.14)
    // duels (1.8.3, S: "bots dueling endlessly ... shouldn't go on forever"): a bots-only duel that's run 3
    // minutes ends with no winner (two healers, or two bots that can't hurt each other). Duels with a real
    // player are left alone.
    if (player->duel && player->duel->opponent && player->duel->startTime && time(nullptr) - player->duel->startTime > 3 * MINUTE &&
        !(ai && ai->IsRealPlayer()) && player->duel->opponent->GetPlayerbotAI() && !player->duel->opponent->GetPlayerbotAI()->IsRealPlayer())
    {
        sLog.outBasic("Silvermoon: duel %s vs %s called off after 3 minutes", player->GetName(), player->duel->opponent->GetName());
        player->DuelComplete(DUEL_INTERRUPTED);
    }
    // gold watch: a bot whose money jumps by 5 gold or more within one 10-second check is logged
    // with what it is doing (5 Horde casters gained 50-96 gold in one hour on 2026-11-22 and the
    // cause could not be traced afterwards)
    {
        static std::mutex moneyLock;
        static std::unordered_map<uint32, uint32> lastMoney;
        uint32 money = player->GetMoney();
        uint32 before = 0;
        {
            std::lock_guard<std::mutex> guard(moneyLock);
            auto it = lastMoney.find(bot);
            before = it != lastMoney.end() ? it->second : money;
            lastMoney[bot] = money;
        }
        if (money > before)
            silvermoon::Ledger(silvermoon::LG_GAIN) += money - before;
        else if (money < before)
            silvermoon::Ledger(silvermoon::LG_LOSS) += before - money;
        if (money >= before + 50000)
        {
            TravelTarget* target = ai->GetAiObjectContext()->GetValue<TravelTarget*>("travel target")->Get();
            sLog.outError("Silvermoon: gold watch: bot %s (level %u, zone %u) went from %u to %u copper in 10 s; goal: %s",
                player->GetName(), player->GetLevel(), player->GetZoneId(), before, money,
                target && target->GetDestination() ? target->GetDestination()->GetTitle().c_str() : "none");
        }
    }
    // Phase 2b step 4: deaths, so routes avoid places a bot died twice in the last 2 hours
    {
        static std::mutex aliveLock;
        static std::unordered_map<uint32, bool> wasAlive;
        bool alive = player->IsAlive();
        bool died = false;
        {
            std::lock_guard<std::mutex> guard(aliveLock);
            auto it = wasAlive.find(bot);
            died = it != wasAlive.end() && it->second && !alive;
            wasAlive[bot] = alive;
        }
        // world PvP option A (S): was it a player? The core writes the death row at the kill;
        // read it on a later tick so the async insert has landed
        {
            static std::mutex pvpLock;
            static std::unordered_map<uint32, std::pair<time_t, uint32>> pending;   // guid -> (death time, zone)
            std::pair<time_t, uint32> check(0, 0);
            {
                std::lock_guard<std::mutex> guard(pvpLock);
                if (died && IsRandomBot(player) && !ai->HasRealPlayerMaster() && !player->InBattleGround())
                    pending[bot] = { time(nullptr), player->GetZoneId() };
                else
                {
                    auto it = pending.find(bot);
                    if (it != pending.end() && time(nullptr) - it->second.first >= 5)
                    {
                        check = it->second;
                        pending.erase(it);
                    }
                }
            }
            // 1.8.20 (S: "when bots die to the same outcome 3 times in a row they should reassess"): the last three
            // deaths all to the same kind of mob, or all to players - the bot drops what it was doing, counts as
            // struggling for 2 hours (its next hubs and quests are 4 levels easier) and looks for another zone
            if (check.first)
                if (auto last = CharacterDatabase.PQuery("SELECT killer_entry, killer_is_player FROM silvermoon_deaths WHERE guid = %u ORDER BY id DESC LIMIT 3", bot))
                {
                    uint32 rows = 0, entry0 = 0, pvp = 0;
                    bool same = true;
                    do
                    {
                        uint32 entry = last->Fetch()[0].GetUInt32();
                        bool byPlayer = last->Fetch()[1].GetUInt32() != 0;
                        if (!rows)
                            entry0 = entry;
                        else if (entry != entry0)
                            same = false;
                        pvp += byPlayer ? 1 : 0;
                        ++rows;
                    } while (last->NextRow());
                    bool allPvp = rows == 3 && pvp == 3;
                    if (rows == 3 && (allPvp || (same && entry0)))
                    {
                        CreatureInfo const* ci = entry0 ? sObjectMgr.GetCreatureTemplate(entry0) : nullptr;
                        sLog.outBasic("Silvermoon: bot %s died to %s three times in a row - reassessing (easier quests and zone for 2 hours)",
                            player->GetName(), allPvp ? "players" : (ci ? ci->Name : "the same mob"));
                        SilvermoonMarkStruggling(bot);
                        SilvermoonWantRelocate(bot);
                        if (TravelTarget* target = ai->GetAiObjectContext()->GetValue<TravelTarget*>("travel target")->Get())
                            target->SetStatus(TravelStatus::TRAVEL_STATUS_EXPIRED);                    }
                }
            if (check.first)
                if (auto result = CharacterDatabase.PQuery("SELECT killer_is_player FROM silvermoon_deaths WHERE guid = %u AND ts >= %u ORDER BY id DESC LIMIT 1",
                    bot, uint32(check.first) - 5))
                    if (result->Fetch()[0].GetUInt32() && SilvermoonNotePvpDeath(bot, check.second))
                    {
                        sLog.outBasic("Silvermoon: bot %s died to players twice in zone %u within 30 minutes, avoiding it for an hour",
                            player->GetName(), check.second);
                        SilvermoonWantRelocate(bot);
                        if (TravelTarget* target = ai->GetAiObjectContext()->GetValue<TravelTarget*>("travel target")->Get())
                            target->SetStatus(TravelStatus::TRAVEL_STATUS_EXPIRED);
                    }
        }
        // death spiral (S, Nov 26: Cavol died 153 times in a day in Ashenvale): 10 or more deaths in
        // 2 hours and the bot looks for another hub (relocation weighs recent PvP deaths, so a
        // contested zone loses), at most every 30 minutes
        if (player->IsAlive() && SilvermoonRecentDeaths(bot, 2 * HOUR) >= 10)
        {
            static std::mutex spiralLock;
            static std::unordered_map<uint32, time_t> spiralAt;
            bool fire = false;
            {
                std::lock_guard<std::mutex> guard(spiralLock);
                time_t& at = spiralAt[bot];
                if (time(nullptr) - at >= 30 * MINUTE)
                {
                    at = time(nullptr);
                    fire = true;
                }
            }
            if (fire)
            {
                sLog.outBasic("Silvermoon: bot %s died %u times in 2 hours, looking for another zone", player->GetName(), SilvermoonRecentDeaths(bot, 2 * HOUR));
                SilvermoonWantRelocate(bot);
            }
        }
        // still standing in the zone it should avoid (graveyard and corpse runs keep it there; one bot
        // died 14 times to players in Stonetalon after the rule fired): hearthstone out when ready,
        // if home is somewhere else
        if (alive && !player->IsInCombat() && !player->IsTaxiFlying())
            if (uint32 avoided = SilvermoonAvoidedZone(bot))
                if (player->GetZoneId() == avoided)
                {
                    float hx = 0.0f, hy = 0.0f, hz = 0.0f;
                    uint32 hmap = 0, hzone = 0, harea = 0;
                    player->GetHomebindLocation(hx, hy, hz, hmap);
                    sTerrainMgr.GetZoneAndAreaId(hzone, harea, hmap, hx, hy, hz);
                    if (hzone != avoided && ai->GetAiObjectContext()->GetValue<bool>("action useful", "hearthstone")->Get() &&
                        ai->DoSpecificAction("hearthstone", Event("silvermoon pvp avoid"), true))
                    {
                        sLog.outBasic("Silvermoon: bot %s hearthed out of zone %u (players kept killing it there)", player->GetName(), avoided);
                        return;   // casting / teleporting: nothing more this tick
                    }
                }
        if (died)
        {
            ++silvermoon::Ledger(silvermoon::LG_DEATHS);
            SilvermoonNoteDeath(bot, player->GetMapId(), player->GetPositionX(), player->GetPositionY());
            // second death here within the hour: drop the goal, the brain then avoids this spot
            if (SilvermoonDeathsNearPoint(bot, player->GetMapId(), player->GetPositionX(), player->GetPositionY(), 250.0f, HOUR) >= 2)
                if (TravelTarget* target = ai->GetAiObjectContext()->GetValue<TravelTarget*>("travel target")->Get())
                    target->SetStatus(TravelStatus::TRAVEL_STATUS_EXPIRED);
        }

        // death-loop rescue: 5 deaths in an hour at level 6+ -> a zone that fits its level
        if (alive && player->GetLevel() >= 6 && !player->GetGroup() && !ai->HasRealPlayerMaster() && !player->IsInCombat() &&
            !player->InBattleGround() && !SilvermoonDungeonOf(bot) && SilvermoonRecentDeaths(bot, HOUR) >= 5)
        {
            sLog.outBasic("Silvermoon: death-loop rescue: bot %s (level %u) died 5 times in an hour, moving it to a zone for its level",
                player->GetName(), player->GetLevel());
            SilvermoonClearDeaths(bot);
            ++silvermoon::Tp(silvermoon::TP_TOO_DANGEROUS);
            // struggling (S, 1.6.20): the hub it is sent to is 4 levels easier, safe, and not in this zone
            SilvermoonMarkStruggling(bot);
            if (!SilvermoonHubTeleport(player)) RandomTeleportForLevel(player, false);
            // crash 2026-11-23 (x3): after a teleport to another map the rest of this function
            // called GetMap() on a bot that had no map yet (assert in WorldObject::GetMap)
            return;
        }

        // starter rescue: a bot under level 6 that died twice in 30 minutes far from where it
        // started (wandered into level 5-6 mobs) goes back to its starting spot, hearthstone included,
        // once it is alive again
        if (alive && player->GetLevel() < 6 && !player->GetGroup() && !ai->HasRealPlayerMaster() && !player->IsInCombat() &&
            SilvermoonRecentDeaths(bot, 30 * MINUTE) >= 2)
            if (PlayerInfo const* start = sObjectMgr.GetPlayerInfo(player->getRace(), player->getClass()))
            {
                WorldPosition startPos(start->mapId, start->positionX, start->positionY, start->positionZ);
                if (player->GetMapId() != start->mapId || startPos.distance(WorldPosition(player)) > 400.0f)
                {
                    sLog.outBasic("Silvermoon: starter rescue: bot %s (level %u) died twice far from its starting area, sending it back",
                        player->GetName(), player->GetLevel());
                    WorldLocation startLoc(start->mapId, start->positionX, start->positionY, start->positionZ, start->orientation);
                    player->SetHomebindToLocation(startLoc, start->areaId);
                    if (TravelTarget* target = ai->GetAiObjectContext()->GetValue<TravelTarget*>("travel target")->Get())
                        target->SetStatus(TravelStatus::TRAVEL_STATUS_EXPIRED);
                    player->TeleportTo(start->mapId, start->positionX, start->positionY, start->positionZ, start->orientation);
                    SilvermoonClearDeaths(bot);
                    return;   // the bot may have left its map: nothing below may touch GetMap() now
                }
            }
    }
    // Phase 2b: hubs within 150 yards count as visited (cheap: ~90 distance checks), and relocation
    // trips: arrival (home bind at the innkeeper) and failed trips
    if (sPlayerbotAIConfig.silvermoonTravel && player->GetMap() && player->GetMap()->IsContinent())
    {
        if (player->IsAlive())
            silvermoon::Hubs::NoteVisits(player);
        SilvermoonRelocateTick(player, ai);   // also while dead: deaths on the way count
    }
    {
        std::lock_guard<std::mutex> guard(fastLock);
        auto& next = nextCheck[bot];
        if (fastNow >= next.first) { stuckDue = true; next.first = fastNow + 60; }   // 3 checks = 3 minutes
        if (fastNow >= next.second) { progressDue = true; next.second = fastNow + 2 * MINUTE; }
    }
        // Silvermoon brain Phase 2a: stuck recovery. Every 30 seconds while a brain bot travels to a
        // goal: if it moved less than 5 yards, (1) recompute the path, then (2) skip to the next
        // waypoint, then (3) give up: the destination is left out of its goals for an hour and the
        // give-up is logged to silvermoon_decisions with where it happened. Waiting is not stuck:
        // fighting, dead, flying, on or waiting for a transport, sitting, casting, looting or
        // talking to an NPC resets the check.
        if (ai && sPlayerbotAIConfig.silvermoonSpread && sPlayerbotAIConfig.silvermoonBrain && sRandomPlayerbotMgr.IsRandomBot(player) &&
            player->IsInWorld() && !player->GetGroup() && !ai->HasRealPlayerMaster() && !SilvermoonDungeonOf(bot) &&
            player->GetMap() && player->GetMap()->IsContinent() && stuckDue)
        {
            static std::mutex stuckLock;
            struct StuckState { WorldPosition pos; uint8 stage = 0; TravelDestination* dest = nullptr; };
            static std::unordered_map<uint32, StuckState> stuck;
            AiObjectContext* context = ai->GetAiObjectContext();
            TravelTarget* target = context->GetValue<TravelTarget*>("travel target")->Get();
            LastMovement& lastMove = context->GetValue<LastMovement&>("last movement")->Get();
            // waiting at a dock: the next path point is a transport and the bot is at it. (The old
            // "last transport entry" stays set after any ride, which hid every stuck bot that had
            // ever taken a boat or lift.)
            bool waitingForTransport = false;
            if (!lastMove.lastPath.empty() && lastMove.lastPath.getPath().size() > 1)
            {
                PathNodePoint const& next = *std::next(lastMove.lastPath.getPath().begin());
                waitingForTransport = next.type == PathNodeType::NODE_TRANSPORT && next.point.getMapId() == player->GetMapId() &&
                    next.point.distance(WorldPosition(player)) < 40.0f;
            }
            WorldPosition here(player);
            GuidPosition rpgTarget = context->GetValue<GuidPosition>("rpg target")->Get();
            // any rpg target counts as busy (town chores: selling, training, repairing, chatting),
            // and so does resting in a town or inn area: 270 bots an hour "gave up" in Sentinel
            // Hill, Thelsamar, the Crossroads and other hubs while doing chores there
            bool talking = bool(rpgTarget) || player->HasFlag(PLAYER_FLAGS, PLAYER_FLAGS_RESTING);
            bool looting = context->GetValue<LootObjectStack*>("available loot")->Get()->CanLoot(INTERACTION_DISTANCE * 2);
            // resurrection sickness: the bot waits at the spirit healer until it wears off (up to 10
            // minutes) - every bot in the hub "stuck" clusters (graveyards at Sentinel Hill, the
            // Crossroads, Southshore, Lakeshire...) had it
            bool sick = ai->HasAura(SPELL_ID_PASSIVE_RESURRECTION_SICKNESS, player);
            bool waiting = !player->IsAlive() || player->IsInCombat() || player->IsTaxiFlying() || player->GetTransport() ||
                waitingForTransport || player->IsSitState() || player->IsNonMeleeSpellCasted(false) || talking || looting || sick;
            // any state but working at a destination counts: a stuck bot's goal keeps dropping into
            // cooldown or expiring and being chosen again, so it is rarely in "travel" right then
            bool travelling = target && target->GetStatus() != TravelStatus::TRAVEL_STATUS_WORK;
            uint8 stage = 0;
            TravelDestination* dest = travelling ? target->GetDestination() : nullptr;
            if (dest && typeid(*dest) == typeid(NullTravelDestination))
                dest = nullptr;
            if (!dest)
                travelling = false;     // no goal at all: idle between goals is not stuck
            // standing close to the goal is not stuck: talking to a quest giver, trainer or vendor,
            // or waiting for it, kept 300 bots an hour "stuck" in Sentinel Hill, Auberdine and the
            // Crossroads, and the give-up then hid their quest turn-ins for an hour
            if (travelling && target->GetPosition() && target->GetPosition()->getMapId() == player->GetMapId() &&
                target->GetPosition()->distance(WorldPosition(player)) < 40.0f)
                travelling = false;
            {
                std::lock_guard<std::mutex> guard(stuckLock);
                StuckState& st = stuck[bot];
                // anchored on position only: a bot that re-picks a new destination every few seconds
                // without moving (Evievera, cycling vendors) is just as stuck
                if (!travelling || waiting || st.pos.getMapId() != here.getMapId() || st.pos.distance(here) >= 5.0f)
                {
                    st.pos = here;
                    st.stage = 0;
                    st.dest = dest;
                }
                else
                    stage = ++st.stage;
                if (stage >= 3)
                    st.stage = 0;
            }
            if (stage == 1)
            {
                ai->StopMoving();
                lastMove.clear();       // the next move asks for a fresh path
            }
            else if (stage == 2)
            {
                std::vector<PathNodePoint>& points = lastMove.lastPath.getPath();
                if (points.size() > 1)
                    points.erase(points.begin());
                else
                    lastMove.clear();
            }
            else if (stage >= 3)
            {
                if (dest)
                    SilvermoonSkipDestination(bot, dest, 20 * MINUTE);   // was an hour: a wrong give-up hid quest turn-ins too long
                // a brain-planned Go trip (rank training, bags) that got stuck is dropped for an hour
                // (1.7.6: it was chosen again at once - Cardib gave up 7 times on one trainer)
                SilvermoonGoGiveUp(player);
                silvermoon::DecisionRow row;
                row.ts = uint32(time(nullptr));
                row.guid = bot;
                row.goal = "stuck give-up";
                row.target = dest ? dest->GetTitle() : "no destination";
                row.reason = "no progress for 3 minutes";
                row.map = player->GetMapId();
                row.x = player->GetPositionX();
                row.y = player->GetPositionY();
                silvermoon::DecisionLog::Add(row);
                target->SetStatus(TravelStatus::TRAVEL_STATUS_EXPIRED);
                lastMove.clear();
            }
        }

        // Silvermoon patch: no-progress watchdog (stopgap until Phase 2a's stuck recovery). A bot
        // that can't path out of where it stands (Mowor, in a ravine below the Burning Blade camp)
        // keeps choosing goals it never reaches, and the skip list then walks it through every
        // vendor in the world. Every 2 minutes: a solo bot that has moved less than 5 yards in
        // 15 minutes, while not working at a destination, fishing, sitting or fighting, is sent home.
        if (ai && sRandomPlayerbotMgr.IsRandomBot(player) && player->IsInWorld() && player->IsAlive() &&
            !player->IsTaxiFlying() && !player->IsBeingTeleported() && !player->InBattleGround() && !player->GetTransport() &&
            !player->GetGroup() && !ai->HasRealPlayerMaster() && player->GetMap() && player->GetMap()->IsContinent() &&
            progressDue)
        {
            static std::mutex progressLock;
            static std::unordered_map<uint32, std::pair<WorldPosition, time_t>> anchors;
            time_t now = time(nullptr);
            TravelTarget* travelTarget = ai->GetAiObjectContext()->GetValue<TravelTarget*>("travel target")->Get();
            bool busy = player->IsInCombat() || player->IsSitState() ||
                (travelTarget && travelTarget->GetStatus() == TravelStatus::TRAVEL_STATUS_WORK) ||
                (travelTarget && travelTarget->GetDestination() && travelTarget->GetDestination()->GetPurpose() == TravelDestinationPurpose::GatherFishing);
            bool sendHome = false;
            uint32 minutes = 0;
            {
                std::lock_guard<std::mutex> guard(progressLock);
                WorldPosition here(player);
                auto it = anchors.find(bot);
                if (busy || it == anchors.end() || it->second.first.getMapId() != here.getMapId() || it->second.first.distance(here) > 5.0f)
                    anchors[bot] = { here, now };
                else if (now - it->second.second >= 15 * MINUTE)
                {
                    minutes = uint32((now - it->second.second) / MINUTE);
                    anchors.erase(it);
                    sendHome = true;
                }
            }
            if (sendHome)
            {
                sLog.outBasic("Silvermoon: bot %s (level %u) has not moved for %u minutes, sending it home", player->GetName(), player->GetLevel(), minutes);
                if (travelTarget)
                    travelTarget->SetStatus(TravelStatus::TRAVEL_STATUS_EXPIRED);
                ++silvermoon::Tp(silvermoon::TP_STUCK);
                player->TeleportToHomebind();
            }
        }

}

void RandomPlayerbotMgr::SilvermoonProcessBot(Player* player, PlayerbotAI* ai, uint32 bot)
{
        // Silvermoon patch: a random bot that ends up inside a zone (or sub-area)
        // owned by the enemy faction is sent back to its home bind point, unless a
        // real player is leading it. This catches every route into enemy territory
        // (exploring, grinding, gathering, travel teleports) and runs on every bot
        // update, also when AiPlayerbot.DisableRandomLevels = 1.
        if (ai && sRandomPlayerbotMgr.IsRandomBot(player) && player->IsAlive() && !player->IsTaxiFlying() &&
            !player->InBattleGround() && !ai->HasRealPlayerMaster() && player->GetMap() && player->GetMap()->IsContinent())
        {
            auto isEnemyTerritory = [player](uint32 zone, uint32 area)
            {
                for (uint32 id : { zone, area })
                {
                    AreaTableEntry const* entry = id ? GetAreaEntryByAreaID(id) : nullptr;
                    if (entry && ((entry->team == AREATEAM_ALLY && player->GetTeam() == HORDE) ||
                                  (entry->team == AREATEAM_HORDE && player->GetTeam() == ALLIANCE)))
                        return true;
                }
                return false;
            };

            uint32 zoneId = 0, areaId = 0;
            player->GetZoneAndAreaId(zoneId, areaId);

            // Only low-level bots are sent home from enemy territory, plus anyone inside an
            // enemy capital. From level 20 on, contested-but-enemy zones such as the
            // Barrens are normal leveling ground (Ratchet, Alliance quests there).
            AreaTableEntry const* zoneEntry = zoneId ? GetAreaEntryByAreaID(zoneId) : nullptr;
            AreaTableEntry const* areaEntry = areaId ? GetAreaEntryByAreaID(areaId) : nullptr;
            bool inCapital = (zoneEntry && (zoneEntry->flags & AREA_FLAG_CAPITAL)) || (areaEntry && (areaEntry->flags & AREA_FLAG_CAPITAL));
            // enemy starter and early zones stay off-limits at any level (their guards and
            // quest givers are not leveling content): Elwynn, Dun Morogh, Teldrassil, Westfall,
            // Loch Modan, Darkshore, Durotar, Mulgore, Tirisfal, Silverpine
            static const std::set<uint32> earlyZones = { 12, 1, 141, 40, 38, 148, 14, 215, 85, 130 };
            if (isEnemyTerritory(zoneId, areaId) && (player->GetLevel() < 20 || inCapital || earlyZones.count(zoneId)))
            {
                TravelTarget* travelTarget = ai->GetAiObjectContext()->GetValue<TravelTarget*>("travel target")->Get();
                if (travelTarget)
                    travelTarget->SetStatus(TravelStatus::TRAVEL_STATUS_EXPIRED);

                // If the hearthstone is bound inside enemy territory too, "home" would
                // just send the bot back there, so use the race's starting area instead
                // and rebind the hearthstone to it.
                float hx = 0.0f, hy = 0.0f, hz = 0.0f;
                uint32 hmap = 0, hzone = 0, harea = 0;
                player->GetHomebindLocation(hx, hy, hz, hmap);
                sTerrainMgr.GetZoneAndAreaId(hzone, harea, hmap, hx, hy, hz);
                PlayerInfo const* start = sObjectMgr.GetPlayerInfo(player->getRace(), player->getClass());

                if (isEnemyTerritory(hzone, harea) && start)
                {
                    sLog.outBasic("Silvermoon: bot %s (level %u) was in enemy zone %u area %u and its home is too, sending it to its starting area",
                        player->GetName(), player->GetLevel(), zoneId, areaId);
                    WorldLocation startLoc(start->mapId, start->positionX, start->positionY, start->positionZ, start->orientation);
                    player->SetHomebindToLocation(startLoc, start->areaId);
                    ++silvermoon::Tp(silvermoon::TP_ENEMY_ZONE);
                    player->TeleportTo(start->mapId, start->positionX, start->positionY, start->positionZ, start->orientation);
                }
                else
                {
                    sLog.outBasic("Silvermoon: bot %s (level %u) was in enemy zone %u area %u, sending it home",
                        player->GetName(), player->GetLevel(), zoneId, areaId);
                    ++silvermoon::Tp(silvermoon::TP_ENEMY_ZONE);
                    player->TeleportToHomebind();
                }
            }
        }

        // Silvermoon patch: city watchdog. Bots that log in or hearth into a capital often
        // cannot path out (Thunder Bluff lifts, a goal on the other continent) and re-pick
        // goals in place for an hour or more; the level-zone check below only catches them
        // after two 45-90 minute checks. Every 2 minutes: a solo bot that has been in a
        // capital for 10+ minutes is sent to a level-appropriate zone.
        if (ai && sRandomPlayerbotMgr.IsRandomBot(player) && player->IsInWorld() && player->IsAlive() &&
            !player->IsTaxiFlying() && !player->IsBeingTeleported() && !player->InBattleGround() &&
            !player->InBattleGroundQueue() && !player->IsInCombat() && !player->GetGroup() &&
            !ai->HasRealPlayerMaster() && player->GetLevel() >= 10 &&
            player->GetMap() && player->GetMap()->IsContinent() &&
            !GetEventValue(bot, "silvermoon_city_check"))
        {
            SetEventValue(bot, "silvermoon_city_check", 1, 2 * MINUTE);
            if (ai->IsInCapitalCity())
            {
                uint32 since = GetEventValue(bot, "silvermoon_city_since");
                uint32 now = uint32(time(nullptr));
                if (!since)
                    SetEventValue(bot, "silvermoon_city_since", now, 2 * HOUR);
                else if (now - since >= 10 * MINUTE)
                {
                    sLog.outBasic("Silvermoon: bot %s (level %u) stuck in a city for %u minutes, sending it to a level-appropriate zone",
                        player->GetName(), player->GetLevel(), (now - since) / MINUTE);
                    TravelTarget* travelTarget = ai->GetAiObjectContext()->GetValue<TravelTarget*>("travel target")->Get();
                    if (travelTarget)
                        travelTarget->SetStatus(TravelStatus::TRAVEL_STATUS_EXPIRED);
                    ++silvermoon::Tp(silvermoon::TP_CITY);
                    if (!SilvermoonHubTeleport(player)) RandomTeleportForLevel(player, false);
                    SetEventValue(bot, "silvermoon_city_since", 0, 0);
                    SetEventValue(bot, "silvermoon_bind_home", 1, 10 * MINUTE);
                }
            }
            else if (GetEventValue(bot, "silvermoon_city_since"))
                SetEventValue(bot, "silvermoon_city_since", 0, 0);
        }

        // (stuck recovery and the no-progress watchdog run from SilvermoonFastProcessBot every 10 s)

        // Silvermoon patch: a random bot keeps a real player as its master after leaving that
        // player's group, and with it the player-bot strategy set ("chat" only for Velyna), so it
        // stands idle for days. Out of the group: no master, default random-bot strategies.
        if (ai && sRandomPlayerbotMgr.IsRandomBot(player) && player->IsInWorld() && ai->HasRealPlayerMaster() &&
            !SilvermoonDungeonOf(bot))
        {
            Player* master = ai->GetMaster();
            if (master && (!player->GetGroup() || !player->GetGroup()->IsMember(master->GetObjectGuid())))
            {
                sLog.outBasic("Silvermoon: bot %s left %s's group but kept them as master, freeing it", player->GetName(), master->GetName());
                ai->SetMaster(nullptr);
                ai->ResetStrategies(false);
            }
        }

        // Silvermoon patch: brain on saved strategies. A bot whose strategy lists were saved before
        // Phase 1 (ai_playerbot_db_store "nc", e.g. after a player gave it commands) loads that
        // list at login, which has no "silvermoon brain" (Reneliora, Nynitiz, Issanne, Zannor).
        // Every 5 minutes: a solo random bot that should have the brain gets it back.
        if (ai && sPlayerbotAIConfig.silvermoonBrain && sRandomPlayerbotMgr.IsRandomBot(player) && player->IsInWorld() &&
            !ai->HasRealPlayerMaster() && !SilvermoonDungeonOf(bot) && !GetEventValue(bot, "silvermoon_brain_check"))
        {
            SetEventValue(bot, "silvermoon_brain_check", 1, 5 * MINUTE);
            if (ai->HasStrategy("travel", BotState::BOT_STATE_NON_COMBAT) && !ai->HasStrategy("silvermoon brain", BotState::BOT_STATE_NON_COMBAT))
            {
                ai->ChangeStrategy("+silvermoon brain", BotState::BOT_STATE_NON_COMBAT);
                sLog.outBasic("Silvermoon: bot %s had no brain (saved strategies), added it", player->GetName());
            }
            // a solo bot left with almost no strategies (Velyna: non-combat "chat" only, idle for days,
            // likely after a group with a player ended): back to the defaults, brain included
            else if (!player->GetGroup() && !ai->HasStrategy("travel", BotState::BOT_STATE_NON_COMBAT) &&
                     !ai->HasStrategy("grind", BotState::BOT_STATE_NON_COMBAT) && !ai->HasStrategy("dungeon", BotState::BOT_STATE_NON_COMBAT))
            {
                ai->ResetStrategies(false);
                sLog.outBasic("Silvermoon: bot %s had no travel or grind strategy, reset it to the defaults", player->GetName());
            }
        }

        // Silvermoon patch: ghost watchdog. Some bots never make it back to their corpse
        // (Nynitiz and Beardo were ghosts for 40-55 hours). Every 2 minutes: a solo bot that
        // has been dead for 15+ minutes is revived where it stands.
        if (ai && sRandomPlayerbotMgr.IsRandomBot(player) && player->IsInWorld() && !player->IsAlive() &&
            !player->IsBeingTeleported() && !player->InBattleGround() && !ai->HasRealPlayerMaster() &&
            !SilvermoonDungeonOf(bot) && !GetEventValue(bot, "silvermoon_dead_check"))
        {
            SetEventValue(bot, "silvermoon_dead_check", 1, 2 * MINUTE);
            uint32 since = GetEventValue(bot, "silvermoon_dead_since");
            uint32 now = uint32(time(nullptr));
            if (!since)
                SetEventValue(bot, "silvermoon_dead_since", now, 2 * HOUR);
            else if (now - since >= 15 * MINUTE)
            {
                sLog.outBasic("Silvermoon: bot %s (level %u) dead for %u minutes, reviving it",
                    player->GetName(), player->GetLevel(), (now - since) / MINUTE);
                player->ResurrectPlayer(0.5f);
                player->SpawnCorpseBones();
                TravelTarget* travelTarget = ai->GetAiObjectContext()->GetValue<TravelTarget*>("travel target")->Get();
                if (travelTarget)
                    travelTarget->SetStatus(TravelStatus::TRAVEL_STATUS_EXPIRED);
                SetEventValue(bot, "silvermoon_dead_since", 0, 0);
            }
        }
        else if (ai && player->IsAlive() && GetEventValue(bot, "silvermoon_dead_since"))
            SetEventValue(bot, "silvermoon_dead_since", 0, 0);

        // Silvermoon patch: level-appropriate zones. With DisableRandomLevels = 1 the
        // stock "teleport for level" code below never runs, so bots only leave their
        // starter zone by wandering and the leaders end up grinding grey mobs. A bot
        // whose area is well below its level is teleported to a spot that fits its
        // level. Each faction's front-runners are checked more often, with a smaller
        // margin, so they keep progressing steadily.
        if (ai && sRandomPlayerbotMgr.IsRandomBot(player) && player->IsInWorld() && player->IsAlive() &&
            !player->IsTaxiFlying() && !player->IsBeingTeleported() && !player->InBattleGround() &&
            !player->InBattleGroundQueue() && !player->IsInCombat() && !player->GetGroup() &&
            !ai->HasRealPlayerMaster() && !ai->HasPlayerNearby() && player->GetLevel() >= 6 &&
            player->GetMap() && player->GetMap()->IsContinent() &&
            !GetEventValue(bot, "silvermoon_level_zone"))
        {
            bool frontRunner = player->GetLevel() >= g_silvermoonTopLevel[player->GetTeam() == ALLIANCE ? 0 : 1];
            SetEventValue(bot, "silvermoon_level_zone", 1, frontRunner ? urand(15 * MINUTE, 25 * MINUTE) : urand(45 * MINUTE, 90 * MINUTE));

            uint32 zoneId = 0, areaId = 0;
            player->GetZoneAndAreaId(zoneId, areaId);
            int32 areaLevel = 0;
            for (uint32 id : { areaId, zoneId })
            {
                AreaTableEntry const* entry = id ? GetAreaEntryByAreaID(id) : nullptr;
                if (entry && entry->area_level > 0)
                {
                    areaLevel = entry->area_level;
                    break;
                }
            }

            // Cities: a short visit (trainer, auction house, bank) is fine, but a bot still
            // in a capital at the next check has been idling there; send it out to level.
            bool lingering = false;
            if (ai->IsInCapitalCity())
            {
                lingering = GetEventValue(bot, "silvermoon_in_city") != 0;
                SetEventValue(bot, "silvermoon_in_city", lingering ? 0 : 1, lingering ? 0 : 3 * HOUR);
                areaLevel = 0;
            }
            else
                SetEventValue(bot, "silvermoon_in_city", 0, 0);

            int32 margin = frontRunner ? 3 : 5;
            bool outleveled = areaLevel > 0 && int32(player->GetLevel()) > areaLevel + margin;
            // An area's map level is often its town (Lakeshire 15) while the zone's mobs run
            // higher. If there are still several mobs worth XP nearby, the bot stays put.
            if (outleveled && !lingering)
            {
                std::list<Unit*> nearby;
                MaNGOS::AnyUnitInObjectRangeCheck check(player, 120.0f);
                MaNGOS::UnitListSearcher<MaNGOS::AnyUnitInObjectRangeCheck> searcher(nearby, check);
                Cell::VisitAllObjects(player, searcher, 120.0f);
                uint32 worthwhile = 0;
                for (Unit* unit : nearby)
                    if (unit->GetTypeId() == TYPEID_UNIT && unit->IsAlive() && unit->CanAttack(player) &&
                        int32(unit->GetLevel()) >= int32(player->GetLevel()) - 3 && int32(unit->GetLevel()) <= int32(player->GetLevel()) + 2)
                        ++worthwhile; // Silvermoon patch: barely-green mobs gave next to no XP and kept bots in old zones
                if (worthwhile >= 5)
                    outleveled = false;
            }
            // Phase 2b: an outleveled bot travels to a quest hub itself (Relocate goal); the teleport
            // is only the fallback after 3 failed trips
            bool fallback = false;
            if (outleveled && !lingering && sPlayerbotAIConfig.silvermoonTravel && !player->GetGroup())
            {
                if (SilvermoonRelocateFailures(bot) < 3)
                {
                    SilvermoonWantRelocate(bot);
                    outleveled = false;
                }
                else
                {
                    fallback = true;
                    SilvermoonResetRelocateFailures(bot);
                    ++silvermoon::Tp(silvermoon::TP_FALLBACK);
                    sLog.outBasic("Silvermoon: bot %s failed 3 trips to a quest hub, fallback teleport", player->GetName());
                }
            }
            if (lingering || outleveled)
            {
                sLog.outBasic("Silvermoon: bot %s (level %u%s) outleveled area %u (level %d), teleporting it to a level-appropriate zone",
                    player->GetName(), player->GetLevel(), frontRunner ? ", front-runner" : "", areaId, areaLevel);
                TravelTarget* travelTarget = ai->GetAiObjectContext()->GetValue<TravelTarget*>("travel target")->Get();
                if (travelTarget)
                    travelTarget->SetStatus(TravelStatus::TRAVEL_STATUS_EXPIRED);
                if (!fallback)
                    ++silvermoon::Tp(silvermoon::TP_LEVEL_ZONE);
                if (!SilvermoonHubTeleport(player)) RandomTeleportForLevel(player, false);
                SetEventValue(bot, "silvermoon_bind_home", 1, 10 * MINUTE);
            }
        }

        // Silvermoon patch: the reverse case. A bot (alive or dead) in an area well above
        // its level - wandered in, or followed a quest too far - dies over and over. Every
        // 3 minutes: if the area is more than 4 levels above it, revive it if needed and
        // send it to a level-appropriate zone. Left alone when a real player leads it or
        // when a group member is strong enough for the area.
        if (ai && sRandomPlayerbotMgr.IsRandomBot(player) && player->IsInWorld() && !ai->HasRealPlayerMaster() &&
            !player->IsTaxiFlying() && !player->IsBeingTeleported() && !player->InBattleGround() &&
            player->GetMap() && player->GetMap()->IsContinent() && !GetEventValue(bot, "silvermoon_too_high"))
        {
            SetEventValue(bot, "silvermoon_too_high", 1, 3 * MINUTE);
            uint32 zoneId = 0, areaId = 0;
            player->GetZoneAndAreaId(zoneId, areaId);
            int32 areaLevel = 0;
            for (uint32 id : { areaId, zoneId })
            {
                AreaTableEntry const* entry = id ? GetAreaEntryByAreaID(id) : nullptr;
                if (entry && entry->area_level > 0)
                {
                    areaLevel = entry->area_level;
                    break;
                }
            }
            bool covered = false;
            if (Group* group = player->GetGroup())
                for (GroupReference* ref = group->GetFirstMember(); ref; ref = ref->next())
                    if (Player* member = ref->getSource())
                        if (member != player && int32(member->GetLevel()) + 4 >= areaLevel)
                            covered = true;
            if (areaLevel > 0 && int32(player->GetLevel()) + 4 < areaLevel && !covered)
            {
                sLog.outBasic("Silvermoon: bot %s (level %u%s) is in area %u (level %d), far too dangerous, moving it",
                    player->GetName(), player->GetLevel(), player->IsAlive() ? "" : ", dead", areaId, areaLevel);
                if (!player->IsAlive())
                {
                    player->ResurrectPlayer(0.5f);
                    player->SpawnCorpseBones();
                }
                TravelTarget* travelTarget = ai->GetAiObjectContext()->GetValue<TravelTarget*>("travel target")->Get();
                if (travelTarget)
                    travelTarget->SetStatus(TravelStatus::TRAVEL_STATUS_EXPIRED);
                ++silvermoon::Tp(silvermoon::TP_TOO_DANGEROUS);
                if (!SilvermoonHubTeleport(player)) RandomTeleportForLevel(player, false);
                SetEventValue(bot, "silvermoon_bind_home", 1, 10 * MINUTE);
            }
        }

        // Silvermoon (S: "way too many Alliance bots in Hillsbrad"): every one of the 52 Alliance
        // bots there had its hearthstone in Southshore - bound by the old random rescue teleports,
        // before 1.1 - so hearth trips kept bringing level 20s back to a 32-39 hub. Every 30 minutes
        // a random bot whose hearthstone sits at a hub that doesn't fit its level (or the other
        // faction's) moves it to the inn of the nearest hub that does.
        if (ai && player->IsInWorld() && player->IsAlive() && !player->IsInCombat() && !player->GetGroup() &&
            !sPlayerbotAIConfig.IsFreeAltBot(player) && !ai->IsRealPlayer() && !GetEventValue(bot, "silvermoon_bindcheck"))
        {
            SetEventValue(bot, "silvermoon_bindcheck", 1, 30 * MINUTE);
            SilvermoonFixMisfitBind(player);
        }

        // Silvermoon patch: once a level-zone teleport has landed, make the new area the
        // bot's home. Before, the hearthstone stayed in the starter zone (the stock inn
        // rebind never worked), so bots hearthed back to Goldshire, Razor Hill or Kharanos
        // to sell or repair and stayed there.
        if (ai && player->IsInWorld() && !player->IsBeingTeleported() && player->IsAlive() &&
            GetEventValue(bot, "silvermoon_bind_home") && player->GetMap() && player->GetMap()->IsContinent())
        {
            uint32 zoneId = 0, areaId = 0;
            player->GetZoneAndAreaId(zoneId, areaId);
            int32 hereLevel = 0;
            for (uint32 id : { areaId, zoneId })
            {
                AreaTableEntry const* entry = id ? GetAreaEntryByAreaID(id) : nullptr;
                if (entry && entry->area_level > 0)
                {
                    hereLevel = entry->area_level;
                    break;
                }
            }
            // still in the old, low-level area: the teleport has not landed yet
            if (hereLevel <= 0 || hereLevel + 5 < int32(player->GetLevel()))
                goto silvermoonBindDone;
            SetEventValue(bot, "silvermoon_bind_home", 0, 0);
            WorldLocation home(player->GetMapId(), player->GetPositionX(), player->GetPositionY(), player->GetPositionZ(), player->GetOrientation());
            player->SetHomebindToLocation(home, areaId ? areaId : zoneId);
            sLog.outBasic("Silvermoon: bot %s (level %u) now calls area %u home", player->GetName(), player->GetLevel(), areaId);
        }
        silvermoonBindDone:;

}

// Called from RandomPlayerbotMgr::HandlePlayerbotConsoleCommand: true when it was a Silvermoon command.
bool RandomPlayerbotMgr::SilvermoonConsoleCommand(ChatHandler* handler, char const* args)
{
    // Silvermoon patch: ".rndbot inspect <name>" lists any character's equipped gear in chat
    // as item links (any faction, any distance, online or offline).
    if (std::string(args).rfind("inspect", 0) == 0)
    {
        std::string name = std::string(args).size() > 8 ? std::string(args).substr(8) : "";
        while (!name.empty() && name.back() == ' ')
            name.pop_back();
        if (name.empty() || !normalizePlayerName(name))
        {
            handler->SendSysMessage("Usage: .rndbot inspect <name>");
            return true;
        }
        static const char* slotNames[] = { "Head", "Neck", "Shoulders", "Shirt", "Chest", "Waist", "Legs", "Feet", "Wrists",
            "Hands", "Finger", "Finger", "Trinket", "Trinket", "Back", "Main hand", "Off hand", "Ranged", "Tabard" };
        static const char* qualityColor[] = { "ff9d9d9d", "ffffffff", "ff1eff00", "ff0070dd", "ffa335ee", "ffff8000", "ffe6cc80" };
        ObjectGuid guid = sObjectMgr.GetPlayerGuidByName(name);
        if (!guid)
        {
            handler->PSendSysMessage("No character named %s.", name.c_str());
            return true;
        }
        std::vector<std::pair<uint32, uint32>> gear; // slot, item entry
        uint32 level = 0;
        Player* target = sObjectMgr.GetPlayer(guid);
        if (target)
        {
            level = target->GetLevel();
            for (uint8 slot = 0; slot < EQUIPMENT_SLOT_END; ++slot)
                if (Item* item = target->GetItemByPos(INVENTORY_SLOT_BAG_0, slot))
                    gear.push_back(std::make_pair(slot, item->GetEntry()));
        }
        else
        {
            if (auto result = CharacterDatabase.PQuery("SELECT `level` FROM `characters` WHERE `guid` = '%u'", guid.GetCounter()))
                level = result->Fetch()[0].GetUInt32();
            if (auto result = CharacterDatabase.PQuery("SELECT `slot`, `item_template` FROM `character_inventory` WHERE `guid` = '%u' AND `bag` = 0 AND `slot` < %u ORDER BY `slot`", guid.GetCounter(), uint32(EQUIPMENT_SLOT_END)))
            {
                do
                    gear.push_back(std::make_pair(result->Fetch()[0].GetUInt32(), result->Fetch()[1].GetUInt32()));
                while (result->NextRow());
            }
        }
        handler->PSendSysMessage("|cff88ccff%s|r (level %u%s):", name.c_str(), level, target ? "" : ", offline");
        for (auto const& entry : gear)
        {
            ItemPrototype const* proto = sObjectMgr.GetItemPrototype(entry.second);
            if (!proto || entry.first >= EQUIPMENT_SLOT_END)
                continue;
            handler->PSendSysMessage("  %s: |c%s|Hitem:%u:0:0:0|h[%s]|h|r", slotNames[entry.first],
                qualityColor[proto->Quality < 7 ? proto->Quality : 1], proto->ItemId, proto->Name1);
        }
        return true;
    }

    // Silvermoon patch: ".rndbot lootwatch all|off" - in-game loot messages for every dungeon
    // and raid on the realm (spectating a character already shows its party's loot).
    if (std::string(args).rfind("lootwatch", 0) == 0)
    {
        Player* gm = handler->GetSession() ? handler->GetSession()->GetPlayer() : nullptr;
        if (!gm)
            return true;
        bool off = std::string(args).find("off") != std::string::npos;
        {
            std::lock_guard<std::mutex> guard(g_silvermoonLootWatchLock);
            if (off)
                g_silvermoonLootWatch.erase(gm->GetGUIDLow());
            else
                g_silvermoonLootWatch[gm->GetGUIDLow()] = 0;
        }
        handler->SendSysMessage(off ? "Dungeon loot messages off." : "Dungeon loot messages on for every dungeon and raid.");
        return true;
    }

    // Silvermoon patch: ".rndbot spectate <name>" keeps the GM next to that character
    // wherever it goes (teleports along when it gets 25+ yards away or changes map).
    // ".rndbot spectate off" (or no name) stops.
    if (std::string(args).rfind("spectate", 0) == 0)
    {
        Player* gm = handler->GetSession() ? handler->GetSession()->GetPlayer() : nullptr;
        if (!gm)
            return true;
        std::string name = std::string(args).size() > 9 ? std::string(args).substr(9) : "";
        while (!name.empty() && name.back() == ' ')
            name.pop_back();
        if (name.empty() || name == "off")
        {
            {
                std::lock_guard<std::mutex> guard(g_silvermoonLootWatchLock);
                auto watch = g_silvermoonLootWatch.find(gm->GetGUIDLow());
                if (watch != g_silvermoonLootWatch.end() && watch->second)
                    g_silvermoonLootWatch.erase(watch);
            }
            g_silvermoonSpectate.erase(gm->GetObjectGuid());
            handler->SendSysMessage("Spectating stopped.");
            return true;
        }
        if (!normalizePlayerName(name))
            return true;
        Player* target = sObjectAccessor.FindPlayerByName(name.c_str());
        if (!target || target == gm)
        {
            handler->PSendSysMessage("%s is not online.", name.c_str());
            return true;
        }
        g_silvermoonSpectate[gm->GetObjectGuid()] = target->GetObjectGuid();
        {
            // dungeon loot of the party you follow shows up in your chat
            std::lock_guard<std::mutex> guard(g_silvermoonLootWatchLock);
            g_silvermoonLootWatch[gm->GetGUIDLow()] = target->GetGUIDLow();
        }
        handler->PSendSysMessage("Spectating %s. Stop with .rndbot spectate off (tip: .gm on, .gm visible off, .gm fly on).", target->GetName());
        return true;
    }

    // Silvermoon patch: ".rndbot join <bot> <party member>" puts an online random bot into the
    // dungeon party of another bot (same faction, party not full): it joins the group, commits
    // to the same run and is brought to that member inside the party's copy of the dungeon.
    if (std::string(args).rfind("join", 0) == 0)
    {
        std::vector<std::string> words;
        split(words, std::string(args), " ");
        if (words.size() < 3 || !normalizePlayerName(words[1]) || !normalizePlayerName(words[2]))
        {
            handler->SendSysMessage("Usage: .rndbot join <bot> <party member>");
            return true;
        }
        Player* joiner = sObjectMgr.GetPlayer(sObjectMgr.GetPlayerGuidByName(words[1]));
        Player* member = sObjectMgr.GetPlayer(sObjectMgr.GetPlayerGuidByName(words[2]));
        if (!joiner || !member || !joiner->IsInWorld() || !member->IsInWorld())
        {
            handler->SendSysMessage("Both characters must be online.");
            return true;
        }
        if (!joiner->GetPlayerbotAI() || !sRandomPlayerbotMgr.IsRandomBot(joiner) || joiner->GetPlayerbotAI()->HasRealPlayerMaster())
        {
            handler->PSendSysMessage("%s is not a free random bot.", joiner->GetName());
            return true;
        }
        uint32 map = sRandomPlayerbotMgr.GetEventValue(member->GetGUIDLow(), "silvermoon_dungeon");
        Group* group = member->GetGroup();
        if (!map || !group)
        {
            handler->PSendSysMessage("%s is not in a dungeon party.", member->GetName());
            return true;
        }
        if (joiner->GetTeam() != member->GetTeam())
        {
            handler->SendSysMessage("They are not on the same faction.");
            return true;
        }
        for (auto const& entry : g_silvermoonDungeons)
            if (entry.second.map == map && joiner->GetLevel() > entry.second.maxLevel + 3)
            {
                handler->PSendSysMessage("%s (level %u) is over that dungeon's level range (up to %u).", joiner->GetName(), joiner->GetLevel(), entry.second.maxLevel);
                return true;
            }
        if (joiner->GetGroup() != group)
        {
            if (group->IsFull())
            {
                handler->PSendSysMessage("%s's party is full.", member->GetName());
                return true;
            }
            if (Group* old = joiner->GetGroup())
                old->RemoveMember(joiner->GetObjectGuid(), 0);
            if (joiner->GetMapId() != map)
                joiner->UnbindInstance(map);
            if (!group->AddMember(joiner->GetObjectGuid(), joiner->GetName()))
            {
                handler->SendSysMessage("Could not add the bot to the party.");
                return true;
            }
        }
        uint32 partyId = sRandomPlayerbotMgr.GetEventValue(member->GetGUIDLow(), "silvermoon_dungeon_party");
        if (!partyId)
            partyId = member->GetGUIDLow();
        sRandomPlayerbotMgr.SetEventValue(joiner->GetGUIDLow(), "silvermoon_dungeon", map, 150 * MINUTE);
        sRandomPlayerbotMgr.SetEventValue(joiner->GetGUIDLow(), "silvermoon_dungeon_party", partyId, 150 * MINUTE);
        sRandomPlayerbotMgr.SetEventValue(joiner->GetGUIDLow(), "silvermoon_dungeon_wipes", 0, 0);
        if (!joiner->IsAlive())
        {
            joiner->ResurrectPlayer(1.0f);
            joiner->SpawnCorpseBones();
        }
        if (member->GetMapId() == map)
            joiner->TeleportTo(map, member->GetPositionX(), member->GetPositionY(), member->GetPositionZ(), member->GetOrientation());
        handler->PSendSysMessage("%s joined %s's dungeon party (%u members).", joiner->GetName(), member->GetName(), group->GetMembersCount());
        return true;
    }

    // Silvermoon patch: ".rndbot dungeon <rfc|wc|dm> <horde|alliance>" forms a party of five
    // online random bots of the right level (a tank, a healer and three others where the
    // classes allow), makes the highest-level one leader and teleports them inside.
    if (std::string(args).rfind("dungeon", 0) == 0)
    {
        std::vector<std::string> words;
        split(words, std::string(args), " ");
        auto dungeon = words.size() > 1 ? g_silvermoonDungeons.find(words[1]) : g_silvermoonDungeons.end();
        bool alliance = words.size() > 2 && words[2] == "alliance";
        if (dungeon == g_silvermoonDungeons.end())
        {
            {
                std::string keys;
                for (auto const& entry : g_silvermoonDungeons)
                    keys += (keys.empty() ? "" : "|") + entry.first;
                handler->PSendSysMessage("Usage: .rndbot dungeon <%s> <horde|alliance>", keys.c_str());
            }
            return true;
        }
        SilvermoonDungeon const& d = dungeon->second;
        std::vector<Player*> pool;
        sRandomPlayerbotMgr.ForEachPlayerbot([&](Player* p)
        {
            if (p && p->IsInWorld() && p->IsAlive() && !p->InBattleGround() && p->GetMap() && p->GetMap()->IsContinent() &&
                IsAlliance(p->getRace()) == alliance && p->GetLevel() >= d.minLevel + 1 && p->GetLevel() <= d.maxLevel && // Silvermoon: +2, the 13-14s kept dying to the Searing Blade; 1.8.19: and 1 under the top (S: an upper cap)
                p->GetPlayerbotAI() && !p->GetPlayerbotAI()->HasRealPlayerMaster() &&
                !sRandomPlayerbotMgr.SilvermoonDungeonOf(p->GetGUIDLow())) // already on a dungeon run: leave that party alone
                pool.push_back(p);
        });
        // 1.8.19 (S: "an upper level cap on rndbot dungeon - prioritise more level-appropriate people"): the
        // party was the highest-level bots in range (Deadmines 17-26: all 25-26s, out-levelling the quests and
        // loot). Bots nearest the dungeon's sweet spot - a level above the middle of its range - come first.
        int32 ideal = int32(d.minLevel + d.maxLevel) / 2 + 1;
        std::sort(pool.begin(), pool.end(), [ideal](Player* a, Player* b)
        {
            // 1.8.23 (S: "too restrictive - SMGY doesn't need only 30s, should be a range"): everyone within 3 levels
            // of the sweet spot counts the same (a mix across the range); only the edges come after them
            int32 da = std::max(0, std::abs(int32(a->GetLevel()) - ideal) - 3), db = std::max(0, std::abs(int32(b->GetLevel()) - ideal) - 3);
            if (da != db)
                return da < db;
            return (a->GetGUIDLow() * 2654435761u) < (b->GetGUIDLow() * 2654435761u);   // shuffled, not highest first
        });
        std::vector<Player*> party;
        auto take = [&](std::function<bool(Player*)> want)
        {
            for (auto it = pool.begin(); it != pool.end(); ++it)
                if (want(*it)) { party.push_back(*it); pool.erase(it); return; }
        };
        // The tank comes first: the warrior or paladin nearest the dungeon's level (the pool is
        // sorted that way since 1.8.19), and it leads and pulls. The rest are then picked at or below the
        // tank's level where possible, so the tank is the highest level in the party; only when
        // there are not enough such bots do higher-level ones fill the remaining places.
        take([](Player* p) { return p->getClass() == CLASS_WARRIOR || p->getClass() == CLASS_PALADIN; });                           // tank
        uint32 tankLevel = party.empty() ? 255 : party.front()->GetLevel();
        auto isHealer = [](Player* p) { return p->getClass() == CLASS_PRIEST || p->getClass() == CLASS_SHAMAN || p->getClass() == CLASS_DRUID; };
        size_t before = party.size();
        take([&](Player* p) { return isHealer(p) && p->GetLevel() <= tankLevel; });                                               // healer
        if (party.size() == before)
            take(isHealer);
        // no priest, shaman or druid online at this level: a paladin heals instead (a party of two
        // paladins went in with neither one healing)
        auto isPaladin = [](Player* p) { return p->getClass() == CLASS_PALADIN; };
        if (party.size() == before)
            take([&](Player* p) { return isPaladin(p) && p->GetLevel() <= tankLevel; });
        if (party.size() == before)
            take(isPaladin);
        Player* healer = party.size() > before ? party.back() : nullptr;
        while (party.size() < 5 && !pool.empty())
        {
            before = party.size();
            take([&](Player* p) { return p->GetLevel() <= tankLevel; });
            if (party.size() == before)
                take([](Player*) { return true; });
        }
        if (party.size() < 3)
        {
            handler->PSendSysMessage("Only %u suitable bots online for that dungeon.", uint32(party.size()));
            return true;
        }
        for (Player* p : party)
        {
            if (Group* old = p->GetGroup())
                old->RemoveMember(p->GetObjectGuid(), 0);
            // a fresh copy of the dungeon for the new party, so several parties can run at once
            p->UnbindInstance(d.map);
        }
        Player* leader = party.front();
        Group* group = new Group;
        if (!group->Create(leader->GetObjectGuid(), leader->GetName()))
        {
            delete group;
            handler->SendSysMessage("Could not create the group.");
            return true;
        }
        sObjectMgr.AddGroup(group);
        std::ostringstream names;
        for (Player* p : party)
        {
            if (p != leader)
                group->AddMember(p->GetObjectGuid(), p->GetName());
            names << p->GetName() << " (" << p->GetLevel() << ") ";
        }
        for (Player* p : party)
        {
            if (TravelTarget* t = p->GetPlayerbotAI()->GetAiObjectContext()->GetValue<TravelTarget*>("travel target")->Get())
                t->SetStatus(TravelStatus::TRAVEL_STATUS_EXPIRED);
            p->TeleportTo(d.map, d.x, d.y, d.z, d.o);
            // commit to the dungeon for up to 2.5 hours (see the dungeon watchdog)
            sRandomPlayerbotMgr.SetEventValue(p->GetGUIDLow(), "silvermoon_dungeon", d.map, 150 * MINUTE);
            sRandomPlayerbotMgr.SetEventValue(p->GetGUIDLow(), "silvermoon_dungeon_party", leader->GetGUIDLow(), 150 * MINUTE);
            sRandomPlayerbotMgr.SetEventValue(p->GetGUIDLow(), "silvermoon_dungeon_wipes", 0, 0);
            // roles: 1 = tank (the first pick, a warrior/paladin/druid), 2 = healer (the healer pick:
            // a priest/shaman/druid, or a paladin when none is online), 3 = damage
            uint32 role = 3;
            uint8 cls = p->getClass();
            if (p == party.front() && (cls == CLASS_WARRIOR || cls == CLASS_PALADIN || cls == CLASS_DRUID))
                role = 1;
            else if (p == healer)
                role = 2;
            sRandomPlayerbotMgr.SetEventValue(p->GetGUIDLow(), "silvermoon_dungeon_role", role, 150 * MINUTE);
            SilvermoonStockUp(p);
        }
        sLog.outBasic("Silvermoon: dungeon party for map %u: %s", d.map, names.str().c_str());
        handler->PSendSysMessage("Sent into the dungeon: %s", names.str().c_str());
        return true;
    }

    return false;
}
