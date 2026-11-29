#pragma once
#include <cstdint>
#include <string>
#include <vector>

class Player;

// Mercenaries (1.8.12, S: "a mercenary hire functionality where i can pay bots silver per hour on a
// level-based scaling route to be in my grp and money goes from my pocket to theirs, hourly flat fee
// then over time"). A random bot of your level (3 either side) and faction joins your group for pay.
// The first hour is paid when you hire, then another hour every hour while it stays; the money moves
// from your character to the bot's (nothing is made or lost). Rate: 1 silver + 2 x level x level copper
// an hour (level 20: 9s, level 30: 19s, level 40: 33s, level 60: 73s). When you can't pay the next hour, or
// you log out, the bot leaves; kicking it ends the contract (the hour already paid isn't returned).
//
// Chat command (the Hire window whispers it): ".bot pol merc list | hire <guid> | fire <guid> | show".
// The window gets "SMMERC\tL;<guid>|<name>|<class>|<level>|<role>|<rate>|<where>^..." (candidates, then
// "SMMERC\tL+;..." lines) and "SMMERC\tC;<guid>|<name>|<class>|<level>|<role>|<rate>|<minutes left>^..."
// (your hired bots).
namespace ai
{
    uint32_t SilvermoonMercRate(uint32_t level);
    bool SilvermoonMercCommand(Player* master, std::string const& param, std::string& reply, std::vector<std::string>& messages);
    // every 10 s: joins, hourly pay, leaving
    void SilvermoonMercTick();
    // hired by a player right now (its master stays that player)
    bool SilvermoonIsMerc(uint32_t botGuid);
}
