/*
 * This file is part of the AzerothCore Project. See AUTHORS file for Copyright information
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful, but WITHOUT
 * ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or
 * FITNESS FOR A PARTICULAR PURPOSE. See the GNU General Public License for
 * more details.
 *
 * You should have received a copy of the GNU General Public License along
 * with this program. If not, see <http://www.gnu.org/licenses/>.
 */

#ifndef DEF_ICECROWN_LICH_KING_DATA_H
#define DEF_ICECROWN_LICH_KING_DATA_H

#include "Define.h"

namespace IcecrownLichKing
{
enum Phase : uint8
{
    PHASE_NONE                  = 0,
    PHASE_INTRO                 = 1,
    PHASE_ONE                   = 2,
    PHASE_TWO                   = 3,
    PHASE_THREE                 = 4,
    PHASE_TRANSITION            = 5,
    PHASE_FROSTMOURNE           = 6, // only set on heroic mode when all players are sent into frostmourne
    PHASE_OUTRO                 = 7,
};

enum Data : uint32
{
    PhaseData = 1
};

inline constexpr uint32 Encounter = 12;
inline constexpr uint32 NecroticPlague = 70337;
inline constexpr uint32 NecroticPlagueJump = 70338;
inline constexpr uint32 Valkyr = 36609;
inline constexpr uint32 Strangulate = 36598;
}

#endif
