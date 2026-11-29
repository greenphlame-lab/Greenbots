#include "playerbot/playerbot.h"
#include "SurviveStrategy.h"
#include "Policies.h"
#include <map>
#include <mutex>
#include <unordered_map>
#include <cmath>
#include <algorithm>
#include <array>
#include <deque>
#include <vector>
#include "playerbot/RandomPlayerbotMgr.h"
#include "Tools/Formulas.h"
#include "playerbot/TravelMgr.h"
#include "Entities/Creature.h"
#include "Entities/Pet.h"
#include "Server/DBCStores.h"
#include "Spells/SpellMgr.h"

using namespace ai;

void SurviveStrategy::InitCombatTriggers(std::list<TriggerNode*>& triggers)
{
    triggers.push_back(new TriggerNode(
        "very often",
        NextAction::array(0, new NextAction("silvermoon flee outmatched", ACTION_EMERGENCY + 5), NULL)));
    // guards (S, 1.6.20): always run from a guard, above walking past greys, below the lifesavers
    // (Vanish, Blink, Ice Block... still go first when low)
    triggers.push_back(new TriggerNode(
        "very often",
        NextAction::array(0, new NextAction("silvermoon flee guard", ACTION_EMERGENCY + 5.8f), NULL)));
    // gathering past grey mobs (S): above the flee step, below the lifesavers
    triggers.push_back(new TriggerNode(
        "very often",
        NextAction::array(0, new NextAction("silvermoon walk past greys", ACTION_EMERGENCY + 5.5f), NULL)));
    // lifesavers for every class (S: Mommy, a paladin, died to a level 6 Kobold Miner with Divine
    // Protection, Blessing of Protection and Lay on Hands all ready) - above the flee step
    triggers.push_back(new TriggerNode(
        "very often",
        NextAction::array(0, new NextAction("silvermoon lifesaver", ACTION_EMERGENCY + 6), NULL)));
    // rotation (S, 1.7): your priority list, above the class rotations (they top out around
    // ACTION_HIGH + 5), below moving into range, interrupts, heals and the lifesavers
    triggers.push_back(new TriggerNode(
        "very often",
        NextAction::array(0, new NextAction("silvermoon rotation", ACTION_HIGH + 8), NULL)));
    // policies (S): your "use a potion below X% health"
    triggers.push_back(new TriggerNode(
        "very often",
        NextAction::array(0, new NextAction("silvermoon policy potion", ACTION_EMERGENCY + 4), NULL)));
}

// lifesavers (S audit, 2026-11-24): every class's escape or survival button, in order, below 25%
// health in a fight. It runs above the flee step (which otherwise ran first and the bot died running
// with Intimidating Shout, Vanish, Ice Block, Divine Protection... still ready). "target": cast on
// the enemy instead of on itself.
namespace
{
    struct Saver { char const* spell; bool target; };
    std::vector<Saver> const& SaversFor(uint8 cls)
    {
        static const std::map<uint8, std::vector<Saver>> savers = {
            { CLASS_PALADIN, { { "divine shield", false }, { "divine protection", false }, { "blessing of protection", false }, { "lay on hands", false } } },
            { CLASS_WARRIOR, { { "intimidating shout", false }, { "shield wall", false }, { "last stand", false }, { "retaliation", false } } },
            { CLASS_ROGUE,   { { "vanish", false }, { "evasion", false }, { "blind", true }, { "gouge", true } } },
            { CLASS_MAGE,    { { "ice block", false }, { "frost nova", false }, { "blink", false }, { "mana shield", false } } },
            { CLASS_PRIEST,  { { "power word: shield", false }, { "psychic scream", false }, { "desperate prayer", false }, { "flash heal", false } } },
            { CLASS_WARLOCK, { { "death coil", true }, { "howl of terror", false }, { "fear", true } } },
            { CLASS_HUNTER,  { { "feign death", false }, { "scatter shot", true }, { "wing clip", true } } },
            { CLASS_DRUID,   { { "frenzied regeneration", false }, { "entangling roots", true }, { "regrowth", false }, { "healing touch", false } } },
            { CLASS_SHAMAN,  { { "lesser healing wave", false }, { "healing wave", false }, { "earthbind totem", false } } } };
        static const std::vector<Saver> none;
        auto it = savers.find(cls);
        return it == savers.end() ? none : it->second;
    }
}

