#include "playerbot/playerbot.h"
#include "Mercenary.h"
#include "playerbot/AiFactory.h"
#include "playerbot/RandomPlayerbotMgr.h"
#include "playerbot/PlayerbotSecurity.h"
#include "Chat/Chat.h"
#include "Groups/Group.h"
#include "Server/DBCStores.h"
#include <cstdlib>
#include <algorithm>
#include <ctime>
#include <mutex>
#include <sstream>
#include <unordered_map>
#include <vector>

using namespace ai;

namespace
{
    struct Contract
    {
        uint32 master = 0;
        uint32 rate = 0;
        time_t paidUntil = 0;
        time_t invitedAt = 0;
        time_t lastAccept = 0;
        bool joined = false;
        std::string name;
    };
    std::mutex mercLock;
    std::unordered_map<uint32, Contract> contracts;   // bot guid -> contract

    Player* Online(uint32 guid)
    {
        Player* p = sObjectMgr.GetPlayer(ObjectGuid(HIGHGUID_PLAYER, guid));
        return p && p->IsInWorld() ? p : nullptr;
    }

    void Tell(Player* master, std::string const& text)
    {
        if (master && master->GetSession())
            ChatHandler(master->GetSession()).SendSysMessage(("|cffffd100Mercenary:|r " + text).c_str());
    }

    std::string Money(uint32 copper)
    {
        std::ostringstream out;
        if (copper >= 10000)
            out << copper / 10000 << "g ";
        if (copper >= 100)
            out << (copper / 100) % 100 << "s ";
        out << copper % 100 << "c";
        return out.str();
    }

    bool InMastersGroup(Player* bot, Player* master)
    {
        return bot && master && bot->GetGroup() && bot->GetGroup() == master->GetGroup();
    }

    // could this bot be hired by this player now
    bool Hireable(Player* bot, Player* master)
    {
        if (!bot || !master || bot == master || !bot->IsInWorld() || !bot->GetPlayerbotAI() || !bot->GetSession())
            return false;
        if (!sRandomPlayerbotMgr.IsRandomBot(bot) || sRandomPlayerbotMgr.SilvermoonDungeonOf(bot->GetGUIDLow()))
            return false;
        if (bot->GetGroup() || bot->GetGroupInvite() || bot->InBattleGround() || bot->InBattleGroundQueue() || !bot->IsAlive())
            return false;
        if (bot->GetTeam() != master->GetTeam() || !bot->GetMap() || !bot->GetMap()->IsContinent())
            return false;
        if (std::abs(int32(bot->GetLevel()) - int32(master->GetLevel())) > 3)
            return false;
        if (contracts.count(bot->GetGUIDLow()))
            return false;
        // would it take your invite at all (level and gear checks)
        return bot->GetPlayerbotAI()->GetSecurity()->CheckLevelFor(PlayerbotSecurityLevel::PLAYERBOT_SECURITY_INVITE, true, master);
    }

    // 1.8.13 (S: the list should say the role - tank, dps, healer)
    std::string Role(Player* bot)
    {
        if (!bot)
            return "";
        // 1.8.17 (S: "why is there only DPS in the hire list"): the role checks look at group strategies a bot
        // only has in a group - out of one, everyone read as DPS. The talent tree with the most points says it:
        // protection warriors and paladins and feral druids tank; holy/discipline priests, holy paladins,
        // restoration druids and shamans heal
        int tab = AiFactory::GetPlayerSpecTab(bot);
        switch (bot->getClass())
        {
            case CLASS_WARRIOR: return tab == 2 ? "Tank" : "DPS";
            case CLASS_PALADIN: return tab == 1 ? "Tank" : tab == 0 ? "Healer" : "DPS";
            case CLASS_DRUID:   return tab == 1 ? "Tank" : tab == 2 ? "Healer" : "DPS";
            case CLASS_PRIEST:  return tab == 2 ? "DPS" : "Healer";
            case CLASS_SHAMAN:  return tab == 2 ? "Healer" : "DPS";
            default:            return "DPS";
        }
    }

    void SendLeave(Player* bot)
    {
        if (!bot)
            return;
        if (bot->GetPlayerbotAI())
            bot->GetPlayerbotAI()->DoSpecificAction("leave", Event(), true);
        if (Group* g = bot->GetGroup())
            g->RemoveMember(bot->GetObjectGuid(), 0);
    }
}

uint32_t ai::SilvermoonMercRate(uint32_t level)
{
    return 100 + 2 * level * level;   // S: "steeper" (was 50 + level x level)
}

bool ai::SilvermoonIsMerc(uint32_t botGuid)
{
    std::lock_guard<std::mutex> guard(mercLock);
    auto it = contracts.find(botGuid);
    return it != contracts.end() && it->second.joined;
}

