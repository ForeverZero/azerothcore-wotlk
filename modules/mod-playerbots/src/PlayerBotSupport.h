#ifndef PLAYER_BOT_SUPPORT_H
#define PLAYER_BOT_SUPPORT_H

#include "Define.h"
#include "Duration.h"
#include "ObjectGuid.h"
#include "Position.h"
#include <optional>

class Player;
class Unit;

namespace PlayerBots
{
struct BotTalentBuild;

struct BotEncounterDecision
{
    ObjectGuid Target;
    bool Pause = false;
    bool StopCombat = false;
    bool ControlsPosition = false;
    bool ArenaTank = false;
};

struct BotOnyxiaState
{
    ObjectGuid Boss;
    uint32 BreathSpell = 0;
    TimePoint BreathClear{};
    TimePoint EruptionClear{};
};

struct BotEyeVehicleState
{
    ObjectGuid Mount;
    ObjectGuid DiskTarget;
    TimePoint NextUpdate{};
    uint32 SurgeSequence = 0;
    bool ShieldedForSurge = false;
};

struct BotRaidVehicleState
{
    ObjectGuid Seat;
    TimePoint NextUpdate{};
    std::optional<Position> Destination;
};

struct BotCombatState
{
    TimePoint NextPositionCheck{};
    TimePoint NextPetCommandCheck{};
    TimePoint NextEncounterCheck{};
    ObjectGuid FollowTarget;
    BotEncounterDecision Encounter;
    std::optional<Position> MechanicDestination;
    BotOnyxiaState Onyxia;
    BotEyeVehicleState EyeVehicle;
    BotRaidVehicleState UlduarVehicle;
    BotRaidVehicleState IcecrownVehicle;
    ObjectGuid IcecrownSavedShirt;
    ObjectGuid IcecrownLandingShip;
    Position IcecrownLandingOffset;
    TimePoint IcecrownLandingUntil{};
    std::optional<Position> UlduarVezaxCrash;
    TimePoint UlduarVezaxCrashUntil{};
    TimePoint UlduarYoggPortalReady{};
    bool UlduarYoggRecovering = false;
};

bool BuffNearbyParty(Player& caster);
uint32 GetRefreshmentSpell(Player const& player, bool drink);
bool UpdateClassMode(Player& player, BotTalentBuild const& build, bool fighting, bool initializing = false);
bool PrepareForCombat(Player& player, BotTalentBuild const& build);
bool PrepareHunterPet(Player& player, uint32& entry);
inline constexpr uint32 Rebirth = 20484;
inline constexpr uint32 LayOnHands = 633;
bool TryHealerLayOnHands(Player& player, Player& owner);
bool IsHeroicChampionFocus(Player const& player, Unit const& attacker);
bool ResurrectNearbyParty(Player& player, bool battle = false, bool grantRebirth = false);
bool TryBattleSelfResurrection(Player& player);
void RestockReincarnation(Player& player);
bool PrepareSoulstone(Player& player);
bool IsManagedBot(Player const& player);
bool IsInObsidianTwilight(Player const& player);
bool HasEncounterPhase(Player const& player);
bool IsInFrostmourne(Player const& player);
ObjectGuid SelectCombatTarget(Player& player, Player& owner, BotTalentBuild const& build);
BotEncounterDecision UpdateEncounter(Player& player, Player& owner, BotTalentBuild const& build,
    BotCombatState& state, TimePoint now);
bool UpdateEncounterVehicle(Player& player, Player& owner, BotTalentBuild const& build, BotCombatState& state,
    TimePoint now);
void StopCombatPet(Player& player);
void UpdateCombat(Player& player, Player& owner, BotTalentBuild const& build, ObjectGuid target,
    BotCombatState& state, TimePoint now);
}

#endif
