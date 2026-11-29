#pragma once
#include "playerbot/strategy/actions/ChooseTravelTargetAction.h"
#include "playerbot/silvermoon/GoalScorer.h"

namespace ai
{
    // One scored destination.
    struct SilvermoonScoredGoal
    {
        TravelDestination* destination = nullptr;
        WorldPosition* position = nullptr;
        silvermoon::GoalKind kind = silvermoon::GoalKind::Other;
        silvermoon::GoalScore score;
    };

    // Flattens a fetched list nearest-first, keeps active destinations (at most 40, one per
    // destination), and scores them. Sorted best first.
    std::vector<SilvermoonScoredGoal> SilvermoonScoreGoals(Player* bot, PlayerbotAI* ai, PartitionedTravelList& list);

    // Scores a single destination at a given distance (used to re-score the current goal).
    SilvermoonScoredGoal SilvermoonScoreOne(Player* bot, PlayerbotAI* ai, TravelDestination* destination, WorldPosition* position, float distance);

    // Writes one decision row (the chosen goal and up to two runners-up) to the decision log.
    void SilvermoonLogDecision(Player* bot, SilvermoonScoredGoal const& chosen, SilvermoonScoredGoal const* runnerUp1,
        SilvermoonScoredGoal const* runnerUp2, std::string const& reasonPrefix = "");

    // True when the bot has delivered mail with items or money from a real player (not a bot or
    // the auction house): the brain then goes to a mailbox without waiting.
    bool SilvermoonHasPlayerMail(Player* bot);
    bool SilvermoonGoalIsFight(Player* bot);   // 1.8.17: your character's current goal is grinding or a kill/loot objective

    // Leaves a destination out of this bot's goal lists for a while (Phase 2a stuck give-up).
    void SilvermoonSkipDestination(uint32 guid, TravelDestination* destination, time_t seconds);
    // a quest the bot just took (follow-up priority: its nearby objectives score higher for a while)
    void SilvermoonNoteNewQuest(uint32 guid, uint32 questId);

    // resurrection sickness (S, 1.6.20): a solo bot doesn't fight, quest or gather until it wears off.
    // It walks to the nearest friendly inn (when it can get there in time) and waits there, or sits
    // where it is. True when the rule applies to this bot now.
    bool SilvermoonResSickRestApplies(Player* bot);
    // the inn trip chosen for it (pointer compared only, never read)
    bool SilvermoonIsResSickTrip(uint32 guid, TravelDestination* destination);

    // "choose goal": picks the best-scoring destination from the goal list (brain step 5).
    class ChooseGoalAction : public ChooseTravelTargetAction
    {
    public:
        ChooseGoalAction(PlayerbotAI* ai) : ChooseTravelTargetAction(ai, "choose goal") {}
        virtual bool Execute(Event& event) override;
        virtual bool isUseful() override;
    };
}
