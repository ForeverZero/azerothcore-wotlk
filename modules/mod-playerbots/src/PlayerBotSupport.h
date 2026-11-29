#ifndef PLAYER_BOT_SUPPORT_H
#define PLAYER_BOT_SUPPORT_H

#include "Define.h"

class Player;

namespace PlayerBots
{
bool BuffNearbyParty(Player& caster);
uint32 GetRefreshmentSpell(Player const& player, bool drink);
}

#endif
