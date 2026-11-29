#ifndef PLAYER_BOT_SUPPORT_H
#define PLAYER_BOT_SUPPORT_H

#include "Define.h"

class Player;

namespace PlayerBots
{
struct BotTalentBuild;

bool BuffNearbyParty(Player& caster);
uint32 GetRefreshmentSpell(Player const& player, bool drink);
bool UpdateClassMode(Player& player, BotTalentBuild const& build, bool fighting);
}

#endif
