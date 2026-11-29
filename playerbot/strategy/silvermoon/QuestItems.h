#pragma once
#include <cstdint>
#include <string>

class Player;
namespace ai { class WorldPosition; }

// Quest items used on their targets (1.8.14, S: "can we fix bots not using quest items on objects" - The
// Sacred Flame stalled 50 times with 0 finished: its Etched Phial has to be used at the flame). For a quest in
// the log, the items it gives or asks for that have a use spell are matched to what that spell needs: a
// spell focus (an object such as the Sacred Flame, by its focus id) or its script targets (named creatures
// or objects, alive or dead). When one is in reach the bot uses the item on it.
namespace ai
{
    // every bot, at most every 15 s: use a carried quest item on its target when one is in reach
    void SilvermoonUseQuestItems(Player* bot);
    // where a quest's item gets used, nearest spawn on this map (for the action queue's travel); false if
    // the quest has no such item or no known spot
    bool SilvermoonQuestItemSpot(Player* bot, uint32_t questId, WorldPosition& where, std::string& what);
}
