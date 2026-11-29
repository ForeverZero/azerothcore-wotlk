#ifndef PLAYER_BOT_SUPPORT_H
#define PLAYER_BOT_SUPPORT_H

#include "Define.h"
#include "Duration.h"
#include "ObjectGuid.h"

class Player;

namespace PlayerBots
{
struct BotTalentBuild;

struct BotCombatState
{
    TimePoint NextPositionCheck{};
};

bool BuffNearbyParty(Player& caster);
uint32 GetRefreshmentSpell(Player const& player, bool drink);
bool UpdateClassMode(Player& player, BotTalentBuild const& build, bool fighting);
bool PrepareForCombat(Player& player, BotTalentBuild const& build);
ObjectGuid SelectCombatTarget(Player const& player, Player const& owner, BotTalentBuild const& build);
void UpdateCombat(Player& player, Player const& owner, BotTalentBuild const& build, ObjectGuid target,
    BotCombatState& state, TimePoint now);
}

#endif