bool LifesaverAction::isUseful()
{
    return bot->IsAlive() && bot->IsInCombat() && bot->GetHealthPercent() < 25.0f;
}

bool LifesaverAction::Execute(Event& event)
{
    Unit* enemy = bot->GetVictim();
    // "current target" holds a guid (asking it for a Unit* crashed the server, 2026-11-24)
    if (!enemy)
        enemy = ai->GetUnit(AI_VALUE(ObjectGuid, "current target"));
    for (Saver const& s : SaversFor(bot->getClass()))
    {
        Unit* on = s.target ? enemy : bot;
        if (!on)
            continue;
        // 1.8.5 (S: running away at low health, Chino turned round and re-engaged - Gouge at 15% health,
        // then died): a saver cast on the enemy is only used when it's already in that spell's reach - a
        // melee one (Gouge, Wing Clip) never turns a fleeing bot round to walk back into the fight
        if (s.target && on != bot)
        {
            std::string sp = s.spell;
            float reach = (sp == "gouge" || sp == "wing clip") ? 5.0f : sp == "blind" ? 10.0f : 30.0f;
            if (bot->GetDistance(on) > reach || !bot->HasInArc(on, M_PI_F / 2))
                continue;
        }
        // area spells around the caster (Frost Nova, Psychic Scream, Intimidating Shout...) never
        // passed the cast check on the bot itself - 0 uses in the audit with 86 mages and 92 priests
        // knowing them: try them on the enemy too
        if (!s.target && enemy && !ai->CanCastSpell(s.spell, bot, 0))
            on = enemy;
        if (ai->CanCastSpell(s.spell, on, 0) && ai->CastSpell(s.spell, on))
        {
            sLog.outBasic("Silvermoon: lifesaver: %s (level %u, class %u) used %s at %.0f%% health", bot->GetName(), bot->GetLevel(),
                uint32(bot->getClass()), s.spell, bot->GetHealthPercent());
            return true;
        }
    }
    // a Healthstone, any class
    if (AI_VALUE2(uint32, "item count", "healthstone") > 0 && ai->DoSpecificAction("healthstone", Event("silvermoon lifesaver"), true))
    {
        sLog.outBasic("Silvermoon: lifesaver: %s used a healthstone at %.0f%% health", bot->GetName(), bot->GetHealthPercent());
        return true;
    }
    return false;
}