bool ai::SilvermoonMercCommand(Player* master, std::string const& param, std::string& reply, std::vector<std::string>& messages)
{
    std::stringstream ss(param);
    std::string verb;
    ss >> verb;
    std::lock_guard<std::mutex> guard(mercLock);
    if (verb == "list")
    {
        std::vector<std::pair<float, Player*>> found;
        for (auto const& entry : sRandomPlayerbotMgr.GetAllBots())
        {
            Player* bot = entry.second;
            if (!Hireable(bot, master))
                continue;
            float d = bot->GetMapId() == master->GetMapId() ? bot->GetDistance(master) : 100000.0f;
            found.push_back({ d, bot });
        }
        std::sort(found.begin(), found.end(), [](auto const& a, auto const& b) { return a.first < b.first; });
        // 1.8.17 (S: "show a few from each category"): the 3 nearest of each role - tanks, healers, then DPS
        {
            std::vector<std::pair<float, Player*>> picked;
            for (char const* want : { "Tank", "Healer", "DPS" })
            {
                uint32 n = 0;
                for (auto const& f : found)
                    if (n < 3 && Role(f.second) == want)
                    {
                        picked.push_back(f);
                        ++n;
                    }
            }
            found = picked;
        }
        std::string msg = "SMMERC\tL;";
        bool first = true;
        for (size_t i = 0; i < found.size() && i < 12; ++i)
        {
            Player* bot = found[i].second;
            std::string where;
            if (AreaTableEntry const* area = GetAreaEntryByAreaID(bot->GetZoneId()))
                where = area->area_name[0];
            if (found[i].first < 100000.0f)
                where += " (" + std::to_string(uint32(found[i].first)) + " yd)";
            for (char& ch : where)
                if (ch == '|' || ch == '^' || ch == ';' || ch == '\t')
                    ch = ' ';
            std::string part = std::to_string(bot->GetGUIDLow()) + "|" + bot->GetName() + "|" + std::to_string(uint32(bot->getClass())) + "|" +
                std::to_string(bot->GetLevel()) + "|" + Role(bot) + "|" + std::to_string(SilvermoonMercRate(bot->GetLevel())) + "|" + where.substr(0, 40);
            if (!first && msg.size() + part.size() > 200)
            {
                messages.push_back(msg);
                msg = "SMMERC\tL+;";
                first = true;
            }
            msg += (first ? "" : "^") + part;
            first = false;
        }
        messages.push_back(msg);
        reply = found.empty() ? "No one of your level is free for hire right now." : std::to_string(std::min<size_t>(found.size(), 12)) + " for hire.";
    }
    else if (verb == "hire")
    {
        uint32 g = 0;
        ss >> g;
        Player* bot = Online(g);
        if (!Hireable(bot, master))
        {
            reply = "That one isn't for hire any more.";
            return true;
        }
        Group* grp = master->GetGroup();
        if (grp && grp->GetMembersCount() >= (grp->IsRaidGroup() ? 40u : 5u))
        {
            reply = "Your group is full.";
            return true;
        }
        if (grp && grp->GetLeaderGuid() != master->GetObjectGuid())
        {
            reply = "Only the group leader can hire.";
            return true;
        }
        uint32 rate = SilvermoonMercRate(bot->GetLevel());
        if (master->GetMoney() < rate)
        {
            reply = std::string(bot->GetName()) + " wants " + Money(rate) + " an hour, paid up front - you have " + Money(master->GetMoney()) + ".";
            return true;
        }
        master->ModifyMoney(-int32(rate));
        bot->ModifyMoney(int32(rate));
        Contract& c = contracts[g];
        c.master = master->GetGUIDLow();
        c.rate = rate;
        c.invitedAt = time(nullptr);
        c.paidUntil = c.invitedAt + HOUR;
        c.name = bot->GetName();
        WorldPacket p;
        p << std::string(bot->GetName());
        p << uint32(0);
        master->GetSession()->HandleGroupInviteOpcode(p);
        // 1.8.14 (S: "hire should immediately add them to the group, no invite necessary, transfer payment and
        // summon the bot to me"): it takes the invite at once and is brought to you
        if (bot->GetGroupInvite() && bot->GetPlayerbotAI())
            bot->GetPlayerbotAI()->DoSpecificAction("accept invitation", Event(), true);
        sLog.outBasic("Silvermoon: %s hired %s (level %u) for %u copper an hour", master->GetName(), bot->GetName(), bot->GetLevel(), rate);
        if (InMastersGroup(bot, master))
        {
            c.joined = true;
            if (master->GetMap() && !bot->IsInCombat() && (bot->GetMapId() != master->GetMapId() || bot->GetDistance(master) > 20.0f))
                bot->TeleportTo(master->GetMapId(), master->GetPositionX(), master->GetPositionY(), master->GetPositionZ(), master->GetOrientation());
            bot->GetPlayerbotAI()->TellPlayer(master, "For " + Money(rate) + " an hour, I'm yours.");
            reply = "Paid " + Money(rate) + " to " + bot->GetName() + " for the first hour; in your group and on the way to you.";
        }
        else
            reply = "Paid " + Money(rate) + " to " + bot->GetName() + " for the first hour; waiting for it to join.";
    }
    else if (verb == "fire")
    {
        uint32 g = 0;
        ss >> g;
        auto it = contracts.find(g);
        if (it == contracts.end() || it->second.master != master->GetGUIDLow())
            return false;
        reply = it->second.name + " is let go (the hour already paid stays paid).";
        Player* bot = Online(g);
        contracts.erase(it);
        SendLeave(bot);
    }
    else if (verb != "show")
        return false;
    // your hired bots
    std::string msg = "SMMERC\tC;";
    time_t now = time(nullptr);
    bool first = true;
    for (auto const& [g, c] : contracts)
    {
        if (c.master != master->GetGUIDLow())
            continue;
        Player* bot = Online(g);
        std::string part = std::to_string(g) + "|" + c.name + "|" + std::to_string(bot ? uint32(bot->getClass()) : 0u) + "|" +
            std::to_string(bot ? bot->GetLevel() : 0u) + "|" + Role(bot) + "|" + std::to_string(c.rate) + "|" +
            std::to_string(c.paidUntil > now ? uint32((c.paidUntil - now) / MINUTE) : 0u) + (c.joined ? "" : " (invited)");
        if (!first && msg.size() + part.size() > 200)
        {
            messages.push_back(msg);
            msg = "SMMERC\tC+;";
            first = true;
        }
        msg += (first ? "" : "^") + part;
        first = false;
    }
    messages.push_back(msg);
    if (reply.empty())
        reply = "OK.";
    return true;
}

