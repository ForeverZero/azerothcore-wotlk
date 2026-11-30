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
    TimePoint NextPetCommandCheck{};
    ObjectGuid FollowTarget;
};

bool BuffNearbyParty(Player& caster);
uint32 GetRefreshmentSpell(Player const& player, bool drink);
bool UpdateClassMode(Player& player, BotTalentBuild const& build, bool fighting, bool initializing = false);
bool PrepareForCombat(Player& player, BotTalentBuild const& build);
bool PrepareHunterPet(Player& player, uint32& entry);
bool ResurrectNearbyParty(Player& player);
ObjectGuid SelectCombatTarget(Player& player, Player& owner, BotTalentBuild const& build);
void StopCombatPet(Player& player);
void UpdateCombat(Player& player, Player& owner, BotTalentBuild const& build, ObjectGuid target,
    BotCombatState& state, TimePoint now);
}

#endif