bool PolicyRotationAction::Pick(std::string& name, Unit*& target)
{
    if (!bot->IsAlive() || !bot->IsInCombat() || !SilvermoonIsOwn(bot) || bot->IsNonMeleeSpellCasted(true))
        return false;
    // "current target" holds a guid (S, 1.7.1: asking it for a Unit* gave a null value and crashed the server)
    Unit* enemy = ai->GetUnit(AI_VALUE(ObjectGuid, "current target"));
    if (!enemy || !enemy->IsAlive() || !bot->CanAttack(enemy))
        return false;
    for (auto const& [spell, cond] : SilvermoonRotationFor(bot->GetGUIDLow()))
    {
        uint32 id = AI_VALUE2(uint32, "spell id", spell);
        if (!id || !bot->HasSpell(id))
            continue;
        bool positive = IsPositiveSpell(id);
        Unit* t = positive ? (Unit*)bot : enemy;
        // conditions are bits that must all hold (see SilvermoonPolicy::rotation)
        if ((cond & 1) && ai->HasAura(spell, t, false, !positive))
            continue;                       // not active: still on
        if ((cond & 2) && enemy->GetHealthPercent() >= 20.0f)
            continue;
        if ((cond & 4) && bot->GetHealthPercent() >= 50.0f)
            continue;
        if ((cond & 8) && enemy->GetHealthPercent() < 90.0f)
            continue;
        if ((cond & 32) && !enemy->IsNonMeleeSpellCasted(false))
            continue;
        // target is humanoid (1.8.1, S: Pick Pocket "just if humanoid")
        if ((cond & 128) && enemy->GetCreatureType() != CREATURE_TYPE_HUMANOID)
            continue;
        // combo points (1.8.1, S: rogue finishers "if x combo points"): N * 256 = at least N
        if (uint32 cp = (cond >> 8) & 7)
            if (bot->GetComboPoints() < cp)
                continue;
        if (cond & 64)
        {
            uint32 n = 0;
            for (ObjectGuid const& guid : AI_VALUE(std::list<ObjectGuid>, "attackers"))
                if (Unit* u = ai->GetUnit(guid))
                    if (u->IsAlive())
                        ++n;
            if (n < 2)
                continue;
        }
        if (cond & 16)
        {
            // the class's own condition (1.7.1): the trigger its default rotation uses for this spell
            std::string trig = SilvermoonDefaultTrigger(bot, spell);
            if (!trig.empty())
            {
                Trigger* tr = context->GetTrigger(trig);
                if (!tr || !tr->IsActive())
                    continue;
            }
        }
        if (!ai->CanCastSpell(id, t, 0))
            continue;
        name = spell;
        target = t;
        return true;
    }
    return false;
}

void SurviveStrategy::InitNonCombatTriggers(std::list<TriggerNode*>& triggers)
{
    // above the class buffs (ACTION_HIGH and below), below eating, drinking and healing
    triggers.push_back(new TriggerNode(
        "often",
        NextAction::array(0, new NextAction("silvermoon rotation buff", ACTION_HIGH + 9), NULL)));
}

std::string PolicyRotationBuffAction::Pick()
{
    if (!bot->IsAlive() || bot->IsInCombat() || !SilvermoonIsOwn(bot) || bot->IsMounted() || bot->IsTaxiFlying() ||
        bot->IsNonMeleeSpellCasted(true) || bot->getStandState() != UNIT_STAND_STATE_STAND)
        return "";
    for (auto const& [spell, cond] : SilvermoonRotationFor(bot->GetGUIDLow()))
    {
        if (!(cond & 1))
            continue;
        // 1.8.18b (S: "he's still stealthing while pathing to nodes - do a deeper dive"): THIS was the stealth
        // all along. Chino's rotation has "Stealth: not active", and this out-of-combat step keeps every
        // "not active" self-buff on the list up - so it re-stealthed him whenever stealth dropped, whatever the
        // trip, errand or gather order (the stealth checks fixed in 1.8.7-1.8.17 only govern the rogue's own
        // stealth step). Stealth-type spells are left to that step, which knows when sneaking makes sense.
        {
            std::string lower = spell;
            std::transform(lower.begin(), lower.end(), lower.begin(), ::tolower);
            if (lower == "stealth" || lower == "prowl" || lower == "shadowmeld" || lower == "vanish")
                continue;
        }
        uint32 id = AI_VALUE2(uint32, "spell id", spell);
        if (!id || !bot->HasSpell(id) || !IsPositiveSpell(id))
            continue;
        if (ai->HasAura(spell, bot))
            continue;
        if (!ai->CanCastSpell(id, bot, 0))
            continue;
        return spell;
    }
    return "";
}

bool PolicyRotationBuffAction::isUseful()
{
    return !Pick().empty();
}

bool PolicyRotationBuffAction::Execute(Event& event)
{
    std::string spell = Pick();
    return !spell.empty() && ai->CastSpell(spell, bot);
}

bool PolicyRotationAction::isUseful()
{
    std::string name;
    Unit* target = nullptr;
    return Pick(name, target);
}