void ai::SilvermoonMercTick()
{
    std::lock_guard<std::mutex> guard(mercLock);
    time_t now = time(nullptr);
    for (auto it = contracts.begin(); it != contracts.end();)
    {
        Contract& c = it->second;
        Player* bot = Online(it->first);
        Player* master = Online(c.master);
        std::string end;
        if (!master)
            end = "you logged out";
        else if (!bot)
            end = "it logged out";
        else if (!c.joined)
        {
            if (InMastersGroup(bot, master))
            {
                c.joined = true;
                Tell(master, c.name + " joined your group for " + Money(c.rate) + " an hour.");
                bot->GetPlayerbotAI()->TellPlayer(master, "For " + Money(c.rate) + " an hour, I'm yours.");
                // it comes to you (a summon, like a meeting stone)
                if (master->GetMap() && !bot->IsInCombat() &&
                    (bot->GetMapId() != master->GetMapId() || bot->GetDistance(master) > 20.0f))
                    bot->TeleportTo(master->GetMapId(), master->GetPositionX(), master->GetPositionY(), master->GetPositionZ(), master->GetOrientation());
            }
            else if (now - c.invitedAt > 90)
            {
                // never joined: the money goes back
                uint32 back = std::min<uint32>(c.rate, bot->GetMoney());
                bot->ModifyMoney(-int32(back));
                master->ModifyMoney(int32(back));
                Tell(master, c.name + " didn't join; " + Money(back) + " returned.");
                it = contracts.erase(it);
                continue;
            }
            else if (bot->GetGroupInvite() && now - c.lastAccept >= 5)
            {
                c.lastAccept = now;
                bot->GetPlayerbotAI()->DoSpecificAction("accept invitation", Event(), true);
            }
            ++it;
            continue;
        }
        else if (!InMastersGroup(bot, master))
            end = "it left your group";
        else if (now >= c.paidUntil)
        {
            if (master->GetMoney() >= c.rate)
            {
                master->ModifyMoney(-int32(c.rate));
                bot->ModifyMoney(int32(c.rate));
                c.paidUntil += HOUR;
                Tell(master, "Paid " + c.name + " " + Money(c.rate) + " for another hour.");
                sLog.outBasic("Silvermoon: %s paid %s %u copper for another hour", master->GetName(), c.name.c_str(), c.rate);
            }
            else
            {
                bot->GetPlayerbotAI()->TellPlayer(master, "No pay, no blade. Good luck out there.");
                end = "you couldn't pay the next hour (" + Money(c.rate) + ")";
            }
        }
        if (!end.empty())
        {
            Tell(master, c.name + "'s contract ended: " + end + ".");
            if (bot && master && InMastersGroup(bot, master))
                SendLeave(bot);
            else if (bot && !master && bot->GetGroup())
                SendLeave(bot);
            sLog.outBasic("Silvermoon: mercenary %s's contract ended: %s", c.name.c_str(), end.c_str());
            it = contracts.erase(it);
            continue;
        }
        ++it;
    }
}
