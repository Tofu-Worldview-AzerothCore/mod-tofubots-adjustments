/*
 * mod-tofubots-adjustments (Tofu Worldview): group credit for the player kills of two Grizzly Hills dailies, Keep 'Em on Their Heels (12284, Horde) and Kick 'Em While They're Down (12289, Alliance).
 *
 * The core (OutdoorPvPGH::HandleKill) gives a player kill in Grizzly Hills only to the killer, or to the owner when a pet or another controlled unit made it. Here every other member of the killer's party or raid, bots included, gets it too, under the killer's own conditions (the victim is not gray to the member, and the member's side has the quest in progress) and within group reward distance of the victim. The killer is always left out, so nobody is credited twice. In a raid group the core counts these quests, the killer's too, only with Quests.IgnoreRaid = 1. No conf keys.
 *
 * The hook runs at the end of Unit::Kill on the victim's map thread; only members on that map are touched.
 */

#include "Group.h"
#include "OutdoorPvP.h"
#include "Player.h"
#include "QuestDef.h"
#include "ScriptMgr.h"

namespace
{
    // As in the core's OutdoorPvPGH.h, which modules cannot include.
    constexpr uint32 QUEST_KEEP_EM_ON_THEIR_HEELS = 12284;
    constexpr uint32 QUEST_KICK_EM_WHILE_THEYRE_DOWN = 12289;
    constexpr uint32 NPC_PLAYER_KILL_CREDIT = 27453;
}

class TofuGrizzlyPvPCredit_UnitScript : public UnitScript
{
public:
    TofuGrizzlyPvPCredit_UnitScript() : UnitScript("TofuGrizzlyPvPCredit_UnitScript", true, { UNITHOOK_ON_UNIT_DEATH }) {}

    void OnUnitDeath(Unit* unit, Unit* killer) override
    {
        if (!unit || !killer || killer == unit || !unit->IsPlayer())
            return;
        Player* killerPlayer = killer->GetCharmerOrOwnerPlayerOrPlayerItself();
        if (!killerPlayer || killerPlayer == unit)
            return;
        Group* group = killerPlayer->GetGroup();
        if (!group)
            return;
        // The core's own condition: the killer stands in a zone that the Grizzly Hills PvP script runs (394).
        OutdoorPvP* pvp = killerPlayer->GetOutdoorPvP();
        if (!pvp || pvp->GetTypeId() != OUTDOOR_PVP_GH)
            return;

        Player* victim = unit->ToPlayer();
        for (GroupReference* ref = group->GetFirstMember(); ref; ref = ref->next())
        {
            Player* member = ref->GetSource();
            if (!member || member == killerPlayer || member == victim || !member->IsAtGroupRewardDistance(victim))
                continue;
            if (member->GetTeamId() == victim->GetTeamId() || !member->isHonorOrXPTarget(victim))
                continue;
            uint32 const questId = member->GetTeamId() == TEAM_ALLIANCE ? QUEST_KICK_EM_WHILE_THEYRE_DOWN : QUEST_KEEP_EM_ON_THEIR_HEELS;
            if (member->GetQuestStatus(questId) == QUEST_STATUS_INCOMPLETE)
                member->KilledMonsterCredit(NPC_PLAYER_KILL_CREDIT);
        }
    }
};

void AddSC_tofubots_grizzly_pvp_credit()
{
    new TofuGrizzlyPvPCredit_UnitScript();
}