bool PolicyRotationAction::Execute(Event& event)
{
    std::string name;
    Unit* target = nullptr;
    if (!Pick(name, target))
        return false;
    return ai->CastSpell(name, target);
}

bool PolicyPotionAction::isUseful()
{
    if (!bot->IsAlive() || !bot->IsInCombat() || !SilvermoonIsOwn(bot))
        return false;
    SilvermoonPolicy p = SilvermoonPolicyFor(bot->GetGUIDLow());
    uint8 at = p.potionAt ? p.potionAt : 20;
    return bot->GetHealthPercent() < float(at) && AI_VALUE2(uint32, "item count", "healing potion") > 0;
}

bool PolicyPotionAction::Execute(Event& event)
{
    return ai->DoSpecificAction("healing potion", Event("silvermoon policy potion"), true);
}

namespace ai { uint8 SilvermoonTravelRules(Player* bot); float SilvermoonGatherOrderFactor(uint32 guid, uint32 skill); bool SilvermoonGoActive(Player* bot); }

bool WalkPastGreysAction::isUseful()
{
    if (!bot->IsAlive() || !bot->IsInCombat() || !SilvermoonIsOwn(bot))
        return false;
    // gathering or travelling (S, 1.7.1: Mommy stopped to fight a grey level 9 mob on her way to the
    // herbalism trainer), with "ignore grey mobs" on (travel bit 2 clear = greys ignored)
    bool gathering = SilvermoonGatherOrderFactor(bot->GetGUIDLow(), 182) > 1.0f || SilvermoonGatherOrderFactor(bot->GetGUIDLow(), 186) > 1.0f;
    bool goTrip = SilvermoonGoActive(bot);
    if (!gathering && !goTrip && !AI_VALUE(bool, "travel target traveling"))
        return false;
    uint8 rules = SilvermoonTravelRules(bot);
    bool walkGreys = !(rules & 2);
    // 1.7.1 (S: "avoid mobs while travelling" and she still fought on the way to Stormwind): with
    // that policy on, a trip also walks on past ordinary mobs that jump it - not elites, nothing
    // more than 2 levels above it, at most 2 of them - while above half health
    bool walkMobs = (rules & 1) != 0;
    if (!walkGreys && !walkMobs)
        return false;
    if (bot->GetHealthPercent() < (walkMobs ? 50.0f : 40.0f))
        return false;                     // hurt: fight it out (the flee and lifesaver steps decide)
    TravelTarget* target = AI_VALUE(TravelTarget*, "travel target");
    if (!target || !target->GetPosition() || target->GetPosition()->getMapId() != bot->GetMapId())
        return false;
    uint32 attackers = 0;
    for (ObjectGuid const& guid : AI_VALUE(std::list<ObjectGuid>, "attackers"))
    {
        Unit* u = ai->GetUnit(guid);
        if (!u || !u->IsAlive())
            continue;
        if (u->GetTypeId() != TYPEID_UNIT)
            return false;                 // a player: the normal fight
        bool grey = !MaNGOS::XP::Gain(bot, (Creature*)u);
        if (grey ? !walkGreys : (!walkMobs || ((Creature*)u)->IsElite() || int32(u->GetLevel()) > int32(bot->GetLevel()) + 2))
            return false;                 // a mob it doesn't walk past: the normal fight
        ++attackers;
    }
    return attackers > 0 && attackers <= (walkMobs ? 2u : 99u);
}

bool WalkPastGreysAction::Execute(Event& event)
{
    TravelTarget* target = AI_VALUE(TravelTarget*, "travel target");
    WorldPosition* to = target ? target->GetPosition() : nullptr;
    if (!to)
        return false;
    bot->AttackStop();
    SET_AI_VALUE(ObjectGuid, "current target", ObjectGuid());
    return MoveTo(to->getMapId(), to->getX(), to->getY(), to->getZ(), false, false, false, true);
}

bool FleeOutmatchedAction::isUseful()
{
    if (!bot->IsAlive() || !bot->IsInCombat() || bot->InBattleGround())
        return false;
    if (bot->GetGroup() && bot->GetGroup()->GetMembersCount() > 1)
        return false;
    bool own = SilvermoonIsOwn(bot);
    if (!own && (ai->HasRealPlayerMaster() || !sRandomPlayerbotMgr.IsRandomBot(bot)))
        return false;
    if (sRandomPlayerbotMgr.SilvermoonDungeonOf(bot->GetGUIDLow()))
        return false;
    // policies (S): your flee rules - N or more mobs on it, or health under X%
    if (own)
    {
        // defaults (S): flee from 2 or more mobs, or below 30% health
        SilvermoonPolicy p = SilvermoonPolicyFor(bot->GetGUIDLow());
        if (!p.fleeHealth) p.fleeHealth = 30;
        if (!p.fleeMobs) p.fleeMobs = 2;
        // 1.8.14 (S: Chino's gathering deaths - 60 in 5 hours to level 6-7 Wendigos at the Grizzled Den, one every
        // 3 minutes from the moment 1.8.13's break-off flee went live): mobs well below the character (5+ levels)
        // don't count toward "flee from N mobs" - running from greys only let them hit his back. And a flee that
        // isn't shaking them off (still hit 12 s after breaking off, health above the flee line) gives up for 30 s:
        // it fights instead.
        uint32 n = 0;
        for (ObjectGuid const& guid : AI_VALUE(std::list<ObjectGuid>, "attackers"))
            if (Unit* u = ai->GetUnit(guid))
                if (u->IsAlive() && u->GetTypeId() == TYPEID_UNIT && int32(u->GetLevel()) > int32(bot->GetLevel()) - 5)
                    ++n;
        static std::mutex fleeLock;
        static std::unordered_map<uint32, std::pair<time_t, time_t>> fleeState;   // first break-off, fight until
        bool lowHealth = bot->GetHealthPercent() < float(p.fleeHealth);
        if (!lowHealth && n >= p.fleeMobs)
        {
            std::lock_guard<std::mutex> guard(fleeLock);
            auto& st = fleeState[bot->GetGUIDLow()];
            time_t now = time(nullptr);
            if (now < st.second)
                return false;                              // fighting it out for now
            if (!st.first || now - st.first > 60)
                st.first = now;                            // a new flee
            else if (now - st.first >= 12)
            {
                st = { 0, now + 30 };                      // not shaking them off - fight
                return false;
            }
        }
        if (lowHealth || n >= p.fleeMobs)
        {
            // logged at most every 30 seconds, so the policy can be checked (S: "not firing")
            static std::mutex logLock;
            static std::unordered_map<uint32, time_t> lastLog;
            std::lock_guard<std::mutex> guard(logLock);
            time_t& last = lastLog[bot->GetGUIDLow()];
            if (time(nullptr) - last >= 30)
            {
                last = time(nullptr);
                sLog.outBasic("Silvermoon: %s flee policy: %u mobs on it, %.0f%% health (flee from %u, below %u%%)",
                    bot->GetName(), n, bot->GetHealthPercent(), uint32(p.fleeMobs), uint32(p.fleeHealth));
            }
            return true;
        }
    }
    for (ObjectGuid const& guid : AI_VALUE(std::list<ObjectGuid>, "attackers"))
    {
        Unit* attacker = ai->GetUnit(guid);
        if (attacker && attacker->IsAlive() && attacker->GetTypeId() == TYPEID_UNIT &&
            int32(attacker->GetLevel()) >= int32(bot->GetLevel()) + 4)
            return true;
    }
    return false;
}

// 1.8.13 (S: "Mommy has flee from 2 or more mobs but didn't flee" - the policy fired, 3 mobs at 96%
// health): the stock flee only steps a few yards out of melee to kite and turns back to the fight. Your
// characters now break off: stop attacking and run 45 yards straight away from the middle of the pack
// (trying angles to either side when that way is blocked), again while the mobs are still on it.
// 1.8.14 (S: "Chino not properly running away from 4 mobs, ran deeper into the cave rather than toward the
// entrance"): straight away from the pack can be further in. Your characters leave a trail - where they
// stood every 3 seconds out of combat, the last 2 minutes - and flee back along it: the newest trail point
// 30+ yards off that's farther from the pack than they are (the way they came in). The straight-away run is
// the fallback when there's no such point.
static std::mutex g_trailLock;
static std::unordered_map<uint32, std::deque<std::array<float, 4>>> g_trail;   // map, x, y, z

void ai::SilvermoonTrail(Player* bot)
{
    if (!bot || bot->IsInCombat() || !bot->IsAlive() || bot->IsTaxiFlying())
        return;
    std::lock_guard<std::mutex> guard(g_trailLock);
    auto& trail = g_trail[bot->GetGUIDLow()];
    std::array<float, 4> here = { float(bot->GetMapId()), bot->GetPositionX(), bot->GetPositionY(), bot->GetPositionZ() };
    if (!trail.empty() && trail.back()[0] == here[0] && std::hypot(trail.back()[1] - here[1], trail.back()[2] - here[2]) < 4.0f)
        return;
    trail.push_back(here);
    while (trail.size() > 40)
        trail.pop_front();
}

bool FleeOutmatchedAction::Execute(Event& event)
{
    if (!SilvermoonIsOwn(bot))
        return FleeAction::Execute(event);
    static std::mutex runLock;
    static std::unordered_map<uint32, time_t> runAt;
    {
        std::lock_guard<std::mutex> guard(runLock);
        time_t& at = runAt[bot->GetGUIDLow()];
        if (bot->IsMoving() && time(nullptr) - at < 3)
            return true;                                       // still running from the last order
        at = time(nullptr);
    }
    float cx = 0.0f, cy = 0.0f;
    uint32 n = 0;
    for (ObjectGuid const& guid : AI_VALUE(std::list<ObjectGuid>, "attackers"))
        if (Unit* u = ai->GetUnit(guid))
            if (u->IsAlive())
            {
                cx += u->GetPositionX();
                cy += u->GetPositionY();
                ++n;
            }
    if (!n)
        return FleeAction::Execute(event);
    cx /= n;
    cy /= n;
    {
        std::array<float, 4> back = { -1.0f, 0.0f, 0.0f, 0.0f };
        {
            std::lock_guard<std::mutex> guard(g_trailLock);
            auto it = g_trail.find(bot->GetGUIDLow());
            float mine = std::hypot(bot->GetPositionX() - cx, bot->GetPositionY() - cy);
            if (it != g_trail.end())
                for (auto p = it->second.rbegin(); p != it->second.rend(); ++p)
                    if ((*p)[0] == float(bot->GetMapId()) && std::hypot((*p)[1] - bot->GetPositionX(), (*p)[2] - bot->GetPositionY()) >= 30.0f &&
                        std::hypot((*p)[1] - cx, (*p)[2] - cy) > mine + 10.0f)
                    {
                        back = *p;
                        break;
                    }
        }
        if (back[0] >= 0.0f)
        {
            bot->AttackStop();
            SET_AI_VALUE(ObjectGuid, "current target", ObjectGuid());
            if (MoveTo(bot->GetMapId(), back[1], back[2], back[3], false, false, false, true))
            {
                sLog.outBasic("Silvermoon: %s breaks off and runs back the way it came from %u mobs (%.0f%% health)", bot->GetName(), n, bot->GetHealthPercent());
                return true;
            }
        }
    }
    float away = std::atan2(bot->GetPositionY() - cy, bot->GetPositionX() - cx);
    for (float off : { 0.0f, 0.6f, -0.6f, 1.2f, -1.2f, 1.8f, -1.8f })
    {
        float x = bot->GetPositionX() + std::cos(away + off) * 45.0f;
        float y = bot->GetPositionY() + std::sin(away + off) * 45.0f;
        float z = bot->GetMap()->GetHeight(x, y, bot->GetPositionZ() + 10.0f);
        if (z < bot->GetPositionZ() - 30.0f || z > bot->GetPositionZ() + 30.0f)
            continue;                                          // a cliff or a wall that way
        bot->AttackStop();
        SET_AI_VALUE(ObjectGuid, "current target", ObjectGuid());
        if (MoveTo(bot->GetMapId(), x, y, z, false, false, false, true))
        {
            sLog.outBasic("Silvermoon: %s breaks off and runs from %u mobs (%.0f%% health)", bot->GetName(), n, bot->GetHealthPercent());
            return true;
        }
    }
    return FleeAction::Execute(event);
}

// guards and the other faction's NPCs (S, 1.6.20): 458 bot deaths in a day were to guards
// (Astranaar Sentinels 241, Hillsbrad Footmen 51, Ghost Walker Braves 46...), and more to enemy
// quest givers and town NPCs the bots had pulled
uint8 ai::SilvermoonFactionNpcKind(Player* bot, Unit* unit)
{
    if (!bot || !unit || unit->GetTypeId() != TYPEID_UNIT || !unit->GetOwnerGuid().IsEmpty())
        return 0;
    Creature* creature = (Creature*)unit;
    if (creature->IsGuard())
        return 1;
    FactionTemplateEntry const* ft = unit->GetFactionTemplateEntry();
    if (!ft)
        return 0;
    uint32 own = bot->GetTeam() == ALLIANCE ? FACTION_GROUP_MASK_ALLIANCE : FACTION_GROUP_MASK_HORDE;
    uint32 other = bot->GetTeam() == ALLIANCE ? FACTION_GROUP_MASK_HORDE : FACTION_GROUP_MASK_ALLIANCE;
    uint32 sides = ft->factionGroupMask | ft->friendGroupMask;
    return ((sides & other) && !(sides & own)) ? 2 : 0;
}

Unit* FleeGuardAction::GuardOnBot()
{
    for (Unit* attacker : bot->getAttackers())
        if (attacker && attacker->IsAlive() && SilvermoonFactionNpcKind(bot, attacker) == 1)
            return attacker;
    return nullptr;
}

bool FleeGuardAction::isUseful()
{
    if (!bot->IsAlive() || !bot->IsInCombat() || bot->InBattleGround())
        return false;
    return GuardOnBot() != nullptr;
}

bool FleeGuardAction::Execute(Event& event)
{
    Unit* guard = GuardOnBot();
    if (!guard)
        return false;
    {
        // logged at most every 30 seconds per bot
        static std::mutex logLock;
        static std::unordered_map<uint32, time_t> lastLog;
        std::lock_guard<std::mutex> lock(logLock);
        time_t& last = lastLog[bot->GetGUIDLow()];
        if (time(nullptr) - last >= 30)
        {
            last = time(nullptr);
            sLog.outBasic("Silvermoon: %s (level %u) runs from guard %s (entry %u) at %.0f%% health", bot->GetName(), bot->GetLevel(),
                guard->GetName(), guard->GetEntry(), bot->GetHealthPercent());
        }
    }
    bot->AttackStop();
    if (Pet* pet = bot->GetPet())
        pet->AttackStop();
    SET_AI_VALUE(ObjectGuid, "current target", ObjectGuid());
    if (Flee(guard))
        return true;
    // no flee point found: run straight away from the guard
    float angle = guard->GetAngle(bot);
    float x = bot->GetPositionX() + cos(angle) * 30.0f;
    float y = bot->GetPositionY() + sin(angle) * 30.0f;
    return MoveTo(bot->GetMapId(), x, y, bot->GetPositionZ(), false, false, false, true);
}
