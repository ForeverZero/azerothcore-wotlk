#include "PlayerBotSupport.h"
#include "AreaDefines.h"
#include "CellImpl.h"
#include "CharmInfo.h"
#include "CombatManager.h"
#include "Corpse.h"
#include "Creature.h"
#include "CreatureAI.h"
#include "DynamicObject.h"
#include "GameObject.h"
#include "GameTime.h"
#include "GridNotifiersImpl.h"
#include "Group.h"
#include "GroupReference.h"
#include "InstanceScript.h"
#include "Item.h"
#include "ItemTemplate.h"
#include "LFGMgr.h"
#include "LootMgr.h"
#include "Map.h"
#include "MotionMaster.h"
#include "MoveSpline.h"
#include "MovementTypedefs.h"
#include "ObjectAccessor.h"
#include "ObjectMgr.h"
#include "Pet.h"
#include "PetDefines.h"
#include "Player.h"
#include "PlayerBotTalents.h"
#include "Random.h"
#include "SharedDefines.h"
#include "Spell.h"
#include "SpellAuraEffects.h"
#include "SpellAuras.h"
#include "SpellInfo.h"
#include "SpellMgr.h"
#include "TemporarySummon.h"
#include "Transport.h"
#include "Vehicle.h"
#include "WorldSession.h"
#include "../../../src/server/scripts/Northrend/IcecrownCitadel/icecrown_lich_king_data.h"
#include "../../../src/server/scripts/Northrend/Naxxramas/naxxramas.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <initializer_list>
#include <list>
#include <map>
#include <span>
#include <tuple>
#include <utility>
#include <vector>

namespace PlayerBots
{
namespace
{
bool HasEncounterAura(Unit const& unit, uint32 first);

constexpr uint32 ChampionAntiAoe = 68595;
constexpr uint32 ChampionUnstableAffliction = 65812;
constexpr uint32 AnubarakBurrower = 34607, AnubarakPermafrost = 66193;

bool IsUnprotectedBurrower(Unit const& unit)
{
    return unit.GetEntry() == AnubarakBurrower && unit.GetMapId() == MAP_TRIAL_OF_THE_CRUSADER &&
        !unit.HasAura(sSpellMgr->GetSpellIdForDifficulty(AnubarakPermafrost, &unit));
}

bool HasLichKingPlague(Unit const& unit)
{
    return unit.GetMapId() == MAP_ICECROWN_CITADEL &&
        (HasEncounterAura(unit, IcecrownLichKing::NecroticPlague) ||
         HasEncounterAura(unit, IcecrownLichKing::NecroticPlagueJump));
}

struct Buff
{
    uint32 Single;
    uint32 Group = 0;
    uint32 Equivalent = 0;
    bool ManaOnly = false;
    uint32 EquivalentGroup = 0;
};

struct ClassBuff
{
    Classes Class;
    Buff Spells;
};

constexpr ClassBuff PartyBuffs[] =
{
    { CLASS_MAGE, { 1459, 23028, 0, true } }, // Arcane Intellect / Brilliance
    { CLASS_PRIEST, { 1243, 21562 } },       // Fortitude
    { CLASS_PRIEST, { 14752, 27681 } },      // Divine Spirit
    { CLASS_PRIEST, { 976, 27683, 19876 } }, // Shadow Protection
    { CLASS_DRUID, { 1126, 21849 } },        // Mark / Gift of the Wild
    { CLASS_DRUID, { 467 } },               // Thorns
    { CLASS_WARRIOR, { 0, 6673, 19740, false, 25782 } }, // Battle Shout
    { CLASS_WARRIOR, { 0, 469, 6307 } },                // Commanding Shout
    { CLASS_DEATH_KNIGHT, { 0, 57330, 8076 } },          // Horn of Winter
};

constexpr std::array PaladinAuras =
{
    Buff{ 465 },   // Devotion
    Buff{ 7294 },  // Retribution
    Buff{ 19746 }, // Concentration
    Buff{ 19876 }, // Shadow Resistance
    Buff{ 19888 }, // Frost Resistance
    Buff{ 19891 }, // Fire Resistance
};

constexpr std::array PaladinBlessings =
{
    Buff{ 20217, 25898 },             // Kings
    Buff{ 19740, 25782, 6673 },       // Might
    Buff{ 19742, 25894, 0, true },    // Wisdom
    Buff{ 20911, 25899 },             // Sanctuary
};

// Ordinary vendor refreshments, strongest first. Their templates supply the required level and aura spell.
constexpr uint32 FoodItems[] = { 35953, 33454, 27854, 8952, 4599, 3771, 3770, 2287, 117 };
constexpr uint32 DrinkItems[] = { 33445, 33444, 27860, 28399, 8766, 1645, 1708, 1205, 1179, 159 };
constexpr float BuffRange = 40.0f;
constexpr float CombatAssistRange = 100.0f;
constexpr uint32 CombatPositionPoint = 1;

enum ClassModeSpell : uint32
{
    BattleStance = 2457,
    DefensiveStance = 71,
    BerserkerStance = 2458,
    CatForm = 768,
    BearForm = 5487,
    DireBearForm = 9634,
    MoonkinForm = 24858,
    TreeOfLife = 33891,
    BloodPresence = 48266,
    FrostPresence = 48263,
    AspectOfTheMonkey = 13163,
    AspectOfTheHawk = 13165,
    AspectOfTheDragonhawk = 61846,
    Shadowform = 15473,
    Metamorphosis = 47241,
};

constexpr uint32 DruidCombatForms[] = { CatForm, BearForm, DireBearForm, MoonkinForm, TreeOfLife };

uint32 HighestKnownRank(Player const& caster, uint32 first)
{
    uint32 best = 0;
    for (uint32 rank = first; rank; rank = sSpellMgr->GetNextSpellInChain(rank))
        if (caster.HasSpell(rank))
            best = rank;

    return best;
}

bool HasActiveDuel(Player const& player)
{
    return player.duel && player.duel->State == DUEL_STATE_IN_PROGRESS;
}

bool IsDuelOpponent(Player const& player, Unit const& target)
{
    return HasActiveDuel(player) && target.GetAffectingPlayer() == player.duel->Opponent;
}

bool CanAttack(Player const& player, Unit const& target, bool includeControlled = false)
{
    if (!CombatManager::CanBeginCombat(&player, &target) || !player.IsValidAttackTarget(&target) ||
        (!includeControlled && target.HasBreakableByDamageCrowdControlAura()))
        return false;

    Creature const* creature = target.ToCreature();
    return !creature || !creature->IsEvadingAttacks();
}

template <typename Visitor>
void VisitOpponents(Player const& player, Player const& fighter, Visitor&& visit, bool includeControlled = false)
{
    if (!fighter.IsAlive() || !fighter.IsInCombat())
        return;

    auto consider = [&](CombatReference const* reference)
    {
        Unit* target = reference->GetOther(&fighter);
        if (!reference->IsSuppressedFor(&fighter) && !IsDuelOpponent(fighter, *target) &&
            CanAttack(player, *target, includeControlled))
            visit(*target);
    };

    CombatManager const& combat = fighter.GetCombatManager();
    for (auto const& [guid, reference] : combat.GetPvECombatRefs())
        consider(reference);

    for (auto const& [guid, reference] : combat.GetPvPCombatRefs())
        consider(reference);
}

Unit* NearestOpponent(Player const& player, Player const& fighter)
{
    Unit* nearest = nullptr;
    Unit const* current = player.GetVictim();
    VisitOpponents(player, fighter, [&](Unit& target)
    {
        if (!player.IsWithinDistInMap(&target, CombatAssistRange))
            return;

        if (!nearest || &target == current ||
            (nearest != current && player.GetExactDistSq(target.GetPosition()) <
                                   player.GetExactDistSq(nearest->GetPosition())))
            nearest = &target;
    });
    return nearest;
}

Unit* SelectAssistTarget(Player& player, Player& owner)
{
    if (player.IsInCombat())
        if (Unit* target = NearestOpponent(player, player))
            return target;

    if (player.IsWithinDistInMap(&owner, CombatAssistRange))
        if (Unit* target = NearestOpponent(player, owner))
            return target;

    if (Group const* group = player.GetGroup())
        for (GroupReference const* ref = group->GetFirstMember(); ref; ref = ref->next())
            if (Player const* member = ref->GetSource(); member && member != &player && member != &owner &&
                player.IsWithinDistInMap(member, CombatAssistRange))
                if (Unit* target = NearestOpponent(player, *member))
                    return target;

    return nullptr;
}

uint8 PartyRole(Player const& player)
{
    if (Group const* group = player.GetGroup())
        for (Group::MemberSlot const& member : group->GetMemberSlots())
            if (member.guid == player.GetGUID())
                return member.roles;

    return lfg::PLAYER_ROLE_NONE;
}

Player* AllyUnderAttack(Player const& player, Player const& owner, Unit const& target)
{
    if (!target.CanHaveThreatList())
        return nullptr;

    Unit* victim = target.GetVictim();
    Player* ally = victim ? victim->ToPlayer() : nullptr;
    if (!ally || ally == &player || !ally->IsAlive() || !player.IsWithinDistInMap(ally, CombatAssistRange) ||
        (ally != &owner && (!player.GetGroup() || player.GetGroup() != ally->GetGroup())) ||
        (PartyRole(*ally) & lfg::PLAYER_ROLE_TANK))
        return nullptr;

    return ally;
}

std::vector<Player const*> EncounterTanks(Player const& player, Player const& anchor)
{
    std::vector<Player const*> tanks;
    if (Group const* group = player.GetGroup())
        for (GroupReference const* ref = group->GetFirstMember(); ref; ref = ref->next())
            if (Player const* member = ref->GetSource(); member && member->IsAlive() &&
                anchor.IsWithinDistInMap(member, CombatAssistRange) && !HasActiveDuel(*member) &&
                (PartyRole(*member) & lfg::PLAYER_ROLE_TANK))
                tanks.push_back(member);

    std::ranges::sort(tanks, {}, [](Player const* member) { return member->GetGUID().GetRawValue(); });
    return tanks;
}

Unit* AssignTankTarget(Player const& player, std::span<Player const* const> tanks, std::span<Unit* const> targets,
    std::size_t priorityCount = 0)
{
    std::vector<Player const*> available(tanks.begin(), tanks.end());
    std::vector<Player const*> assigned(targets.size());
    auto assign = [&](std::size_t first, std::size_t last)
    {
        for (std::size_t i = first; i < last && !available.empty(); ++i)
        {
            Unit const* victim = targets[i]->GetVictim();
            auto tank = victim ? std::ranges::find(available, victim->ToPlayer()) : available.end();
            if (tank != available.end())
            {
                assigned[i] = *tank;
                available.erase(tank);
            }
        }

        for (std::size_t i = first; i < last && !available.empty(); ++i)
            if (!assigned[i])
            {
                assigned[i] = available.front();
                available.erase(available.begin());
            }
    };

    assign(0, priorityCount);
    assign(priorityCount, targets.size());

    auto const slot = std::ranges::find(assigned, &player);
    return slot == assigned.end() ? nullptr : targets[slot - assigned.begin()];
}

Unit* FindTankTarget(Player& player, Player& owner, bool assign)
{
    Unit* best = nullptr;
    std::vector<Unit*> enemies;
    auto bestScore = std::tuple(0, false, 0.0f);
    auto consider = [&](Unit& enemy)
    {
        if (!player.IsWithinDistInMap(&enemy, CombatAssistRange))
            return;

        if (assign && enemy.CanHaveThreatList() && std::ranges::find(enemies, &enemy) == enemies.end())
            enemies.push_back(&enemy);

        int priority = enemy.GetVictim() == &player ? 2 : 1;
        if (Player const* ally = AllyUnderAttack(player, owner, enemy))
        {
            priority = player.IsWithinDistInMap(&enemy, 30.0f) && player.IsWithinLOSInMap(&enemy) ? 4 : 3;
            if (priority == 4 && ((PartyRole(*ally) & lfg::PLAYER_ROLE_HEALER) || ally->GetHealthPct() < 35.0f))
                priority = 5;
        }

        auto const score = std::tuple(priority, player.GetVictim() == &enemy,
            -player.GetExactDistSq(enemy.GetPosition()));
        if (!best || score > bestScore)
        {
            best = &enemy;
            bestScore = score;
        }
    };

    VisitOpponents(player, player, consider);
    if (player.IsWithinDistInMap(&owner, CombatAssistRange))
        VisitOpponents(player, owner, consider);

    if (Group const* group = player.GetGroup())
        for (GroupReference const* ref = group->GetFirstMember(); ref; ref = ref->next())
            if (Player const* member = ref->GetSource(); member && member != &player && member != &owner &&
                player.IsWithinDistInMap(member, CombatAssistRange))
                VisitOpponents(player, *member, consider);

    if (!assign)
        return best;

    if (enemies.size() > 1)
    {
        auto const tanks = EncounterTanks(player, owner);
        if (tanks.size() > 1)
        {
            std::ranges::sort(enemies, {}, [](Unit const* enemy) { return enemy->GetGUID().GetRawValue(); });
            if (Unit* assigned = AssignTankTarget(player, tanks, enemies))
                return assigned;
        }
    }

    return nullptr;
}

Unit* SelectTankTarget(Player& player, Player& owner)
{
    return FindTankTarget(player, owner, false);
}

enum PaladinSpell : uint32
{
    RighteousFury = 25780,
    SealOfVengeance = 31801,
    SealOfCorruption = 53736,
    SealOfRighteousness = 21084,
    StartingSealOfRighteousness = 20154,
    HolyShield = 20925,
    DivineProtection = 498,
    Forbearance = 25771,
    DivinePlea = 54428,
    HandOfReckoning = 62124,
    RighteousDefense = 31789,
    JudgementOfWisdom = 53408,
    JudgementOfLight = 20271,
    AvengersShield = 31935,
    HammerOfTheRighteous = 53595,
    ShieldOfRighteousness = 53600,
    Consecration = 26573,
    HammerOfJustice = 853,
    CrusaderStrike = 35395,
    DivineStorm = 53385,
    HammerOfWrath = 24275,
    Exorcism = 879,
    ArtOfWarQuickened = 53489,
    ArtOfWarInstant = 59578,
    AvengingWrath = 31884,
    HolyLight = 635,
    FlashOfLight = 19750,
    HolyShock = 20473,
    BeaconOfLight = 53563,
    SacredShield = 53601,
    DivineIllumination = 31842,
    Cleanse = 4987,
    Purify = 1152,
};

SpellInfo const* ReadySpell(Player& player, uint32 first)
{
    uint32 const rank = HighestKnownRank(player, first);
    SpellInfo const* spell = rank ? sSpellMgr->GetSpellInfo(rank) : nullptr;
    if (!spell || player.HasSpellCooldown(rank) || player.GetGlobalCooldownMgr().HasGlobalCooldown(spell))
        return nullptr;

    return spell;
}

bool TryCombatSpell(Player& player, Unit& target, uint32 first)
{
    SpellInfo const* spell = ReadySpell(player, first);
    if (!spell)
        return false;

    if (&player != &target)
    {
        float const range = spell->GetMaxRange(player.IsFriendlyTo(&target), &player);
        if ((range > 0.0f && !player.IsWithinDistInMap(&target, range)) || !player.IsWithinLOSInMap(&target))
            return false;
    }

    return player.CastSpell(&target, spell, false) == SPELL_CAST_OK;
}

bool MaintainSelfBuff(Player& player, std::initializer_list<uint32> spells)
{
    for (uint32 first : spells)
        if (HighestKnownRank(player, first))
            return !player.GetAuraOfRankedSpell(first) && TryCombatSpell(player, player, first);

    return false;
}

bool DurableEnemy(Player const& player, Unit const& target)
{
    return target.GetHealth() > player.GetMaxHealth();
}

bool EnsureSpellReagents(Player& player, SpellInfo const& spell)
{
    if (player.CanNoReagentCast(&spell))
        return true;

    for (std::size_t i = 0; i < spell.Reagent.size(); ++i)
    {
        if (spell.Reagent[i] <= 0)
            continue;

        uint32 const item = uint32(spell.Reagent[i]);
        uint32 const count = player.GetItemCount(item);
        if (count < spell.ReagentCount[i] && !player.AddItem(item, spell.ReagentCount[i] - count))
            return false;
    }

    return true;
}

bool PrepareMeleeSeal(Player& player)
{
    // The faction-specific seals replace Righteousness when learned.
    for (uint32 seal : { SealOfVengeance, SealOfCorruption, SealOfRighteousness, StartingSealOfRighteousness })
        if (player.HasSpell(seal))
            return !player.HasAura(seal) && TryCombatSpell(player, player, seal);

    return false;
}

bool PrepareProtectionPaladin(Player& player)
{
    return (!player.HasAura(RighteousFury) && TryCombatSpell(player, player, RighteousFury)) ||
           PrepareMeleeSeal(player);
}

bool IsFightingParty(Player const& player, Player const& owner, Unit const& enemy)
{
    if (HasActiveDuel(player))
        return &enemy == player.duel->Opponent;

    if (enemy.IsInCombatWith(&player) || (enemy.IsInCombatWith(&owner) && !IsDuelOpponent(owner, enemy)))
        return true;

    if (Group const* group = player.GetGroup())
        for (GroupReference const* ref = group->GetFirstMember(); ref; ref = ref->next())
            if (Player const* member = ref->GetSource(); member && enemy.IsInCombatWith(member) &&
                !IsDuelOpponent(*member, enemy))
                return true;

    return false;
}

bool SafeDamageArea(Player const& player, Player const& owner, Unit const& center, float radius, uint32 minimum)
{
    uint32 count = 0;
    auto check = [&](Unit* enemy)
    {
        if (!enemy->IsAlive() || !player.IsValidAttackTarget(enemy) ||
            !center.IsWithinDistInMap(enemy, radius))
            return false;

        // The champions' area-damage reduction makes these rotations waste their burst and break control.
        if (!IsFightingParty(player, owner, *enemy) || enemy->HasBreakableByDamageCrowdControlAura() ||
            IsUnprotectedBurrower(*enemy) ||
            (player.GetMapId() == MAP_TRIAL_OF_THE_CRUSADER && enemy->HasAura(ChampionAntiAoe)))
            return true;

        ++count;
        return false;
    };
    Unit* blocker = nullptr;
    Acore::UnitSearcher<decltype(check)> searcher(&center, blocker, check);
    Cell::VisitObjects(&center, searcher, radius);
    return !blocker && count >= minimum;
}

bool UseProtectionPaladinAction(Player& player, Player& owner, Unit& target)
{
    if (!player.HasAura(Forbearance))
    {
        if (player.GetHealthPct() < 20.0f && TryCombatSpell(player, player, LayOnHands))
            return true;

        if (player.GetHealthPct() < 40.0f && TryCombatSpell(player, player, DivineProtection))
            return true;
    }

    if (Player* ally = AllyUnderAttack(player, owner, target))
    {
        // Righteous Defense selects up to three attackers itself. Use the single-target taunt for a lone leak.
        if (ally->getAttackers().size() >= 2 &&
            std::ranges::all_of(ally->getAttackers(), [&](Unit const* enemy) { return CanAttack(player, *enemy); }) &&
            TryCombatSpell(player, *ally, RighteousDefense))
            return true;

        if (TryCombatSpell(player, target, HandOfReckoning) ||
            (ally->getAttackers().size() == 1 && TryCombatSpell(player, *ally, RighteousDefense)))
            return true;
    }

    if (PrepareProtectionPaladin(player))
        return true;

    if (player.GetPowerPct(POWER_MANA) < 70.0f && !player.HasAura(DivinePlea) &&
        TryCombatSpell(player, player, DivinePlea))
        return true;

    bool const hasShield = player.GetShield(true);
    if (hasShield && target.GetVictim() == &player && !player.GetAuraOfRankedSpell(HolyShield) &&
        TryCombatSpell(player, player, HolyShield))
        return true;

    if (target.IsNonMeleeSpellCast(false) && TryCombatSpell(player, target, HammerOfJustice))
        return true;

    if (hasShield && player.IsWithinMeleeRange(&target) && TryCombatSpell(player, target, ShieldOfRighteousness))
        return true;

    if (player.IsWithinDistInMap(&target, 10.0f))
    {
        uint32 const judgement = player.HasSpell(JudgementOfWisdom) ? JudgementOfWisdom : JudgementOfLight;
        if (TryCombatSpell(player, target, judgement))
            return true;
    }

    if (!player.IsWithinMeleeRange(&target))
        return hasShield && ReadySpell(player, AvengersShield) &&
               player.IsWithinDistInMap(&target, 30.0f) && player.IsWithinLOSInMap(&target) &&
               SafeDamageArea(player, owner, target, 20.0f, 1) && TryCombatSpell(player, target, AvengersShield);

    uint32 const consecrationTargets = DurableEnemy(player, target) && player.GetPowerPct(POWER_MANA) > 50.0f ? 1 : 2;
    if (ReadySpell(player, Consecration) && SafeDamageArea(player, owner, player, 8.0f, consecrationTargets) &&
        TryCombatSpell(player, player, Consecration))
        return true;

    // Both chain abilities can make two 10-yard jumps from the primary target.
    return ReadySpell(player, HammerOfTheRighteous) && SafeDamageArea(player, owner, target, 20.0f, 1) &&
           TryCombatSpell(player, target, HammerOfTheRighteous);
}

bool MoveAroundEnemy(Player& player, Unit& enemy, float frontAngle, BotCombatState& state, TimePoint now)
{
    if (now < state.NextPositionCheck || !enemy.IsStopped() || player.IsImmobilizedState())
        return false;

    state.NextPositionCheck = now + Seconds{2};

    // Step around the nearer flank while staying within melee range.
    float const side = std::sin(enemy.GetAbsoluteAngle(&player) - frontAngle) < 0.0f ? -1.0f : 1.0f;
    float const angle = frontAngle + side * (float(M_PI) * 2.0f / 3.0f);
    float x, y, z;
    enemy.GetNearPoint(&player, x, y, z, player.GetCombatReach(), 0.0f, angle);
    Position const destination(x, y, z);
    if (enemy.GetExactDist(destination) >= player.GetMeleeRange(&enemy) ||
        std::abs(player.GetPositionZ() - z) > 2.0f || !player.IsWithinLOS(x, y, z) ||
        player.GetExactDist(destination) < 1.0f)
        return false;

    player.GetMotionMaster()->MovePoint(CombatPositionPoint, destination, FORCED_MOVEMENT_NONE, 0.0f, true, false);
    return true;
}

bool IsRepositioning(Player& player)
{
    return player.GetMotionMaster()->GetMotionSlotType(MOTION_SLOT_ACTIVE) == POINT_MOTION_TYPE &&
           !player.IsStopped();
}

bool PositionTank(Player& player, Player const& owner, Unit& enemy, BotCombatState& state, TimePoint now)
{
    if (!enemy.ToCreature() || enemy.GetVictim() != &player || !player.IsWithinMeleeRange(&enemy))
        return false;

    return IsRepositioning(player) ||
           (owner.IsAlive() && enemy.IsWithinDistInMap(&owner, 15.0f) && enemy.isInFront(&owner) &&
            MoveAroundEnemy(player, enemy, enemy.GetAbsoluteAngle(&owner), state, now));
}

Player* FindPartyTank(Player const& player)
{
    if (Group const* group = player.GetGroup())
        for (GroupReference const* ref = group->GetFirstMember(); ref; ref = ref->next())
            if (Player* member = ref->GetSource(); member && member != &player && member->IsAlive() &&
                !HasActiveDuel(*member) &&
                player.IsWithinDistInMap(member, CombatAssistRange) && (PartyRole(*member) & lfg::PLAYER_ROLE_TANK))
                return member;

    return nullptr;
}

Unit* SelectDamageTarget(Player& player, Player& owner)
{
    if (Player const* tank = FindPartyTank(player))
        if (Unit* target = tank->GetVictim(); target && player.IsWithinDistInMap(target, CombatAssistRange) &&
            target->IsInCombatWith(tank) && CanAttack(player, *target) && !IsUnprotectedBurrower(*target))
            return target;

    Unit* assist = SelectAssistTarget(player, owner);
    return assist && !IsUnprotectedBurrower(*assist) ? assist : nullptr;
}

bool UseRetributionAction(Player& player, Player& owner, Unit& target)
{
    bool const melee = player.IsWithinMeleeRange(&target);
    bool const artOfWar = player.HasAura(ArtOfWarInstant) ||
        (melee && player.IsStopped() && player.HasAura(ArtOfWarQuickened));
    if (player.GetHealthPct() < 35.0f && artOfWar && TryCombatSpell(player, player, FlashOfLight))
        return true;

    if (player.GetHealthPct() < 35.0f && !player.HasAura(Forbearance) &&
        TryCombatSpell(player, player, DivineProtection))
        return true;

    if (target.IsNonMeleeSpellCast(false) && TryCombatSpell(player, target, HammerOfJustice))
        return true;

    if (PrepareMeleeSeal(player))
        return true;

    if (melee && DurableEnemy(player, target) && TryCombatSpell(player, player, AvengingWrath))
        return true;

    uint32 const judgement = player.HasSpell(JudgementOfWisdom) ? JudgementOfWisdom : JudgementOfLight;
    if (TryCombatSpell(player, target, judgement))
        return true;

    if (target.GetHealthPct() <= 20.0f && TryCombatSpell(player, target, HammerOfWrath))
        return true;

    if (melee && TryCombatSpell(player, target, CrusaderStrike))
        return true;

    if (melee && ReadySpell(player, DivineStorm) && SafeDamageArea(player, owner, player, 8.0f, 1) &&
        TryCombatSpell(player, player, DivineStorm))
        return true;

    if (artOfWar && TryCombatSpell(player, target, Exorcism))
        return true;

    return melee && player.GetPowerPct(POWER_MANA) > 50.0f && ReadySpell(player, Consecration) &&
           SafeDamageArea(player, owner, player, 8.0f, DurableEnemy(player, target) ? 1 : 2) &&
           TryCombatSpell(player, player, Consecration);
}

bool PositionRetribution(Player& player, Player const&, Unit& target, BotCombatState& state, TimePoint now)
{
    if (!target.ToCreature() || target.GetVictim() == &player || !player.IsWithinMeleeRange(&target))
        return false;

    return IsRepositioning(player) ||
           (target.isInFront(&player) && MoveAroundEnemy(player, target, target.GetOrientation(), state, now));
}

template <typename Visitor>
void VisitHealingParty(Player& player, Player& owner, Visitor const& visit)
{
    auto consider = [&](Player& member)
    {
        if (member.IsAlive() && !HasActiveDuel(member) && player.IsWithinDistInMap(&member, CombatAssistRange) &&
            player.IsValidAssistTarget(&member))
            visit(member);
    };

    visit(player);
    consider(owner);
    if (Group const* group = player.GetGroup())
        for (GroupReference const* ref = group->GetFirstMember(); ref; ref = ref->next())
            if (Player* member = ref->GetSource(); member && member != &owner && member != &player)
                consider(*member);
}

Unit* SelectHealingTarget(Player& player, Player& owner)
{
    bool fighting = player.IsInCombat();
    Unit* best = nullptr;
    float score = 0.0f;
    Player* tank = FindPartyTank(player);
    VisitHealingParty(player, owner, [&](Player& ally)
    {
        fighting |= ally.IsInCombat();
        if (ally.GetHealthPct() >= 95.0f)
            return;

        float const urgency = 100.0f - ally.GetHealthPct() + (&ally == tank ? 12.0f : 0.0f) +
            (!ally.getAttackers().empty() ? 8.0f : 0.0f) -
            (player.IsWithinDistInMap(&ally, 38.0f) && player.IsWithinLOSInMap(&ally) ? 0.0f : 15.0f);
        if (!best || urgency > score)
        {
            score = urgency;
            best = &ally;
        }
    });

    if (!fighting)
        return nullptr;

    if (best)
        return best;

    if (tank)
        return tank;

    return owner.IsAlive() && !HasActiveDuel(owner) && player.IsWithinDistInMap(&owner, CombatAssistRange)
        ? &owner : &player;
}

bool DispelPartyMember(Player& player, Player& owner, Unit& ally, uint32 ability)
{
    SpellInfo const* spell = ReadySpell(player, ability);
    if (!spell)
        return false;

    uint32 mask = 0;
    for (SpellEffectInfo const& effect : spell->Effects)
        if (effect.Effect == SPELL_EFFECT_DISPEL)
            mask |= SpellInfo::GetDispelMask(DispelType(effect.MiscValue));

    auto hasDebuff = [&](Unit& candidate)
    {
        // Removing Mutating Injection immediately detonates it at the target's current position.
        // The encounter planner dispels Necrotic Plague once the carrier has reached a safe target.
        if ((candidate.GetMapId() == MAP_NAXXRAMAS && candidate.HasAura(28169)) || HasLichKingPlague(candidate))
            return false;

        // Unstable Affliction silences and damages the healer who dispels it.
        if (candidate.GetMapId() == MAP_TRIAL_OF_THE_CRUSADER && candidate.HasAura(ChampionUnstableAffliction) &&
            (mask & SpellInfo::GetDispelMask(DISPEL_MAGIC)))
            return false;

        if (&candidate != &player &&
            (!player.IsWithinDistInMap(&candidate, spell->GetMaxRange(true, &player)) ||
             !player.IsWithinLOSInMap(&candidate)))
            return false;

        DispelChargesList auras;
        candidate.GetDispellableAuraList(&player, mask, auras, spell);
        return !auras.empty();
    };

    Unit* target = hasDebuff(ally) ? &ally : nullptr;
    if (!target)
        VisitHealingParty(player, owner, [&](Player& member)
        {
            if (!target && &member != &ally && hasDebuff(member))
                target = &member;
        });

    return target && player.CastSpell(target, spell, false) == SPELL_CAST_OK;
}

bool UseHolyAction(Player& player, Player& owner, Unit& ally)
{
    float const health = ally.GetHealthPct();
    if (health < 55.0f && player.HasAura(DivinePlea))
    {
        // Divine Plea reduces healing while active.
        player.RemoveAurasDueToSpell(DivinePlea, player.GetGUID());
        return true;
    }

    if (health < 20.0f && !ally.HasAura(Forbearance) && TryCombatSpell(player, ally, LayOnHands))
        return true;

    if (health < 65.0f && TryCombatSpell(player, ally, HolyShock))
        return true;

    if (health >= 40.0f && health < 90.0f && player.GetPowerPct(POWER_MANA) < 65.0f &&
        TryCombatSpell(player, player, DivineIllumination))
        return true;

    if (health < 65.0f && TryCombatSpell(player, ally, HolyLight))
        return true;

    if (health < 90.0f && TryCombatSpell(player, ally, FlashOfLight))
        return true;

    if (health < 80.0f && !player.HasSpell(FlashOfLight) && TryCombatSpell(player, ally, HolyLight))
        return true;

    if (health >= 65.0f && DispelPartyMember(player, owner, ally, player.HasSpell(Cleanse) ? Cleanse : Purify))
        return true;

    if (health < 75.0f)
        return false;

    Player* tank = FindPartyTank(player);
    if (!tank && owner.IsAlive() && player.IsValidAssistTarget(&owner))
        tank = &owner;

    if (tank && ((!tank->HasAura(BeaconOfLight, player.GetGUID()) && TryCombatSpell(player, *tank, BeaconOfLight)) ||
                 (!tank->HasAura(SacredShield, player.GetGUID()) && TryCombatSpell(player, *tank, SacredShield))))
        return true;

    return player.GetPowerPct(POWER_MANA) < 40.0f && health >= 90.0f && !player.HasAura(DivinePlea) &&
           TryCombatSpell(player, player, DivinePlea);
}

bool PositionHealer(Player& player, Player const&, Unit& ally, BotCombatState& state, TimePoint now)
{
    MotionMaster* motion = player.GetMotionMaster();
    float const range = ally.GetHealthPct() < 90.0f ? 35.0f : 27.0f;
    if (&player == &ally || (player.IsWithinDistInMap(&ally, range) && player.IsWithinLOSInMap(&ally)))
    {
        if (motion->GetMotionSlotType(MOTION_SLOT_ACTIVE) == FOLLOW_MOTION_TYPE)
        {
            motion->MovementExpiredOnSlot(MOTION_SLOT_ACTIVE);
            player.StopMoving();
        }

        state.FollowTarget.Clear();
        return false;
    }

    if (player.IsImmobilizedState())
        return false;

    if (state.FollowTarget == ally.GetGUID() && motion->GetMotionSlotType(MOTION_SLOT_ACTIVE) == FOLLOW_MOTION_TYPE &&
        now < state.NextPositionCheck)
        return true;

    state.FollowTarget = ally.GetGUID();
    state.NextPositionCheck = now + Seconds{2};
    motion->MoveFollow(&ally, 2.0f, float(M_PI), MOTION_SLOT_ACTIVE, false);
    return true;
}

enum MageSpell : uint32
{
    Fireball = 133,
    Frostbolt = 116,
    FireBlast = 2136,
    FrostNova = 122,
    ManaShield = 1463,
    IceBarrier = 11426,
    Evocation = 12051,
    MoltenArmor = 30482,
    MageArmor = 6117,
    IceArmor = 7302,
    FrostArmor = 168,
    IcyVeins = 12472,
    PresenceOfMind = 12043,
    ArcaneBlast = 30451,
    ArcaneBlastStacks = 36032,
    ArcaneMissiles = 5143,
    MissileBarrage = 44401,
    ArcaneBarrage = 44425,
    ArcanePower = 12042,
    HotStreak = 48108,
    Pyroblast = 11366,
    Scorch = 2948,
    ImprovedScorch = 11095,
    ImprovedScorchAura = 22959,
    WintersChillAura = 12579,
    ShadowMasteryAura = 17800,
    LivingBomb = 44457,
    Combustion = 11129,
    DeepFreeze = 44572,
    FingersOfFrost = 44544,
    FingersOfFrostCharges = 74396,
    BrainFreeze = 57761,
    FrostfireBolt = 44614,
    IceLance = 30455,
    SummonWaterElemental = 31687,
    Blizzard = 10,
};

enum WarlockSpell : uint32
{
    SummonImp = 688,
    SummonFelhunter = 691,
    SummonFelguard = 30146,
    FelArmor = 28176,
    DemonArmor = 706,
    DemonSkin = 687,
    LifeTap = 1454,
    CurseOfAgony = 980,
    Corruption = 172,
    UnstableAffliction = 30108,
    Haunt = 48181,
    DrainSoul = 1120,
    DrainLife = 689,
    ShadowBolt = 686,
    Immolate = 348,
    ImmolationAura = 50589,
    DemonicEmpowerment = 47193,
    SoulFire = 6353,
    DecimationRank1 = 63165,
    DecimationRank2 = 63167,
    MoltenCoreRank1 = 47383,
    MoltenCoreRank2 = 71162,
    MoltenCoreRank3 = 71165,
    Incinerate = 29722,
    Conflagrate = 17962,
    ChaosBolt = 50796,
    RainOfFire = 5740,
};

bool ApplyDamageAura(Player& player, Unit& target, uint32 spell, float minimumHealth)
{
    return (target.GetHealthPct() > minimumHealth || DurableEnemy(player, target)) &&
           !target.GetAuraOfRankedSpell(spell, player.GetGUID()) &&
           TryCombatSpell(player, target, spell);
}

bool TryGroundDamage(Player& player, Player const& owner, Unit& target, uint32 first, uint32 minimum = 3)
{
    SpellInfo const* spell = ReadySpell(player, first);
    if (!spell || target.isMoving() || !player.IsWithinDistInMap(&target, spell->GetMaxRange(false, &player)) ||
        !player.IsWithinLOSInMap(&target))
        return false;

    float radius = 0.0f;
    for (SpellEffectInfo const& effect : spell->Effects)
        radius = std::max(radius, effect.CalcRadius(&player));

    if (radius <= 0.0f || !SafeDamageArea(player, owner, target, radius, minimum))
        return false;

    return player.CastSpell(target.GetPositionX(), target.GetPositionY(), target.GetPositionZ(), spell->Id, false) ==
           SPELL_CAST_OK;
}

bool PrepareMage(Player& player)
{
    return MaintainSelfBuff(player, { MoltenArmor, MageArmor, IceArmor, FrostArmor });
}

bool UseMageDefense(Player& player, Player const& owner, Unit& target)
{
    if (target.GetVictim() == &player && player.IsWithinDistInMap(&target, 7.0f) &&
        ReadySpell(player, FrostNova) && SafeDamageArea(player, owner, player, 10.0f, 1) &&
        TryCombatSpell(player, player, FrostNova))
        return true;

    if (player.GetHealthPct() < 65.0f && !player.getAttackers().empty())
    {
        if (!player.GetAuraOfRankedSpell(IceBarrier) && TryCombatSpell(player, player, IceBarrier))
            return true;

        if (!player.HasSpell(IceBarrier) && player.GetPowerPct(POWER_MANA) > 35.0f &&
            !player.GetAuraOfRankedSpell(ManaShield) && TryCombatSpell(player, player, ManaShield))
            return true;
    }

    return (player.GetPowerPct(POWER_MANA) < 25.0f && player.getAttackers().empty() &&
            target.GetVictim() != &player && TryCombatSpell(player, player, Evocation)) ||
           (DurableEnemy(player, target) && PrepareMage(player));
}

bool UseArcaneAction(Player& player, Player& owner, Unit& target)
{
    if (UseMageDefense(player, owner, target))
        return true;

    Aura const* stacks = player.GetAura(ArcaneBlastStacks);
    bool const conserveMana = player.GetPowerPct(POWER_MANA) < 40.0f;
    bool const fullStacks = stacks && stacks->GetStackAmount() >= 4;
    if (!conserveMana && DurableEnemy(player, target) &&
        (TryCombatSpell(player, player, ArcanePower) || TryCombatSpell(player, player, IcyVeins) ||
         (player.HasSpell(ArcaneBlast) && !fullStacks && TryCombatSpell(player, player, PresenceOfMind))))
        return true;

    if (player.HasAura(MissileBarrage) && (fullStacks || conserveMana || !player.HasSpell(ArcaneBlast)) &&
        TryCombatSpell(player, target, ArcaneMissiles))
        return true;

    if ((conserveMana || !player.HasSpell(ArcaneBlast)) && TryCombatSpell(player, target, ArcaneBarrage))
        return true;

    if ((!conserveMana || !stacks) && TryCombatSpell(player, target, ArcaneBlast))
        return true;

    if (TryCombatSpell(player, target, ArcaneMissiles) || TryCombatSpell(player, target, Fireball))
        return true;

    return TryCombatSpell(player, target, Frostbolt);
}

bool UseFireAction(Player& player, Player& owner, Unit& target)
{
    if (UseMageDefense(player, owner, target))
        return true;

    if (player.HasAura(HotStreak) && TryCombatSpell(player, target, Pyroblast))
        return true;

    if (DurableEnemy(player, target) &&
        (TryCombatSpell(player, player, Combustion) || TryCombatSpell(player, player, IcyVeins)))
        return true;

    if ((target.GetHealthPct() > 55.0f || DurableEnemy(player, target)) && ReadySpell(player, LivingBomb) &&
        !target.GetAuraOfRankedSpell(LivingBomb, player.GetGUID()) &&
        SafeDamageArea(player, owner, target, 10.0f, 1) && TryCombatSpell(player, target, LivingBomb))
        return true;

    if (DurableEnemy(player, target) && HighestKnownRank(player, ImprovedScorch) &&
        !target.HasAura(ImprovedScorchAura) && !target.HasAura(WintersChillAura) && !target.HasAura(ShadowMasteryAura) &&
        TryCombatSpell(player, target, Scorch))
        return true;

    if (target.GetHealthPct() < 12.0f && TryCombatSpell(player, target, FireBlast))
        return true;

    return TryCombatSpell(player, target, Fireball) || TryCombatSpell(player, target, FireBlast);
}

bool UseFrostAction(Player& player, Player& owner, Unit& target)
{
    if (UseMageDefense(player, owner, target))
        return true;

    if (!player.GetGuardianPet() && TryCombatSpell(player, player, SummonWaterElemental))
        return true;

    if (DurableEnemy(player, target) && TryCombatSpell(player, player, IcyVeins))
        return true;

    bool const frozen = target.isFrozen() || player.HasAura(FingersOfFrost) || player.HasAura(FingersOfFrostCharges);
    if (frozen && TryCombatSpell(player, target, DeepFreeze))
        return true;

    if (player.HasAura(BrainFreeze) &&
        (TryCombatSpell(player, target, FrostfireBolt) || TryCombatSpell(player, target, Fireball)))
        return true;

    if (frozen && TryCombatSpell(player, target, IceLance))
        return true;

    return TryGroundDamage(player, owner, target, Blizzard) ||
           TryCombatSpell(player, target, Frostbolt) || TryCombatSpell(player, target, Fireball);
}

bool PrepareWarlockArmor(Player& player)
{
    return MaintainSelfBuff(player, { FelArmor, DemonArmor, DemonSkin });
}

bool PrepareDemon(Player& player, std::initializer_list<uint32> spells)
{
    if (PrepareWarlockArmor(player))
        return true;

    Pet* pet = player.GetPet();
    if (pet && !pet->IsAlive())
    {
        player.RemovePet(pet, PET_SAVE_AS_DELETED);
        return true;
    }

    for (uint32 id : spells)
    {
        if (!player.HasSpell(id))
            continue;

        SpellInfo const* spell = ReadySpell(player, id);
        if (!spell || (pet && (player.IsInCombat() || pet->GetEntry() == uint32(spell->Effects[EFFECT_0].MiscValue))))
            return false;

        return EnsureSpellReagents(player, *spell) && player.CastSpell(&player, spell, false) == SPELL_CAST_OK;
    }

    return false;
}

bool PrepareAffliction(Player& player) { return PrepareDemon(player, { SummonFelhunter, SummonImp }); }
bool PrepareDemonology(Player& player) { return PrepareDemon(player, { SummonFelguard, SummonFelhunter, SummonImp }); }
bool PrepareDestruction(Player& player) { return PrepareDemon(player, { SummonImp }); }

bool CanResummonDemon(Player const& player, Pet const* pet)
{
    return (!pet || !pet->IsAlive()) && player.getAttackers().empty();
}

bool UseWarlockResources(Player& player, Unit& target)
{
    if (player.GetHealthPct() < 45.0f && target.GetVictim() != &player && TryCombatSpell(player, target, DrainLife))
        return true;

    float const minimumHealth = player.getAttackers().empty() ? 55.0f : 75.0f;
    return (player.GetPowerPct(POWER_MANA) < 35.0f && player.GetHealthPct() > minimumHealth &&
            TryCombatSpell(player, player, LifeTap)) ||
           (DurableEnemy(player, target) && PrepareWarlockArmor(player));
}

bool UseAfflictionAction(Player& player, Player&, Unit& target)
{
    if (UseWarlockResources(player, target))
        return true;

    if (CanResummonDemon(player, player.GetPet()) && PrepareAffliction(player))
        return true;

    Aura const* haunt = target.GetAuraOfRankedSpell(Haunt, player.GetGUID());
    if ((DurableEnemy(player, target) || target.GetHealthPct() > 20.0f) &&
        (!haunt || haunt->GetDuration() <= 1500) && TryCombatSpell(player, target, Haunt))
        return true;

    if (ApplyDamageAura(player, target, Corruption, 25.0f) ||
        ApplyDamageAura(player, target, UnstableAffliction, 30.0f) ||
        ApplyDamageAura(player, target, CurseOfAgony, 45.0f))
        return true;

    if (target.GetHealthPct() <= 25.0f && TryCombatSpell(player, target, DrainSoul))
        return true;

    return TryCombatSpell(player, target, ShadowBolt);
}

bool UseDemonologyAction(Player& player, Player& owner, Unit& target)
{
    if (UseWarlockResources(player, target))
        return true;

    Pet* pet = player.GetPet();
    if (CanResummonDemon(player, pet) && PrepareDemonology(player))
        return true;

    if (DurableEnemy(player, target) && TryCombatSpell(player, player, Metamorphosis))
        return true;

    if (player.HasAura(Metamorphosis) && ReadySpell(player, ImmolationAura) &&
        SafeDamageArea(player, owner, player, 8.0f, DurableEnemy(player, target) ? 1 : 2) &&
        TryCombatSpell(player, player, ImmolationAura))
        return true;

    if (pet && pet->IsAlive() && pet->GetVictim() == &target && TryCombatSpell(player, *pet, DemonicEmpowerment))
        return true;

    if (ApplyDamageAura(player, target, Corruption, 25.0f) || ApplyDamageAura(player, target, Immolate, 35.0f) ||
        ApplyDamageAura(player, target, CurseOfAgony, 55.0f))
        return true;

    if ((player.HasAura(DecimationRank1) || player.HasAura(DecimationRank2)) &&
        TryCombatSpell(player, target, SoulFire))
        return true;

    if ((player.HasAura(MoltenCoreRank1) || player.HasAura(MoltenCoreRank2) || player.HasAura(MoltenCoreRank3)) &&
        TryCombatSpell(player, target, Incinerate))
        return true;

    return TryCombatSpell(player, target, ShadowBolt);
}

bool UseDestructionAction(Player& player, Player& owner, Unit& target)
{
    if (UseWarlockResources(player, target))
        return true;

    if (CanResummonDemon(player, player.GetPet()) && PrepareDestruction(player))
        return true;

    if (target.GetAuraOfRankedSpell(Immolate, player.GetGUID()) && TryCombatSpell(player, target, Conflagrate))
        return true;

    if (TryGroundDamage(player, owner, target, RainOfFire) || ApplyDamageAura(player, target, Immolate, 30.0f) ||
        TryCombatSpell(player, target, ChaosBolt) || TryCombatSpell(player, target, Incinerate))
        return true;

    return TryCombatSpell(player, target, ShadowBolt);
}

bool PositionRangedCaster(Player& player, Player const& owner, Unit& enemy, BotCombatState& state,
    TimePoint now, float range, bool keepMinimumRange = false)
{
    if (IsRepositioning(player))
        return true;

    MotionMaster* motion = player.GetMotionMaster();
    if (!player.IsWithinDistInMap(&enemy, range) || !player.IsWithinLOSInMap(&enemy))
    {
        if (player.IsImmobilizedState())
            return false;

        if (state.FollowTarget != enemy.GetGUID() || motion->GetMotionSlotType(MOTION_SLOT_ACTIVE) !=
            FOLLOW_MOTION_TYPE || now >= state.NextPositionCheck)
        {
            state.FollowTarget = enemy.GetGUID();
            state.NextPositionCheck = now + Seconds{2};
            motion->MoveFollow(&enemy, 2.0f, float(M_PI), MOTION_SLOT_ACTIVE, false);
        }

        return true;
    }

    if (motion->GetMotionSlotType(MOTION_SLOT_ACTIVE) == FOLLOW_MOTION_TYPE)
    {
        motion->MovementExpiredOnSlot(MOTION_SLOT_ACTIVE);
        player.StopMoving();
    }

    state.FollowTarget.Clear();
    if ((keepMinimumRange || enemy.GetVictim() == &player) && player.IsWithinMeleeRange(&enemy) &&
        !player.IsImmobilizedState() &&
        now >= state.NextPositionCheck)
    {
        state.NextPositionCheck = now + Seconds{4};
        Position destination = player.GetPosition();
        float const away = player.GetAbsoluteAngle(&enemy) + float(M_PI) - player.GetOrientation();
        player.MovePositionToFirstCollision(destination, 8.0f, away);
        if (player.GetExactDist(destination) >= 4.0f && owner.GetExactDist(destination) <= 40.0f &&
            enemy.GetExactDist(destination) > enemy.GetExactDist(player.GetPosition()))
        {
            motion->MovePoint(CombatPositionPoint, destination, FORCED_MOVEMENT_NONE, 0.0f, true, false);
            return true;
        }
    }

    player.SetInFront(&enemy);
    return false;
}

bool PositionCaster(Player& player, Player const& owner, Unit& enemy, BotCombatState& state, TimePoint now)
{
    return PositionRangedCaster(player, owner, enemy, state, now, 27.0f);
}

enum PriestSpell : uint32
{
    PowerWordShield = 17,
    WeakenedSoul = 6788,
    Penance = 47540,
    PainSuppression = 33206,
    GuardianSpirit = 47788,
    Renew = 139,
    LesserHeal = 2050,
    Heal = 2054,
    GreaterHeal = 2060,
    FlashHeal = 2061,
    BindingHeal = 32546,
    PrayerOfMending = 33076,
    PrayerOfMendingAura = 41635,
    PrayerOfHealing = 596,
    CircleOfHealing = 34861,
    SurgeOfLight = 33151,
    DispelMagic = 527,
    AbolishDisease = 552,
    CureDisease = 528,
    InnerFire = 588,
    Fade = 586,
    Shadowfiend = 34433,
    Dispersion = 47585,
    VampiricEmbrace = 15286,
    VampiricTouch = 34914,
    ShadowWordPain = 589,
    DevouringPlague = 2944,
    MindBlast = 8092,
    MindFlay = 15407,
    ShadowWordDeath = 32379,
    ShadowWeaving = 15257,
    ShadowWeavingAura = 15258,
    MindSear = 48045,
    HolyFire = 14914,
    Smite = 585,
};

bool PreparePriest(Player& player)
{
    return !player.GetAuraOfRankedSpell(InnerFire) && TryCombatSpell(player, player, InnerFire);
}

bool ShieldAlly(Player& player, Unit& ally)
{
    return !ally.HasAura(WeakenedSoul) && !ally.GetAuraOfRankedSpell(PowerWordShield) &&
           TryCombatSpell(player, ally, PowerWordShield);
}

bool MendParty(Player& player, Player& owner, Unit& ally)
{
    if (ally.getAttackers().empty() || !ReadySpell(player, PrayerOfMending))
        return false;

    bool active = false;
    VisitHealingParty(player, owner, [&](Player const& member)
    {
        if (member.GetAuraOfRankedSpell(PrayerOfMendingAura, player.GetGUID()))
            active = true;
    });
    return !active && TryCombatSpell(player, ally, PrayerOfMending);
}

bool TryGroupHeal(Player& player, Player& owner, uint32 first)
{
    Group const* group = player.GetGroup();
    SpellInfo const* spell = group ? ReadySpell(player, first) : nullptr;
    if (!spell)
        return false;

    float const radius = spell->Effects[EFFECT_0].CalcRadius(&player);
    float const range = spell->GetMaxRange(true, &player);
    std::vector<Player*> injured;
    VisitHealingParty(player, owner, [&](Player& member)
    {
        if (group->IsMember(member.GetGUID()) && member.GetHealthPct() < 83.0f)
            injured.push_back(&member);
    });
    if (injured.size() < 3)
        return false;

    Player* best = nullptr;
    std::size_t bestCount = 2;
    for (Player* center : injured)
    {
        if (center != &player &&
            (!player.IsWithinDistInMap(center, range) || !player.IsWithinLOSInMap(center)))
            continue;

        uint8 const subgroup = group->GetMemberGroup(center->GetGUID());
        auto const count = std::ranges::count_if(injured, [&](Player const* member)
        {
            return (first != PrayerOfHealing || group->GetMemberGroup(member->GetGUID()) == subgroup) &&
                   center->IsWithinDistInMap(member, radius);
        });
        if (static_cast<std::size_t>(count) > bestCount)
        {
            best = center;
            bestCount = static_cast<std::size_t>(count);
        }
    }

    return best && player.CastSpell(best, spell, false) == SPELL_CAST_OK;
}

bool UseBasicPriestHeals(Player& player, Player& owner, Unit& ally)
{
    float const health = ally.GetHealthPct();
    if (health < 60.0f && TryCombatSpell(player, ally, GreaterHeal))
        return true;

    if (health < 88.0f && TryCombatSpell(player, ally, FlashHeal))
        return true;

    if (health < 82.0f && (TryCombatSpell(player, ally, Heal) || TryCombatSpell(player, ally, LesserHeal)))
        return true;

    if (health >= 65.0f && (DispelPartyMember(player, owner, ally, DispelMagic) ||
        DispelPartyMember(player, owner, ally, player.HasSpell(AbolishDisease) ? AbolishDisease : CureDisease)))
        return true;

    if (health < 95.0f && !ally.getAttackers().empty() && !ally.GetAuraOfRankedSpell(Renew, player.GetGUID()) &&
        TryCombatSpell(player, ally, Renew))
        return true;

    if (player.GetPowerPct(POWER_MANA) < 30.0f)
        if (Unit* enemy = SelectDamageTarget(player, owner))
            if (!player.GetGuardianPet() && TryCombatSpell(player, *enemy, Shadowfiend))
                return true;

    return false;
}

bool UseDisciplineAction(Player& player, Player& owner, Unit& ally)
{
    float const health = ally.GetHealthPct();
    bool const pressured = !ally.getAttackers().empty();
    if (health < 35.0f && pressured && TryCombatSpell(player, ally, PainSuppression))
        return true;

    if ((health < 55.0f || (pressured && health >= 75.0f)) && ShieldAlly(player, ally))
        return true;

    if (health < 76.0f && TryCombatSpell(player, ally, Penance))
        return true;

    if (health >= 55.0f && (MendParty(player, owner, ally) || TryGroupHeal(player, owner, PrayerOfHealing)))
        return true;

    return UseBasicPriestHeals(player, owner, ally);
}

bool UseHolyPriestAction(Player& player, Player& owner, Unit& ally)
{
    float const health = ally.GetHealthPct();
    if (health < 30.0f && !ally.getAttackers().empty() && TryCombatSpell(player, ally, GuardianSpirit))
        return true;

    if (health < 85.0f && player.HasAura(SurgeOfLight) && TryCombatSpell(player, ally, FlashHeal))
        return true;

    if (&player != &ally && health < 72.0f && player.GetHealthPct() < 72.0f &&
        TryCombatSpell(player, ally, BindingHeal))
        return true;

    if (health >= 40.0f && TryGroupHeal(player, owner, CircleOfHealing))
        return true;

    if (health >= 60.0f && (MendParty(player, owner, ally) || TryGroupHeal(player, owner, PrayerOfHealing)))
        return true;

    if (health < 40.0f && ShieldAlly(player, ally))
        return true;

    return UseBasicPriestHeals(player, owner, ally);
}

bool UseShadowAction(Player& player, Player& owner, Unit& target)
{
    bool const pressured = !player.getAttackers().empty();
    float const mana = player.GetPowerPct(POWER_MANA);
    if (player.HasAura(Dispersion))
        return true;

    if ((mana < 16.0f || (pressured && player.GetHealthPct() < 25.0f)) &&
        TryCombatSpell(player, player, Dispersion))
        return true;

    if (pressured && (TryCombatSpell(player, player, Fade) ||
        (player.GetHealthPct() < 75.0f && ShieldAlly(player, player))))
        return true;

    if (mana < 40.0f && !player.GetGuardianPet() && TryCombatSpell(player, target, Shadowfiend))
        return true;

    if (!player.HasAura(VampiricEmbrace) && TryCombatSpell(player, player, VampiricEmbrace))
        return true;

    if (ReadySpell(player, MindSear) && SafeDamageArea(player, owner, target, 10.0f, 4) &&
        TryCombatSpell(player, target, MindSear))
        return true;

    if (ApplyDamageAura(player, target, VampiricTouch, 32.0f) ||
        ApplyDamageAura(player, target, DevouringPlague, 40.0f))
        return true;

    Aura const* weaving = player.GetAura(ShadowWeavingAura);
    if ((!DurableEnemy(player, target) || !HighestKnownRank(player, ShadowWeaving) ||
         (weaving && weaving->GetStackAmount() >= 5)) && ApplyDamageAura(player, target, ShadowWordPain, 25.0f))
        return true;

    if (TryCombatSpell(player, target, MindBlast))
        return true;

    if (target.GetHealthPct() < 20.0f && player.GetHealthPct() > 60.0f &&
        TryCombatSpell(player, target, ShadowWordDeath))
        return true;

    return TryCombatSpell(player, target, MindFlay) ||
           (!player.HasAura(Shadowform) &&
            (TryCombatSpell(player, target, HolyFire) || TryCombatSpell(player, target, Smite)));
}

bool PositionShadowPriest(Player& player, Player const& owner, Unit& enemy, BotCombatState& state, TimePoint now)
{
    // Mind Flay has a shorter base range than the priest's other damage spells.
    float range = 27.0f;
    if (uint32 const rank = HighestKnownRank(player, MindFlay))
        if (SpellInfo const* spell = sSpellMgr->GetSpellInfo(rank))
            range = std::clamp(spell->GetMaxRange(false, &player) - 2.0f, 10.0f, range);

    return PositionRangedCaster(player, owner, enemy, state, now, range);
}

bool DirectCasterPet(Player& player, Unit& target)
{
    Guardian* pet = player.GetGuardianPet();
    if (!pet || !pet->IsAlive() || !pet->IsAIEnabled)
        return false;

    if (!pet->CanCreatureAttack(&target))
    {
        Unit const* victim = pet->GetVictim();
        if (!victim || CanAttack(player, *victim))
            return false;

        StopCombatPet(player);
        return true;
    }

    pet->SetReactState(REACT_PASSIVE);
    if (pet->GetVictim() == &target)
        return false;

    if (Pet* demon = pet->ToPet())
    {
        // Felguard cleave and taunt would bypass the party's target and crowd-control rules.
        for (uint32 first : { 30213u, 33698u })
            for (uint32 spell = first; spell; spell = sSpellMgr->GetNextSpellInChain(spell))
                if (demon->HasSpell(spell))
                    demon->ToggleAutocast(sSpellMgr->GetSpellInfo(spell), false);
    }

    if (CharmInfo* charm = pet->GetCharmInfo())
    {
        charm->SetIsCommandAttack(true);
        charm->SetIsAtStay(false);
        charm->SetIsFollowing(false);
        charm->SetIsCommandFollow(false);
        charm->SetIsReturning(false);
    }

    pet->ClearUnitState(UNIT_STATE_FOLLOW);
    pet->AttackStop();
    pet->AI()->AttackStart(&target);
    return true;
}

enum class CombatStyle
{
    Melee,
    Healing,
    Ranged
};

enum RogueSpell : uint32
{
    Stealth = 1784,
    CheapShot = 1833,
    Garrote = 703,
    Ambush = 8676,
    Backstab = 53,
    SinisterStrike = 1752,
    Mutilate = 1329,
    Hemorrhage = 16511,
    SliceAndDice = 5171,
    CutToTheChase = 51664,
    Eviscerate = 2098,
    Rupture = 1943,
    Envenom = 32645,
    DeadlyPoison = 2818,
    HungerForBlood = 51662,
    HungerForBloodAura = 63848,
    BladeFlurry = 13877,
    KillingSpree = 51690,
    AdrenalineRush = 13750,
    Premeditation = 14183,
    ShadowDance = 51713,
    Shadowstep = 36554,
    Kick = 1766,
    Evasion = 5277,
    Feint = 1966,
    TricksOfTheTrade = 57934,
};

constexpr uint32 InstantPoisons[] = { 43231, 43230, 21927, 8928, 8927, 8926, 6950, 6949, 6947 };
constexpr uint32 DeadlyPoisons[] = { 43233, 43232, 22054, 22053, 20844, 8985, 8984, 2893, 2892 };

bool CoatWeapon(Player& player, WeaponAttackType hand, std::span<uint32 const> poisons)
{
    Item* weapon = player.GetWeaponForAttack(hand, true);
    if (!weapon || weapon->GetEnchantmentId(TEMP_ENCHANTMENT_SLOT))
        return false;

    for (uint32 entry : poisons)
    {
        ItemTemplate const* item = sObjectMgr->GetItemTemplate(entry);
        if (!item || player.GetLevel() < item->RequiredLevel || player.CanUseItem(item) != EQUIP_ERR_OK)
            continue;

        if (item->Spells[0].SpellId <= 0 || player.HasSpellCooldown(item->Spells[0].SpellId))
            return false;

        if (!player.GetItemCount(entry) && !player.AddItem(entry, 1))
            return false;

        Item* poison = player.GetItemByEntry(entry);
        weapon = player.GetWeaponForAttack(hand, true);
        if (!poison || !weapon || weapon->GetEnchantmentId(TEMP_ENCHANTMENT_SLOT))
            return false;

        SpellCastTargets targets;
        targets.SetItemTarget(weapon);
        player.CastItemUseSpell(poison, targets, 0, 0);
        return true;
    }

    return false;
}

bool PrepareRoguePoisons(Player& player)
{
    Item const* mainHand = player.GetWeaponForAttack(BASE_ATTACK, true);
    Item const* offHand = player.GetWeaponForAttack(OFF_ATTACK, true);
    bool const useDeadly = mainHand && offHand && player.GetLevel() >= 30;
    bool const mainHandFaster = useDeadly && mainHand->GetTemplate()->Delay < offHand->GetTemplate()->Delay;
    if (mainHandFaster)
        return CoatWeapon(player, BASE_ATTACK, DeadlyPoisons) || CoatWeapon(player, OFF_ATTACK, InstantPoisons);

    return CoatWeapon(player, BASE_ATTACK, InstantPoisons) ||
           (useDeadly ? CoatWeapon(player, OFF_ATTACK, DeadlyPoisons) : CoatWeapon(player, OFF_ATTACK, InstantPoisons));
}

bool PrepareStealthRogue(Player& player)
{
    return PrepareRoguePoisons(player) ||
           (!player.HasStealthAura() && TryCombatSpell(player, player, Stealth));
}

bool HasDagger(Player const& player, WeaponAttackType hand)
{
    Item const* weapon = player.GetWeaponForAttack(hand, true);
    return weapon && weapon->GetTemplate()->SubClass == ITEM_SUBCLASS_WEAPON_DAGGER;
}

bool CanKick(Unit const& enemy)
{
    for (CurrentSpellTypes type : { CURRENT_GENERIC_SPELL, CURRENT_CHANNELED_SPELL })
    {
        Spell const* cast = enemy.GetCurrentSpell(type);
        if (!cast || (cast->getState() != SPELL_STATE_CASTING &&
            (cast->getState() != SPELL_STATE_PREPARING || cast->GetCastTime() <= 0)))
            continue;

        SpellInfo const* spell = cast->GetSpellInfo();
        if (spell->PreventionType == SPELL_PREVENTION_TYPE_SILENCE &&
            (type == CURRENT_GENERIC_SPELL ? spell->InterruptFlags & SPELL_INTERRUPT_FLAG_INTERRUPT :
                                            spell->ChannelInterruptFlags & CHANNEL_INTERRUPT_FLAG_INTERRUPT))
            return true;
    }

    return false;
}

bool UseRogueDefense(Player& player, Unit& target)
{
    if (CanKick(target) && TryCombatSpell(player, target, Kick))
        return true;

    if (target.GetVictim() != &player)
        return false;

    if (player.GetHealthPct() < 40.0f && TryCombatSpell(player, player, Evasion))
        return true;

    return FindPartyTank(player) && TryCombatSpell(player, target, Feint);
}

bool OpenFromStealth(Player& player, Unit& target, bool preferBleed)
{
    if (!player.HasStealthAura() && !player.HasAura(ShadowDance))
        return false;

    if (player.GetComboPoints(&target) <= 3 && TryCombatSpell(player, target, Premeditation))
        return true;

    if (!target.isInFront(&player))
    {
        if (preferBleed && !target.HasAuraWithMechanic(1ULL << MECHANIC_BLEED) &&
            TryCombatSpell(player, target, Garrote))
            return true;

        if (HasDagger(player, BASE_ATTACK) && TryCombatSpell(player, target, Ambush))
            return true;

        if (!target.GetAuraOfRankedSpell(Garrote, player.GetGUID()) && TryCombatSpell(player, target, Garrote))
            return true;
    }

    return TryCombatSpell(player, target, CheapShot);
}

bool SpendRogueComboPoints(Player& player, Unit& target, bool assassination)
{
    uint8 const points = player.GetComboPoints(&target);
    bool const longFight = DurableEnemy(player, target);
    Aura const* slice = player.GetAuraOfRankedSpell(SliceAndDice);
    bool const refreshesSlice = assassination && HighestKnownRank(player, CutToTheChase);
    if ((longFight || target.GetHealthPct() > 30.0f) &&
        ((!slice && points >= (longFight ? 1 : 2)) ||
         (slice && slice->GetDuration() <= 2500 && !refreshesSlice && points >= 3)) &&
        TryCombatSpell(player, target, SliceAndDice))
        return true;

    if (points < 4 && (points < 2 || target.GetHealthPct() > 20.0f))
        return false;

    if (assassination)
    {
        if (longFight && player.HasSpell(HungerForBlood) && !player.HasAura(HungerForBloodAura) &&
            !target.HasAuraWithMechanic(1ULL << MECHANIC_BLEED) && ApplyDamageAura(player, target, Rupture, 45.0f))
            return true;

        if (target.GetAuraOfRankedSpell(DeadlyPoison, player.GetGUID()) && TryCombatSpell(player, target, Envenom))
            return true;
    }

    if (points >= 4 && longFight && ApplyDamageAura(player, target, Rupture, 45.0f))
        return true;

    return TryCombatSpell(player, target, Eviscerate);
}

bool UseAssassinationAction(Player& player, Player&, Unit& target)
{
    if (!player.IsWithinMeleeRange(&target))
        return false;

    player.SetInFront(&target);
    if (UseRogueDefense(player, target) || OpenFromStealth(player, target, true))
        return true;

    if (!player.HasAura(HungerForBloodAura) && target.HasAuraWithMechanic(1ULL << MECHANIC_BLEED) &&
        TryCombatSpell(player, player, HungerForBlood))
        return true;

    if (SpendRogueComboPoints(player, target, true))
        return true;

    if (HasDagger(player, BASE_ATTACK) && HasDagger(player, OFF_ATTACK) &&
        TryCombatSpell(player, target, Mutilate))
        return true;

    return TryCombatSpell(player, target, SinisterStrike);
}

bool UseCombatRogueAction(Player& player, Player& owner, Unit& target)
{
    if (player.HasAura(KillingSpree))
        return true;

    if (!player.IsWithinMeleeRange(&target))
        return false;

    player.SetInFront(&target);
    if (UseRogueDefense(player, target))
        return true;

    if (Player* tank = FindPartyTank(player); tank && target.IsInCombatWith(tank) &&
        TryCombatSpell(player, *tank, TricksOfTheTrade))
        return true;

    bool const durable = DurableEnemy(player, target);
    if (ReadySpell(player, BladeFlurry) && SafeDamageArea(player, owner, player, NOMINAL_MELEE_RANGE, durable ? 1 : 2) &&
        TryCombatSpell(player, player, BladeFlurry))
        return true;

    if (durable && player.GetPowerPct(POWER_ENERGY) < 45.0f &&
        TryCombatSpell(player, player, AdrenalineRush))
        return true;

    if (durable && !player.HasAura(AdrenalineRush) && ReadySpell(player, KillingSpree) &&
        SafeDamageArea(player, owner, player, 10.0f, 1) && TryCombatSpell(player, player, KillingSpree))
        return true;

    return SpendRogueComboPoints(player, target, false) || TryCombatSpell(player, target, SinisterStrike);
}

bool UseSubtletyAction(Player& player, Player& owner, Unit& target)
{
    if (!player.IsWithinMeleeRange(&target))
    {
        return target.GetVictim() != &player && owner.IsWithinDistInMap(&target, 35.0f) &&
               TryCombatSpell(player, target, Shadowstep);
    }

    player.SetInFront(&target);
    if (UseRogueDefense(player, target) ||
        (player.HasAura(ShadowDance) && player.GetComboPoints(&target) >= 4 &&
         SpendRogueComboPoints(player, target, false)) ||
        OpenFromStealth(player, target, false))
        return true;

    bool const behind = !target.isInFront(&player);
    bool const dagger = HasDagger(player, BASE_ATTACK);
    bool const canOpener = dagger ||
        (!target.GetAuraOfRankedSpell(Garrote, player.GetGUID()) && player.HasSpell(Garrote));
    if (behind && canOpener && !player.HasAura(ShadowDance) && player.GetPowerPct(POWER_ENERGY) >= 60.0f &&
        target.GetHealthPct() > 35.0f && TryCombatSpell(player, player, ShadowDance))
        return true;

    if (SpendRogueComboPoints(player, target, false) || TryCombatSpell(player, target, Hemorrhage))
        return true;

    if (behind && dagger && TryCombatSpell(player, target, Backstab))
        return true;

    return TryCombatSpell(player, target, SinisterStrike);
}

enum DruidSpell : uint32
{
    Growl = 6795,
    ChallengingRoar = 5209,
    SurvivalInstincts = 61336,
    Barkskin = 22812,
    FrenziedRegeneration = 22842,
    BearMangle = 33878,
    Lacerate = 33745,
    BearSwipe = 779,
    FeralFaerieFire = 16857,
    Maul = 6807,
    Bash = 5211,
    Rake = 1822,
    Rip = 1079,
    SavageRoar = 52610,
    SavageRoarAura = 62071,
    FerociousBite = 22568,
    CatMangle = 33876,
    Shred = 5221,
    Claw = 1082,
    TigersFury = 5217,
    Berserk = 50334,
    CatSwipe = 62078,
    Swiftmend = 18562,
    Rejuvenation = 774,
    Regrowth = 8936,
    NaturesSwiftness = 17116,
    HealingTouch = 5185,
    Nourish = 50464,
    Lifebloom = 33763,
    WildGrowth = 48438,
    RemoveCurse = 2782,
    AbolishPoison = 2893,
    CurePoison = 8946,
    Innervate = 29166,
    LunarEclipse = 48518,
    SolarEclipse = 48517,
    NaturesGraceAura = 16886,
    Moonfire = 8921,
    InsectSwarm = 5570,
    Starfall = 48505,
    Hurricane = 16914,
    Wrath = 5176,
    Starfire = 2912,
};

bool DruidSurvival(Player& player)
{
    return player.GetHealthPct() < 45.0f && !player.getAttackers().empty() &&
           TryCombatSpell(player, player, Barkskin);
}

bool DruidManaRecovery(Player& player)
{
    return player.GetPowerPct(POWER_MANA) < 30.0f && TryCombatSpell(player, player, Innervate);
}

bool UseBearAction(Player& player, Player& owner, Unit& target)
{
    ShapeshiftForm const form = player.GetShapeshiftForm();
    if (form != FORM_BEAR && form != FORM_DIREBEAR)
        return ApplyDamageAura(player, target, Moonfire, 45.0f);

    float const health = player.GetHealthPct();
    uint32 const rage = player.GetPower(POWER_RAGE);
    if ((health < 25.0f && TryCombatSpell(player, player, SurvivalInstincts)) || DruidSurvival(player) ||
        (health < 35.0f && rage >= 100 && TryCombatSpell(player, player, FrenziedRegeneration)))
        return true;

    if (Player const* ally = AllyUnderAttack(player, owner, target))
    {
        if (ally->getAttackers().size() >= 2 && player.IsWithinDistInMap(&target, 10.0f) &&
            ReadySpell(player, ChallengingRoar) && SafeDamageArea(player, owner, player, 10.0f, 2) &&
            TryCombatSpell(player, player, ChallengingRoar))
            return true;

        if (TryCombatSpell(player, target, Growl))
            return true;
    }

    if (player.IsWithinMeleeRange(&target))
    {
        if (CanKick(target) && TryCombatSpell(player, target, Bash))
            return true;

        if (ReadySpell(player, BearSwipe) && SafeDamageArea(player, owner, player, 8.0f, 2) &&
            TryCombatSpell(player, player, BearSwipe))
            return true;

        // Leave rage for active threat abilities and avoid replacing an already queued swing.
        if (rage >= 450 && !player.GetCurrentSpell(CURRENT_MELEE_SPELL) && TryCombatSpell(player, target, Maul))
            return true;

        if (TryCombatSpell(player, target, BearMangle))
            return true;

        Aura const* lacerate = target.GetAuraOfRankedSpell(Lacerate, player.GetGUID());
        if (target.GetHealthPct() > 25.0f && (!lacerate || lacerate->GetStackAmount() < 5 ||
            lacerate->GetDuration() < 3000) && TryCombatSpell(player, target, Lacerate))
            return true;
    }

    return TryCombatSpell(player, target, FeralFaerieFire);
}

bool UseCatAction(Player& player, Player& owner, Unit& target)
{
    if (player.GetShapeshiftForm() != FORM_CAT)
        return ApplyDamageAura(player, target, Moonfire, 45.0f);

    if (DruidSurvival(player) ||
        (player.GetHealthPct() < 25.0f && TryCombatSpell(player, player, SurvivalInstincts)))
        return true;

    if (!player.IsWithinMeleeRange(&target))
        return false;

    float const energy = player.GetPowerPct(POWER_ENERGY);
    bool const berserk = player.HasAura(Berserk);
    if (!berserk && ((energy <= 35.0f && TryCombatSpell(player, player, TigersFury)) ||
        (energy >= 60.0f && DurableEnemy(player, target) && TryCombatSpell(player, player, Berserk))))
        return true;

    uint8 const points = player.GetComboPoints(&target);
    float const health = target.GetHealthPct();
    bool const durable = DurableEnemy(player, target);
    Aura const* roar = player.GetAura(SavageRoar);
    if (points >= 1 && (durable || health > 45.0f || points >= 3) &&
        (!player.HasAura(SavageRoarAura) || (roar && roar->GetDuration() <= 2000 && points >= 4)) &&
        TryCombatSpell(player, target, SavageRoar))
        return true;

    if (points >= (durable ? 5 : 4) && ApplyDamageAura(player, target, Rip, 50.0f))
        return true;

    Aura const* rip = target.GetAuraOfRankedSpell(Rip, player.GetGUID());
    bool const canBite = durable ? points >= 5 && (!player.HasSpell(Rip) || (rip && rip->GetDuration() > 6000)) :
                                  points >= 4 || (points >= 2 && health < 25.0f);
    if (canBite && TryCombatSpell(player, target, FerociousBite))
        return true;

    if (SpellInfo const* swipe = ReadySpell(player, CatSwipe))
    {
        Unit const& center = swipe->HasAttribute(SPELL_ATTR2_CHAIN_FROM_CASTER) ? player : target;
        float const radius = swipe->JumpDistance > 0.0f ? swipe->JumpDistance : 10.0f;
        if (SafeDamageArea(player, owner, center, radius, 3) && TryCombatSpell(player, target, CatSwipe))
            return true;
    }

    if (health > 35.0f && !target.GetAuraOfRankedSpell(CatMangle) && !target.GetAuraOfRankedSpell(BearMangle) &&
        TryCombatSpell(player, target, CatMangle))
        return true;

    if (ApplyDamageAura(player, target, Rake, 30.0f) ||
        (!target.isInFront(&player) && TryCombatSpell(player, target, Shred)))
        return true;

    return TryCombatSpell(player, target, CatMangle) || TryCombatSpell(player, target, Claw);
}

bool UseRestorationDruidAction(Player& player, Player& owner, Unit& ally)
{
    float const health = ally.GetHealthPct();
    bool const hasRejuvenation = ally.GetAuraOfRankedSpell(Rejuvenation);
    bool const hasRegrowth = ally.GetAuraOfRankedSpell(Regrowth);
    Aura const* lifebloom = ally.GetAuraOfRankedSpell(Lifebloom, player.GetGUID());
    if (health < 45.0f)
    {
        if ((hasRejuvenation || hasRegrowth) && TryCombatSpell(player, ally, Swiftmend))
            return true;

        if (health < 30.0f &&
            (player.HasAura(NaturesSwiftness) ? TryCombatSpell(player, ally, HealingTouch) :
                TryCombatSpell(player, player, NaturesSwiftness)))
            return true;

        if (TryCombatSpell(player, ally, Nourish) || TryCombatSpell(player, ally, Regrowth) ||
            TryCombatSpell(player, ally, HealingTouch))
            return true;
    }

    if (DruidSurvival(player) || DruidManaRecovery(player) ||
        (health >= 55.0f && TryGroupHeal(player, owner, WildGrowth)))
        return true;

    if (health < 88.0f && !ally.GetAuraOfRankedSpell(Rejuvenation, player.GetGUID()) &&
        TryCombatSpell(player, ally, Rejuvenation))
        return true;

    // A complete stack can expire and bloom while other heals cover the target.
    if (health < 75.0f && !ally.getAttackers().empty() && (!lifebloom || lifebloom->GetStackAmount() < 3) &&
        TryCombatSpell(player, ally, Lifebloom))
        return true;

    if (health < 72.0f && (health < 60.0f || hasRejuvenation || hasRegrowth || lifebloom) &&
        TryCombatSpell(player, ally, Nourish))
        return true;

    if (health < 75.0f && ((!ally.GetAuraOfRankedSpell(Regrowth, player.GetGUID()) &&
        TryCombatSpell(player, ally, Regrowth)) || (health < 60.0f && TryCombatSpell(player, ally, HealingTouch))))
        return true;

    return health >= 60.0f && (DispelPartyMember(player, owner, ally, RemoveCurse) ||
           DispelPartyMember(player, owner, ally, player.HasSpell(AbolishPoison) ? AbolishPoison : CurePoison));
}

bool UseBalanceDruidAction(Player& player, Player& owner, Unit& target)
{
    if (DruidSurvival(player) || DruidManaRecovery(player))
        return true;

    // Stars can strike targets at 30 yards and splash another five yards around them.
    bool const durable = DurableEnemy(player, target);
    uint32 const starfallTargets = durable ? 1 : 2;
    if (ReadySpell(player, Starfall) && SafeDamageArea(player, owner, player, 35.0f, starfallTargets) &&
        SafeDamageArea(player, owner, player, 30.0f, starfallTargets) && TryCombatSpell(player, player, Starfall))
        return true;

    if (TryGroundDamage(player, owner, target, Hurricane))
        return true;

    if (player.HasAura(LunarEclipse) &&
        ((durable && ApplyDamageAura(player, target, Moonfire, 30.0f)) || TryCombatSpell(player, target, Starfire)))
        return true;

    if (player.HasAura(SolarEclipse) &&
        ((durable && ApplyDamageAura(player, target, InsectSwarm, 40.0f)) || TryCombatSpell(player, target, Wrath)))
        return true;

    if (ApplyDamageAura(player, target, Moonfire, 30.0f) || ApplyDamageAura(player, target, InsectSwarm, 40.0f))
        return true;

    // Between eclipses, use the shorter Starfire cast from Nature's Grace to try for Solar.
    if (player.HasAura(NaturesGraceAura) && TryCombatSpell(player, target, Starfire))
        return true;

    return TryCombatSpell(player, target, Wrath) || TryCombatSpell(player, target, Starfire);
}

enum WarriorSpell : uint32
{
    Charge = 100,
    Intercept = 20252,
    Taunt = 355,
    ChallengingShout = 1161,
    ShieldBash = 72,
    Pummel = 6552,
    Bloodrage = 2687,
    BattleShout = 6673,
    BlessingOfMight = 19740,
    GreaterBlessingOfMight = 25782,
    ShieldWall = 871,
    LastStand = 12975,
    ShieldBlock = 2565,
    ShieldSlam = 23922,
    Revenge = 6572,
    ThunderClap = 6343,
    Shockwave = 46968,
    Devastate = 20243,
    SunderArmor = 7386,
    HeroicStrike = 78,
    Cleave = 845,
    Rend = 772,
    Overpower = 7384,
    MortalStrike = 12294,
    Bladestorm = 46924,
    SweepingStrikes = 12328,
    Slam = 1464,
    Execute = 5308,
    SuddenDeath = 52437,
    VictoryRush = 34428,
    Bloodthirst = 23881,
    Whirlwind = 1680,
    Bloodsurge = 46916,
    DeathWish = 12292,
    Recklessness = 1719,
    ConcussionBlow = 12809,
};

bool TryPlateArea(Player& player, Player const& owner, Unit& castTarget, Unit const& center,
    uint32 spell, float radius, uint32 minimum)
{
    return ReadySpell(player, spell) && SafeDamageArea(player, owner, center, radius, minimum) &&
           TryCombatSpell(player, castTarget, spell);
}

bool WarriorRageAction(Player& player)
{
    return (player.GetPowerPct(POWER_RAGE) < 15.0f && TryCombatSpell(player, player, Bloodrage)) ||
           (!player.GetAuraOfRankedSpell(BlessingOfMight) && !player.GetAuraOfRankedSpell(GreaterBlessingOfMight) &&
            MaintainSelfBuff(player, { BattleShout }));
}

bool QueueWarriorSwing(Player& player, Player& owner, Unit& target, float minimumRage)
{
    if (player.GetVictim() != &target || player.GetCurrentSpell(CURRENT_MELEE_SPELL) ||
        player.GetPowerPct(POWER_RAGE) < minimumRage)
        return false;

    if (SpellInfo const* cleave = ReadySpell(player, Cleave))
    {
        Unit const& center = cleave->HasAttribute(SPELL_ATTR2_CHAIN_FROM_CASTER) ? player : target;
        float const radius = cleave->JumpDistance > 0.0f ? cleave->JumpDistance : 10.0f;
        if (SafeDamageArea(player, owner, center, radius, 2) && TryCombatSpell(player, target, Cleave))
            return true;
    }

    return TryCombatSpell(player, target, HeroicStrike);
}

bool UseArmsWarriorAction(Player& player, Player& owner, Unit& target)
{
    if (!player.IsWithinMeleeRange(&target))
        return TryCombatSpell(player, target, Charge);

    bool const durable = DurableEnemy(player, target);
    if ((CanKick(target) && TryCombatSpell(player, target, ShieldBash)) ||
        (durable && ApplyDamageAura(player, target, Rend, 45.0f)) ||
        TryCombatSpell(player, target, Overpower) ||
        ((player.HasAura(SuddenDeath) || target.GetHealthPct() <= 20.0f) && TryCombatSpell(player, target, Execute)))
        return true;

    if (TryPlateArea(player, owner, player, player, SweepingStrikes, 8.0f, 2) ||
        TryPlateArea(player, owner, player, player, Bladestorm, 8.0f, durable ? 1 : 2) ||
        TryCombatSpell(player, target, MortalStrike) || TryCombatSpell(player, target, VictoryRush))
        return true;

    if (WarriorRageAction(player) || ApplyDamageAura(player, target, Rend, 70.0f) ||
        QueueWarriorSwing(player, owner, target, player.HasSpell(MortalStrike) ? 85.0f : 35.0f))
        return true;

    return player.IsStopped() && player.GetPowerPct(POWER_RAGE) >= 35.0f && TryCombatSpell(player, target, Slam);
}

bool UseFuryWarriorAction(Player& player, Player& owner, Unit& target)
{
    if (!player.IsWithinMeleeRange(&target))
        return TryCombatSpell(player, target, Charge) || TryCombatSpell(player, target, Intercept);

    if (CanKick(target) && (TryCombatSpell(player, target, Pummel) || TryCombatSpell(player, target, ShieldBash)))
        return true;

    bool const durable = DurableEnemy(player, target);
    if (durable && (TryCombatSpell(player, player, DeathWish) || TryCombatSpell(player, player, Recklessness)))
        return true;

    if (TryCombatSpell(player, target, Bloodthirst) ||
        TryPlateArea(player, owner, player, player, Whirlwind, 8.0f, 1) ||
        (player.HasAura(Bloodsurge) && TryCombatSpell(player, target, Slam)) ||
        (target.GetHealthPct() <= 20.0f && TryCombatSpell(player, target, Execute)) ||
        TryCombatSpell(player, target, VictoryRush))
        return true;

    if (WarriorRageAction(player) ||
        QueueWarriorSwing(player, owner, target, player.HasSpell(Bloodthirst) ? 65.0f : 35.0f))
        return true;

    return !player.HasSpell(Bloodthirst) && ApplyDamageAura(player, target, Rend, 60.0f);
}

bool UseProtectionWarriorAction(Player& player, Player& owner, Unit& target)
{
    if (Player const* ally = AllyUnderAttack(player, owner, target))
    {
        if (ally->getAttackers().size() >= 2 && player.IsWithinDistInMap(&target, 10.0f) &&
            TryPlateArea(player, owner, player, player, ChallengingShout, 10.0f, 2))
            return true;

        if (TryCombatSpell(player, target, Taunt))
            return true;
    }

    bool const shield = player.GetShield(true);
    float const health = player.GetHealthPct();
    if ((health < 35.0f && shield && TryCombatSpell(player, player, ShieldWall)) ||
        (health < 30.0f && !player.HasAura(ShieldWall) && TryCombatSpell(player, player, LastStand)))
        return true;

    if (!player.IsWithinMeleeRange(&target))
        return TryCombatSpell(player, target, Charge) || TryCombatSpell(player, target, Intercept);

    player.SetInFront(&target);
    if (CanKick(target) && ((shield && TryCombatSpell(player, target, ShieldBash)) ||
                            TryCombatSpell(player, target, ConcussionBlow)))
        return true;

    if (shield && target.GetVictim() == &player && TryCombatSpell(player, player, ShieldBlock))
        return true;

    if (TryPlateArea(player, owner, player, player, ThunderClap, 8.0f, 2) ||
        TryPlateArea(player, owner, player, player, Shockwave, 10.0f, 2) ||
        (shield && TryCombatSpell(player, target, ShieldSlam)) ||
        TryPlateArea(player, owner, target, target, Revenge, 10.0f, 1))
        return true;

    float const swingRage = player.HasSpell(Devastate) ? 60.0f : 35.0f;
    if (WarriorRageAction(player) || QueueWarriorSwing(player, owner, target, swingRage))
        return true;

    Aura const* sunder = target.GetAuraOfRankedSpell(SunderArmor);
    if (TryCombatSpell(player, target, Devastate) ||
        ((!sunder || sunder->GetStackAmount() < 5 || sunder->GetDuration() < 3000) &&
         TryCombatSpell(player, target, SunderArmor)))
        return true;

    return TryPlateArea(player, owner, player, player, ThunderClap, 8.0f, 1);
}

enum DeathKnightSpell : uint32
{
    MindFreeze = 47528,
    Strangulate = 47476,
    DarkCommand = 56222,
    DeathGrip = 49576,
    IceboundFortitude = 48792,
    AntiMagicShell = 48707,
    VampiricBlood = 55233,
    RuneTap = 48982,
    BoneShield = 49222,
    RuneStrike = 56815,
    DeathStrike = 49998,
    IcyTouch = 45477,
    PlagueStrike = 45462,
    FrostFever = 55095,
    BloodPlague = 55078,
    BloodStrike = 45902,
    HeartStrike = 55050,
    BloodBoil = 48721,
    Pestilence = 50842,
    DeathAndDecay = 43265,
    HornOfWinter = 57330,
    FrostStrike = 49143,
    Obliterate = 49020,
    HowlingBlast = 49184,
    FreezingFog = 59052,
    KillingMachine = 51124,
    ScourgeStrike = 55090,
    DeathCoil = 47541,
    RaiseDead = 46584,
    RaiseDeadReagent = 48289,
    MasterOfGhouls = 52143,
    GhoulFrenzy = 63560,
    SummonGargoyle = 49206,
    EmpowerRuneWeapon = 47568,
};

bool DeathKnightInterrupt(Player& player, Unit& target)
{
    return CanKick(target) &&
           (TryCombatSpell(player, target, MindFreeze) || TryCombatSpell(player, target, Strangulate));
}

bool DeathKnightDefense(Player& player, Unit& target)
{
    return (player.GetHealthPct() < 35.0f && !player.getAttackers().empty() &&
            TryCombatSpell(player, player, IceboundFortitude)) ||
           (target.GetVictim() == &player && target.IsNonMeleeSpellCast(false) &&
            TryCombatSpell(player, player, AntiMagicShell));
}

bool MaintainDeathKnightDiseases(Player& player, Unit& target)
{
    if (!DurableEnemy(player, target) && target.GetHealthPct() <= 35.0f)
        return false;

    ObjectGuid const caster = player.GetGUID();
    return (!target.GetAura(FrostFever, caster) && TryCombatSpell(player, target, IcyTouch)) ||
           (!target.GetAura(BloodPlague, caster) && TryCombatSpell(player, target, PlagueStrike));
}

bool SpreadDeathKnightDiseases(Player& player, Player& owner, Unit& target)
{
    constexpr float spreadRadius = 10.0f;
    ObjectGuid const caster = player.GetGUID();
    if (!ReadySpell(player, Pestilence) || !target.GetAura(FrostFever, caster) ||
        !target.GetAura(BloodPlague, caster) || !SafeDamageArea(player, owner, target, spreadRadius, 2))
        return false;

    auto needsDiseases = [&](Unit const* enemy)
    {
        return enemy != &target && player.IsWithinLOSInMap(enemy) && target.IsWithinDistInMap(enemy, spreadRadius) &&
               CanAttack(player, *enemy) && IsFightingParty(player, owner, *enemy) &&
               (!enemy->GetAura(FrostFever, caster) || !enemy->GetAura(BloodPlague, caster));
    };
    Unit* secondary = nullptr;
    Acore::UnitSearcher<decltype(needsDiseases)> searcher(&target, secondary, needsDiseases);
    Cell::VisitObjects(&target, searcher, spreadRadius);
    return secondary && TryCombatSpell(player, target, Pestilence);
}

bool RecoverDeathKnightRunes(Player& player, Unit& target)
{
    if (DurableEnemy(player, target) && ReadySpell(player, EmpowerRuneWeapon))
    {
        bool allRunesOnCooldown = true;
        for (uint8 i = 0; i < MAX_RUNES; ++i)
            allRunesOnCooldown &= player.GetRuneCooldown(i) != 0;

        if (allRunesOnCooldown && TryCombatSpell(player, player, EmpowerRuneWeapon))
            return true;
    }

    return player.GetPowerPct(POWER_RUNIC_POWER) < 30.0f && TryCombatSpell(player, player, HornOfWinter);
}

bool UseBloodDeathKnightAction(Player& player, Player& owner, Unit& target)
{
    if (AllyUnderAttack(player, owner, target))
    {
        if (TryCombatSpell(player, target, DarkCommand))
            return true;

        Creature const* creature = target.ToCreature();
        if (creature && !creature->isWorldBoss() && !player.IsWithinMeleeRange(&target) &&
            TryCombatSpell(player, target, DeathGrip))
            return true;
    }

    float const health = player.GetHealthPct();
    if (DeathKnightInterrupt(player, target) || DeathKnightDefense(player, target) ||
        (health < 45.0f && TryCombatSpell(player, player, VampiricBlood)) ||
        (health < 60.0f && TryCombatSpell(player, player, RuneTap)))
        return true;

    bool const melee = player.IsWithinMeleeRange(&target);
    if ((melee && health < 45.0f && TryCombatSpell(player, target, DeathStrike)) ||
        TryGroundDamage(player, owner, target, DeathAndDecay, 2) || MaintainDeathKnightDiseases(player, target))
        return true;

    if (!melee)
        return TryCombatSpell(player, target, IcyTouch);

    if ((player.GetVictim() == &target && !player.GetCurrentSpell(CURRENT_MELEE_SPELL) &&
         TryCombatSpell(player, target, RuneStrike)) || SpreadDeathKnightDiseases(player, owner, target) ||
        TryPlateArea(player, owner, player, player, BloodBoil, 10.0f, 2) ||
        (health < 80.0f && TryCombatSpell(player, target, DeathStrike)))
        return true;

    return TryPlateArea(player, owner, target, target, HeartStrike, 10.0f, 1) ||
           TryCombatSpell(player, target, BloodStrike) || TryCombatSpell(player, target, DeathStrike) ||
           TryCombatSpell(player, target, DeathCoil) || RecoverDeathKnightRunes(player, target);
}

bool UseFrostDeathKnightAction(Player& player, Player& owner, Unit& target)
{
    if (DeathKnightInterrupt(player, target) || DeathKnightDefense(player, target))
        return true;

    bool const freeBlast = player.HasAura(FreezingFog);
    if ((freeBlast && TryPlateArea(player, owner, target, target, HowlingBlast, 10.0f, 1)) ||
        (player.HasAura(KillingMachine) && TryCombatSpell(player, target, FrostStrike)) ||
        MaintainDeathKnightDiseases(player, target))
        return true;

    if (!player.IsWithinMeleeRange(&target))
        return TryCombatSpell(player, target, IcyTouch);

    if ((player.GetPowerPct(POWER_RUNIC_POWER) >= 80.0f && TryCombatSpell(player, target, FrostStrike)) ||
        SpreadDeathKnightDiseases(player, owner, target) ||
        TryPlateArea(player, owner, target, target, HowlingBlast, 10.0f, 3) ||
        TryCombatSpell(player, target, Obliterate) ||
        TryPlateArea(player, owner, player, player, BloodBoil, 10.0f, 3))
        return true;

    return TryCombatSpell(player, target, BloodStrike) || TryCombatSpell(player, target, FrostStrike) ||
           (!player.HasSpell(Obliterate) && TryCombatSpell(player, target, DeathStrike)) ||
           (!player.HasSpell(FrostStrike) && TryCombatSpell(player, target, DeathCoil)) ||
           RecoverDeathKnightRunes(player, target);
}

bool RaiseUnholyGhoul(Player& player)
{
    if (Pet* ghoul = player.GetPet(); ghoul && !ghoul->IsAlive())
    {
        player.RemovePet(ghoul, PET_SAVE_AS_DELETED);
        return true;
    }

    if (!ReadySpell(player, RaiseDead) || player.GetGuardianPet())
        return false;

    // Raise Dead delegates Corpse Dust consumption to a separate spell when no corpse is available.
    SpellInfo const* reagent = sSpellMgr->GetSpellInfo(RaiseDeadReagent);
    return reagent && EnsureSpellReagents(player, *reagent) && TryCombatSpell(player, player, RaiseDead);
}

bool PrepareUnholyDeathKnight(Player& player)
{
    return MaintainSelfBuff(player, { BoneShield }) ||
           (player.HasAura(MasterOfGhouls) && RaiseUnholyGhoul(player));
}

bool UseUnholyDeathKnightAction(Player& player, Player& owner, Unit& target)
{
    if (DeathKnightInterrupt(player, target) || DeathKnightDefense(player, target) ||
        (player.GetHealthPct() < 70.0f && target.GetVictim() == &player && MaintainSelfBuff(player, { BoneShield })))
        return true;

    bool const durable = DurableEnemy(player, target);
    if ((durable && RaiseUnholyGhoul(player)) || MaintainDeathKnightDiseases(player, target))
        return true;

    if (durable && TryCombatSpell(player, target, SummonGargoyle))
        return true;

    if (Guardian* ghoul = player.GetGuardianPet(); durable && ghoul && ghoul->IsAlive() &&
        ghoul->GetVictim() == &target && !ghoul->HasAura(GhoulFrenzy) && TryCombatSpell(player, *ghoul, GhoulFrenzy))
        return true;

    if ((player.GetPowerPct(POWER_RUNIC_POWER) >= 80.0f && TryCombatSpell(player, target, DeathCoil)) ||
        SpreadDeathKnightDiseases(player, owner, target) || TryGroundDamage(player, owner, target, DeathAndDecay))
        return true;

    if (!player.IsWithinMeleeRange(&target))
        return TryCombatSpell(player, target, DeathCoil) || TryCombatSpell(player, target, IcyTouch);

    if (player.GetHealthPct() < 50.0f && TryCombatSpell(player, target, DeathStrike))
        return true;

    return TryCombatSpell(player, target, ScourgeStrike) ||
           TryPlateArea(player, owner, player, player, BloodBoil, 10.0f, 3) ||
           TryCombatSpell(player, target, BloodStrike) || TryCombatSpell(player, target, DeathCoil) ||
           (!player.HasSpell(ScourgeStrike) && TryCombatSpell(player, target, DeathStrike)) ||
           RecoverDeathKnightRunes(player, target);
}

enum HunterSpell : uint32
{
    AutoShot = 75,
    TameBeast = 1515,
    RevivePet = 982,
    MendPet = 136,
    BestialWrath = 19574,
    KillCommand = 34026,
    RapidFire = 3045,
    SerpentSting = 1978,
    ArcaneShot = 3044,
    SteadyShot = 56641,
    KillShot = 53351,
    MultiShot = 2643,
    RaptorStrike = 2973,
    MongooseBite = 1495,
    ChimeraShot = 53209,
    AimedShot = 19434,
    Readiness = 23989,
    ExplosiveShot = 53301,
    BlackArrow = 3674,
    HuntersMark = 1130,
    SilencingShot = 34490,
};

void ConfigureHunterPet(Pet& pet)
{
    // Single-target attacks and utility retain the native pet AI's focus and cooldown checks.
    constexpr std::array enabled{ 16827u, 17253u, 49966u, 24604u, 59881u, 50498u, 23099u }; // Includes Dash.
    for (auto const& [id, data] : pet.m_spells)
    {
        SpellInfo const* spell = sSpellMgr->GetSpellInfo(id);
        if (data.state != PETSPELL_REMOVED && spell && spell->IsAutocastable())
            pet.ToggleAutocast(spell, std::ranges::find(enabled, sSpellMgr->GetFirstSpellInChain(id)) != enabled.end());
    }
}

bool StartHunterAutoShot(Player& player, Unit& target)
{
    if (Spell const* shot = player.GetCurrentSpell(CURRENT_AUTOREPEAT_SPELL))
    {
        if (shot->GetSpellInfo()->Id == AutoShot && shot->m_targets.GetUnitTargetGUID() == target.GetGUID())
            return false;

        player.InterruptSpell(CURRENT_AUTOREPEAT_SPELL);
    }

    return TryCombatSpell(player, target, AutoShot);
}

bool UseHunterOpening(Player& player, Unit& target)
{
    if (player.IsWithinMeleeRange(&target))
        return false;

    if (StartHunterAutoShot(player, target))
        return true;

    if (target.GetHealthPct() <= 20.0f && TryCombatSpell(player, target, KillShot))
        return true;

    if (Pet* pet = player.GetPet(); pet && pet->IsAlive() && pet->GetVictim() == &target)
    {
        if (pet->GetHealthPct() < 60.0f && !pet->GetAuraOfRankedSpell(MendPet, player.GetGUID()) &&
            TryCombatSpell(player, *pet, MendPet))
            return true;

        if (DurableEnemy(player, target) && TryCombatSpell(player, player, KillCommand))
            return true;
    }

    return DurableEnemy(player, target) &&
           ((!target.GetAuraOfRankedSpell(HuntersMark) && TryCombatSpell(player, target, HuntersMark)) ||
            TryCombatSpell(player, player, RapidFire));
}

bool UseHunterFiller(Player& player, Player& owner, Unit& target, bool useArcaneShot)
{
    if (player.IsWithinMeleeRange(&target))
        return TryCombatSpell(player, target, MongooseBite) ||
               (player.GetVictim() == &target && !player.GetCurrentSpell(CURRENT_MELEE_SPELL) &&
                TryCombatSpell(player, target, RaptorStrike));

    return TryPlateArea(player, owner, target, target, MultiShot, 20.0f, 2) ||
           (useArcaneShot && TryCombatSpell(player, target, ArcaneShot)) ||
           TryCombatSpell(player, target, SteadyShot);
}

bool UseBeastMasteryAction(Player& player, Player& owner, Unit& target)
{
    if (UseHunterOpening(player, target))
        return true;

    if (DurableEnemy(player, target))
        if (Pet* pet = player.GetPet(); pet && pet->IsAlive() && pet->GetVictim() == &target &&
            TryCombatSpell(player, *pet, BestialWrath))
            return true;

    return ApplyDamageAura(player, target, SerpentSting, 40.0f) || UseHunterFiller(player, owner, target, true);
}

bool UseMarksmanshipAction(Player& player, Player& owner, Unit& target)
{
    if ((CanKick(target) && TryCombatSpell(player, target, SilencingShot)) || UseHunterOpening(player, target))
        return true;

    if (DurableEnemy(player, target) && player.HasSpell(RapidFire) && player.HasSpellCooldown(RapidFire) &&
        !player.HasAura(RapidFire) && TryCombatSpell(player, player, Readiness))
        return true;

    return ApplyDamageAura(player, target, SerpentSting, 40.0f) ||
           TryCombatSpell(player, target, ChimeraShot) || TryCombatSpell(player, target, AimedShot) ||
           UseHunterFiller(player, owner, target, !player.HasSpell(ChimeraShot));
}

bool UseSurvivalHunterAction(Player& player, Player& owner, Unit& target)
{
    return UseHunterOpening(player, target) ||
           (!target.GetAuraOfRankedSpell(ExplosiveShot, player.GetGUID()) &&
            TryCombatSpell(player, target, ExplosiveShot)) ||
           ApplyDamageAura(player, target, BlackArrow, 60.0f) ||
           ApplyDamageAura(player, target, SerpentSting, 40.0f) ||
           TryCombatSpell(player, target, AimedShot) ||
           UseHunterFiller(player, owner, target, !player.HasSpell(ExplosiveShot));
}

bool PositionHunter(Player& player, Player const& owner, Unit& enemy, BotCombatState& state, TimePoint now)
{
    return player.GetWeaponForAttack(RANGED_ATTACK, true) &&
           PositionRangedCaster(player, owner, enemy, state, now, 30.0f, true);
}

enum ShamanSpell : uint32
{
    LightningBolt = 403,
    ChainLightning = 421,
    LavaBurst = 51505,
    FlameShock = 8050,
    EarthShock = 8042,
    WindShear = 57994,
    Stormstrike = 17364,
    LavaLash = 60103,
    MaelstromWeapon = 53817,
    FeralSpirit = 51533,
    ChainHeal = 1064,
    EarthShield = 974,
    Riptide = 61295,
    HealingWave = 331,
    LesserHealingWave = 8004,
    NaturesSwiftnessShaman = 16188,
    ManaTideTotem = 16190,
    StrengthOfEarth = 8075,
    WrathOfAir = 3738,
    WindfuryTotem = 8512,
    ManaSpring = 5675,
    HealingStream = 5394,
    TotemOfWrath = 30706,
    FlametongueTotem = 8227,
    FireNova = 1535,
    WindfuryWeapon = 8232,
    FlametongueWeapon = 8024,
    EarthlivingWeapon = 51730,
    WaterShield = 52127,
    LightningShield = 324,
    CleanseSpirit = 51886,
    CureToxins = 526,
};

bool ImbueShamanWeapon(Player& player, WeaponAttackType hand, std::initializer_list<uint32> imbues)
{
    Item* weapon = player.GetWeaponForAttack(hand, true);
    if (!weapon || weapon->GetEnchantmentId(TEMP_ENCHANTMENT_SLOT))
        return false;

    for (uint32 first : imbues)
        if (SpellInfo const* spell = ReadySpell(player, first))
        {
            SpellCastTargets targets;
            targets.SetItemTarget(weapon);
            return player.CastSpell(targets, spell, nullptr) == SPELL_CAST_OK;
        }

    return false;
}

bool PrepareElementalShaman(Player& player)
{
    return MaintainSelfBuff(player, { WaterShield, LightningShield }) ||
           ImbueShamanWeapon(player, BASE_ATTACK, { FlametongueWeapon });
}

bool PrepareEnhancementShaman(Player& player)
{
    return MaintainSelfBuff(player, { LightningShield }) ||
           ImbueShamanWeapon(player, BASE_ATTACK, { WindfuryWeapon, FlametongueWeapon }) ||
           ImbueShamanWeapon(player, OFF_ATTACK, { FlametongueWeapon });
}

bool PrepareRestorationShaman(Player& player)
{
    return MaintainSelfBuff(player, { WaterShield }) ||
           ImbueShamanWeapon(player, BASE_ATTACK, { EarthlivingWeapon, FlametongueWeapon });
}

Creature* FindShamanTotem(Player& player, uint8 slot)
{
    ObjectGuid const guid = player.m_SummonSlot[slot];
    return guid ? player.GetMap()->GetCreature(guid) : nullptr;
}

bool CastShamanTotem(Player& player, uint8 slot, uint32 first)
{
    if (!ReadySpell(player, first))
        return false;

    // At low levels the native cast still requires the corresponding class quest totem.
    constexpr std::array tools{ 5176u, 5175u, 5177u, 5178u };
    uint32 const tool = tools[slot - SUMMON_SLOT_TOTEM_FIRE];
    return (player.HasItemCount(tool) || player.AddItem(tool, 1)) && TryCombatSpell(player, player, first);
}

bool MaintainShamanTotem(Player& player, uint8 slot, std::initializer_list<uint32> spells)
{
    if (Creature const* totem = FindShamanTotem(player, slot); totem && totem->IsAlive() &&
        player.IsWithinDistInMap(totem, 23.0f))
        return false;

    for (uint32 first : spells)
        if (CastShamanTotem(player, slot, first))
            return true;

    return false;
}

bool UseShamanTotems(Player& player, bool melee)
{
    if (MaintainShamanTotem(player, SUMMON_SLOT_TOTEM_FIRE, { TotemOfWrath, FlametongueTotem }))
        return true;

    if (melee ? MaintainShamanTotem(player, SUMMON_SLOT_TOTEM_AIR, { WindfuryTotem, WrathOfAir }) :
                MaintainShamanTotem(player, SUMMON_SLOT_TOTEM_AIR, { WrathOfAir, WindfuryTotem }))
        return true;

    return MaintainShamanTotem(player, SUMMON_SLOT_TOTEM_EARTH, { StrengthOfEarth }) ||
           MaintainShamanTotem(player, SUMMON_SLOT_TOTEM_WATER, { HealingStream, ManaSpring });
}

bool UseShamanFireNova(Player& player, Player& owner)
{
    if (!ReadySpell(player, FireNova))
        return false;

    Creature const* totem = FindShamanTotem(player, SUMMON_SLOT_TOTEM_FIRE);
    return totem && SafeDamageArea(player, owner, *totem, 10.0f, 3) &&
           TryCombatSpell(player, player, FireNova);
}

bool UseElementalShamanAction(Player& player, Player& owner, Unit& target)
{
    if ((CanKick(target) && TryCombatSpell(player, target, WindShear)) ||
        (DurableEnemy(player, target) && (PrepareElementalShaman(player) || UseShamanTotems(player, false))) ||
        ApplyDamageAura(player, target, FlameShock, 45.0f))
        return true;

    return TryCombatSpell(player, target, LavaBurst) ||
           TryPlateArea(player, owner, target, target, ChainLightning, 30.0f, 2) ||
           UseShamanFireNova(player, owner) || TryCombatSpell(player, target, LightningBolt) ||
           TryCombatSpell(player, target, EarthShock);
}

bool UseEnhancementShamanAction(Player& player, Player& owner, Unit& target)
{
    if (CanKick(target) && TryCombatSpell(player, target, WindShear))
        return true;

    if (DurableEnemy(player, target) &&
        (PrepareEnhancementShaman(player) ||
         (player.GetVictim() == &target && TryCombatSpell(player, player, FeralSpirit)) ||
         UseShamanTotems(player, true)))
        return true;

    if (Aura const* maelstrom = player.GetAura(MaelstromWeapon); maelstrom && maelstrom->GetStackAmount() >= 5)
        if (TryPlateArea(player, owner, target, target, ChainLightning, 30.0f, 2) ||
            TryCombatSpell(player, target, LightningBolt))
            return true;

    if (!player.IsWithinMeleeRange(&target))
        return ApplyDamageAura(player, target, FlameShock, 55.0f) || TryCombatSpell(player, target, EarthShock);

    return TryCombatSpell(player, target, Stormstrike) || ApplyDamageAura(player, target, FlameShock, 45.0f) ||
           UseShamanFireNova(player, owner) || TryCombatSpell(player, target, LavaLash) ||
           TryCombatSpell(player, target, EarthShock);
}

bool UseRestorationShamanAction(Player& player, Player& owner, Unit& ally)
{
    float const health = ally.GetHealthPct();
    if (health < 35.0f && ((player.HasAura(NaturesSwiftnessShaman) && TryCombatSpell(player, ally, HealingWave)) ||
        TryCombatSpell(player, player, NaturesSwiftnessShaman)))
        return true;

    if (health < 80.0f && !ally.GetAuraOfRankedSpell(Riptide, player.GetGUID()) &&
        TryCombatSpell(player, ally, Riptide))
        return true;

    if (health < 45.0f &&
        (TryCombatSpell(player, ally, LesserHealingWave) || TryCombatSpell(player, ally, HealingWave)))
        return true;

    if (health < 80.0f && ReadySpell(player, ChainHeal))
    {
        uint32 injured = 0;
        VisitHealingParty(player, owner, [&](Player const& member)
        {
            if (&member != &ally && member.GetHealthPct() < 82.0f && ally.IsWithinDistInMap(&member, 12.5f))
                ++injured;
        });
        if (injured && TryCombatSpell(player, ally, ChainHeal))
            return true;
    }

    if (health < 75.0f && ((health < 50.0f && TryCombatSpell(player, ally, HealingWave)) ||
        TryCombatSpell(player, ally, LesserHealingWave) || TryCombatSpell(player, ally, HealingWave)))
        return true;

    if (DispelPartyMember(player, owner, ally, player.HasSpell(CleanseSpirit) ? CleanseSpirit : CureToxins))
        return true;

    Player* tank = FindPartyTank(player);
    if (!tank && owner.IsAlive())
        tank = &owner;

    if (tank && !tank->GetAuraOfRankedSpell(EarthShield) && TryCombatSpell(player, *tank, EarthShield))
        return true;

    if (player.GetPowerPct(POWER_MANA) < 30.0f && CastShamanTotem(player, SUMMON_SLOT_TOTEM_WATER, ManaTideTotem))
        return true;

    return PrepareRestorationShaman(player) || UseShamanTotems(player, false);
}

struct CombatBehavior
{
    Unit* (*Select)(Player&, Player&);
    bool (*Prepare)(Player&);
    bool (*Act)(Player&, Player&, Unit&);
    bool (*Position)(Player&, Player const&, Unit&, BotCombatState&, TimePoint);
    CombatStyle Style = CombatStyle::Melee;
};

CombatBehavior const& GetCombatBehavior(BotTalentBuild const& build, bool duel = false)
{
    static constexpr CombatBehavior assist{ SelectAssistTarget, nullptr, nullptr, nullptr };
    static constexpr CombatBehavior protectionPaladin
    {
        SelectTankTarget, PrepareProtectionPaladin, UseProtectionPaladinAction, PositionTank
    };
    static constexpr CombatBehavior retributionPaladin
    {
        SelectDamageTarget, PrepareMeleeSeal, UseRetributionAction, PositionRetribution
    };
    static constexpr CombatBehavior holyPaladin
    {
        SelectHealingTarget, nullptr, UseHolyAction, PositionHealer, CombatStyle::Healing
    };
    static constexpr std::array priest
    {
        CombatBehavior{ SelectHealingTarget, PreparePriest, UseDisciplineAction, PositionHealer, CombatStyle::Healing },
        CombatBehavior{ SelectHealingTarget, PreparePriest, UseHolyPriestAction, PositionHealer, CombatStyle::Healing },
        CombatBehavior{ SelectDamageTarget, PreparePriest, UseShadowAction, PositionShadowPriest, CombatStyle::Ranged }
    };
    static constexpr std::array rogue
    {
        CombatBehavior{ SelectDamageTarget, PrepareStealthRogue, UseAssassinationAction, PositionRetribution },
        CombatBehavior{ SelectDamageTarget, PrepareRoguePoisons, UseCombatRogueAction, PositionRetribution },
        CombatBehavior{ SelectDamageTarget, PrepareStealthRogue, UseSubtletyAction, PositionRetribution }
    };
    static constexpr std::array hunter
    {
        CombatBehavior{ SelectDamageTarget, nullptr, UseBeastMasteryAction, PositionHunter, CombatStyle::Ranged },
        CombatBehavior{ SelectDamageTarget, nullptr, UseMarksmanshipAction, PositionHunter, CombatStyle::Ranged },
        CombatBehavior{ SelectDamageTarget, nullptr, UseSurvivalHunterAction, PositionHunter, CombatStyle::Ranged }
    };
    static constexpr std::array shaman
    {
        CombatBehavior{ SelectDamageTarget, PrepareElementalShaman, UseElementalShamanAction,
            PositionCaster, CombatStyle::Ranged },
        CombatBehavior{ SelectDamageTarget, PrepareEnhancementShaman, UseEnhancementShamanAction,
            PositionRetribution },
        CombatBehavior{ SelectHealingTarget, PrepareRestorationShaman, UseRestorationShamanAction,
            PositionHealer, CombatStyle::Healing }
    };
    static constexpr std::array warrior
    {
        CombatBehavior{ SelectDamageTarget, nullptr, UseArmsWarriorAction, PositionRetribution },
        CombatBehavior{ SelectDamageTarget, nullptr, UseFuryWarriorAction, PositionRetribution },
        CombatBehavior{ SelectTankTarget, nullptr, UseProtectionWarriorAction, PositionTank }
    };
    static constexpr std::array deathKnight
    {
        CombatBehavior{ SelectTankTarget, nullptr, UseBloodDeathKnightAction, PositionTank },
        CombatBehavior{ SelectDamageTarget, nullptr, UseFrostDeathKnightAction, PositionRetribution },
        CombatBehavior{ SelectDamageTarget, PrepareUnholyDeathKnight, UseUnholyDeathKnightAction, PositionRetribution }
    };
    static constexpr CombatBehavior bear
    {
        SelectTankTarget, nullptr, UseBearAction, PositionTank
    };
    static constexpr CombatBehavior cat
    {
        SelectDamageTarget, nullptr, UseCatAction, PositionRetribution
    };
    static constexpr CombatBehavior restorationDruid
    {
        SelectHealingTarget, nullptr, UseRestorationDruidAction, PositionHealer, CombatStyle::Healing
    };
    static constexpr CombatBehavior balanceDruid
    {
        SelectDamageTarget, nullptr, UseBalanceDruidAction, PositionCaster, CombatStyle::Ranged
    };
    static constexpr std::array mage
    {
        CombatBehavior{ SelectDamageTarget, PrepareMage, UseArcaneAction, PositionCaster, CombatStyle::Ranged },
        CombatBehavior{ SelectDamageTarget, PrepareMage, UseFireAction, PositionCaster, CombatStyle::Ranged },
        CombatBehavior{ SelectDamageTarget, PrepareMage, UseFrostAction, PositionCaster, CombatStyle::Ranged }
    };
    static constexpr std::array warlock
    {
        CombatBehavior{ SelectDamageTarget, PrepareAffliction, UseAfflictionAction,
            PositionCaster, CombatStyle::Ranged },
        CombatBehavior{ SelectDamageTarget, PrepareDemonology, UseDemonologyAction,
            PositionCaster, CombatStyle::Ranged },
        CombatBehavior{ SelectDamageTarget, PrepareDestruction, UseDestructionAction,
            PositionCaster, CombatStyle::Ranged }
    };
    if (duel && build.Role == BotRole::Healer)
    {
        switch (build.Class)
        {
            case CLASS_DRUID: return balanceDruid;
            case CLASS_PALADIN: return retributionPaladin;
            case CLASS_PRIEST: return priest[2];
            case CLASS_SHAMAN: return shaman[0];
            default: return assist;
        }
    }

    if (build.Class == CLASS_MAGE && build.PrimaryTree < mage.size())
        return mage[build.PrimaryTree];

    if (build.Class == CLASS_PRIEST && build.PrimaryTree < priest.size())
        return priest[build.PrimaryTree];

    if (build.Class == CLASS_ROGUE && build.PrimaryTree < rogue.size())
        return rogue[build.PrimaryTree];

    if (build.Class == CLASS_HUNTER && build.PrimaryTree < hunter.size())
        return hunter[build.PrimaryTree];

    if (build.Class == CLASS_SHAMAN && build.PrimaryTree < shaman.size())
        return shaman[build.PrimaryTree];

    if (build.Class == CLASS_WARRIOR && build.PrimaryTree < warrior.size())
        return warrior[build.PrimaryTree];

    if (build.Class == CLASS_DEATH_KNIGHT && build.PrimaryTree < deathKnight.size())
        return deathKnight[build.PrimaryTree];

    if (build.Class == CLASS_WARLOCK && build.PrimaryTree < warlock.size())
        return warlock[build.PrimaryTree];

    if (build.Class == CLASS_DRUID)
    {
        if (build.Role == BotRole::Tank)
            return bear;

        if (build.Role == BotRole::Healer)
            return restorationDruid;

        return build.PrimaryTree == 1 ? cat : balanceDruid;
    }

    if (build.Class == CLASS_PALADIN)
    {
        if (build.Role == BotRole::Tank && build.Abbreviation == "prot")
            return protectionPaladin;

        if (build.Role == BotRole::Dps && build.Abbreviation == "ret")
            return retributionPaladin;

        if (build.Role == BotRole::Healer && build.Abbreviation == "holy")
            return holyPaladin;
    }

    return assist;
}

uint32 FirstKnownMode(Player const& player, std::initializer_list<uint32> spells)
{
    for (uint32 first : spells)
        if (uint32 const spell = HighestKnownRank(player, first))
            return spell;

    return 0;
}

uint32 PreferredMode(Player const& player, BotTalentBuild const& build, bool fighting)
{
    switch (build.Class)
    {
        case CLASS_DRUID:
            if (build.Role == BotRole::Tank)
                return FirstKnownMode(player, { DireBearForm, BearForm });

            if (build.Role == BotRole::Healer)
                return FirstKnownMode(player, { TreeOfLife });

            return FirstKnownMode(player, { build.PrimaryTree == 1 ? CatForm : MoonkinForm });
        case CLASS_WARRIOR:
            if (build.Role == BotRole::Tank)
                return FirstKnownMode(player, { DefensiveStance, BattleStance });

            if (build.PrimaryTree == 1)
                return FirstKnownMode(player, { BerserkerStance, BattleStance });

            return FirstKnownMode(player, { BattleStance });
        case CLASS_DEATH_KNIGHT:
            if (build.Role == BotRole::Tank)
                return FirstKnownMode(player, { FrostPresence, BloodPresence });

            return FirstKnownMode(player, { BloodPresence });
        case CLASS_HUNTER:
            return FirstKnownMode(player, { AspectOfTheDragonhawk, AspectOfTheHawk, AspectOfTheMonkey });
        case CLASS_PRIEST:
            return fighting && build.PrimaryTree == 2 ? FirstKnownMode(player, { Shadowform }) : 0;
        default:
            return 0;
    }
}

bool HasBuff(Player const& target, Buff const& buff, ObjectGuid caster = ObjectGuid::Empty)
{
    return (buff.Single && target.GetAuraOfRankedSpell(buff.Single, caster)) ||
           (buff.Group && target.GetAuraOfRankedSpell(buff.Group, caster)) ||
           (!caster && ((buff.Equivalent && target.GetAuraOfRankedSpell(buff.Equivalent)) ||
                        (buff.EquivalentGroup && target.GetAuraOfRankedSpell(buff.EquivalentGroup))));
}

bool CastBuff(Player& caster, Player& target, SpellInfo const& spell)
{
    return EnsureSpellReagents(caster, spell) && caster.CastSpell(&target, &spell, false) == SPELL_CAST_OK;
}

bool TryBuff(Player& caster, std::vector<Player*> const& party, Buff const& buff)
{
    for (uint32 first : { buff.Group, buff.Single })
    {
        uint32 const rank = HighestKnownRank(caster, first);
        SpellInfo const* spell = rank ? sSpellMgr->GetSpellInfo(rank) : nullptr;
        if (!spell || caster.HasSpellCooldown(rank))
            continue;

        float casterRadius = 0.0f;
        for (SpellEffectInfo const& effect : spell->Effects)
            if (effect.TargetA.GetTarget() == TARGET_UNIT_CASTER_AREA_RAID)
                casterRadius = std::max(casterRadius, effect.CalcRadius(&caster));

        float const range = std::min(BuffRange, casterRadius > 0.0f ? casterRadius : spell->GetMaxRange(true, &caster));
        for (Player* member : party)
        {
            if ((buff.ManaOnly && !member->GetMaxPower(POWER_MANA)) || HasBuff(*member, buff) ||
                !caster.IsWithinDistInMap(member, range) || !caster.IsWithinLOSInMap(member))
                continue;

            if (CastBuff(caster, casterRadius > 0.0f ? caster : *member, *spell))
                return true;

            if (casterRadius > 0.0f)
                break;
        }
    }

    return false;
}

template <std::size_t N>
Buff const* AssignedPaladinBuff(Player const& caster, std::vector<Player*> const& party,
    std::array<Buff, N> const& choices)
{
    std::array<bool, N> used{};
    std::vector<Player const*> bots;
    for (Player const* paladin : party)
    {
        if (paladin->getClass() != CLASS_PALADIN)
            continue;

        if (paladin->GetSession()->IsTransient())
        {
            bots.push_back(paladin);
            continue;
        }

        for (std::size_t i = 0; i < N; ++i)
            used[i] = used[i] || std::ranges::any_of(party, [&](Player const* member)
            {
                return HasBuff(*member, choices[i], paladin->GetGUID());
            });
    }

    // Give paladins with fewer spells first pick. Every bot uses the same order.
    std::ranges::sort(bots, {}, [](Player const* bot)
    {
        return std::tuple(bot->GetLevel(), bot->GetGUID().GetRawValue());
    });
    for (Player const* bot : bots)
    {
        Buff const* assigned = nullptr;
        for (std::size_t i = 0; i < N; ++i)
        {
            if (used[i] || (!HighestKnownRank(*bot, choices[i].Single) && !HighestKnownRank(*bot, choices[i].Group)))
                continue;

            used[i] = true;
            assigned = &choices[i];
            break;
        }

        if (bot == &caster)
            return assigned;
    }

    return nullptr;
}

template <std::size_t N>
bool ClearOldPaladinBuff(Player& member, ObjectGuid caster, Buff const* assigned, std::array<Buff, N> const& choices)
{
    for (Buff const& buff : choices)
    {
        if (&buff == assigned)
            continue;

        for (uint32 first : { buff.Group, buff.Single })
        {
            Aura const* old = first ? member.GetAuraOfRankedSpell(first, caster) : nullptr;
            if (!old)
                continue;

            member.RemoveAura(old->GetId(), caster);
            return true;
        }
    }

    return false;
}
}

bool BuffNearbyParty(Player& caster)
{
    std::vector<Player*> party{ &caster };
    if (Group* group = caster.GetGroup())
        for (GroupReference* ref = group->GetFirstMember(); ref; ref = ref->next())
            if (Player* member = ref->GetSource(); member && member != &caster && member->IsAlive() &&
                caster.IsInMap(member) && caster.InSamePhase(member))
                party.push_back(member);

    if (caster.getClass() == CLASS_PALADIN)
    {
        ObjectGuid const guid = caster.GetGUID();
        Buff const* aura = AssignedPaladinBuff(caster, party, PaladinAuras);
        if (ClearOldPaladinBuff(caster, guid, aura, PaladinAuras))
            return true;

        if (aura && !HasBuff(caster, *aura, guid))
            if (uint32 const rank = HighestKnownRank(caster, aura->Single))
                if (caster.CastSpell(&caster, rank, false) == SPELL_CAST_OK)
                    return true;

        Buff const* blessing = AssignedPaladinBuff(caster, party, PaladinBlessings);
        for (Player* member : party)
            if (ClearOldPaladinBuff(*member, guid, blessing, PaladinBlessings))
                return true;

        return blessing && TryBuff(caster, party, *blessing);
    }

    for (ClassBuff const& buff : PartyBuffs)
        if (caster.getClass() == buff.Class && TryBuff(caster, party, buff.Spells))
            return true;

    return false;
}

bool UpdateClassMode(Player& player, BotTalentBuild const& build, bool fighting, bool initializing)
{
    bool const casterDruidDuel = build.Class == CLASS_DRUID && build.Role == BotRole::Healer && HasActiveDuel(player);
    uint32 const spell = casterDruidDuel ? 0 : PreferredMode(player, build, fighting);
    if (initializing && spell)
        return !player.HasAura(spell) && player.CastSpell(&player, spell, true) == SPELL_CAST_OK;

    if (spell && (player.HasAura(spell) || player.HasSpellCooldown(spell)))
        return false;

    // Clear an old form when changing builds or when Shadowform is no longer wanted.
    std::span<uint32 const> forms;
    constexpr uint32 priestForms[] = { Shadowform };
    if (build.Class == CLASS_DRUID)
        forms = DruidCombatForms;
    else if (build.Class == CLASS_PRIEST)
        forms = priestForms;

    for (uint32 form : forms)
    {
        if (!player.HasAura(form, player.GetGUID()))
            continue;

        player.RemoveAurasDueToSpell(form, player.GetGUID());
        return true;
    }

    return spell && player.CastSpell(&player, spell, false) == SPELL_CAST_OK;
}

bool PrepareForCombat(Player& player, BotTalentBuild const& build)
{
    CombatBehavior const& behavior = GetCombatBehavior(build);
    return behavior.Prepare && behavior.Prepare(player);
}

bool PrepareHunterPet(Player& player, uint32& entry)
{
    if (player.GetLevel() < 10 || !(player.HasSpell(TameBeast) || player.HasSpell(RevivePet)) ||
        player.IsBeingTeleported() || player.IsNonMeleeSpellCast(false, false, true))
        return false;

    if (Pet* pet = player.GetPet())
    {
        if (!pet->IsAlive())
            return player.getAttackers().empty() && TryCombatSpell(player, player, RevivePet);

        ConfigureHunterPet(*pet);
        return !player.IsInCombat() && pet->GetHealthPct() < 70.0f && !pet->GetAuraOfRankedSpell(MendPet) &&
               TryCombatSpell(player, *pet, MendPet);
    }

    if (!player.getAttackers().empty())
        return false;

    // The transient session has no persisted pet to load after a map transfer.
    constexpr std::array pets{ 1131u, 2043u, 685u }; // Winter Wolf, Nightsaber Stalker, Stranglethorn Raptor.
    if (!entry)
        entry = pets[urand(0, static_cast<uint32>(pets.size() - 1))];

    CreatureTemplate const* creature = sObjectMgr->GetCreatureTemplate(entry);
    if (!creature || !creature->IsTameable(false))
        return false;

    PetStable& stable = player.GetOrInitPetStable();
    stable.CurrentPet.reset();
    stable.UnslottedPets.clear();
    player.SetTemporaryUnsummonedPetNumber(0);
    if (Pet* pet = player.CreatePet(entry, TameBeast))
    {
        ConfigureHunterPet(*pet);
        pet->SetPower(POWER_HAPPINESS, pet->GetMaxPower(POWER_HAPPINESS));
        pet->SetReactState(REACT_PASSIVE);
        return true;
    }

    return false;
}

namespace
{
constexpr uint32 Reincarnation = 20608;
constexpr uint32 ReincarnationResurrection = 21169;
constexpr uint32 Ankh = 17030;
constexpr uint32 GlyphOfRenewedLife = 58059;
constexpr uint32 CreateSoulstone = 693;
constexpr uint32 SoulstoneVisual = 99;
constexpr uint32 SoulstoneIcon = 92;
constexpr std::array SoulstoneResurrections{ 3026u, 20758u, 20759u, 20760u, 20761u, 27240u, 47882u };
constexpr std::array SoulstoneAuras{ 20707u, 20762u, 20763u, 20764u, 20765u, 27239u, 47883u };

bool NearbyPartyInCombat(Player const& player)
{
    if (player.IsInCombat())
        return true;

    if (Group const* group = player.GetGroup())
        for (GroupReference const* ref = group->GetFirstMember(); ref; ref = ref->next())
            if (Player const* member = ref->GetSource(); member && member->IsInCombat() &&
                player.InSamePhase(member) && player.IsWithinDistInMap(member, CombatAssistRange))
                return true;

    return false;
}

int ResurrectionRolePriority(Player& player)
{
    uint8 const role = PartyRole(player);
    if (!(role & (lfg::PLAYER_ROLE_HEALER | lfg::PLAYER_ROLE_TANK | lfg::PLAYER_ROLE_DAMAGE)))
        return player.HasHealSpec() ? 2 : player.HasTankSpec() ? 1 : 0;

    return (role & lfg::PLAYER_ROLE_HEALER) ? 2 : (role & lfg::PLAYER_ROLE_TANK) ? 1 : 0;
}
}

void RestockReincarnation(Player& player)
{
    if (player.HasSpell(Reincarnation) && !player.HasAura(GlyphOfRenewedLife) && !player.HasItemCount(Ankh))
        player.AddItem(Ankh, 1);
}

bool TryBattleSelfResurrection(Player& player)
{
    if (player.GetMapId() == MAP_ICECROWN_CITADEL)
        if (InstanceScript* instance = player.GetInstanceScript();
            instance && instance->GetBossState(IcecrownLichKing::Encounter) == IN_PROGRESS)
            if (Creature* boss = instance->GetCreature(IcecrownLichKing::Encounter);
                boss && boss->IsAIEnabled &&
                boss->AI()->GetData(IcecrownLichKing::PhaseData) == IcecrownLichKing::PHASE_OUTRO)
                return false;

    uint32 const spellId = player.GetUInt32Value(PLAYER_SELF_RES_SPELL);
    if ((spellId != ReincarnationResurrection &&
        std::ranges::find(SoulstoneResurrections, spellId) == SoulstoneResurrections.end()) ||
        player.HasSpellCooldown(spellId) || player.HasGhostAura() || !NearbyPartyInCombat(player))
        return false;

    SpellInfo const* spell = sSpellMgr->GetSpellInfo(spellId);
    if (!spell || (player.HasPreventResurectionAura() && !spell->HasAttribute(SPELL_ATTR7_BYPASS_NO_RESURRECTION_AURA)))
        return false;

    if (player.CastSpell(&player, spell, false) != SPELL_CAST_OK)
        return false;

    player.SetUInt32Value(PLAYER_SELF_RES_SPELL, 0);
    return true;
}

bool PrepareSoulstone(Player& player)
{
    if (player.getClass() != CLASS_WARLOCK || NearbyPartyInCombat(player))
        return false;

    SpellInfo const* create = sSpellMgr->GetSpellInfo(HighestKnownRank(player, CreateSoulstone));
    Group const* group = player.GetGroup();
    if (!create || !group)
        return false;

    uint32 const entry = create->Effects[EFFECT_0].ItemType;
    ItemTemplate const* item = sObjectMgr->GetItemTemplate(entry);
    SpellInfo const* use = item ? sSpellMgr->GetSpellInfo(item->Spells[0].SpellId) : nullptr;
    if (!use || std::ranges::any_of(SoulstoneAuras, [&](uint32 aura) { return player.HasSpellCooldown(aura); }))
        return false;

    Player* target = nullptr;
    int priority = 0;
    for (GroupReference const* ref = group->GetFirstMember(); ref; ref = ref->next())
    {
        Player* member = ref->GetSource();
        if (!member || !member->IsAlive() || member->IsBeingTeleported() || !player.InSamePhase(member) ||
            !player.IsWithinDistInMap(member, use->GetMaxRange(true, &player)) || !player.IsWithinLOSInMap(member))
            continue;

        int const memberPriority = ResurrectionRolePriority(*member);
        if (memberPriority <= priority)
            continue;

        if (std::ranges::any_of(member->GetAuraEffectsByType(SPELL_AURA_DUMMY), [](AuraEffect const* aura)
            {
                SpellInfo const* spell = aura->GetSpellInfo();
                return spell->SpellVisual[0] == SoulstoneVisual && spell->SpellIconID == SoulstoneIcon;
            }))
            continue;

        target = member;
        priority = memberPriority;
    }

    if (!target)
        return false;

    if (Item* stone = player.GetItemByEntry(entry))
    {
        if (player.CanUseItem(stone) != EQUIP_ERR_OK || player.GetGlobalCooldownMgr().HasGlobalCooldown(use))
            return false;

        SpellCastTargets targets;
        targets.SetUnitTarget(target);
        player.CastItemUseSpell(stone, targets, 0, 0);
        return true;
    }

    return ReadySpell(player, CreateSoulstone) && EnsureSpellReagents(player, *create) &&
           player.CastSpell(&player, create, false) == SPELL_CAST_OK;
}

bool TryHealerLayOnHands(Player& player, Player& owner)
{
    if (player.IsNonMeleeSpellCast(false) || player.HasSpellCooldown(LayOnHands))
        return false;

    SpellInfo const* spell = sSpellMgr->GetSpellInfo(LayOnHands);
    for (uint32 rank = sSpellMgr->GetNextSpellInChain(LayOnHands); rank; rank = sSpellMgr->GetNextSpellInChain(rank))
    {
        SpellInfo const* next = sSpellMgr->GetSpellInfo(rank);
        if (!next || next->SpellLevel > player.GetLevel())
            break;
        spell = next;
    }
    if (!spell || player.HasSpellCooldown(spell->Id) || player.GetGlobalCooldownMgr().HasGlobalCooldown(spell))
        return false;

    Player* target = nullptr;
    float lowest = 25.0f;
    VisitHealingParty(player, owner, [&](Player& ally)
    {
        if (ally.GetHealthPct() < lowest && !ally.HasAura(Forbearance) &&
            (&player == &ally || (player.IsWithinDistInMap(&ally, spell->GetMaxRange(true, &player)) &&
                player.IsWithinLOSInMap(&ally))))
        {
            target = &ally;
            lowest = ally.GetHealthPct();
        }
    });
    if (!target)
        return false;

    if (spell->CheckShapeshift(player.GetShapeshiftForm()) != SPELL_CAST_OK)
    {
        for (uint32 form : DruidCombatForms)
            if (player.HasAura(form, player.GetGUID()))
            {
                player.RemoveAurasDueToSpell(form, player.GetGUID());
                return true;
            }
        return false;
    }

    return player.CastSpell(target, spell, false) == SPELL_CAST_OK;
}

bool ResurrectNearbyParty(Player& player, bool battle, bool grantRebirth)
{
    if (battle && !grantRebirth && player.getClass() != CLASS_DRUID)
        return false;

    if (battle)
        if (Spell const* cast = player.GetCurrentSpell(CURRENT_GENERIC_SPELL);
            cast && sSpellMgr->GetFirstSpellInChain(cast->GetSpellInfo()->Id) == Rebirth)
            return true;

    uint32 first;
    switch (player.getClass())
    {
        case CLASS_PRIEST: first = 2006; break;
        case CLASS_PALADIN: first = 7328; break;
        case CLASS_SHAMAN: first = 2008; break;
        case CLASS_DRUID: first = battle ? Rebirth : 50769; break;
        default: return false;
    }

    Group const* group = player.GetGroup();
    SpellInfo const* spell = group ? ReadySpell(player, first) : nullptr;
    if (group && battle && grantRebirth)
    {
        spell = sSpellMgr->GetSpellInfo(Rebirth);
        for (uint32 rank = sSpellMgr->GetNextSpellInChain(Rebirth); rank; rank = sSpellMgr->GetNextSpellInChain(rank))
        {
            SpellInfo const* next = sSpellMgr->GetSpellInfo(rank);
            if (!next || next->SpellLevel > player.GetLevel())
                break;
            spell = next;
        }
        if (!spell || player.HasSpellCooldown(Rebirth) || player.HasSpellCooldown(spell->Id) ||
            player.GetGlobalCooldownMgr().HasGlobalCooldown(spell))
            return false;
    }
    if (!spell || player.IsNonMeleeSpellCast(false) || NearbyPartyInCombat(player) != battle ||
        (battle && !player.getAttackers().empty() && ResurrectionRolePriority(player) == 1) ||
        int32(player.GetPower(POWER_MANA)) < spell->CalcPowerCost(&player, spell->GetSchoolMask()))
        return false;

    Player* target = nullptr;
    int priority = -1;
    for (GroupReference const* ref = group->GetFirstMember(); ref; ref = ref->next())
    {
        Player* member = ref->GetSource();
        if (!member || !member->isDead() || member->isResurrectRequested() || member->IsBeingTeleported() ||
            !player.InSamePhase(member))
            continue;

        Corpse* corpse = member->GetCorpse();
        WorldObject const* body = corpse ? static_cast<WorldObject const*>(corpse) : member;
        if (!player.IsWithinDistInMap(body, spell->GetMaxRange(true, &player)) || !player.IsWithinLOSInMap(body))
            continue;

        int const memberPriority = battle ? ResurrectionRolePriority(*member) : 0;
        if (memberPriority <= priority)
            continue;

        bool alreadyCasting = false;
        for (GroupReference const* casterRef = group->GetFirstMember(); casterRef; casterRef = casterRef->next())
            if (Player const* caster = casterRef->GetSource(); caster && caster != &player)
                if (Spell const* cast = caster->GetCurrentSpell(CURRENT_GENERIC_SPELL);
                    cast && cast->GetSpellInfo()->HasEffect(SPELL_EFFECT_RESURRECT_NEW) &&
                    (cast->m_targets.GetUnitTargetGUID() == member->GetGUID() ||
                     (corpse && cast->m_targets.GetCorpseTargetGUID() == corpse->GetGUID())))
                    alreadyCasting = true;

        if (alreadyCasting)
            continue;

        target = member;
        priority = memberPriority;
        if (!battle)
            break;
    }

    if (!target || (battle && !EnsureSpellReagents(player, *spell)))
        return false;

    if (player.getClass() == CLASS_DRUID &&
        (!battle || spell->CheckShapeshift(player.GetShapeshiftForm()) != SPELL_CAST_OK))
        for (uint32 form : DruidCombatForms)
            if (player.HasAura(form, player.GetGUID()))
            {
                player.RemoveAurasDueToSpell(form, player.GetGUID());
                return true;
            }

    MotionMaster* motion = player.GetMotionMaster();
    if (motion->GetMotionSlotType(MOTION_SLOT_ACTIVE) == FOLLOW_MOTION_TYPE ||
        motion->GetMotionSlotType(MOTION_SLOT_ACTIVE) == CHASE_MOTION_TYPE)
        motion->MovementExpiredOnSlot(MOTION_SLOT_ACTIVE);

    player.StopMoving();
    player.SetStandState(UNIT_STAND_STATE_STAND);
    SpellCastTargets targets;
    if (Corpse* corpse = target->GetCorpse())
        targets.SetCorpseTarget(corpse);
    else
        targets.SetUnitTarget(target);

    return player.CastSpell(targets, spell, nullptr) == SPELL_CAST_OK;
}

ObjectGuid SelectCombatTarget(Player& player, Player& owner, BotTalentBuild const& build)
{
    if (Unit const* target = GetCombatBehavior(build).Select(player, owner))
        return target->GetGUID();

    return ObjectGuid::Empty;
}

void StopCombatPet(Player& player)
{
    Guardian* pet = player.GetGuardianPet();
    if (!pet || !pet->IsAlive() || !pet->GetVictim())
        return;

    pet->SetReactState(REACT_PASSIVE);
    if (CharmInfo* charm = pet->GetCharmInfo())
    {
        charm->SetIsCommandAttack(false);
        charm->SetCommandState(COMMAND_FOLLOW);
    }

    pet->AttackStop();
}

bool IsInObsidianTwilight(Player const& player)
{
    return player.GetMapId() == MAP_THE_OBSIDIAN_SANCTUM && player.HasAura(57620);
}

namespace
{
constexpr uint32 OnyxiaEntry = 10184;
constexpr uint32 OnyxiaFireball = 18392;
constexpr uint32 OnyxiaTremorTotem = 8143;
constexpr uint32 OnyxiaHeatedGroundFirst = 22191;
constexpr uint32 OnyxiaHeatedGroundLast = 22202;
constexpr uint32 ArchavonEntry = 31125;
constexpr uint32 KoralonEntry = 35013;
constexpr uint32 ChokingCloud = 58965;
constexpr uint32 ChokingCloud25 = 61672;
constexpr uint32 FlamingCinder = 66684;
constexpr uint32 FlamingCinder25 = 67332;
constexpr uint32 ParalyticSpray = 66901, BurningSpray = 66902;

bool IsWormSpray(Unit const& caster, uint32 spell)
{
    return spell == ParalyticSpray || spell == BurningSpray ||
        spell == sSpellMgr->GetSpellIdForDifficulty(ParalyticSpray, &caster) ||
        spell == sSpellMgr->GetSpellIdForDifficulty(BurningSpray, &caster);
}

struct GroundHazard
{
    Position Start;
    Position End;
    float Radius;
    ObjectGuid MovingSource{};
    bool IgnoreHeight = false;
    float ConeHalfAngle = 0.0f;

    float Clearance(Position const& point) const
    {
        if (!IgnoreHeight && std::abs(point.GetPositionZ() - Start.GetPositionZ()) > 6.0f)
            return 100.0f;

        float const dx = End.GetPositionX() - Start.GetPositionX();
        float const dy = End.GetPositionY() - Start.GetPositionY();
        float const x = point.GetPositionX() - Start.GetPositionX();
        float const y = point.GetPositionY() - Start.GetPositionY();
        if (ConeHalfAngle > 0.0f)
        {
            float const distance = std::hypot(x, y);
            float const angle = std::abs(std::atan2(dx * y - dy * x, dx * x + dy * y));
            return std::max(distance - Radius, distance * std::sin(angle - ConeHalfAngle)) - 1.0f;
        }

        float const length = dx * dx + dy * dy;
        float const t = length > 0.0f ? std::clamp((x * dx + y * dy) / length, 0.0f, 1.0f) : 0.0f;
        return std::hypot(x - dx * t, y - dy * t) - Radius;
    }
};

struct EncounterMovementBounds
{
    Position Center;
    float Radius;
    float InnerRadius = 0.0f;

    bool Contains(Position const& point) const
    {
        float const distance = Center.GetExactDist2d(point);
        return distance >= InnerRadius && distance <= Radius;
    }
};

struct EncounterPlan
{
    std::vector<GroundHazard> Hazards;
    Unit* Target = nullptr;
    Unit* ActionTarget = nullptr;
    Unit* ExtraTaunt = nullptr;
    Unit* HoldTaunt = nullptr;
    bool TauntWhileMoving = false;
    std::vector<Unit*> InterruptTargets;
    bool Taunt = false;
    bool Hold = false;
    bool PrioritizeInterrupts = false;
    bool UrgentAction = false;
    bool ControlsPosition = false;
    bool PreserveChannel = false;
    bool CancelCast = false;
    bool Fly = false;
    bool EncounterGrantedSpell = false;
    uint32 PrioritySpell = 0;
    Creature* SpellClickTarget = nullptr;
    int8 SpellClickSeat = -1;
    GameObject* UseObject = nullptr;
    Item* UseItem = nullptr;
    std::optional<SpellCastTargets> ItemTargets;
    Creature* GossipTarget = nullptr;
    Creature* LootCreature = nullptr;
    uint8 LootSlot = 0;
    std::optional<Position> MoveTo;
    std::optional<Position> JumpTo;
    std::optional<EncounterMovementBounds> MovementBounds;
    std::optional<float> FaceDirection;
    Unit const* FaceWhileMoving = nullptr;
    bool CheckHazardRoute = false;
};

void AddCircle(std::vector<GroundHazard>& hazards, Position const& position, float radius, ObjectGuid source = {})
{
    hazards.push_back({ position, position, radius + 1.0f, source });
}

void AddTelegraph(std::vector<GroundHazard>& hazards, Creature& caster, Spell const& cast)
{
    SpellInfo const& spell = *cast.GetSpellInfo();
    if (spell.IsPositive() || cast.getState() == SPELL_STATE_FINISHED)
        return;

    for (SpellEffectInfo const& effect : spell.Effects)
    {
        if (!(effect.IsEffect(SPELL_EFFECT_SCHOOL_DAMAGE) || effect.IsEffect(SPELL_EFFECT_PERSISTENT_AREA_AURA) ||
              effect.IsEffect(SPELL_EFFECT_WEAPON_DAMAGE) || effect.IsEffect(SPELL_EFFECT_WEAPON_PERCENT_DAMAGE)))
            continue;

        float const radius = effect.CalcRadius(&caster);
        if (radius <= 0.0f || radius > 30.0f)
            continue;

        for (SpellImplicitTargetInfo const& target : { effect.TargetA, effect.TargetB })
        {
            if (target.GetSelectionCategory() != TARGET_SELECT_CATEGORY_AREA ||
                target.GetCheckType() != TARGET_CHECK_ENEMY)
                continue;

            Position const* center = nullptr;
            switch (target.GetReferenceType())
            {
                case TARGET_REFERENCE_TYPE_CASTER: center = &caster; break;
                case TARGET_REFERENCE_TYPE_SRC:
                    center = cast.m_targets.HasSrc() ? cast.m_targets.GetSrcPos() : &caster;
                    break;
                case TARGET_REFERENCE_TYPE_DEST:
                    if (cast.m_targets.HasDst())
                        center = cast.m_targets.GetDstPos();
                    else
                        center = cast.m_targets.GetUnitTarget();
                    break;
                case TARGET_REFERENCE_TYPE_TARGET: center = cast.m_targets.GetUnitTarget(); break;
                default: break;
            }

            if (center)
                AddCircle(hazards, *center, radius, center == &caster ? caster.GetGUID() : ObjectGuid::Empty);

            break;
        }
    }
}

void CollectHazards(Player& player, EncounterPlan& plan)
{
    auto collect = [&](WorldObject* object)
    {
        if (!player.IsWithinDistInMap(object, 48.0f))
            return;

        if (Creature* creature = object->ToCreature(); creature && creature->IsAlive() &&
            !creature->GetAffectingPlayer() && player.IsValidAttackTarget(creature))
        {
            for (CurrentSpellTypes type : { CURRENT_GENERIC_SPELL, CURRENT_CHANNELED_SPELL })
                if (Spell const* spell = creature->GetCurrentSpell(type))
                    if ((creature->GetEntry() != OnyxiaEntry || spell->GetSpellInfo()->Id != OnyxiaFireball) &&
                        (player.GetMapId() != MAP_TRIAL_OF_THE_CRUSADER ||
                         !IsWormSpray(*creature, spell->GetSpellInfo()->Id)))
                        AddTelegraph(plan.Hazards, *creature, *spell);
        }
        else if (DynamicObject* ground = object->ToDynObject())
        {
            Unit const* caster = ground->GetCaster();
            SpellInfo const* spell = sSpellMgr->GetSpellInfo(ground->GetSpellId());
            if (!caster || !spell || caster->GetAffectingPlayer() || ground->GetRadius() <= 0.0f)
                return;

            if (player.GetMapId() == MAP_TRIAL_OF_THE_CRUSADER &&
                (spell->Id == AnubarakPermafrost ||
                 spell->Id == sSpellMgr->GetSpellIdForDifficulty(AnubarakPermafrost, caster)))
                return; // Permafrost is required for the burrowers and pursuing spikes.

            bool const heatedGround = caster->GetEntry() == OnyxiaEntry && spell->Id >= OnyxiaHeatedGroundFirst &&
                spell->Id <= OnyxiaHeatedGroundLast && player.IsValidAttackTarget(caster);
            bool const chokingCloud = caster->GetEntry() == ArchavonEntry &&
                (spell->Id == ChokingCloud || spell->Id == ChokingCloud25);
            bool const flamingCinder = caster->GetEntry() == KoralonEntry &&
                (spell->Id == FlamingCinder || spell->Id == FlamingCinder25);
            bool const vaultGround = player.GetMapId() == MAP_VAULT_OF_ARCHAVON &&
                (chokingCloud || flamingCinder) && player.IsValidAttackTarget(caster);
            // Shadow Crash's remaining pool is useful to damage casters after the missile lands.
            if (player.GetMapId() == MAP_ULDUAR && spell->Id == 63277)
                return;

            if (heatedGround || vaultGround ||
                (!spell->IsPositive() && caster->_IsValidAttackTarget(&player, spell, ground)))
                AddCircle(plan.Hazards, *ground, ground->GetRadius());
        }
    };
    Acore::WorldObjectWorker<decltype(collect)> worker(&player, collect,
        GRID_MAP_TYPE_MASK_CREATURE | GRID_MAP_TYPE_MASK_DYNAMICOBJECT);
    Cell::VisitObjects(&player, worker, 48.0f);
}

float HazardClearance(Position const& position, std::vector<GroundHazard> const& hazards)
{
    float clearance = 100.0f;
    for (GroundHazard const& hazard : hazards)
        clearance = std::min(clearance, hazard.Clearance(position));

    return clearance;
}

bool RouteAvoidsHazards(Position const& from, Position const& to, std::vector<GroundHazard> const& hazards)
{
    float const distance = from.GetExactDist2d(to);
    float const minimum = std::min(0.0f, HazardClearance(from, hazards));
    for (float step = 2.0f; step < distance; step += 2.0f)
    {
        float const t = step / distance;
        Position sample(std::lerp(from.GetPositionX(), to.GetPositionX(), t),
            std::lerp(from.GetPositionY(), to.GetPositionY(), t), from.GetPositionZ());
        if (HazardClearance(sample, hazards) < minimum)
            return false;
    }
    return true;
}

std::optional<Position> EscapeHazards(WorldObject& player, std::vector<GroundHazard> const& hazards,
    float margin = 0.0f, EncounterMovementBounds const* bounds = nullptr, bool checkRoute = false)
{
    Position const& origin = player.GetPosition();
    float const current = HazardClearance(origin, hazards);
    float bestScore = std::min(current - margin, 0.0f);
    std::optional<Position> best;
    for (float distance : { 5.0f, 10.0f, 16.0f, 24.0f, 32.0f })
    {
        for (uint8 step = 0; step < 16; ++step)
        {
            Position candidate = origin;
            player.MovePositionToFirstCollision(candidate, distance, float(step) * float(M_PI) / 8.0f);
            float const travelled = origin.GetExactDist2d(candidate);
            if (travelled < 2.0f || std::abs(candidate.GetPositionZ() - origin.GetPositionZ()) > 3.0f ||
                (bounds && !bounds->Contains(candidate)) || (checkRoute && !RouteAvoidsHazards(origin, candidate, hazards)))
                continue;

            float const clearance = HazardClearance(candidate, hazards) - margin;
            Position const midpoint((origin.GetPositionX() + candidate.GetPositionX()) * 0.5f,
                (origin.GetPositionY() + candidate.GetPositionY()) * 0.5f,
                (origin.GetPositionZ() + candidate.GetPositionZ()) * 0.5f);
            if (HazardClearance(midpoint, hazards) < std::min(current, -1.0f))
                continue;

            float const score = clearance >= 0.0f ? 50.0f - travelled + std::min(clearance, 3.0f) : clearance;
            if (score > bestScore)
            {
                bestScore = score;
                best = candidate;
            }
        }

        if (bestScore > 0.0f)
            break;
    }

    return best;
}

bool MoveForEncounter(Player& player, BotCombatState& state, EncounterPlan const& plan)
{
    if (player.IsImmobilizedState())
        return false;

    auto* motion = player.GetMotionMaster();
    if (plan.JumpTo && !player.IsFalling() && !player.HasUnitState(UNIT_STATE_JUMPING))
    {
        state.MechanicDestination.reset();
        if (motion->GetMotionSlotType(MOTION_SLOT_ACTIVE) == POINT_MOTION_TYPE)
            motion->MovementExpiredOnSlot(MOTION_SLOT_ACTIVE);

        player.InterruptNonMeleeSpells(false);
        motion->MoveJump(*plan.JumpTo, 16.0f, 9.0f);
        return true;
    }

    bool const movingForMechanic = state.MechanicDestination &&
        motion->GetMotionSlotType(MOTION_SLOT_ACTIVE) == POINT_MOTION_TYPE && !player.movespline->Finalized();
    bool const facingSafe = !plan.FaceWhileMoving ||
        (player.movespline->IsOrientationFixed() &&
         player.HasInArc(float(M_PI) * 0.7f, plan.FaceWhileMoving));
    if (movingForMechanic && facingSafe && HazardClearance(*state.MechanicDestination, plan.Hazards) >= 0.0f &&
        (!plan.CheckHazardRoute || RouteAvoidsHazards(player, *state.MechanicDestination, plan.Hazards)) &&
        (!plan.MovementBounds || plan.MovementBounds->Contains(*state.MechanicDestination)) &&
        (!plan.MoveTo || plan.MoveTo->GetExactDist2d(*state.MechanicDestination) < 4.0f))
        return true;

    bool const unsafe = HazardClearance(player.GetPosition(), plan.Hazards) < 0.0f;
    auto destination = unsafe
        ? EscapeHazards(player, plan.Hazards, plan.CheckHazardRoute ? 2.0f : 0.0f,
            plan.MovementBounds ? &*plan.MovementBounds : nullptr, plan.CheckHazardRoute)
        : plan.MoveTo;
    if (!destination && unsafe && plan.MovementBounds && plan.MoveTo &&
        HazardClearance(*plan.MoveTo, plan.Hazards) >= 0.0f)
        destination = plan.MoveTo;

    if (!destination || (plan.CheckHazardRoute && !RouteAvoidsHazards(player, *destination, plan.Hazards)) ||
        (plan.MovementBounds && !plan.MovementBounds->Contains(*destination)) ||
        (!unsafe && HazardClearance(*destination, plan.Hazards) < 0.0f))
    {
        state.MechanicDestination.reset();
        if (movingForMechanic)
            motion->MovementExpiredOnSlot(MOTION_SLOT_ACTIVE);

        return false;
    }

    state.MechanicDestination = destination;
    player.InterruptNonMeleeSpells(false);
    if (plan.Fly)
        motion->MovePoint(CombatPositionPoint, *destination, FORCED_MOVEMENT_FLY, 0.0f, false, true, AnimTier::Fly);
    else
    {
        if (plan.FaceWhileMoving)
            destination->SetOrientation(player.GetAbsoluteAngle(plan.FaceWhileMoving));

        motion->MovePoint(CombatPositionPoint, *destination, FORCED_MOVEMENT_RUN, 0.0f, true, false,
            std::nullopt, plan.FaceWhileMoving != nullptr);
    }

    return true;
}

bool TauntAssignedTarget(Player& player, Unit& target)
{
    Unit* victim = target.GetVictim();
    if (!victim || victim == &player || player.IsNonMeleeSpellCast(false))
        return false;

    switch (player.getClass())
    {
        case CLASS_WARRIOR: return TryCombatSpell(player, target, Taunt);
        case CLASS_DRUID: return TryCombatSpell(player, target, Growl);
        case CLASS_DEATH_KNIGHT: return TryCombatSpell(player, target, DarkCommand);
        case CLASS_PALADIN:
            return TryCombatSpell(player, target, HandOfReckoning) ||
                   (victim->ToPlayer() && TryCombatSpell(player, *victim, RighteousDefense));
        default: return false;
    }
}

constexpr uint32 TrialOfTheCrusader = 649;
constexpr uint32 NorthrendBeasts = 0;
constexpr uint32 Jaraxxus = 1;
constexpr uint32 FactionChampions = 2;
constexpr uint32 TwinValkyr = 3;
constexpr uint32 Anubarak = 4;
constexpr uint32 GormokData = 5;
constexpr uint32 DreadscaleData = 6;
constexpr uint32 AcidmawData = 7;
constexpr uint32 IcehowlData = 8;
constexpr uint32 JaraxxusData = 10;
constexpr uint32 LightbaneData = 11;
constexpr uint32 DarkbaneData = 12;
constexpr uint32 AnubarakData = 14;
constexpr uint32 SnoboldEntry = 34800;
constexpr uint32 FireBombEntry = 34854;
constexpr uint32 SlimePoolEntry = 35176;
constexpr uint32 IcehowlStalkerEntry = 35062;
constexpr uint32 GormokImpale = 66331;
constexpr uint32 SlimePoolAura = 66882;
constexpr uint32 ParalyticToxin = 66823;
constexpr uint32 BurningBile = 66869;
constexpr uint32 FrothingRage = 66759;
constexpr uint32 TranquilizingShot = 19801;

bool HasEncounterAura(Unit const& unit, uint32 first)
{
    return unit.HasAura(sSpellMgr->GetSpellIdForDifficulty(first, &unit)) || unit.HasAura(first);
}

uint8 ImpaleStacks(Player const& tank)
{
    Aura const* aura = tank.GetAura(sSpellMgr->GetSpellIdForDifficulty(GormokImpale, &tank));
    if (!aura)
        aura = tank.GetAura(GormokImpale);

    return aura ? aura->GetStackAmount() : 0;
}

bool HasReadyGormokTaunt(Player const& tank)
{
    auto ready = [&](uint32 spell) { return tank.HasSpell(spell) && !tank.HasSpellCooldown(spell); };
    switch (tank.getClass())
    {
        case CLASS_WARRIOR: return ready(Taunt);
        case CLASS_DRUID: return ready(Growl);
        case CLASS_DEATH_KNIGHT: return ready(DarkCommand);
        case CLASS_PALADIN: return ready(HandOfReckoning) || ready(RighteousDefense);
        default: return false;
    }
}

Player const* GormokTank(Player const& player, Player& owner, Creature const& gormok)
{
    Player const* current = gormok.GetVictim() ? gormok.GetVictim()->ToPlayer() : nullptr;
    auto const tanks = EncounterTanks(player, player);
    bool const holding = current &&
        (std::ranges::find(tanks, current) != tanks.end() || (current == &owner && owner.HasTankSpec()));
    uint8 const stacks = holding ? ImpaleStacks(*current) : 0;
    if (holding && stacks < 2 && current->GetHealthPct() >= 40.0f)
        return current;

    Player const* best = nullptr;
    auto score = [&](Player const& tank)
    {
        bool const inTauntRange = tank.IsWithinDistInMap(&gormok, 30.0f) && tank.IsWithinLOSInMap(&gormok);
        return std::tuple(!inTauntRange || !HasReadyGormokTaunt(tank), ImpaleStacks(tank), -tank.GetHealthPct(),
            tank.GetExactDistSq(gormok), tank.GetGUID().GetRawValue());
    };
    for (Player const* tank : tanks)
    {
        if (tank == current || !IsManagedBot(*tank) || tank->IsCrowdControlled() || tank->GetHealthPct() < 40.0f ||
            (holding && ImpaleStacks(*tank) >= stacks &&
             (current->GetHealthPct() >= 40.0f || ImpaleStacks(*tank) >= 2)))
            continue;

        if (!best || score(*tank) < score(*best))
            best = tank;
    }
    return best ? best : holding ? current : tanks.empty() ? &player : tanks.front();
}

void PlanRaidTankDefensive(Player& player, EncounterPlan& plan);

void PlanImpaleDisarm(Player& player, Creature& gormok, EncounterPlan& plan)
{
    Player const* victim = gormok.GetVictim() ? gormok.GetVictim()->ToPlayer() : nullptr;
    if (!victim || ImpaleStacks(*victim) < 2 || !player.IsWithinMeleeRange(&gormok) ||
        gormok.HasUnitFlag(UNIT_FLAG_DISARMED))
        return;

    uint32 disarm = 0;
    if (player.getClass() == CLASS_WARRIOR)
        disarm = 676;
    else if (player.getClass() == CLASS_ROGUE)
        disarm = 51722;

    if (SpellInfo const* spell = disarm ? ReadySpell(player, disarm) : nullptr;
        spell && spell->CheckShapeshift(player.GetShapeshiftForm()) == SPELL_CAST_OK &&
        !static_cast<Unit&>(gormok).IsImmunedToSpell(spell, &player))
    {
        plan.PrioritySpell = disarm;
        plan.ActionTarget = &gormok;
    }
}

void PlanImpaleDefensive(Player& player, Creature const* gormok, EncounterPlan& plan)
{
    uint8 const stacks = ImpaleStacks(player);
    float const health = player.GetHealthPct();
    bool const holding = gormok && gormok->GetVictim() == &player;
    if (!stacks || !(health < 40.0f || (holding && (stacks >= 3 || (stacks >= 2 && health < 75.0f)))))
        return;

    PlanRaidTankDefensive(player, plan);
    if (plan.PrioritySpell && ReadySpell(player, plan.PrioritySpell))
        plan.UrgentAction = true;
    else
        plan.PrioritySpell = 0;
}

Unit* SelectBeastsHealingTarget(Player& player, Player& owner, Creature const* gormok)
{
    Unit* target = SelectHealingTarget(player, owner);
    float best = target ? 100.0f - target->GetHealthPct() : 0.0f;
    VisitHealingParty(player, owner, [&](Player& ally)
    {
        uint8 const stacks = ImpaleStacks(ally);
        if (!stacks || ally.GetHealthPct() >= 88.0f || !player.IsWithinDistInMap(&ally, 38.0f) ||
            !player.IsWithinLOSInMap(&ally))
            return;

        bool const holding = gormok && gormok->GetVictim() == &ally;
        float const score = 100.0f - ally.GetHealthPct() + float(stacks) * 6.0f + (holding ? 10.0f : 0.0f);
        if (score > best)
        {
            target = &ally;
            best = score;
        }
    });
    return target;
}

bool PlanToxinCleanse(Player& player, Player& owner, EncounterPlan& plan)
{
    bool const toxin = HasEncounterAura(player, ParalyticToxin);
    bool const bile = HasEncounterAura(player, BurningBile);
    if (!toxin && !bile)
        return false;

    // The bile's periodic pulse removes the toxin within 10 yards. Keep a margin for moving targets.
    constexpr float rendezvousRange = 7.0f;
    Player* partner = nullptr;
    auto score = [&](Player const& member)
    {
        float const distance = player.GetExactDist(member);
        return std::tuple(distance > rendezvousRange, bile && !member.IsImmobilizedState(), distance,
            member.GetGUID().GetRawValue());
    };
    VisitHealingParty(player, owner, [&](Player& member)
    {
        if (&member != &player && HasEncounterAura(member, toxin ? BurningBile : ParalyticToxin) &&
            (!partner || score(member) < score(*partner)))
            partner = &member;
    });

    if ((!partner && !(toxin && bile)) || (toxin && !bile && player.IsImmobilizedState()))
        return false;

    plan.Hold = true;
    if ((toxin && bile) || player.GetExactDist(*partner) <= rendezvousRange)
    {
        // Keep both players in range until the native bile pulse clears the toxin.
        MotionMaster* motion = player.GetMotionMaster();
        if (motion->GetMotionSlotType(MOTION_SLOT_ACTIVE) == POINT_MOTION_TYPE)
        {
            motion->MovementExpiredOnSlot(MOTION_SLOT_ACTIVE);
            player.StopMoving();
        }
        return true;
    }

    float const bearing = player.GetRelativeAngle(partner);
    float const distance = player.GetExactDist2d(partner);
    float const step = std::clamp(distance - 6.0f, 2.0f, 18.0f);
    std::vector<Player const*> bystanders;
    if (bile)
        VisitHealingParty(player, owner, [&](Player const& ally)
        {
            if (&ally != &player && !HasEncounterAura(ally, ParalyticToxin))
                bystanders.push_back(&ally);
        });

    auto best = std::tuple(bystanders.size() + 1, distance);
    for (float turn : { 0.0f, 0.45f, -0.45f, 0.9f, -0.9f })
    {
        Position point = player.GetPosition();
        player.MovePositionToFirstCollision(point, step, bearing + turn);
        float const remaining = point.GetExactDist2d(partner);
        if (remaining + 0.5f >= distance || HazardClearance(point, plan.Hazards) < 0.0f ||
            (plan.CheckHazardRoute && !RouteAvoidsHazards(player, point, plan.Hazards)) ||
            (plan.MovementBounds && !plan.MovementBounds->Contains(point)))
            continue;

        auto const exposed = std::ranges::count_if(bystanders, [&](Player const* ally)
        {
            return point.GetExactDist2d(ally) < 11.0f;
        });
        auto const rank = std::tuple(std::size_t(exposed), remaining);
        if (rank < best)
        {
            best = rank;
            plan.MoveTo = point;
        }
    }
    return true;
}

namespace Worms
{
constexpr uint32 Acidmaw = 35144, Dreadscale = 34799;
constexpr uint32 MobileAcidmaw = 29816, MobileDreadscale = 24564, BurrowMarker = 35226;
constexpr uint32 AcidSpew = 66818, MoltenSpew = 66821, Enrage = 68335;
constexpr float SplashSpacing = 12.0f;
Position const ArenaCenter{ 563.672974f, 139.571f, 393.837006f };
constexpr float ArenaRadius = 43.0f;

bool IsMobile(Creature const& worm)
{
    return worm.GetDisplayId() == MobileAcidmaw || worm.GetDisplayId() == MobileDreadscale;
}

struct TankPressure
{
    Creature* Attacker = nullptr;
    uint32 Attackers = 0;
    bool Enraged = false;
};

TankPressure PressureOn(Unit const& victim, std::vector<Creature*> const& exposed)
{
    TankPressure pressure;
    for (Creature* worm : exposed)
    {
        if (worm->GetVictim() != &victim)
            continue;

        ++pressure.Attackers;
        bool const enraged = HasEncounterAura(*worm, Enrage);
        if (!pressure.Attacker || (IsMobile(*worm) && !IsMobile(*pressure.Attacker)) ||
            (IsMobile(*worm) == IsMobile(*pressure.Attacker) && enraged && !pressure.Enraged))
            pressure.Attacker = worm;

        pressure.Enraged |= enraged;
    }
    return pressure;
}

bool SetUrgentSpell(Player& player, Unit& target, EncounterPlan& plan, uint32 spell)
{
    if (plan.UrgentAction || !spell || !ReadySpell(player, spell) || target.GetAuraOfRankedSpell(spell))
        return false;

    plan.PrioritySpell = spell;
    plan.ActionTarget = &target;
    plan.UrgentAction = true;
    return true;
}

void ProtectTank(Player& player, TankPressure pressure, EncounterPlan& plan)
{
    if (!pressure.Attacker)
        return;

    plan.FaceWhileMoving = pressure.Attacker;
    if (player.IsWithinMeleeRange(pressure.Attacker) && !player.HasInArc(float(M_PI) * 0.7f, pressure.Attacker))
        plan.FaceDirection = player.GetAbsoluteAngle(pressure.Attacker);

    if (plan.UrgentAction)
        return;

    float const health = player.GetHealthPct();
    bool const underBurst = pressure.Enraged || pressure.Attackers > 1;
    bool const protectedNow = player.HasAura(ShieldWall) || player.HasAura(DivineProtection) ||
        player.HasAura(Barkskin) || player.HasAura(IceboundFortitude);
    if (!protectedNow && health < (underBurst ? 85.0f : 64.0f))
    {
        uint32 cooldown = 0;
        switch (player.getClass())
        {
            case CLASS_WARRIOR: cooldown = player.GetShield(true) ? ShieldWall : 0; break;
            case CLASS_PALADIN: cooldown = player.HasAura(Forbearance) ? 0 : DivineProtection; break;
            case CLASS_DRUID: cooldown = Barkskin; break;
            case CLASS_DEATH_KNIGHT: cooldown = IceboundFortitude; break;
            default: break;
        }
        if (SetUrgentSpell(player, player, plan, cooldown))
            return;
    }

    if (health < 44.0f)
    {
        uint32 emergency = 0;
        switch (player.getClass())
        {
            case CLASS_WARRIOR: emergency = LastStand; break;
            case CLASS_PALADIN: emergency = player.HasAura(Forbearance) ? 0 : LayOnHands; break;
            case CLASS_DRUID: emergency = SurvivalInstincts; break;
            case CLASS_DEATH_KNIGHT:
                emergency = ReadySpell(player, VampiricBlood) ? VampiricBlood : RuneTap;
                break;
            default: break;
        }
        if (SetUrgentSpell(player, player, plan, emergency))
            return;
    }

    if (IsMobile(*pressure.Attacker) && player.GetShield(true))
    {
        if (player.getClass() == CLASS_WARRIOR)
            SetUrgentSpell(player, player, plan, ShieldBlock);
        else if (player.getClass() == CLASS_PALADIN)
            SetUrgentSpell(player, player, plan, HolyShield);
    }
}

Unit* SelectWormHealingTarget(Player& player, Player& owner, Creature const* gormok,
    std::vector<Creature*> const& exposed, EncounterPlan& plan)
{
    Unit* target = SelectBeastsHealingTarget(player, owner, gormok);
    float best = target ? 100.0f - target->GetHealthPct() : 0.0f;
    TankPressure targeted;
    VisitHealingParty(player, owner, [&](Player& ally)
    {
        TankPressure const pressure = PressureOn(ally, exposed);
        if (!pressure.Attacker || ally.GetHealthPct() >= 95.0f)
            return;

        bool const reachable = player.IsWithinDistInMap(&ally, 38.0f) && player.IsWithinLOSInMap(&ally);
        float const score = 100.0f - ally.GetHealthPct() + 12.0f * float(pressure.Attackers) +
            (pressure.Enraged ? 12.0f : 0.0f) - (reachable ? 0.0f : 18.0f);
        if (score > best)
        {
            target = &ally;
            best = score;
            targeted = pressure;
        }
    });

    if (!target || !targeted.Attacker || target->GetHealthPct() >= (targeted.Enraged ? 65.0f : 52.0f) ||
        !player.IsWithinDistInMap(target, 38.0f) || !player.IsWithinLOSInMap(target) ||
        target->HasAura(PainSuppression) || target->HasAura(GuardianSpirit) || target->HasAura(6940))
        return target;

    if (player.getClass() == CLASS_PRIEST)
    {
        if (!SetUrgentSpell(player, *target, plan, PainSuppression))
            SetUrgentSpell(player, *target, plan, GuardianSpirit);
    }
    else if (player.getClass() == CLASS_PALADIN && target != &player && player.GetHealthPct() > 75.0f)
        SetUrgentSpell(player, *target, plan, 6940); // Hand of Sacrifice.

    return target;
}

Unit* SprayTarget(Creature const& worm)
{
    Spell const* cast = worm.GetCurrentSpell(CURRENT_GENERIC_SPELL);
    return cast && cast->getState() != SPELL_STATE_FINISHED && IsWormSpray(worm, cast->GetSpellInfo()->Id)
        ? cast->m_targets.GetUnitTarget() : nullptr;
}

float RoomAt(Position const& point, std::vector<Player const*> const& members, float spacing)
{
    float room = spacing;
    for (Player const* member : members)
        room = std::min(room, point.GetExactDist2d(member));

    return room;
}

std::optional<Position> FindSpot(Player& player, EncounterPlan const& plan, Position const& center,
    std::initializer_list<float> radii, std::vector<Player const*> const& members, float bearing,
    float spacing = SplashSpacing)
{
    float bestScore = -10000.0f;
    std::optional<Position> best;
    for (float radius : radii)
    {
        for (int step = -9; step <= 9; ++step)
        {
            float const angle = bearing + float(step) * float(M_PI) / 9.0f;
            float const x = center.GetPositionX() + radius * std::cos(angle);
            float const y = center.GetPositionY() + radius * std::sin(angle);
            Position point(x, y, center.GetPositionZ());
            if (!plan.MovementBounds->Contains(point) || HazardClearance(point, plan.Hazards) < 0.0f)
                continue;

            float const room = RoomAt(point, members, spacing);
            float const score = 4.0f * room - player.GetExactDist2d(point) - std::abs(float(step)) * 1.8f;
            if (score <= bestScore || !RouteAvoidsHazards(player, point, plan.Hazards))
                continue;

            float const z = player.GetMapHeight(x, y, center.GetPositionZ() + 3.0f);
            if (std::abs(z - ArenaCenter.GetPositionZ()) > 4.0f || !player.IsWithinLOS(x, y, z))
                continue;

            point.Relocate(x, y, z);
            bestScore = score;
            best = point;
        }
    }

    return best;
}

void StopPointMovement(Player& player)
{
    MotionMaster* motion = player.GetMotionMaster();
    if (motion->GetMotionSlotType(MOTION_SLOT_ACTIVE) == POINT_MOTION_TYPE)
    {
        motion->MovementExpiredOnSlot(MOTION_SLOT_ACTIVE);
        player.StopMoving();
    }
}

void AddWormHazards(Player& player, Creature& worm, EncounterPlan& plan, bool& sprayed)
{
    if (Unit* marked = SprayTarget(worm))
    {
        if (marked == &player)
            sprayed = true;
        else
            AddCircle(plan.Hazards, *marked, 10.0f, marked->GetGUID());
    }

    if (!IsMobile(worm))
        return;

    auto castsSpew = [&](CurrentSpellTypes slot)
    {
        Spell const* cast = worm.GetCurrentSpell(slot);
        if (!cast || cast->getState() == SPELL_STATE_FINISHED)
            return false;
        uint32 const id = cast->GetSpellInfo()->Id;
        return id == sSpellMgr->GetSpellIdForDifficulty(AcidSpew, &worm) ||
            id == sSpellMgr->GetSpellIdForDifficulty(MoltenSpew, &worm);
    };
    bool const spewing = castsSpew(CURRENT_GENERIC_SPELL) || castsSpew(CURRENT_CHANNELED_SPELL) ||
        HasEncounterAura(worm, AcidSpew) || HasEncounterAura(worm, MoltenSpew);
    if (!spewing)
        return;
    float const facing = worm.GetOrientation();
    Position const end(worm.GetPositionX() + std::cos(facing), worm.GetPositionY() + std::sin(facing),
        worm.GetPositionZ());
    plan.Hazards.push_back({ worm.GetPosition(), end, 57.0f, worm.GetGUID(), false, float(M_PI) / 3.0f });
}

void PlanTankPosition(Player& player, Creature& worm, EncounterPlan& plan,
    std::vector<Player const*> const& members)
{
    if (!IsMobile(worm) || worm.GetVictim() != &player)
        return;

    float const outward = ArenaCenter.GetAbsoluteAngle(worm.GetPosition());
    float const angle = worm.GetAbsoluteAngle(player.GetPosition());
    bool const safe = HazardClearance(worm, plan.Hazards) >= 0.0f;
    if (safe && player.IsWithinMeleeRange(&worm) && plan.FaceWhileMoving && player.GetHealthPct() < 76.0f &&
        HazardClearance(player, plan.Hazards) >= 0.0f)
    {
        StopPointMovement(player);
        return;
    }
    if (safe && player.IsWithinMeleeRange(&worm) && std::cos(angle - outward) > 0.25f)
        return;

    float const reach = std::max(3.0f, worm.GetMeleeRange(&player) - 0.8f);
    if (auto point = FindSpot(player, plan, worm, { safe ? reach : reach + 8.0f, reach + 4.0f },
        members, outward); point && player.GetExactDist2d(*point) > 1.5f)
        plan.MoveTo = point;
}

bool Plan(Player& player, Player& owner, BotTalentBuild const& build, InstanceScript& instance,
    Creature* snobold, Creature* gormok, Player const* gormokTank, EncounterPlan& plan)
{
    std::vector<Creature*> worms;
    std::vector<Creature*> exposed;
    bool sprayed = false;
    bool burrowing = false;
    for (uint32 data : { AcidmawData, DreadscaleData })
    {
        Creature* worm = instance.GetCreature(data);
        if (!worm || !worm->IsAlive() || !worm->IsInCombat())
            continue;

        worms.push_back(worm);
        if (worm->HasUnitFlag(UNIT_FLAG_NOT_SELECTABLE))
            burrowing = true;
        else if (CanAttack(player, *worm))
        {
            exposed.push_back(worm);
            AddWormHazards(player, *worm, plan, sprayed);
        }
    }
    if (worms.empty())
        return false;

    plan.MovementBounds = EncounterMovementBounds{ ArenaCenter, ArenaRadius };
    plan.CheckHazardRoute = true;
    plan.ControlsPosition = true;
    bool const bile = HasEncounterAura(player, BurningBile);
    bool const tank = build.Role == BotRole::Tank;
    bool const healer = build.Role == BotRole::Healer;
    bool const melee = GetCombatBehavior(build).Style == CombatStyle::Melee;
    bool const heroic = player.GetMap()->IsHeroic();
    if (heroic && tank)
        ProtectTank(player, PressureOn(player, exposed), plan);

    Unit* healTarget = nullptr;
    if (healer)
        healTarget = heroic ? SelectWormHealingTarget(player, owner, gormok, exposed, plan)
                            : SelectBeastsHealingTarget(player, owner, gormok);

    // Both worms enrage on their partner's death. Avoid leaving the survivor at high health.
    if (heroic && build.Role == BotRole::Dps && exposed.size() == 2 && exposed.front()->GetHealthPct() <= 15.0f &&
        exposed.back()->GetHealthPct() > 25.0f)
        std::swap(exposed.front(), exposed.back());

    Creature* focus = snobold && !melee ? snobold : exposed.empty() ? nullptr : exposed.front();
    std::vector<Player const*> members;
    VisitHealingParty(player, owner, [&](Player& ally)
    {
        if (&ally != &player)
            members.push_back(&ally);
    });

    if (!tank && burrowing)
    {
        std::list<Creature*> markers;
        player.GetCreatureListWithEntryInGrid(markers, BurrowMarker, CombatAssistRange);
        for (Creature const* marker : markers)
            if (TempSummon const* summon = marker->ToTempSummon())
                if (std::ranges::any_of(worms, [&](Creature const* worm)
                {
                    return worm->GetGUID() == summon->GetSummonerGUID() &&
                        worm->HasUnitFlag(UNIT_FLAG_NOT_SELECTABLE);
                }))
                    AddCircle(plan.Hazards, *marker, 10.0f, marker->GetGUID());
    }

    Creature* assigned = nullptr;
    if (tank && gormok && (gormokTank == &player || gormok->GetVictim() == &player))
        assigned = gormok;
    else if (tank)
    {
        auto tanks = EncounterTanks(player, player);
        if (owner.HasTankSpec() && std::ranges::find(tanks, &owner) == tanks.end() &&
            std::ranges::any_of(worms, [&](Creature const* worm) { return worm->GetVictim() == &owner; }))
            tanks.insert(tanks.begin(), &owner);

        if (gormok)
        {
            std::erase(tanks, gormokTank);
            if (Unit const* current = gormok->GetVictim())
                std::erase(tanks, current->ToPlayer());
        }

        if (heroic && worms.size() == 2 && worms.front()->GetVictim() &&
            worms.front()->GetVictim() == worms.back()->GetVictim())
        {
            // Keep the stationary worm on the shared victim. The free tank taunts the melee attacker.
            if (IsMobile(*worms.front()))
                std::swap(worms.front(), worms.back());
        }

        std::vector<Unit*> targets(worms.begin(), worms.end());
        if (Creature* other = instance.GetCreature(IcehowlData);
            other && other->IsInCombat() && CanAttack(player, *other))
            targets.push_back(other);

        if (tanks.size() == 1 && tanks.front() == &player && !exposed.empty())
        {
            auto const held = std::ranges::find_if(exposed, [&](Creature const* worm)
            {
                return worm->GetVictim() == &player;
            });
            assigned = held != exposed.end() ? *held : exposed.front();
        }
        else if (Unit* target = AssignTankTarget(player, tanks, targets))
            assigned = target->ToCreature();

        if (assigned && !CanAttack(player, *assigned))
            assigned = nullptr;
    }

    if (!sprayed && PlanToxinCleanse(player, owner, plan))
    {
        if (assigned && assigned->GetVictim() != &player)
        {
            plan.HoldTaunt = assigned;
            plan.TauntWhileMoving = true;
        }
        if (healer && !plan.MoveTo)
        {
            plan.Target = healTarget;
            plan.Hold = !plan.Target;
        }
        return true;
    }

    if (sprayed || (bile && !tank))
    {
        float const room = RoomAt(player, members, SplashSpacing);
        if (room < SplashSpacing)
        {
            float const bearing = ArenaCenter.GetAbsoluteAngle(player.GetPosition());
            if (auto point = FindSpot(player, plan, player, { 6.0f, 11.0f, 17.0f }, members, bearing);
                point && RoomAt(*point, members, SplashSpacing) > room + 0.5f)
                plan.MoveTo = point;
        }
        else
            StopPointMovement(player);

        if (sprayed || (melee && (!focus || !player.IsWithinMeleeRange(focus))))
        {
            plan.Hold = true;
            plan.HoldTaunt = assigned;
            plan.TauntWhileMoving = true;
        }
        else
        {
            plan.Target = healer ? healTarget : focus;
            plan.Hold = !plan.Target;
        }
        return true;
    }

    if (tank)
    {
        plan.Target = assigned;
        plan.Hold = !assigned;
        if (assigned)
        {
            plan.Taunt = assigned->GetVictim() != &player;
            if ((assigned->GetEntry() == Acidmaw || assigned->GetEntry() == Dreadscale) &&
                !player.IsWithinMeleeRange(assigned) && (HazardClearance(*assigned, plan.Hazards) < 0.0f ||
                    !RouteAvoidsHazards(player, *assigned, plan.Hazards)))
            {
                float const reach = std::max(3.0f, player.GetMeleeRange(assigned) - 0.8f);
                plan.MoveTo = FindSpot(player, plan, *assigned, { reach }, members, assigned->GetAbsoluteAngle(&player));
                plan.Hold = !plan.MoveTo;
                if (plan.Hold && player.GetMotionMaster()->GetMotionSlotType(MOTION_SLOT_ACTIVE) == CHASE_MOTION_TYPE)
                    player.GetMotionMaster()->MovementExpiredOnSlot(MOTION_SLOT_ACTIVE);
            }
            else
                PlanTankPosition(player, *assigned, plan, members);
            if (plan.Taunt)
            {
                plan.HoldTaunt = assigned;
                plan.TauntWhileMoving = true;
                plan.Taunt = false;
            }
        }
        return true;
    }

    plan.Target = healer ? healTarget : focus;
    if ((healer || !melee) && plan.Target &&
        HazardClearance(player, plan.Hazards) >= 0.0f &&
        player.IsWithinDistInMap(plan.Target, 30.0f) && player.IsWithinLOSInMap(plan.Target))
    {
        // Keep casting from a safe position until a mechanic requires moving.
        StopPointMovement(player);
        return true;
    }

    // Give each player a different preferred direction, even when they start stacked.
    auto const slot = std::ranges::count_if(members, [&](Player const* member)
    {
        return member->GetGUID().GetRawValue() < player.GetGUID().GetRawValue();
    });
    float const bearing = float(slot) * 2.0f * float(M_PI) / float(members.size() + 1);
    if (melee)
    {
        for (Creature* worm : exposed)
        {
            if (player.IsWithinMeleeRange(worm) && player.IsWithinLOSInMap(worm) &&
                HazardClearance(player, plan.Hazards) >= 0.0f)
            {
                plan.Target = worm;
                StopPointMovement(player);
                return true;
            }
        }

        for (Creature* worm : exposed)
        {
            float const reach = std::max(3.0f, player.GetMeleeRange(worm) - 0.5f);
            if (auto point = FindSpot(player, plan, *worm, { reach }, members, bearing))
            {
                plan.Target = worm;
                plan.MoveTo = point;
                return true;
            }
        }

        // Leave the melee ring when there is no room to avoid sharing a spray with nearby players.
        plan.Target = nullptr;
        plan.Hold = true;
    }
    else if (!healer && !focus)
        plan.Hold = true;

    if (!plan.MoveTo)
    {
        Unit const* anchor = plan.Target ? plan.Target : focus;
        Position const& center = anchor ? anchor->GetPosition() : ArenaCenter;
        float const distance = player.GetExactDist2d(center);
        float const room = RoomAt(player, members, SplashSpacing);
        if (room < 11.0f || (anchor && (distance > 35.0f || (!healer && distance < 17.0f))))
            if (auto point = FindSpot(player, plan, center, { 20.0f, 27.0f, 34.0f }, members, bearing);
                point && player.GetExactDist2d(*point) > 1.5f &&
                (distance > 35.0f || (!healer && focus && distance < 17.0f) ||
                 RoomAt(*point, members, SplashSpacing) > room + 0.5f))
                plan.MoveTo = point;
    }

    return true;
}
}

void PlanNorthrendBeasts(Player& player, Player& owner, BotTalentBuild const& build, EncounterPlan& plan)
{
    InstanceScript* instance = player.GetInstanceScript();
    if (!instance || instance->GetBossState(NorthrendBeasts) != IN_PROGRESS)
        return;

    Creature* gormok = instance->GetCreature(GormokData);
    if (gormok && (!gormok->IsInCombat() || !CanAttack(player, *gormok)))
        gormok = nullptr;

    Player const* gormokTank = nullptr;
    if (build.Role == BotRole::Tank)
    {
        if (gormok)
            gormokTank = GormokTank(player, owner, *gormok);

        PlanImpaleDefensive(player, gormok, plan);
    }

    if (gormok && !plan.PrioritySpell && build.Role != BotRole::Healer)
        PlanImpaleDisarm(player, *gormok, plan);

    Creature* icehowl = instance->GetCreature(IcehowlData);
    Creature* snobold = nullptr;
    Creature* chargeMarker = nullptr;
    auto scan = [&](WorldObject* object)
    {
        Creature* creature = object->ToCreature();
        if (!creature || !creature->IsAlive())
            return;

        switch (creature->GetEntry())
        {
            case FireBombEntry:
                if (creature->HasAura(66318))
                    AddCircle(plan.Hazards, creature->GetPosition(), 5.0f);
                break;
            case SlimePoolEntry:
            {
                float radius = 5.0f;
                if (AuraEffect const* growth = creature->GetAuraEffect(SlimePoolAura, EFFECT_0))
                {
                    uint32 trigger = growth->GetSpellInfo()->Effects[EFFECT_0].TriggerSpell;
                    if (SpellInfo const* pulse = sSpellMgr->GetSpellInfo(sSpellMgr->GetSpellIdForDifficulty(trigger, creature)))
                        for (SpellEffectInfo const& effect : pulse->Effects)
                            if (effect.IsEffect())
                            {
                                // Match aura 66882's radius scaling and allow two growth ticks to get clear.
                                float const scale = (0.1f + 0.015f * (growth->GetTickNumber() + 2)) * 2.0f / 3.0f;
                                radius = std::max(radius, effect.CalcRadius(creature) * scale);
                            }
                }
                AddCircle(plan.Hazards, *creature, radius + player.GetCombatReach() + 2.0f);
                break;
            }
            case SnoboldEntry:
                if (Spell const* cast = creature->GetCurrentSpell(CURRENT_GENERIC_SPELL);
                    cast && cast->GetSpellInfo()->Id == 66313 && cast->m_targets.GetUnitTarget())
                    AddCircle(plan.Hazards, cast->m_targets.GetUnitTarget()->GetPosition(), 8.0f);

                if (creature->IsInCombat() && CanAttack(player, *creature) &&
                    (!creature->GetVehicleBase() || creature->GetVehicleBase()->IsPlayer()) &&
                    (!snobold || player.GetExactDistSq(creature->GetPosition()) <
                                 player.GetExactDistSq(snobold->GetPosition())))
                    snobold = creature;
                break;
            case IcehowlStalkerEntry:
                if (TempSummon const* summon = creature->ToTempSummon();
                    icehowl && summon && summon->GetSummonerGUID() == icehowl->GetGUID())
                    chargeMarker = creature;
                break;
            default: break;
        }
    };
    Acore::WorldObjectWorker<decltype(scan)> worker(&player, scan, GRID_MAP_TYPE_MASK_CREATURE);
    Cell::VisitObjects(&player, worker, 105.0f);

    // Bile can remain active during a burrow or an overlapping Icehowl phase.
    if (!HasEncounterAura(player, ParalyticToxin))
        VisitHealingParty(player, owner, [&](Player& ally)
        {
            if (&ally != &player && HasEncounterAura(ally, BurningBile))
                AddCircle(plan.Hazards, ally, 10.0f, ally.GetGUID());
        });

    if (icehowl && icehowl->IsAlive() && icehowl->IsInCombat() && icehowl->HasReactState(REACT_PASSIVE))
    {
        plan.Hold = true;
        if (chargeMarker)
        {
            // The stalker marks the frozen aim point, while the charge continues to the wall.
            Position const center(563.672974f, 139.571f, 393.837006f);
            float const angle = center.GetAbsoluteAngle(chargeMarker->GetPosition());
            float const dx = std::cos(angle);
            float const dy = std::sin(angle);
            Position const start(center.GetPositionX() - 12.0f * dx, center.GetPositionY() - 12.0f * dy,
                center.GetPositionZ());
            Position const end(center.GetPositionX() + 50.0f * dx, center.GetPositionY() + 50.0f * dy,
                center.GetPositionZ());
            plan.Hazards.push_back({ start, end, 13.0f });
        }
        PlanToxinCleanse(player, owner, plan);
        if (gormokTank == &player)
        {
            plan.HoldTaunt = gormok;
            plan.TauntWhileMoving = true;
        }
        return;
    }

    if (Worms::Plan(player, owner, build, *instance, snobold, gormok, gormokTank, plan))
        return;

    if (PlanToxinCleanse(player, owner, plan))
    {
        if (gormokTank == &player)
        {
            plan.HoldTaunt = gormok;
            plan.TauntWhileMoving = true;
        }
        return;
    }

    auto active = [&](uint32 data) -> Unit*
    {
        Creature* boss = instance->GetCreature(data);
        return boss && boss->IsInCombat() && CanAttack(player, *boss) ? boss : nullptr;
    };

    if (build.Role == BotRole::Healer)
    {
        plan.Target = SelectBeastsHealingTarget(player, owner, gormok);
        return;
    }

    Unit* activeIcehowl = active(IcehowlData);
    if (activeIcehowl && player.getClass() == CLASS_HUNTER && !player.GetMap()->IsHeroic() &&
        HasEncounterAura(*activeIcehowl, FrothingRage) && ReadySpell(player, TranquilizingShot))
    {
        plan.Target = activeIcehowl;
        plan.PrioritySpell = TranquilizingShot;
        return;
    }

    if (build.Role != BotRole::Tank)
    {
        plan.Target = snobold ? snobold : gormok ? gormok : activeIcehowl;
        return;
    }

    if (gormok && (gormokTank == &player || gormok->GetVictim() == &player))
    {
        plan.Target = gormok;
        plan.HoldTaunt = gormok;
        plan.TauntWhileMoving = true;
    }
    else if (activeIcehowl)
    {
        auto tanks = EncounterTanks(player, owner);
        std::erase(tanks, gormokTank);
        if (gormok && gormok->GetVictim())
            std::erase(tanks, gormok->GetVictim()->ToPlayer());

        std::array targets{activeIcehowl};
        plan.Target = AssignTankTarget(player, tanks, targets);
        plan.Taunt = plan.Target != nullptr;
    }
    else
        plan.Target = snobold;

    if (gormok || activeIcehowl)
        plan.Hold |= !plan.Target;
}

std::list<Creature*> RaidCreatures(Player const& player, std::initializer_list<uint32> entries)
{
    std::list<Creature*> creatures;
    player.GetCreatureListWithEntryInGrid(creatures, std::vector<uint32>(entries), CombatAssistRange);
    creatures.remove_if([](Creature const* creature) { return !creature->IsAlive(); });
    return creatures;
}

bool IsCastingEncounterSpell(Unit const& caster, uint32 spellId)
{
    uint32 const difficulty = sSpellMgr->GetSpellIdForDifficulty(spellId, &caster);
    for (CurrentSpellTypes type : { CURRENT_GENERIC_SPELL, CURRENT_CHANNELED_SPELL })
        if (Spell const* spell = caster.GetCurrentSpell(type); spell && spell->getState() != SPELL_STATE_FINISHED &&
            (spell->GetSpellInfo()->Id == spellId || spell->GetSpellInfo()->Id == difficulty))
            return true;

    return false;
}

bool TryEncounterInterrupt(Player& player, Unit& target, bool priority, bool checkOnly = false)
{
    if (!CanKick(target) || player.IsCrowdControlled())
        return false;

    if (player.getClass() == CLASS_WARLOCK)
    {
        Pet* pet = player.GetPet();
        if (!pet || !pet->IsAlive() || pet->IsNonMeleeSpellCast(false))
            return false;

        for (uint32 id : { 19647u, 19244u }) // Spell Lock ranks, highest first.
        {
            SpellInfo const* spell = sSpellMgr->GetSpellInfo(id);
            if (!spell || !pet->HasSpell(id) || pet->HasSpellCooldown(id) ||
                !pet->IsWithinDistInMap(&target, spell->GetMaxRange(false, pet)) || !pet->IsWithinLOSInMap(&target))
                continue;

            if (checkOnly)
                return true;

            ObjectGuid const guid = pet->GetGUID();
            if (pet->CastSpell(&target, spell, false) != SPELL_CAST_OK)
                return false;

            if (Pet* active = player.GetPet(); active && active->GetGUID() == guid)
                active->AddSpellCooldown(id, 0, 0);

            return true;
        }

        return false;
    }

    bool const busy = player.IsNonMeleeSpellCast(false, false, true);
    if (busy)
    {
        Spell const* cast = player.GetCurrentSpell(CURRENT_GENERIC_SPELL);
        if (!cast)
            cast = player.GetCurrentSpell(CURRENT_CHANNELED_SPELL);

        if (!priority || !cast || cast->GetSpellInfo()->IsPositive())
            return false;
    }

    auto interrupt = [&](uint32 first)
    {
        if (!busy && !checkOnly)
            return TryCombatSpell(player, target, first);

        SpellInfo const* spell = ReadySpell(player, first);
        if (!spell || !player.IsWithinDistInMap(&target, spell->GetMaxRange(false, &player)) ||
            !player.IsWithinLOSInMap(&target) ||
            (spell->PowerType < uint32(MAX_POWERS) && spell->PowerType != POWER_RUNE &&
             int32(player.GetPower(Powers(spell->PowerType))) < spell->CalcPowerCost(&player, spell->GetSchoolMask())))
            return false;

        if (checkOnly)
            return true;

        player.InterruptNonMeleeSpells(false);
        return player.CastSpell(&target, spell, false) == SPELL_CAST_OK;
    };

    switch (player.getClass())
    {
        case CLASS_WARRIOR:
            return (player.GetShapeshiftForm() == FORM_BERSERKERSTANCE && interrupt(Pummel)) || interrupt(ShieldBash);
        case CLASS_PALADIN:
            return interrupt(31935) || interrupt(853);
        case CLASS_DEATH_KNIGHT:
            return interrupt(MindFreeze) || interrupt(Strangulate);
        case CLASS_ROGUE:
            return interrupt(Kick);
        case CLASS_SHAMAN:
            return interrupt(WindShear);
        case CLASS_MAGE:
            return interrupt(2139);
        case CLASS_PRIEST:
            return interrupt(15487);
        case CLASS_HUNTER:
            return interrupt(SilencingShot);
        case CLASS_DRUID:
            return interrupt(16979) || interrupt(Bash);
        default:
            return false;
    }
}

void PlanRaidTanks(Player& player, Player& owner, EncounterPlan& plan, Unit* boss, std::vector<Unit*> adds)
{
    std::ranges::sort(adds, {}, [](Unit const* add) { return add->GetGUID().GetRawValue(); });
    auto const tanks = EncounterTanks(player, owner);
    if (tanks.size() <= 1)
    {
        auto const loose = std::ranges::find_if(adds, [&](Unit const* add)
        {
            return AllyUnderAttack(player, owner, *add);
        });
        plan.Target = loose != adds.end() ? *loose : boss ? boss : adds.empty() ? nullptr : adds.front();
    }
    else
    {
        if (boss)
            adds.insert(adds.begin(), boss);

        plan.Target = AssignTankTarget(player, tanks, adds);
        plan.Hold = !plan.Target && !adds.empty();
    }
    plan.Taunt = plan.Target != nullptr;
}

void PlanFlee(Player& player, Position const& danger, EncounterPlan& plan)
{
    Position destination = player.GetPosition();
    float const away = danger.GetAbsoluteAngle(destination) - player.GetOrientation();
    player.MovePositionToFirstCollision(destination, 12.0f, away);
    if (player.GetExactDist2d(destination) > 2.0f)
        plan.MoveTo = destination;
}

void PlanMistressKiss(Player& player, Player& owner, BotTalentBuild const& build, Creature& boss,
    EncounterPlan& plan)
{
    // The first spell with a cast time triggers the Kiss and locks its school.
    uint32 decoy = 0;
    switch (player.getClass())
    {
        case CLASS_PRIEST: decoy = build.Role == BotRole::Healer ? MindBlast : 585; break; // Smite.
        case CLASS_SHAMAN: decoy = LavaBurst; break;
        case CLASS_MAGE: decoy = build.PrimaryTree == 1 ? 116 : 133; break; // Frostbolt or Fireball.
        case CLASS_WARLOCK: decoy = 5676; break; // Searing Pain.
        case CLASS_DRUID:
            if (build.Role != BotRole::Healer)
                decoy = 2912; // Starfire.
            break;
        default: break;
    }

    plan.Hold = true;
    if (Spell const* cast = player.GetCurrentSpell(CURRENT_GENERIC_SPELL);
        decoy && cast && sSpellMgr->GetFirstSpellInChain(cast->GetSpellInfo()->Id) == decoy)
    {
        plan.PreserveChannel = true;
        return;
    }

    plan.CancelCast = true;
    if (build.Role == BotRole::Healer)
    {
        Unit* ally = plan.Target ? plan.Target : SelectHealingTarget(player, owner);
        if (ally)
        {
            uint32 instant = 0;
            switch (player.getClass())
            {
                case CLASS_PALADIN: instant = HolyShock; break;
                case CLASS_PRIEST:
                    instant = ally->HasAura(WeakenedSoul) ? Renew : PowerWordShield;
                    break;
                case CLASS_DRUID:
                    instant = ally->GetAuraOfRankedSpell(Rejuvenation) || ally->GetAuraOfRankedSpell(Regrowth)
                        ? Swiftmend : Rejuvenation;
                    break;
                case CLASS_SHAMAN: instant = Riptide; break;
                default: break;
            }

            if (instant && ReadySpell(player, instant) && !ally->GetAuraOfRankedSpell(instant))
            {
                plan.PrioritySpell = instant;
                plan.ActionTarget = ally;
                plan.UrgentAction = true;
                return;
            }
        }
    }

    SpellInfo const* spell = decoy ? ReadySpell(player, decoy) : nullptr;
    if (spell && spell->CheckShapeshift(player.GetShapeshiftForm()) == SPELL_CAST_OK)
    {
        plan.PrioritySpell = decoy;
        plan.ActionTarget = &boss;
        plan.UrgentAction = true;
    }
}

void PlanJaraxxus(Player& player, Player& owner, BotTalentBuild const& build, EncounterPlan& plan)
{
    constexpr uint32 InfernalVolcano = 34813, NetherPortal = 34825, MistressOfPain = 34826, FelflameInfernal = 34815;
    constexpr uint32 LegionFlame = 66197, LegionFlameTrail = 34784, IncinerateFlesh = 66237, NetherPower = 66228;
    constexpr uint32 MistressKiss = 66334;
    Creature* boss = player.GetInstanceScript()->GetCreature(JaraxxusData);
    if (!boss || !boss->IsAlive())
        return;

    auto const creatures = RaidCreatures(player, { InfernalVolcano, NetherPortal, MistressOfPain, FelflameInfernal,
        LegionFlameTrail });
    std::vector<Unit*> adds;
    Creature* spawner = nullptr;
    for (Creature* creature : creatures)
    {
        uint32 const entry = creature->GetEntry();
        if (entry == LegionFlameTrail)
            AddCircle(plan.Hazards, creature->GetPosition(), 3.0f);
        else if (CanAttack(player, *creature))
        {
            if (entry == NetherPortal || entry == InfernalVolcano)
                spawner = creature;
            else
                adds.push_back(creature);
        }
    }

    if (HasEncounterAura(player, LegionFlame) || HasEncounterAura(player, 66199))
    {
        Position const center(563.672974f, 139.571f, 393.837006f);
        // Run outward first, then keep moving along the edge while dropping the flames.
        if (center.GetExactDist2d(player.GetPosition()) < 29.0f)
            PlanFlee(player, center, plan);
        else
        {
            Position destination = player.GetPosition();
            float const tangent = center.GetAbsoluteAngle(destination) - player.GetOrientation() + float(M_PI) / 2.0f;
            player.MovePositionToFirstCollision(destination, 10.0f, tangent);
            if (player.GetExactDist2d(destination) > 2.0f)
                plan.MoveTo = destination;
        }
        plan.Hold = true;
        return;
    }

    if (IsCastingEncounterSpell(*boss, 66532))
        plan.InterruptTargets.push_back(boss);

    bool const kissed = player.GetMap()->IsHeroic() && HasEncounterAura(player, MistressKiss);
    if (HasEncounterAura(*boss, NetherPower) && !kissed)
    {
        switch (player.getClass())
        {
            case CLASS_MAGE: plan.PrioritySpell = 30449; break;
            case CLASS_SHAMAN: plan.PrioritySpell = 370; break;
            case CLASS_PRIEST: plan.PrioritySpell = 527; break;
            case CLASS_HUNTER: plan.PrioritySpell = TranquilizingShot; break;
            default: break;
        }
        plan.ActionTarget = boss;
    }

    if (build.Role == BotRole::Healer)
    {
        VisitHealingParty(player, owner, [&](Player& ally)
        {
            if (HasEncounterAura(ally, IncinerateFlesh))
                if (!plan.Target || ally.GetHealthPct() < plan.Target->GetHealthPct())
                    plan.Target = &ally;
        });
        if (kissed)
            PlanMistressKiss(player, owner, build, *boss, plan);
        else if (plan.Target)
        {
            plan.ActionTarget = plan.Target;
            switch (player.getClass())
            {
                case CLASS_PALADIN: plan.PrioritySpell = HolyLight; break;
                case CLASS_PRIEST: plan.PrioritySpell = GreaterHeal; break;
                case CLASS_DRUID: plan.PrioritySpell = player.HasSpell(Nourish) ? Nourish : Regrowth; break;
                case CLASS_SHAMAN: plan.PrioritySpell = HealingWave; break;
                default: break;
            }
        }
        return;
    }

    if (build.Role == BotRole::Tank)
        PlanRaidTanks(player, owner, plan, boss, std::move(adds));
    else
    {
        plan.Target = spawner ? spawner : adds.empty() ? boss : adds.front();
        if (kissed && GetCombatBehavior(build).Style == CombatStyle::Ranged && player.getClass() != CLASS_HUNTER)
            PlanMistressKiss(player, owner, build, *boss, plan);
    }
}

bool IsEncounterCrowdControlled(Unit const& champion)
{
    return champion.HasBreakableByDamageCrowdControlAura() || champion.HasConfuseAura() ||
           champion.HasFearAura() || champion.HasAura(33786);
}

namespace Champions
{
constexpr std::array Healers{ 34469u, 34465u, 34466u, 34470u, 34459u, 34445u, 34447u, 34444u };
constexpr std::array Melee{ 34461u, 34471u, 34472u, 34463u, 34475u, 34458u, 34456u, 34454u, 34455u, 34453u,
    35465u, 35610u }; // The felhunter and hunter pet can also chase a focused player.
constexpr uint32 Bladestorm = 65947, Hellfire = 65816, DivineShield = 66010, IceBlock = 65802;
constexpr uint32 HandOfProtection = 66009, DispersionAura = 65544, DeterrenceAura = 65871;
constexpr uint32 Bloodlust = 65980, Heroism = 65983, ChampionShield = 66099, EarthShield = 66063;

bool IsHealer(Unit const& champion)
{
    return std::ranges::find(Healers, champion.GetEntry()) != Healers.end();
}

bool IsMelee(Unit const& champion)
{
    return std::ranges::find(Melee, champion.GetEntry()) != Melee.end();
}

bool IsPet(Unit const& champion)
{
    return champion.GetEntry() == 35465 || champion.GetEntry() == 35610;
}

bool IsChampion(Unit const& unit)
{
    return unit.IsCreature() && unit.GetEntry() >= 34441 && unit.GetEntry() <= 34475;
}

bool IsDisabled(Unit const& champion)
{
    return IsEncounterCrowdControlled(champion) || champion.IsCrowdControlled();
}

bool CanDamage(Unit const& champion, bool melee)
{
    return !IsEncounterCrowdControlled(champion) && !champion.HasAura(DivineShield) && !champion.HasAura(IceBlock) &&
        !champion.HasAura(DispersionAura) && (!melee || (!champion.HasAura(HandOfProtection) &&
                                                       !champion.HasAura(DeterrenceAura)));
}

struct Pressure
{
    uint32 Attackers = 0;
    uint32 Melee = 0;
};

Pressure GetPressure(Player const& ally, std::vector<Unit*> const& opponents)
{
    Pressure pressure;
    for (Unit const* enemy : opponents)
    {
        if (IsDisabled(*enemy))
            continue;

        bool const melee = IsMelee(*enemy);
        if (!ally.IsWithinDistInMap(enemy, melee ? 14.0f : 42.0f))
            continue;

        bool threatens = enemy->GetVictim() == &ally;
        for (CurrentSpellTypes type : { CURRENT_GENERIC_SPELL, CURRENT_CHANNELED_SPELL })
            if (Spell const* cast = enemy->GetCurrentSpell(type);
                cast && cast->getState() != SPELL_STATE_FINISHED && !cast->GetSpellInfo()->IsPositive() &&
                cast->m_targets.GetUnitTargetGUID() == ally.GetGUID())
                threatens = true;

        if (threatens)
        {
            ++pressure.Attackers;
            if (melee && !enemy->HasAuraType(SPELL_AURA_MOD_DISARM))
                ++pressure.Melee;
        }
    }

    return pressure;
}

bool NeedsInterrupt(Unit const& champion, bool heroic)
{
    for (CurrentSpellTypes type : { CURRENT_GENERIC_SPELL, CURRENT_CHANNELED_SPELL })
        if (Spell const* cast = champion.GetCurrentSpell(type); cast && cast->getState() != SPELL_STATE_FINISHED)
        {
            SpellInfo const* spell = cast->GetSpellInfo();
            if (spell->HasEffect(SPELL_EFFECT_HEAL) || spell->HasEffect(SPELL_EFFECT_HEAL_PCT) ||
                spell->HasAura(SPELL_AURA_PERIODIC_HEAL))
                return true;

            if (!spell->IsPositive())
                if (Unit const* target = cast->m_targets.GetUnitTarget(); target && target->IsPlayer() &&
                    (target->GetHealthPct() < (heroic ? 60.0f : 50.0f) ||
                        (heroic && (spell->HasAura(SPELL_AURA_MOD_FEAR) || spell->HasAura(SPELL_AURA_MOD_CONFUSE) ||
                            spell->HasAura(SPELL_AURA_MOD_STUN) || spell->HasAura(SPELL_AURA_MOD_SILENCE)))))
                    return true;
        }

    return false;
}

bool SetAction(Player& player, Unit& target, EncounterPlan& plan, std::initializer_list<uint32> abilities,
    bool urgent = false)
{
    for (uint32 ability : abilities)
    {
        SpellInfo const* spell = ReadySpell(player, ability);
        if (!spell || spell->CheckShapeshift(player.GetShapeshiftForm()) != SPELL_CAST_OK ||
            (spell->PowerType < uint32(MAX_POWERS) && spell->PowerType != POWER_RUNE &&
             int32(player.GetPower(Powers(spell->PowerType))) <
                 spell->CalcPowerCost(&player, spell->GetSchoolMask())))
            continue;

        bool const friendly = player.IsFriendlyTo(&target);
        if (friendly && target.GetAuraOfRankedSpell(ability))
            continue;

        if (&target != &player && (!player.IsWithinDistInMap(&target, spell->GetMaxRange(friendly, &player)) ||
                                   !player.IsWithinLOSInMap(&target)))
            continue;

        plan.PrioritySpell = ability;
        plan.ActionTarget = &target;
        plan.UrgentAction = urgent;
        return true;
    }

    return false;
}

bool PlanSelfDefense(Player& player, EncounterPlan& plan, Pressure pressure)
{
    if (player.HasFearAura() || player.HasAuraType(SPELL_AURA_MOD_CHARM) || player.HasConfuseAura() ||
        player.HasAuraType(SPELL_AURA_MOD_STUN))
    {
        if (player.HasFearAura() && SetAction(player, player, plan, { 18499, 7744 }, true))
            return true; // Berserker Rage or Will of the Forsaken.

        if (SetAction(player, player, plan, { 59752 }, true)) // Every Man for Himself.
            return true;

        if (player.IsCrowdControlled() && player.getClass() != CLASS_PALADIN &&
            player.getClass() != CLASS_DEATH_KNIGHT && player.getClass() != CLASS_PRIEST &&
            player.getClass() != CLASS_DRUID)
            return false;
    }

    if (pressure.Melee && player.HasRootAura() && player.GetHealthPct() < 80.0f &&
        (SetAction(player, player, plan, { 20589 }, true) || // Escape Artist.
         (player.getClass() == CLASS_PALADIN && SetAction(player, player, plan, { 1044 }, true))))
        return true;

    float const health = player.GetHealthPct();
    if ((!pressure.Attackers && health >= 25.0f) || health >= (pressure.Attackers >= 2 ? 76.0f : 52.0f))
        return false;

    constexpr uint32 activeDefenses[]{ ShieldWall, LastStand, 55694, 642, DivineProtection, 19263,
        Evasion, 31224, Dispersion, PainSuppression, GuardianSpirit, AntiMagicShell, IceboundFortitude,
        VampiricBlood, 30823, 45438, Barkskin, SurvivalInstincts };
    if (std::ranges::any_of(activeDefenses, [&](uint32 spell) { return player.HasAura(spell); }))
        return false;

    switch (player.getClass())
    {
        case CLASS_WARRIOR:
            if (player.GetShield(true) && player.GetShapeshiftForm() == FORM_DEFENSIVESTANCE &&
                SetAction(player, player, plan, { ShieldWall }, true))
                return true;

            return SetAction(player, player, plan, { LastStand, 55694 }, true); // Enraged Regeneration.
        case CLASS_PALADIN:
            if (player.HasAura(Forbearance))
                return false;

            return health < 34.0f
                ? SetAction(player, player, plan, { 642, DivineProtection, LayOnHands }, true)
                : SetAction(player, player, plan, { DivineProtection }, true);
        case CLASS_HUNTER:
            return SetAction(player, player, plan, { 19263 }, true); // Deterrence.
        case CLASS_ROGUE:
            if (pressure.Melee && SetAction(player, player, plan, { Evasion }, true))
                return true;

            return pressure.Attackers > pressure.Melee && SetAction(player, player, plan, { 31224 }, true);
        case CLASS_PRIEST:
            if (SetAction(player, player, plan, { Dispersion, PainSuppression, GuardianSpirit }, true))
                return true;

            return !player.HasAura(WeakenedSoul) && SetAction(player, player, plan, { PowerWordShield }, true);
        case CLASS_DEATH_KNIGHT:
            if (pressure.Attackers > pressure.Melee && SetAction(player, player, plan, { AntiMagicShell }, true))
                return true;

            return SetAction(player, player, plan, { IceboundFortitude, VampiricBlood, RuneTap }, true);
        case CLASS_SHAMAN:
            return SetAction(player, player, plan, { 30823 }, true); // Shamanistic Rage.
        case CLASS_MAGE:
            if (health < 35.0f && !player.HasAura(41425) && SetAction(player, player, plan, { 45438 }, true))
                return true; // Ice Block, when Hypothermia has worn off.

            return SetAction(player, player, plan, { 11426, 1463 }, true); // Ice Barrier or Mana Shield.
        case CLASS_WARLOCK:
            // Shadow Ward is useful when casters have joined the focus.
            return pressure.Attackers > pressure.Melee && SetAction(player, player, plan, { 6229 }, true);
        case CLASS_DRUID:
            return SetAction(player, player, plan, { Barkskin, SurvivalInstincts }, true);
        default:
            return false;
    }
}

Player* PlanHealing(Player& player, Player& owner, std::vector<Unit*> const& opponents, EncounterPlan& plan)
{
    Player* selected = nullptr;
    Pressure selectedPressure;
    float bestScore = 0.0f;
    VisitHealingParty(player, owner, [&](Player& ally)
    {
        Pressure const pressure = GetPressure(ally, opponents);
        float const health = ally.GetHealthPct();
        if (health >= 95.0f && pressure.Attackers < 2)
            return;

        bool const reachable = player.IsWithinDistInMap(&ally, 38.0f) && player.IsWithinLOSInMap(&ally);
        float const score = (100.0f - health) + float(pressure.Attackers) * 12.0f + float(pressure.Melee) * 4.0f +
            (health < 30.0f ? 30.0f : 0.0f) - (reachable ? 0.0f : 55.0f);
        if (score > bestScore)
        {
            selected = &ally;
            selectedPressure = pressure;
            bestScore = score;
        }
    });

    if (!selected)
        return nullptr;

    plan.Target = selected;
    float const health = selected->GetHealthPct();
    float const rescueHealth = player.GetMap()->IsHeroic() ? 82.0f : 65.0f;
    if (!plan.UrgentAction && selectedPressure.Attackers &&
        health < (selectedPressure.Attackers >= 2 ? rescueHealth : 40.0f))
    {
        if (player.getClass() == CLASS_PRIEST && !selected->HasAura(PainSuppression) &&
            !selected->HasAura(GuardianSpirit))
            SetAction(player, *selected, plan, { PainSuppression, GuardianSpirit }, true);
        else if (player.getClass() == CLASS_PALADIN)
        {
            if ((health < 23.0f && SetAction(player, *selected, plan, { LayOnHands }, true)) ||
                (selected != &player && selectedPressure.Melee >= 2 && health < 39.0f &&
                 !(PartyRole(*selected) & lfg::PLAYER_ROLE_TANK) && !selected->HasAura(Forbearance) &&
                 SetAction(player, *selected, plan, { 1022 }, true))) // Hand of Protection.
                return selected;

            if (selected != &player && health >= 25.0f && player.GetHealthPct() > 70.0f &&
                !selected->HasAura(6940))
                SetAction(player, *selected, plan, { 6940 }, true); // Hand of Sacrifice.
        }
    }

    return selected;
}

void PlanKite(Player& player, Player& owner, BotTalentBuild const& build, EncounterPlan& plan,
    std::vector<Unit*> const& opponents, Pressure pressure)
{
    if (player.IsImmobilizedState() || !pressure.Melee || build.Role == BotRole::Tank)
        return;

    bool const ranged = GetCombatBehavior(build).Style != CombatStyle::Melee;
    float const threshold = pressure.Melee > 1 && player.GetMap()->IsHeroic() ? (ranged ? 85.0f : 65.0f) :
        ranged ? (pressure.Melee > 1 ? 78.0f : 53.0f) : 40.0f;
    if (player.GetHealthPct() >= threshold)
        return;

    // Keep casting when there is merely a pursuer at range; kite only to gain distance from contact.
    std::vector<GroundHazard> escape = plan.Hazards;
    for (Unit* enemy : opponents)
        if (IsMelee(*enemy) && enemy->GetVictim() == &player && !IsDisabled(*enemy) &&
            player.IsWithinDistInMap(enemy, 14.0f))
            AddCircle(escape, *enemy, 9.0f, enemy->GetGUID());

    float const current = HazardClearance(player, escape);
    if (current >= 0.0f)
        return;

    Player const* anchor = nullptr;
    VisitHealingParty(player, owner, [&](Player& ally)
    {
        if (&ally != &player && !ally.IsCrowdControlled() &&
            ((PartyRole(ally) & lfg::PLAYER_ROLE_HEALER) || (&ally == &owner && ally.HasHealSpec())) &&
            (!anchor || player.GetExactDistSq(ally) < player.GetExactDistSq(*anchor)))
            anchor = &ally;
    });

    float bestScore = current;
    for (uint8 direction = 0; direction < 16; ++direction)
    {
        Position point = player.GetPosition();
        player.MovePositionToFirstCollision(point, 12.0f, float(direction) * float(M_PI) / 8.0f);
        if (player.GetExactDist2d(point) < 5.0f ||
            std::abs(point.GetPositionZ() - player.GetPositionZ()) > 2.5f ||
            HazardClearance(point, plan.Hazards) < 0.0f)
            continue;

        if (anchor && (point.GetExactDist2d(*anchor) > std::max(34.0f, player.GetExactDist2d(*anchor)) ||
                       !anchor->IsWithinLOS(point.GetPositionX(), point.GetPositionY(), point.GetPositionZ())))
            continue;

        float const score = HazardClearance(point, escape);
        if (score > bestScore + 0.5f)
        {
            bestScore = score;
            plan.MoveTo = point;
        }
    }
}

bool CanControl(Player& player, Player& owner, Unit& enemy, uint32 ability, bool breakable)
{
    if (IsDisabled(enemy) || enemy.HasAura(Bladestorm) || !CanDamage(enemy, false) ||
        (breakable && (enemy.HasAuraType(SPELL_AURA_PERIODIC_DAMAGE) ||
                       enemy.HasAuraType(SPELL_AURA_PERIODIC_DAMAGE_PERCENT))))
        return false;

    SpellInfo const* spell = ReadySpell(player, ability);
    if (!spell)
        return false;

    DiminishingGroup const group = GetDiminishingReturnsGroupForSpell(spell, false);
    if (group != DIMINISHING_NONE && enemy.GetDiminishing(group) >= GetDiminishingReturnsMaxLevel(group))
        return false;

    bool assigned = false;
    VisitHealingParty(player, owner, [&](Player const& ally)
    {
        if (&ally == &player)
            return;

        if (Spell const* cast = ally.GetCurrentSpell(CURRENT_GENERIC_SPELL);
            cast && cast->getState() != SPELL_STATE_FINISHED &&
            cast->m_targets.GetUnitTargetGUID() == enemy.GetGUID() &&
            GetDiminishingReturnsGroupForSpell(cast->GetSpellInfo(), false) != DIMINISHING_NONE)
            assigned = true;
    });
    return !assigned;
}

bool PlanPeel(Player& player, Player& owner, Unit& enemy, EncounterPlan& plan, bool longControl)
{
    uint32 control = 0;
    if (longControl)
    {
        switch (player.getClass())
        {
            case CLASS_MAGE: control = 118; break; // Polymorph.
            case CLASS_WARLOCK: control = 5782; break; // Fear.
            case CLASS_SHAMAN: control = 51514; break; // Hex.
            case CLASS_DRUID:
                if (!player.GetShapeshiftForm() || player.GetShapeshiftForm() == FORM_MOONKIN ||
                    player.GetShapeshiftForm() == FORM_TREE)
                    control = 33786; // Cyclone.
                break;
            case CLASS_ROGUE: control = 2094; break; // Blind.
            default: break;
        }
        if (control && CanControl(player, owner, enemy, control, control != 33786) &&
            SetAction(player, enemy, plan, { control }))
            return true;
    }

    control = 0;
    switch (player.getClass())
    {
        case CLASS_WARRIOR:
            if (IsMelee(enemy) && !IsPet(enemy) && !enemy.HasAuraType(SPELL_AURA_MOD_DISARM) &&
                ReadySpell(player, 676))
                control = 676; // Disarm.
            else
                control = ConcussionBlow;
            break;
        case CLASS_ROGUE:
            if (IsMelee(enemy) && !IsPet(enemy) && !enemy.HasAuraType(SPELL_AURA_MOD_DISARM))
                control = 51722; // Dismantle.
            break;
        case CLASS_PALADIN: control = HammerOfJustice; break;
        case CLASS_PRIEST: control = 64044; break; // Psychic Horror.
        case CLASS_WARLOCK: control = 6789; break; // Death Coil.
        case CLASS_DEATH_KNIGHT:
            if (IsMelee(enemy) && !enemy.HasAuraType(SPELL_AURA_MOD_DECREASE_SPEED) &&
                !enemy.IsImmobilizedState())
                control = 45524; // Chains of Ice.
            break;
        case CLASS_HUNTER:
        case CLASS_SHAMAN:
            if (IsMelee(enemy) && !enemy.HasAuraType(SPELL_AURA_MOD_DECREASE_SPEED) &&
                !enemy.IsImmobilizedState())
                control = player.getClass() == CLASS_HUNTER ? 5116 : 8056; // Concussive Shot or Frost Shock.
            break;
        case CLASS_DRUID:
            control = player.GetShapeshiftForm() == FORM_DIREBEAR || player.GetShapeshiftForm() == FORM_BEAR
                ? Bash : 0;
            break;
        default: control = 0; break;
    }
    return control && CanControl(player, owner, enemy, control, false) && SetAction(player, enemy, plan, { control });
}

bool PlanOffensiveUtility(Player& player, Unit& focus, EncounterPlan& plan)
{
    if (focus.HasAura(ChampionShield) || focus.HasAura(EarthShield) ||
        focus.HasAura(Bloodlust) || focus.HasAura(Heroism) ||
        focus.HasAura(HandOfProtection) || focus.HasAura(66065) || focus.HasAura(66093))
    {
        switch (player.getClass())
        {
            case CLASS_MAGE: return SetAction(player, focus, plan, { 30449 }); // Spellsteal.
            case CLASS_SHAMAN: return SetAction(player, focus, plan, { 370 }); // Purge.
            case CLASS_PRIEST: return SetAction(player, focus, plan, { DispelMagic });
            case CLASS_HUNTER: return SetAction(player, focus, plan, { TranquilizingShot });
            default: break;
        }
    }

    if (focus.GetAuraOfRankedSpell(MortalStrike) || focus.GetAuraOfRankedSpell(19434))
        return false;

    if (player.getClass() == CLASS_WARRIOR)
        return SetAction(player, focus, plan, { MortalStrike });

    if (player.getClass() == CLASS_HUNTER)
        return SetAction(player, focus, plan, { 19434 }); // Aimed Shot.

    return false;
}

Player* PressuredAlly(Player const& player, Player const& owner, Unit const& enemy)
{
    Unit* victim = enemy.GetVictim();
    Player* ally = victim ? victim->ToPlayer() : nullptr;
    if (!ally || !ally->IsAlive() || !player.IsWithinDistInMap(ally, 45.0f) ||
        (ally != &player && ally != &owner && (!player.GetGroup() || player.GetGroup() != ally->GetGroup())))
        return nullptr;

    return ally;
}

Unit* SharedFocus(Player& player, std::vector<Unit*> const& opponents)
{
    struct Focus
    {
        ObjectGuid Target;
        TimePoint Until{};
    };
    static thread_local std::map<std::pair<uint32, ObjectGuid>, Focus> active;
    TimePoint const now = GameTime::Now();
    std::erase_if(active, [&](auto const& entry) { return entry.second.Until <= now; });
    Group const* group = player.GetGroup();
    Focus& focus = active[{ player.GetInstanceId(), group ? group->GetGUID() : player.GetGUID() }];
    Unit* held = focus.Target ? ObjectAccessor::GetUnit(player, focus.Target) : nullptr;
    auto eligible = [](Unit const* enemy)
    {
        return enemy && enemy->IsAlive() && IsChampion(*enemy) && CanDamage(*enemy, false);
    };
    if (eligible(held))
        return held;

    Unit* best = nullptr;
    auto score = [](Unit const& enemy)
    {
        return std::tuple(enemy.GetHealthPct() >= 18.0f, !IsHealer(enemy),
            enemy.GetHealthPct(), enemy.GetGUID().GetRawValue());
    };
    for (Unit* enemy : opponents)
        if (eligible(enemy) && (!best || score(*enemy) < score(*best)))
            best = enemy;

    focus = { best ? best->GetGUID() : ObjectGuid::Empty, now + Seconds{4} };
    return best;
}

bool PlanFriendlyDispel(Player& player, Player& owner, std::vector<Unit*> const& opponents, EncounterPlan& plan)
{
    Player* target = nullptr;
    uint32 ability = 0;
    int best = 0;
    for (uint32 first : { 527u, 528u, 552u, 4987u, 1152u, 2782u, 2893u, 475u, 51886u, 526u })
    {
        SpellInfo const* spell = ReadySpell(player, first);
        if (!spell)
            continue;
        uint32 mask = 0;
        for (SpellEffectInfo const& effect : spell->Effects)
            if (effect.Effect == SPELL_EFFECT_DISPEL)
                mask |= SpellInfo::GetDispelMask(DispelType(effect.MiscValue));
        if (!mask)
            continue;

        VisitHealingParty(player, owner, [&](Player& ally)
        {
            if ((!player.IsWithinDistInMap(&ally, spell->GetMaxRange(true, &player)) ||
                !player.IsWithinLOSInMap(&ally)) && &ally != &player)
                return;
            if ((mask & SpellInfo::GetDispelMask(DISPEL_MAGIC)) && ally.HasAura(ChampionUnstableAffliction))
                return;

            DispelChargesList auras;
            ally.GetDispellableAuraList(&player, mask, auras, spell);
            int const pressure = int(GetPressure(ally, opponents).Attackers);
            for (auto const& entry : auras)
            {
                SpellInfo const* aura = entry.first->GetSpellInfo();
                bool const control = aura->HasAura(SPELL_AURA_MOD_FEAR) || aura->HasAura(SPELL_AURA_MOD_STUN) ||
                    aura->HasAura(SPELL_AURA_MOD_CONFUSE) || aura->HasAura(SPELL_AURA_MOD_SILENCE) ||
                    aura->HasAura(SPELL_AURA_MOD_ROOT);
                bool const dot = aura->HasAura(SPELL_AURA_PERIODIC_DAMAGE) ||
                    aura->HasAura(SPELL_AURA_PERIODIC_DAMAGE_PERCENT);
                if (!control && (!pressure || (!dot && !aura->HasAura(SPELL_AURA_MOD_HEALING_PCT))))
                    continue;
                int const score = (control ? 100 : 35) + pressure * 15 + int(100.0f - ally.GetHealthPct()) / 3 +
                    (control && (PartyRole(ally) & lfg::PLAYER_ROLE_HEALER) ? 80 : 0);
                if (score > best)
                {
                    best = score;
                    target = &ally;
                    ability = first;
                }
            }
        });
    }
    return target && SetAction(player, *target, plan, { ability }, best >= 160);
}

bool AssignedInterrupt(Player& player, Player& owner, Unit& enemy)
{
    if (!TryEncounterInterrupt(player, enemy, true, true))
        return false;
    auto score = [&](Player const& candidate)
    {
        return std::tuple(bool(PartyRole(candidate) & lfg::PLAYER_ROLE_HEALER),
            candidate.GetExactDistSq(&enemy), candidate.GetGUID().GetRawValue());
    };
    uint32 ahead = 0;
    VisitHealingParty(player, owner, [&](Player& candidate)
    {
        if (&candidate != &player && IsManagedBot(candidate) && score(candidate) < score(player) &&
            TryEncounterInterrupt(candidate, enemy, true, true))
            ++ahead;
    });
    if (!ahead)
        return true;

    Spell* cast = enemy.GetCurrentSpell(CURRENT_GENERIC_SPELL);
    if (!cast)
        cast = enemy.GetCurrentSpell(CURRENT_CHANNELED_SPELL);
    return ahead == 1 && cast && cast->GetCastTimeRemaining() <= 500;
}

void Plan(Player& player, Player& owner, BotTalentBuild const& build, EncounterPlan& plan)
{
    std::vector<Unit*> opponents;
    auto visit = [&](Unit& enemy)
    {
        if ((IsChampion(enemy) || IsPet(enemy)) &&
            player.IsWithinDistInMap(&enemy, CombatAssistRange) &&
            std::ranges::find(opponents, &enemy) == opponents.end())
            opponents.push_back(&enemy);
    };
    VisitOpponents(player, player, visit, true);
    VisitOpponents(player, owner, visit, true);
    VisitHealingParty(player, owner, [&](Player const& ally)
    {
        if (&ally != &player && &ally != &owner)
            VisitOpponents(player, ally, visit, true);
    });

    if (opponents.empty())
        return;

    for (Unit* enemy : opponents)
    {
        if (enemy->HasAura(Bladestorm))
            AddCircle(plan.Hazards, *enemy, 8.0f, enemy->GetGUID());

        if (enemy->HasAura(Hellfire))
            AddCircle(plan.Hazards, *enemy, 10.0f, enemy->GetGUID());
    }

    bool const melee = GetCombatBehavior(build).Style == CombatStyle::Melee;
    auto canFocus = [&](Unit const& enemy)
    {
        return CanDamage(enemy, melee || build.Class == CLASS_HUNTER) &&
            (!melee || HazardClearance(enemy, plan.Hazards) >= 0.0f);
    };
    auto focusScore = [&](Unit const* enemy)
    {
        uint8 const priority = IsPet(*enemy) ? 3 : enemy->GetHealthPct() < 18.0f ? 0 : IsHealer(*enemy) ? 1 : 2;
        return std::tuple(!canFocus(*enemy), priority, enemy->GetHealthPct(), enemy->GetGUID().GetRawValue());
    };
    std::ranges::sort(opponents, {}, focusScore);
    Unit* focus = canFocus(*opponents.front()) ? opponents.front() : nullptr;
    bool const heroic = player.GetMap()->IsHeroic();
    Unit* shared = heroic ? SharedFocus(player, opponents) : nullptr;
    if (shared && canFocus(*shared) && std::ranges::find(opponents, shared) != opponents.end())
        focus = shared;
    if (Guardian* pet = player.GetGuardianPet(); pet && pet->GetVictim() &&
        IsEncounterCrowdControlled(*pet->GetVictim()))
        StopCombatPet(player);

    Pressure const pressure = GetPressure(player, opponents);
    PlanSelfDefense(player, plan, pressure);
    PlanKite(player, owner, build, plan, opponents, pressure);
    Player* patient = nullptr;
    if (build.Role == BotRole::Healer)
        patient = PlanHealing(player, owner, opponents, plan);
    else
    {
        plan.Target = focus;
        plan.Hold = !focus;
    }

    // Preserve sustained healing while a raid member is being burned down.
    bool const savingPatient = patient && patient->GetHealthPct() < 55.0f && GetPressure(*patient, opponents).Attackers;
    if (plan.UrgentAction)
        return;

    for (Unit* enemy : opponents)
        if ((!savingPatient || heroic) && CanKick(*enemy) && NeedsInterrupt(*enemy, heroic) &&
            (!heroic || AssignedInterrupt(player, owner, *enemy)))
            plan.InterruptTargets.push_back(enemy);

    plan.PrioritizeInterrupts = true;
    if (heroic && plan.InterruptTargets.empty() && PlanFriendlyDispel(player, owner, opponents, plan))
    {
        if (!savingPatient || plan.UrgentAction)
            return;
        plan.PrioritySpell = 0;
        plan.ActionTarget = nullptr;
    }
    if (savingPatient)
        return;
    std::vector<Unit*> peel;
    for (Unit* enemy : opponents)
        if (Player* ally = PressuredAlly(player, owner, *enemy); ally && !IsDisabled(*enemy) &&
            (!IsHealer(*enemy) || enemy != focus) &&
            (ally->GetHealthPct() < 72.0f || (PartyRole(*ally) & lfg::PLAYER_ROLE_HEALER) ||
                (heroic && GetPressure(*ally, opponents).Attackers >= 2)) &&
            (IsMelee(*enemy) || enemy->IsNonMeleeSpellCast(false)))
            peel.push_back(enemy);

    std::ranges::sort(peel, [&](Unit const* lhs, Unit const* rhs)
    {
        auto const score = [&](Unit const* enemy)
        {
            Player const* ally = enemy->GetVictim()->ToPlayer();
            return std::tuple(ally->GetHealthPct(), !(PartyRole(*ally) & lfg::PLAYER_ROLE_HEALER),
                enemy->GetExactDist2d(*ally), enemy->GetGUID().GetRawValue());
        };
        return score(lhs) < score(rhs);
    });

    if (build.Role == BotRole::Tank)
    {
        std::vector<GroundHazard> fixedHazards;
        for (GroundHazard const& hazard : plan.Hazards)
            if (!hazard.MovingSource)
                fixedHazards.push_back(hazard);

        for (Unit const* enemy : opponents)
            if (IsMelee(*enemy) && enemy->GetVictim() == &player && HazardClearance(*enemy, fixedHazards) < 0.0f &&
                HazardClearance(player, plan.Hazards) < 7.0f)
            {
                plan.MoveTo = EscapeHazards(player, plan.Hazards, 7.0f);
                if (plan.MoveTo)
                    return;
            }

        auto const tanks = EncounterTanks(player, owner);
        if (Unit* threat = AssignTankTarget(player, tanks, peel, std::min<std::size_t>(peel.size(), 1)))
        {
            plan.Target = threat;
            plan.Taunt = threat->GetVictim() != &player && CanDamage(*threat, true);
            if (HazardClearance(*threat, plan.Hazards) < 0.0f && !player.IsWithinMeleeRange(threat))
            {
                plan.HoldTaunt = plan.Taunt ? threat : nullptr;
                plan.Target = focus != threat ? focus : nullptr;
                plan.Hold = !plan.Target;
                plan.Taunt = false;
            }

            if (PlanPeel(player, owner, *threat, plan, false))
                return;
        }
    }

    if (plan.Hold)
        return;

    for (Unit* threat : peel)
        if (PlanPeel(player, owner, *threat, plan, threat != (shared ? shared : focus)))
            return;

    if (focus && build.Role != BotRole::Healer && PlanOffensiveUtility(player, *focus, plan))
        return;

    // Take spare healers out of the fight independently of the current peel target.
    for (Unit* enemy : opponents)
        if (enemy != (shared ? shared : focus) && IsHealer(*enemy) && PlanPeel(player, owner, *enemy, plan, true))
            return;
}
}

bool HasHeroicChampionFocus(Player const& player, Unit const& attacker)
{
    if (player.GetMapId() != TrialOfTheCrusader || !player.GetMap()->IsHeroic() || !Champions::IsChampion(attacker))
        return false;
    InstanceScript* instance = player.GetInstanceScript();
    if (!instance || instance->GetBossState(FactionChampions) != IN_PROGRESS)
        return false;

    std::vector<Unit*> champions;
    VisitOpponents(player, player, [&](Unit& opponent)
    {
        if (Champions::IsChampion(opponent))
            champions.push_back(&opponent);
    }, true);
    return Champions::GetPressure(player, champions).Attackers >= 2;
}

void PlanTwinValkyr(Player& player, Player& owner, BotTalentBuild const& build, EncounterPlan& plan)
{
    constexpr uint32 LightEssence = 65686, DarkEssence = 65684, LightNpc = 34568, DarkNpc = 34567;
    constexpr uint32 LightOrb = 34630, DarkOrb = 34628, LightTouch = 67297, DarkTouch = 67282;
    InstanceScript* instance = player.GetInstanceScript();
    Creature* light = instance->GetCreature(LightbaneData);
    Creature* dark = instance->GetCreature(DarkbaneData);
    if (!light || !dark || !light->IsAlive() || !dark->IsAlive())
        return;

    bool const lightVortex = IsCastingEncounterSpell(*light, 66046);
    bool const darkVortex = IsCastingEncounterSpell(*dark, 66058);
    bool const lightColor = HasEncounterAura(player, LightEssence);
    bool const darkColor = HasEncounterAura(player, DarkEssence);
    bool const lightShield = HasEncounterAura(*light, 65858);
    bool const darkShield = HasEncounterAura(*dark, 65874);
    bool const lightPact = IsCastingEncounterSpell(*light, 65876) || lightShield;
    bool const darkPact = IsCastingEncounterSpell(*dark, 65875) || darkShield;
    if (lightPact && !lightShield)
        plan.InterruptTargets.push_back(light);
    else if (darkPact && !darkShield)
        plan.InterruptTargets.push_back(dark);

    plan.PrioritizeInterrupts = true;

    if (build.Role == BotRole::Tank)
        PlanRaidTanks(player, owner, plan, light, { dark });
    else if (build.Role != BotRole::Healer)
        plan.Target = lightPact ? light : darkPact ? dark : lightColor ? dark : light;

    uint32 desired = 0;
    if (lightVortex || darkVortex)
        desired = lightVortex ? LightEssence : DarkEssence;
    else if (HasEncounterAura(player, LightTouch))
        desired = LightEssence;
    else if (HasEncounterAura(player, DarkTouch))
        desired = DarkEssence;
    else if (player.GetMap()->IsHeroic() && build.Role == BotRole::Dps && (lightShield || darkShield))
        desired = lightShield ? DarkEssence : LightEssence;
    else if (!lightColor && !darkColor)
        desired = plan.Target == dark ? LightEssence : DarkEssence;

    Creature* essence = nullptr;
    for (Creature* creature : RaidCreatures(player, { LightNpc, DarkNpc, LightOrb, DarkOrb }))
    {
        uint32 const entry = creature->GetEntry();
        if ((entry == LightOrb && !lightColor) || (entry == DarkOrb && !darkColor))
            AddCircle(plan.Hazards, creature->GetPosition(), 7.0f);
        bool const matchesEssence = (entry == LightNpc && desired == LightEssence) ||
            (entry == DarkNpc && desired == DarkEssence);
        if (matchesEssence && (!essence || player.GetExactDistSq(*creature) < player.GetExactDistSq(*essence)))
            essence = creature;
    }

    if (!desired || HasEncounterAura(player, desired) || !essence)
        return;

    if (player.IsWithinDistInMap(essence, 4.0f) && player.IsWithinLOSInMap(essence))
        plan.SpellClickTarget = essence;
    else
    {
        plan.MoveTo = essence->GetPosition();
        plan.Hold = true;
    }
}

namespace AnubarakStrategy
{
constexpr uint32 Scarab = 34605, FrostSphere = 34606, Spike = 34660;
constexpr uint32 Pursued = 67574, Submerge = 65981, FrostModel = 66185, Swarm = 66118;
constexpr uint32 PenetratingCold = 66013, ShadowStrike = 66134;

bool OnPermafrost(Unit const& burrower, std::vector<DynamicObject*> const& ice)
{
    return !IsUnprotectedBurrower(burrower) && std::ranges::any_of(ice, [&](DynamicObject const* patch)
    {
        return patch->GetExactDist(burrower) <= patch->GetRadius();
    });
}

std::optional<Position> PullPosition(Player& tank, Unit const& burrower, std::vector<DynamicObject*> const& ice,
    EncounterPlan const& plan)
{
    // Keep the current stop while the server applies the ground aura.
    if (std::ranges::any_of(ice, [&](DynamicObject const* patch)
        { return patch->GetExactDist(burrower) < patch->GetRadius() - 1.0f; }))
        return std::nullopt;

    float bestDistance = CombatAssistRange;
    std::optional<Position> best;
    for (DynamicObject const* patch : ice)
    {
        float const radius = patch->GetRadius();
        // Stand on the far side so the burrower stops within the patch at its melee range.
        float const offset = std::max(radius * 0.65f, burrower.GetMeleeRange(&tank) - radius * 0.5f);
        float const bearing = burrower.GetAbsoluteAngle(patch);
        for (float adjustment : { 0.0f, -0.35f, 0.35f })
        {
            float const x = patch->GetPositionX() + offset * std::cos(bearing + adjustment);
            float const y = patch->GetPositionY() + offset * std::sin(bearing + adjustment);
            float const z = tank.GetMapHeight(x, y, patch->GetPositionZ() + 3.0f);
            Position const point(x, y, z);
            if (std::abs(z - patch->GetPositionZ()) > 2.5f || HazardClearance(point, plan.Hazards) < 0.0f ||
                !tank.IsWithinLOS(x, y, z))
                continue;

            float const distance = tank.GetExactDist(point) + std::abs(adjustment) * 3.0f;
            if (distance < bestDistance)
            {
                bestDistance = distance;
                best = point;
            }
        }
    }

    return best;
}

void PlanTanks(Player& player, Player& owner, Creature& boss, bool exposed, EncounterPlan& plan,
    std::vector<Unit*> const& burrowers, std::vector<DynamicObject*> const& ice)
{
    bool const heroic = player.GetMap()->IsHeroic();
    auto tanks = EncounterTanks(player, player);
    if (std::ranges::find(tanks, &player) == tanks.end())
        tanks.push_back(&player);

    if (exposed && boss.GetVictim() == &owner && &owner != &player && owner.HasTankSpec() &&
        std::ranges::find(tanks, &owner) == tanks.end())
        tanks.insert(tanks.begin(), &owner);

    Player const* mainTank = nullptr;
    if (exposed)
    {
        auto const current = std::ranges::find(tanks, boss.GetVictim());
        mainTank = current != tanks.end() ? *current : tanks.front();
    }

    // Keep a separate tank on Anub'arak when the raid has someone available for the adds.
    if (tanks.size() > 1 && mainTank)
        std::erase(tanks, mainTank);

    if (std::ranges::find(tanks, &player) == tanks.end())
    {
        plan.Target = &boss;
        plan.Taunt = boss.GetVictim() != &player;
        return;
    }

    Unit* loose = nullptr;
    Unit* towing = nullptr;
    Unit* ready = nullptr;
    std::vector<Player const*> pickupAssignments;
    for (std::size_t i = 0; i < burrowers.size(); ++i)
    {
        Unit* burrower = burrowers[i];
        Unit* victim = burrower->GetVictim();
        if (victim == &player)
        {
            if (OnPermafrost(*burrower, ice))
            {
                if (!ready || burrower->GetHealthPct() < ready->GetHealthPct())
                    ready = burrower;
            }
            else if (!towing || player.GetExactDist(*burrower) > player.GetExactDist(*towing))
                towing = burrower;
        }
        else if (std::ranges::find(tanks, victim) == tanks.end())
        {
            Player const* pickup = tanks[i % tanks.size()];
            if (heroic)
            {
                auto score = [&](Player const* tank)
                {
                    bool const inTauntRange = tank->IsWithinDistInMap(burrower, 30.0f) &&
                        tank->IsWithinLOSInMap(burrower);
                    return std::tuple(tank->IsCrowdControlled(), !inTauntRange,
                        std::ranges::count(pickupAssignments, tank),
                        tank->GetExactDistSq(burrower), tank->GetGUID());
                };
                pickup = *std::ranges::min_element(tanks, {}, score);
                pickupAssignments.push_back(pickup);
            }
            if (pickup == &player && (!loose || player.GetExactDist(*burrower) < player.GetExactDist(*loose)))
                loose = burrower;
        }
    }

    if (loose && player.IsWithinDistInMap(loose, heroic ? 30.0f : 28.0f) && player.IsWithinLOSInMap(loose))
    {
        plan.HoldTaunt = loose;
        plan.TauntWhileMoving = true;
    }

    if (towing || loose)
    {
        plan.Hold = true;
        if (heroic && loose && (!plan.HoldTaunt || !player.IsWithinMeleeRange(loose)))
        {
            Position point = player.GetPosition();
            float const distance = std::clamp(player.GetExactDist2d(loose) - 5.0f, 2.0f, 20.0f);
            player.MovePositionToFirstCollision(point, distance, player.GetRelativeAngle(loose));
            plan.MoveTo = point;
        }
        else if (towing && (!heroic || !loose))
        {
            if (auto point = PullPosition(player, *towing, ice, plan); point && player.GetExactDist(*point) > 1.0f)
                plan.MoveTo = point;
        }
        else if (loose && !plan.HoldTaunt)
        {
            Position point = player.GetPosition();
            float const distance = std::clamp(player.GetExactDist2d(loose) - 22.0f, 3.0f, 20.0f);
            player.MovePositionToFirstCollision(point, distance, player.GetRelativeAngle(loose));
            plan.MoveTo = point;
        }
        return;
    }

    if (ready)
    {
        plan.Target = ready;
        plan.ControlsPosition = true;
    }
    else if (mainTank == &player)
    {
        plan.Target = &boss;
        plan.Taunt = boss.GetVictim() != &player;
    }
    else
        plan.Hold = true;
}

void PlanPursuit(Player& player, Creature const& spike, std::vector<DynamicObject*> const& ice, EncounterPlan& plan)
{
    plan.Hold = true;
    auto const cover = std::ranges::find_if(ice, [&](DynamicObject const* patch)
    {
        return player.GetExactDist(patch) < patch->GetRadius() - 0.5f;
    });

    float const spikeDistance = player.GetExactDist2d(spike);
    float const minimumClearance = std::min(spikeDistance, 7.0f) - 0.5f;
    float best = CombatAssistRange;
    for (DynamicObject const* patch : ice)
    {
        if (cover != ice.end() && patch != *cover)
            continue;

        float const bearing = spike.GetAbsoluteAngle(patch);
        float const radius = patch->GetRadius() * 0.65f;
        for (float offset : { 0.0f, 0.9f, -0.9f })
        {
            float const x = patch->GetPositionX() + radius * std::cos(bearing + offset);
            float const y = patch->GetPositionY() + radius * std::sin(bearing + offset);
            float const z = player.GetMapHeight(x, y, patch->GetPositionZ() + 3.0f);
            Position const point(x, y, z);
            GroundHazard const path{ player.GetPosition(), point, 0.0f };
            if (patch->GetExactDist(point) >= patch->GetRadius() - 0.5f ||
                path.Clearance(spike) < minimumClearance || HazardClearance(point, plan.Hazards) < 0.0f ||
                !player.IsWithinLOS(x, y, z))
                continue;

            float const distance = player.GetExactDist(point);
            if (distance < best)
            {
                best = distance;
                plan.MoveTo = point;
            }
        }
    }

    if (plan.MoveTo && (cover == ice.end() || best > 1.0f))
        return;

    if (cover != ice.end())
    {
        // Stay on the far half of the patch until the spike reaches it and clears the mark.
        plan.MoveTo.reset();
        MotionMaster* motion = player.GetMotionMaster();
        if (motion->GetMotionSlotType(MOTION_SLOT_ACTIVE) == POINT_MOTION_TYPE)
        {
            motion->MovementExpiredOnSlot(MOTION_SLOT_ACTIVE);
            player.StopMoving();
        }
        return;
    }

    // Keep running while a sphere is falling, or go around the spike if it blocks the route to ice.
    float const away = spike.GetAbsoluteAngle(player.GetPosition()) - player.GetOrientation();
    float clearance = spikeDistance;
    for (float turn : { 0.0f, 0.6f, -0.6f, 1.2f, -1.2f, 1.6f, -1.6f })
    {
        Position point = player.GetPosition();
        player.MovePositionToFirstCollision(point, 14.0f, away + turn);
        float const distance = spike.GetExactDist2d(point);
        if (distance <= clearance || HazardClearance(point, plan.Hazards) < 0.0f)
            continue;

        clearance = distance;
        plan.MoveTo = point;
    }
}

void Plan(Player& player, Player& owner, BotTalentBuild const& build, EncounterPlan& plan)
{
    Creature* boss = player.GetInstanceScript()->GetCreature(AnubarakData);
    if (!boss || !boss->IsAlive())
        return;

    std::vector<Unit*> burrowers;
    std::vector<Unit*> scarabs;
    std::vector<DynamicObject*> ice;
    std::vector<Creature*> spheres;
    Creature* spike = nullptr;
    bool const pursued = HasEncounterAura(player, Pursued);
    std::size_t spheresFalling = 0;
    for (Creature* creature : RaidCreatures(player, { AnubarakBurrower, Scarab, FrostSphere, Spike }))
    {
        switch (creature->GetEntry())
        {
            case FrostSphere:
                // The sphere casts a persistent area spell once it lands. The area has its own object.
                if (DynamicObject* patch =
                    creature->GetDynObject(sSpellMgr->GetSpellIdForDifficulty(AnubarakPermafrost, creature)))
                    ice.push_back(patch);
                else if (CanAttack(player, *creature))
                    spheres.push_back(creature);
                else if (creature->HasUnitFlag(UNIT_FLAG_NOT_SELECTABLE) && !creature->HasAura(FrostModel))
                    ++spheresFalling;
                break;
            case Spike:
                spike = creature;
                if (!pursued)
                    AddCircle(plan.Hazards, creature->GetPosition(), 6.0f, creature->GetGUID());
                break;
            case AnubarakBurrower:
                if (CanAttack(player, *creature))
                {
                    burrowers.push_back(creature);
                    if (IsCastingEncounterSpell(*creature, ShadowStrike))
                        plan.InterruptTargets.push_back(creature);
                }
                break;
            case Scarab:
                if (CanAttack(player, *creature))
                    scarabs.push_back(creature);
                break;
        }
    }

    if (spike && pursued)
    {
        PlanPursuit(player, *spike, ice, plan);
        return;
    }

    plan.PrioritizeInterrupts = player.GetMap()->IsHeroic();
    bool const underground = spike || HasEncounterAura(*boss, Submerge);
    bool const exposed = CanAttack(player, *boss);
    bool const swarm = HasEncounterAura(*boss, Swarm) || HasEncounterAura(player, Swarm) ||
        (exposed && boss->GetHealthPct() < 30.0f);
    if (Guardian* pet = player.GetGuardianPet(); pet && pet->GetVictim() &&
        IsUnprotectedBurrower(*pet->GetVictim()))
        StopCombatPet(player);

    if (build.Role == BotRole::Healer)
    {
        if (swarm)
        {
            float best = 0.0f;
            VisitHealingParty(player, owner, [&](Player& ally)
            {
                bool const cold = HasEncounterAura(ally, PenetratingCold);
                bool const tank = (PartyRole(ally) & lfg::PLAYER_ROLE_TANK) || boss->GetVictim() == &ally;
                float const score = (cold ? 65.0f : tank ? 75.0f : 23.0f) - ally.GetHealthPct() + (cold ? 10.0f : 0.0f);
                if (score > best)
                {
                    best = score;
                    plan.Target = &ally;
                }
            });
            plan.Hold = !plan.Target;
        }
        return;
    }

    if (build.Role == BotRole::Tank)
    {
        if (burrowers.empty())
            PlanRaidTanks(player, owner, plan, exposed ? boss : nullptr, scarabs);
        else
        {
            std::ranges::sort(burrowers, {}, [](Unit const* add) { return add->GetGUID().GetRawValue(); });
            PlanTanks(player, owner, *boss, exposed, plan, burrowers, ice);
        }
        return;
    }

    Creature* sphere = nullptr;
    bool const heroicUnderground = underground && player.GetMap()->IsHeroic();
    bool const needsSphere = heroicUnderground ? ice.size() + spheresFalling < 2 : spheresFalling == 0;
    if (needsSphere && !spheres.empty() && GetCombatBehavior(build).Style == CombatStyle::Ranged)
    {
        Unit const* runner = underground && spike ? spike->GetVictim() : nullptr;
        Unit const& anchor = runner ? *runner : *boss;
        sphere = *std::ranges::min_element(spheres, {}, [&](Creature const* candidate)
        {
            return std::tuple(candidate->GetHealthPct() >= 100.0f, anchor.GetExactDist2dSq(candidate),
                candidate->GetGUID());
        });
    }

    if (underground && sphere && (heroicUnderground || ice.empty()))
    {
        plan.Target = sphere;
        return;
    }

    Unit* ready = nullptr;
    for (Unit* add : burrowers)
        if (OnPermafrost(*add, ice) &&
            (!player.GetMap()->IsHeroic() || (add->GetVictim() && add->GetVictim()->IsPlayer() &&
                ((PartyRole(*add->GetVictim()->ToPlayer()) & lfg::PLAYER_ROLE_TANK) ||
                    add->GetVictim()->ToPlayer()->HasTankSpec()))) &&
            (!ready || add->GetHealthPct() < ready->GetHealthPct()))
            ready = add;

    if (ready)
        plan.Target = ready;
    else if (!underground && sphere && ice.empty() && !burrowers.empty())
        plan.Target = sphere;
    else if (!scarabs.empty() && (!exposed || !swarm || player.GetMap()->IsHeroic()))
        plan.Target = scarabs.front();
    else if (!underground && sphere && ice.size() < 2 && !swarm)
        plan.Target = sphere;
    else if (exposed)
        plan.Target = boss;
    else if (!burrowers.empty() || heroicUnderground)
        plan.Hold = true;
}

void TryBurrowerPickup(Player& player, Unit& target)
{
    if (target.GetVictim() == &player || player.IsNonMeleeSpellCast(false))
        return;

    // Use an immediate threat ability when the taunt is unavailable or the add has no victim yet.
    switch (player.getClass())
    {
        case CLASS_WARRIOR:
            if (!TryCombatSpell(player, target, 57755)) // Heroic Throw.
                TryCombatSpell(player, target, ShieldSlam);
            break;
        case CLASS_PALADIN:
            if (!TryCombatSpell(player, target, AvengersShield))
                TryCombatSpell(player, target, HandOfReckoning);
            break;
        case CLASS_DEATH_KNIGHT:
            if (!TryCombatSpell(player, target, DeathGrip))
                TryCombatSpell(player, target, IcyTouch);
            break;
        case CLASS_DRUID:
            TryCombatSpell(player, target, FeralFaerieFire);
            break;
    }
}
}

void PlanTrialShamanHaste(Player& player, Player& owner, InstanceScript& instance, uint32 encounter,
    EncounterPlan& plan)
{
    if (player.getClass() != CLASS_SHAMAN || plan.PrioritySpell || plan.Hold || plan.MoveTo ||
        plan.SpellClickTarget || !plan.InterruptTargets.empty())
        return;

    constexpr uint32 Heroism = 32182, Bloodlust = 2825, Exhaustion = 57723, Sated = 57724;
    uint32 const spell = ReadySpell(player, Heroism) ? Heroism : ReadySpell(player, Bloodlust) ? Bloodlust : 0;
    if (!spell || player.HasAura(Exhaustion) || player.HasAura(Sated))
        return;

    auto active = [&](uint32 data) -> Creature*
    {
        Creature* boss = instance.GetCreature(data);
        return boss && boss->IsAlive() && boss->IsInCombat() && CanAttack(player, *boss) ? boss : nullptr;
    };
    bool burst = false;
    switch (encounter)
    {
        case NorthrendBeasts:
            if (Creature* icehowl = active(IcehowlData))
                burst = icehowl->HasAura(66758) || icehowl->GetHealthPct() < 30.0f; // Staggered Daze or finish.
            break;
        case Jaraxxus:
            if (Creature* boss = active(JaraxxusData))
                burst = boss->GetHealthPct() < 98.0f;
            break;
        case FactionChampions:
            VisitOpponents(player, owner, [&](Unit& enemy) { burst |= Champions::IsChampion(enemy); }, true);
            VisitOpponents(player, player, [&](Unit& enemy) { burst |= Champions::IsChampion(enemy); }, true);
            break;
        case TwinValkyr:
            for (uint32 data : { LightbaneData, DarkbaneData })
                if (Creature* boss = active(data))
                    burst |= HasEncounterAura(*boss, 65858) || HasEncounterAura(*boss, 65874) ||
                        boss->GetHealthPct() < 35.0f;
            break;
        case Anubarak:
            if (Creature* boss = active(AnubarakData))
                burst = HasEncounterAura(*boss, AnubarakStrategy::Swarm) ||
                    HasEncounterAura(player, AnubarakStrategy::Swarm);
            break;
    }
    if (!burst)
        return;

    uint32 nearby = 0;
    uint32 eligible = 0;
    VisitHealingParty(player, owner, [&](Player& ally)
    {
        if (!player.IsWithinDistInMap(&ally, 30.0f))
            return;
        ++nearby;
        if (!ally.HasAura(Exhaustion) && !ally.HasAura(Sated))
            ++eligible;
    });
    if (eligible >= 2 && eligible * 2 >= nearby)
    {
        plan.PrioritySpell = spell;
        plan.ActionTarget = &player;
    }
}

constexpr uint32 OnyxiaData = 0;
constexpr uint32 OnyxianWhelp = 11262;
constexpr uint32 OnyxianLairGuard = 36561;
constexpr uint32 OnyxiaBlastNova = 68958;
constexpr uint32 OnyxiaIgniteWeapon = 68959;
constexpr uint32 OnyxiaBellowingRoar = 18431;
constexpr uint32 OnyxiaFearWard = 6346;
constexpr std::array OnyxiaDeepBreaths{ 17086u, 18351u, 18576u, 18609u, 18564u, 18584u, 18596u, 18617u };

void CollectOnyxiaHazards(Player& player, Creature& boss, BotOnyxiaState& state, EncounterPlan& plan, TimePoint now)
{
    if (Spell const* cast = boss.GetCurrentSpell(CURRENT_GENERIC_SPELL);
        cast && cast->getState() != SPELL_STATE_FINISHED)
    {
        SpellInfo const* spell = cast->GetSpellInfo();
        if (std::ranges::find(OnyxiaDeepBreaths, spell->Id) != OnyxiaDeepBreaths.end())
        {
            state.BreathSpell = spell->Id;
            state.BreathClear = now + Seconds{6};
        }

        if (spell->Id == OnyxiaFireball)
            if (Unit const* target = cast->m_targets.GetUnitTarget(); target && target != &player)
                AddCircle(plan.Hazards, *target, spell->Effects[EFFECT_0].CalcRadius(&boss));

        if (spell->Id == OnyxiaBellowingRoar)
            state.EruptionClear = now + Seconds{2};
    }

    // The first cast triggers successive damage patches with destinations in spell_target_position.
    if (now < state.BreathClear)
        for (uint32 spellId = state.BreathSpell, count = 0; spellId && count < 32; ++count)
        {
            SpellInfo const* spell = sSpellMgr->GetSpellInfo(spellId);
            SpellTargetPosition const* destination = sSpellMgr->GetSpellTargetPosition(spellId, EFFECT_0);
            if (!spell || !destination || destination->target_mapId != MAP_ONYXIAS_LAIR)
                break;

            Position const patch(destination->target_X, destination->target_Y, destination->target_Z);
            plan.Hazards.push_back({ patch, patch, spell->Effects[EFFECT_0].CalcRadius(&boss) + 1.0f, {}, true });
            spellId = spell->Effects[EFFECT_1].TriggerSpell;
        }

    if (now < state.EruptionClear)
    {
        auto collect = [&](WorldObject* object)
        {
            GameObject* fissure = object->ToGameObject();
            if (!fissure || !fissure->isSpawned() || fissure->GetGoType() != GAMEOBJECT_TYPE_TRAP)
                return;

            uint32 const eruption = fissure->GetGOInfo()->trap.spellId;
            if (eruption == 17731 || eruption == 69294)
                if (SpellInfo const* spell = sSpellMgr->GetSpellInfo(eruption))
                    AddCircle(plan.Hazards, *fissure, spell->Effects[EFFECT_0].CalcRadius(fissure));
        };
        Acore::WorldObjectWorker<decltype(collect)> worker(&player, collect, GRID_MAP_TYPE_MASK_GAMEOBJECT);
        Cell::VisitObjects(&player, worker, 40.0f);
    }
}

void PlanDragonGroundPosition(Player& player, Creature& boss, EncounterPlan& plan, bool tank, bool melee)
{
    if (boss.GetVictim() == &player && !tank)
        return;

    float const facing = tank ? boss.GetHomePosition().GetOrientation() + float(M_PI) : boss.GetOrientation();
    float const alignment = std::cos(boss.GetAbsoluteAngle(&player) - facing);
    bool const correctSide = tank ? alignment > 0.87f : std::abs(alignment) < 0.35f;
    bool const inRange = melee ? player.IsWithinMeleeRange(&boss) :
        player.IsWithinDistInMap(&boss, 23.0f) && player.IsWithinLOSInMap(&boss);
    if (correctSide && inRange)
        return;

    float const meleeRadius = player.GetMeleeRange(&boss) - 3.0f;
    float const radius = melee ? meleeRadius : boss.GetCombatReach() + 12.0f;
    float best = 100.0f;
    std::array const angles = tank ? std::array{ 0.0f, -0.35f, 0.35f, 0.46f, -0.46f }
                                  : std::array{ float(M_PI) / 2, -float(M_PI) / 2, 1.3f, -1.3f, 1.8f };
    for (float offset : angles)
    {
        float const angle = facing + offset;
        float const x = boss.GetPositionX() + std::cos(angle) * radius;
        float const y = boss.GetPositionY() + std::sin(angle) * radius;
        float const z = player.GetMapHeight(x, y, boss.GetPositionZ() + 4.0f);
        Position const destination(x, y, z);
        float const distance = player.GetExactDist(destination);
        if (z <= INVALID_HEIGHT || distance <= 2.0f || distance >= best ||
            (melee && boss.GetExactDist(destination) >= player.GetMeleeRange(&boss)) ||
            HazardClearance(destination, plan.Hazards) < 0.0f || !player.IsWithinLOS(x, y, z))
            continue;

        best = distance;
        plan.MoveTo = destination;
    }
}

void PlanRaidFear(Player& player, Creature& boss, bool airborne, EncounterPlan& plan, uint32 fear)
{
    bool const roaring = IsCastingEncounterSpell(boss, fear);
    if (player.getClass() == CLASS_WARRIOR && (player.HasFearAura() || (roaring && boss.GetVictim() == &player)))
    {
        plan.PrioritySpell = 18499; // Berserker Rage
        plan.ActionTarget = &player;
    }
    else if (player.getClass() == CLASS_PRIEST)
    {
        Unit* victim = airborne ? FindPartyTank(player) : boss.GetVictim();
        if (victim && victim->IsPlayer() && player.IsValidAssistTarget(victim) && !victim->HasAura(OnyxiaFearWard))
        {
            plan.PrioritySpell = OnyxiaFearWard;
            plan.ActionTarget = victim;
        }
    }
    else if (player.getClass() == CLASS_SHAMAN)
    {
        Creature const* totem = FindShamanTotem(player, SUMMON_SLOT_TOTEM_EARTH);
        if (!totem || !totem->IsAlive() || totem->GetEntry() != 5913 || !player.IsWithinDistInMap(totem, 23.0f))
        {
            plan.PrioritySpell = OnyxiaTremorTotem;
            plan.ActionTarget = &player;
        }
    }
}

void PlanOnyxia(Player& player, Player& owner, BotTalentBuild const& build, EncounterPlan& plan,
    BotOnyxiaState& state, TimePoint now)
{
    Creature* boss = player.GetInstanceScript()->GetCreature(OnyxiaData);
    if (!boss || !boss->IsAlive())
        return;

    if (state.Boss != boss->GetGUID())
        state = { boss->GetGUID() };

    CollectOnyxiaHazards(player, *boss, state, plan, now);
    // Passive also covers the approach to takeoff and the pause just after touchdown.
    bool const airborne = boss->IsFlying() || boss->HasReactState(REACT_PASSIVE);
    bool const tank = build.Role == BotRole::Tank;
    bool const healer = build.Role == BotRole::Healer;
    bool const melee = GetCombatBehavior(build).Style == CombatStyle::Melee;

    std::vector<Unit*> adds;
    for (Creature* add : RaidCreatures(player, { OnyxianWhelp, OnyxianLairGuard }))
    {
        if (!add->IsInCombat() || !CanAttack(player, *add))
            continue;

        if (add->GetEntry() == OnyxianLairGuard && IsCastingEncounterSpell(*add, OnyxiaBlastNova))
            plan.InterruptTargets.push_back(add);

        if (!melee || now >= state.BreathClear || HazardClearance(*add, plan.Hazards) >= 0.0f)
            adds.push_back(add);
    }

    std::ranges::sort(adds, {}, [](Unit const* add)
    {
        return std::tuple(add->GetEntry() != OnyxianLairGuard, add->GetHealthPct(), add->GetGUID().GetRawValue());
    });

    if (tank)
    {
        auto tanks = EncounterTanks(player, owner);
        Unit* victim = boss->GetVictim();
        auto const presentTank = victim ? std::ranges::find(tanks, victim->ToPlayer()) : tanks.end();
        Player const* bossTank = presentTank != tanks.end() ? *presentTank : tanks.empty() ? &player : tanks.front();
        if (victim == &owner && presentTank == tanks.end() && owner.HasTankSpec())
            bossTank = &owner;

        if (!airborne && bossTank == &player && CanAttack(player, *boss))
        {
            plan.Target = boss;
            plan.Taunt = victim != &player;
            plan.ControlsPosition = true;
            if (victim == &player)
                PlanDragonGroundPosition(player, *boss, plan, true, true);
        }
        else if (!adds.empty())
        {
            if (!airborne)
                std::erase(tanks, bossTank);

            auto const firstWhelp = std::ranges::find(adds, OnyxianWhelp, &Unit::GetEntry);
            std::size_t const guardCount = firstWhelp - adds.begin();
            plan.Target = tanks.empty() ? adds.front() : AssignTankTarget(player, tanks, adds, guardCount);
            plan.Taunt = plan.Target != nullptr;
        }

        if (!plan.Target)
            plan.Hold = true;
    }
    else if (healer)
    {
        if (!airborne)
            PlanDragonGroundPosition(player, *boss, plan, false, false);
    }
    else if (!adds.empty() && (!airborne || melee || adds.front()->GetEntry() == OnyxianLairGuard ||
                              adds.size() >= 5 || !CanAttack(player, *boss)))
        plan.Target = adds.front();
    else if ((!airborne || !melee) && CanAttack(player, *boss))
    {
        plan.Target = boss;
        if (!airborne)
        {
            plan.ControlsPosition = true;
            PlanDragonGroundPosition(player, *boss, plan, false, melee);
        }
    }
    else
        plan.Hold = true;

    if (boss->GetHealthPct() <= 40.0f)
        PlanRaidFear(player, *boss, airborne, plan, OnyxiaBellowingRoar);

    if (!plan.PrioritySpell && plan.Target && plan.Target->GetEntry() == OnyxianLairGuard &&
        HasEncounterAura(*plan.Target, OnyxiaIgniteWeapon))
    {
        if (player.getClass() == CLASS_ROGUE)
            plan.PrioritySpell = 51722; // Dismantle
        else if (player.getClass() == CLASS_WARRIOR)
            plan.PrioritySpell = 676; // Disarm
    }
}

std::vector<Player const*> RaidTanksNearBoss(Player& player, Player& owner, Creature const& boss)
{
    auto tanks = EncounterTanks(player, player);
    std::erase_if(tanks, [&](Player const* tank)
    {
        return !boss.IsWithinDistInMap(tank, CombatAssistRange);
    });

    // The summoner's group slot can be unassigned even while they tank the boss.
    if (boss.GetVictim() == &owner && std::ranges::find(tanks, &owner) == tanks.end() &&
        owner.IsAlive() && !HasActiveDuel(owner) && owner.HasTankSpec())
        tanks.insert(tanks.begin(), &owner);

    return tanks;
}

Player const* RaidMainTank(Creature const& boss, std::vector<Player const*> const& tanks)
{
    Unit const* victim = boss.GetVictim();
    if (victim && std::ranges::find(tanks, victim->ToPlayer()) != tanks.end())
        return victim->ToPlayer();

    return tanks.empty() ? nullptr : tanks.front();
}

void PlanRaidSpread(Player& player, Player& owner, Creature const& boss, float spacing, bool marked,
    EncounterPlan& plan)
{
    Player const* nearby = nullptr;
    float nearest = spacing * spacing;
    VisitHealingParty(player, owner, [&](Player const& ally)
    {
        if (&ally == &player || (!marked && ally.GetGUID().GetRawValue() > player.GetGUID().GetRawValue()))
            return;

        float const distance = player.GetExactDistSq(ally);
        if (distance < nearest)
        {
            nearby = &ally;
            nearest = distance;
        }
    });

    if (nearby)
    {
        PlanFlee(player, *nearby, plan);
        if (plan.MoveTo && boss.GetExactDist(*plan.MoveTo) > 42.0f)
            plan.MoveTo.reset();
    }
}

template <typename Burden>
void PlanRaidTankSwap(Player& player, Player& owner, Creature& boss, uint8 threshold, Burden burden,
    EncounterPlan& plan)
{
    auto const tanks = RaidTanksNearBoss(player, owner, boss);
    Player const* main = RaidMainTank(boss, tanks);
    Unit const* victim = boss.GetVictim();
    if (main && (victim != main || burden(*main) >= threshold))
    {
        for (Player const* candidate : tanks)
            if (burden(*candidate) < threshold && !candidate->IsImmobilizedState() &&
                burden(*candidate) < burden(*main))
                main = candidate;
    }

    if (main && main != &player && (victim != main || !(PartyRole(*main) & lfg::PLAYER_ROLE_TANK)))
    {
        plan.Target = nullptr;
        plan.Hold = true;
        return;
    }

    plan.Taunt = (!main || main == &player) && victim != &player;
}

void PlanRaidTankDefensive(Player& player, EncounterPlan& plan)
{
    switch (player.getClass())
    {
        case CLASS_WARRIOR: plan.PrioritySpell = ShieldWall; break;
        case CLASS_PALADIN:
            if (!player.HasAura(Forbearance))
                plan.PrioritySpell = DivineProtection;
            break;
        case CLASS_DRUID: plan.PrioritySpell = Barkskin; break;
        case CLASS_DEATH_KNIGHT: plan.PrioritySpell = IceboundFortitude; break;
        default: break;
    }

    plan.ActionTarget = &player;
}

void PlanArchavon(Player& player, Player& owner, BotTalentBuild const& build, Creature& boss, EncounterPlan& plan)
{
    constexpr uint32 RockShards = 58678, ImpaleGrab = 58672;
    auto grabbed = [&](Player const& member)
    {
        return member.GetVehicleBase() == &boss || HasEncounterAura(member, ImpaleGrab);
    };
    bool const marked = HasEncounterAura(player, RockShards);
    VisitHealingParty(player, owner, [&](Player& ally)
    {
        if (&ally != &player && HasEncounterAura(ally, RockShards))
            AddCircle(plan.Hazards, ally, 5.0f, ally.GetGUID());

        if (build.Role == BotRole::Healer && grabbed(ally) && ally.GetHealthPct() < 85.0f)
            plan.Target = &ally;
    });

    if (build.Role == BotRole::Tank)
        PlanRaidTankSwap(player, owner, boss, 1, [&](Player const& tank) -> uint8
        {
            return static_cast<uint8>(grabbed(tank));
        }, plan);
    else if (marked || GetCombatBehavior(build).Style != CombatStyle::Melee)
        PlanRaidSpread(player, owner, boss, 6.0f, marked, plan);
}

void PlanEmalon(Player& player, Player& owner, BotTalentBuild const& build, Creature& boss, EncounterPlan& plan)
{
    constexpr uint32 TempestMinion = 33998, Overcharged = 64217, LightningNova = 64216, ChainLightning = 64213;
    if (IsCastingEncounterSpell(boss, LightningNova))
        AddCircle(plan.Hazards, boss, 25.0f, boss.GetGUID());

    if (IsCastingEncounterSpell(boss, ChainLightning))
        plan.InterruptTargets.push_back(&boss);

    Creature* overloaded = nullptr;
    uint8 stacks = 0;
    std::vector<Unit*> adds;
    for (Creature* add : RaidCreatures(player, { TempestMinion }))
    {
        if (!add->IsEngaged() || !CanAttack(player, *add))
            continue;

        adds.push_back(add);
        if (Aura const* aura = add->GetAura(Overcharged); aura && aura->GetStackAmount() > stacks)
        {
            stacks = aura->GetStackAmount();
            overloaded = add;
        }
    }

    if (build.Role == BotRole::Tank)
    {
        auto tanks = RaidTanksNearBoss(player, owner, boss);
        Player const* main = RaidMainTank(boss, tanks);
        if (main && main != &player && !adds.empty())
        {
            std::erase(tanks, main);
            std::ranges::sort(adds, {}, [&](Unit const* add)
            {
                Unit const* victim = add->GetVictim();
                bool const held = victim && std::ranges::find(tanks, victim->ToPlayer()) != tanks.end();
                return std::tuple(held, !AllyUnderAttack(player, owner, *add), add != overloaded,
                    add->GetGUID().GetRawValue());
            });

            auto const offTank = std::ranges::find(tanks, &player);
            auto const slot = std::size_t(offTank - tanks.begin());
            if (offTank != tanks.end() && slot < adds.size())
            {
                Unit* add = adds[slot];
                Unit const* victim = add->GetVictim();
                if (!victim || std::ranges::find(tanks, victim->ToPlayer()) == tanks.end())
                {
                    plan.Target = add;
                    plan.Taunt = true;
                    return;
                }
            }

            auto const held = std::ranges::find_if(adds, [&](Unit const* add) { return add->GetVictim() == &player; });
            plan.Target = held == adds.end() ? nullptr : *held;
            plan.Hold = !plan.Target;
            if (plan.Target && boss.GetExactDist2d(player) < 21.0f)
                PlanFlee(player, boss, plan);
        }
        else
        {
            plan.Taunt = (!main || main == &player) && boss.GetVictim() != &player;
            if (main && main != &player && !(PartyRole(*main) & lfg::PLAYER_ROLE_TANK))
            {
                plan.Target = nullptr;
                plan.Hold = true;
            }
        }
    }
    else
    {
        if (overloaded && build.Role != BotRole::Healer)
            plan.Target = overloaded;

        if (GetCombatBehavior(build).Style != CombatStyle::Melee)
            PlanRaidSpread(player, owner, boss, 9.0f, false, plan);
    }
}

void PlanKoralon(Player& player, Player& owner, BotTalentBuild const& build, Creature& boss, EncounterPlan& plan)
{
    constexpr uint32 MeteorFists = 66725;
    if (build.Role != BotRole::Tank)
        return;

    auto const tanks = RaidTanksNearBoss(player, owner, boss);
    Player const* main = RaidMainTank(boss, tanks);
    plan.Taunt = (!main || main == &player) && boss.GetVictim() != &player;
    if (main && main != &player && !(PartyRole(*main) & lfg::PLAYER_ROLE_TANK))
    {
        plan.Target = nullptr;
        plan.Hold = true;
    }

    plan.ControlsPosition = true;
    if (!HasEncounterAura(boss, MeteorFists) || !main || boss.GetVictim() != main)
        return;

    if (main == &player)
    {
        if (tanks.size() < 2 || player.GetHealthPct() < 65.0f)
            PlanRaidTankDefensive(player, plan);

        return;
    }

    if (player.GetExactDist2d(*main) <= 6.0f)
        return;

    // Stay next to the current victim but choose an approach clear of Flaming Cinders.
    float best = 100.0f;
    for (float offset : { 0.0f, -1.0f, 1.0f, -2.0f, 2.0f, float(M_PI) })
    {
        float const angle = main->GetAbsoluteAngle(&player) + offset;
        float const x = main->GetPositionX() + 3.0f * std::cos(angle);
        float const y = main->GetPositionY() + 3.0f * std::sin(angle);
        float const z = player.GetMapHeight(x, y, main->GetPositionZ() + 3.0f);
        Position const destination(x, y, z);
        float const distance = player.GetExactDist(destination);
        if (z <= INVALID_HEIGHT || distance >= best || HazardClearance(destination, plan.Hazards) < 0.0f ||
            !player.IsWithinLOS(x, y, z))
            continue;

        best = distance;
        plan.MoveTo = destination;
    }
}

void PlanToravon(Player& player, Player& owner, BotTalentBuild const& build, Creature& boss, EncounterPlan& plan)
{
    constexpr uint32 Frostbite = 72004, Frostbite25 = 72098, FreezingGround = 72090, Whiteout = 72034;
    constexpr uint32 FrozenOrb = 38456, FrozenOrbStalker = 38461, FrozenOrbDamage = 72082;
    auto frostbite = [&](Player const& tank) -> uint8
    {
        Aura const* aura = tank.GetAura(Frostbite, boss.GetGUID());
        if (!aura)
            aura = tank.GetAura(Frostbite25, boss.GetGUID());

        return aura ? aura->GetStackAmount() : 0;
    };

    Unit const* victim = boss.GetVictim();
    WorldObject const& anchor = victim ? static_cast<WorldObject const&>(*victim) : boss;
    auto orbScore = [&](Creature const& orb)
    {
        return std::tuple(orb.GetHealthPct(), anchor.GetExactDistSq(orb), orb.GetGUID().GetRawValue());
    };

    Creature* priorityOrb = nullptr;
    for (Creature* orb : RaidCreatures(player, { FrozenOrb, FrozenOrbStalker }))
    {
        float radius = 8.0f;
        if (SpellInfo const* spell = sSpellMgr->GetSpellInfo(FrozenOrbDamage))
            radius = spell->Effects[EFFECT_0].CalcRadius(orb);

        AddCircle(plan.Hazards, *orb, radius, orb->GetGUID());
        if (orb->GetEntry() == FrozenOrb && CanAttack(player, *orb) &&
            (!priorityOrb || orbScore(*orb) < orbScore(*priorityOrb)))
            priorityOrb = orb;
    }

    if (build.Role == BotRole::Tank)
    {
        PlanRaidTankSwap(player, owner, boss, 4, frostbite, plan);
        if (victim == &player && (frostbite(player) >= 4 ||
            (IsCastingEncounterSpell(boss, Whiteout) && player.GetHealthPct() < 75.0f)))
            PlanRaidTankDefensive(player, plan);
    }
    else if (build.Role == BotRole::Dps && GetCombatBehavior(build).Style == CombatStyle::Ranged && priorityOrb)
        plan.Target = priorityOrb;

    uint32 const dispel = player.getClass() == CLASS_PRIEST ? DispelMagic : player.getClass() == CLASS_PALADIN ?
        Cleanse : 0;
    if (!dispel || plan.PrioritySpell)
        return;

    VisitHealingParty(player, owner, [&](Player& ally)
    {
        if (HasEncounterAura(ally, FreezingGround) && player.IsWithinDistInMap(&ally, 30.0f) &&
            player.IsWithinLOSInMap(&ally) && (!plan.ActionTarget || &ally == victim))
            plan.ActionTarget = &ally;
    });
    if (plan.ActionTarget)
        plan.PrioritySpell = dispel;
}

void PlanVaultOfArchavon(Player& player, Player& owner, BotTalentBuild const& build, InstanceScript const& instance,
    EncounterPlan& plan)
{
    // The Vault's legacy instance stores GUIDs, while the creatures expose live engagement.
    using Planner = void (*)(Player&, Player&, BotTalentBuild const&, Creature&, EncounterPlan&);
    static constexpr std::array<Planner, 4> strategies{ PlanArchavon, PlanEmalon, PlanKoralon, PlanToravon };
    Creature* boss = nullptr;
    Planner strategy = nullptr;
    auto score = [&](Creature const& candidate)
    {
        return std::tuple(candidate.GetVictim() != &player, player.GetExactDistSq(candidate));
    };
    for (uint32 id = 0; id < strategies.size(); ++id)
        if (Creature* candidate = ObjectAccessor::GetCreature(player, instance.GetGuidData(id));
            candidate && candidate->IsEngaged() && CanAttack(player, *candidate) &&
            player.IsWithinDistInMap(candidate, CombatAssistRange) && (!boss || score(*candidate) < score(*boss)))
        {
            boss = candidate;
            strategy = strategies[id];
        }

    if (!boss)
        return;

    if (build.Role != BotRole::Healer)
        plan.Target = boss;

    strategy(player, owner, build, *boss, plan);
    if (plan.Target && GetCombatBehavior(build).Style == CombatStyle::Melee &&
        !player.IsWithinMeleeRange(plan.Target) && HazardClearance(*plan.Target, plan.Hazards) < 0.0f &&
        !(plan.Taunt && plan.Target->GetVictim() != &player))
    {
        plan.Target = nullptr;
        plan.Hold = true;
    }
}

// Only explicitly selected targets can override the normal combat and healing rotations.
std::vector<Unit*> RaidAttackableAdds(Player& player, std::initializer_list<uint32> entries)
{
    std::vector<Unit*> adds;
    for (Creature* add : RaidCreatures(player, entries))
        if (CanAttack(player, *add))
            adds.push_back(add);

    std::ranges::sort(adds, {}, [&](Unit const* add)
    {
        return std::tuple(!add->IsInCombat(), add->GetHealthPct(), player.GetExactDistSq(*add),
            add->GetGUID().GetRawValue());
    });
    return adds;
}

void SelectNaxxAdds(Player& player, Player& owner, BotTalentBuild const& build, Creature& boss,
    EncounterPlan& plan, std::vector<Unit*> adds, bool bossAvailable = true)
{
    if (build.Role == BotRole::Tank)
    {
        PlanRaidTanks(player, owner, plan, bossAvailable ? &boss : nullptr, std::move(adds));
        if (!plan.Target && !bossAvailable)
            plan.Hold = true;
    }
    else if (build.Role == BotRole::Dps)
    {
        plan.Target = adds.empty() ? (bossAvailable ? &boss : nullptr) : adds.front();
        plan.Hold = !plan.Target;
    }
}

uint8 EncounterStacks(Unit const& unit, uint32 id)
{
    Aura const* aura = unit.GetAura(sSpellMgr->GetSpellIdForDifficulty(id, &unit));
    if (!aura)
        aura = unit.GetAura(id);

    return aura ? aura->GetStackAmount() : 0;
}

void PlanNaxxDecurse(Player& player, Player& owner, uint32 aura, EncounterPlan& plan)
{
    uint32 spell = 0;
    switch (player.getClass())
    {
        case CLASS_MAGE: spell = 475; break;
        case CLASS_DRUID: spell = RemoveCurse; break;
        case CLASS_SHAMAN: spell = CleanseSpirit; break;
        default: return;
    }

    if (!ReadySpell(player, spell))
        return;

    VisitHealingParty(player, owner, [&](Player& ally)
    {
        if (!plan.ActionTarget && HasEncounterAura(ally, aura) && player.IsWithinDistInMap(&ally, 30.0f) &&
            player.IsWithinLOSInMap(&ally))
        {
            plan.ActionTarget = &ally;
            plan.PrioritySpell = spell;
            plan.Hold = false;
        }
    });
}

void PlanNaxxPatchwerk(Player& player, Player& owner, BotTalentBuild const& build, Creature& boss,
    EncounterPlan& plan)
{
    auto const tanks = RaidTanksNearBoss(player, owner, boss);
    Player const* main = RaidMainTank(boss, tanks);
    if (build.Role == BotRole::Tank)
    {
        plan.Taunt = (!main || main == &player) && boss.GetVictim() != &player;
        if (player.GetHealthPct() < 55.0f)
            PlanRaidTankDefensive(player, plan);
    }
    else if (build.Role == BotRole::Healer)
    {
        for (Player const* tank : tanks)
            if (tank->GetHealthPct() < 85.0f && (!plan.Target || tank->GetHealthPct() < plan.Target->GetHealthPct()))
                plan.Target = ObjectAccessor::GetPlayer(player, tank->GetGUID());
    }
    else if (GetCombatBehavior(build).Style == CombatStyle::Melee && tanks.size() > 1 &&
        std::ranges::count_if(tanks, [&](Player const* tank) { return boss.IsWithinMeleeRange(tank); }) < 2)
    {
        plan.Target = nullptr;
        plan.Hold = true;
    }
}

void PlanNaxxGrobbulus(Player& player, Player& owner, BotTalentBuild const& build, Creature& boss,
    EncounterPlan& plan)
{
    for (Creature* cloud : RaidCreatures(player, { 16363 }))
        AddCircle(plan.Hazards, *cloud, cloud->GetCombatReach() + player.GetCombatReach());

    if (HasEncounterAura(player, 28169))
    {
        PlanRaidSpread(player, owner, boss, 12.0f, true, plan);
        if (plan.MoveTo)
        {
            plan.Hold = true;
            return;
        }
    }

    SelectNaxxAdds(player, owner, build, boss, plan, RaidAttackableAdds(player, { 16290 }));
    if (build.Role == BotRole::Tank && boss.GetVictim() == &player &&
        HazardClearance(boss, plan.Hazards) < 0.0f)
        plan.MoveTo = EscapeHazards(player, plan.Hazards, 5.0f);
}

void PlanNaxxGluth(Player& player, Player& owner, BotTalentBuild const& build, Creature& boss, EncounterPlan& plan)
{
    auto zombies = RaidAttackableAdds(player, { 16360 });
    auto const tanks = RaidTanksNearBoss(player, owner, boss);
    Player const* main = RaidMainTank(boss, tanks);
    if (build.Role == BotRole::Tank)
    {
        auto wounds = [](Player const& tank) { return EncounterStacks(tank, 25646); };
        PlanRaidTankSwap(player, owner, boss, 4, wounds, plan);
        if (!plan.Taunt && main && main != &player && !zombies.empty())
        {
            plan.Target = zombies.front();
            plan.Taunt = plan.Target->GetVictim() != &player;
            plan.Hold = false;
            if (plan.Target->GetVictim() == &player && boss.GetExactDist2d(player) < 26.0f)
                PlanFlee(player, boss, plan);
        }
    }
    else if (build.Role == BotRole::Dps && !zombies.empty())
    {
        std::ranges::sort(zombies, {}, [&](Unit const* zombie)
        {
            return std::tuple(zombie->GetHealthPct() > 10.0f, boss.GetExactDistSq(*zombie),
                zombie->GetGUID().GetRawValue());
        });
        Unit* zombie = zombies.front();
        if (zombie->GetHealthPct() <= 10.0f || boss.GetExactDist2d(*zombie) < 20.0f ||
            GetCombatBehavior(build).Style == CombatStyle::Ranged)
            plan.Target = zombie;

        if (zombie->GetHealthPct() > 10.0f && zombie->GetVictim() == &player && boss.GetExactDist2d(player) < 28.0f)
            PlanFlee(player, boss, plan);
    }

    if (player.getClass() == CLASS_HUNTER && HasEncounterAura(boss, 28371))
    {
        plan.ActionTarget = &boss;
        plan.PrioritySpell = TranquilizingShot;
    }
}

void PlanNaxxNoth(Player& player, Player& owner, BotTalentBuild const& build, Creature& boss, EncounterPlan& plan)
{
    SelectNaxxAdds(player, owner, build, boss, plan, RaidAttackableAdds(player, { 16984, 16983, 16981 }),
        CanAttack(player, boss) && !boss.HasReactState(REACT_PASSIVE) && player.IsWithinLOSInMap(&boss));
    PlanNaxxDecurse(player, owner, 29213, plan);
}

void PlanNaxxHeigan(Player& player, BotTalentBuild const& build, Creature& boss, EncounterPlan& plan)
{
    // Ground positions inside the four sections used by the instance's eruption script.
    static Position const dance[] =
    {
        { 2757.0f, -3699.0f, 274.35f },
        { 2756.0f, -3681.0f, 274.35f },
        { 2774.0f, -3669.0f, 274.35f },
        { 2792.0f, -3668.0f, 274.35f },
    };
    if (!boss.AI())
        return;

    uint32 const section = boss.AI()->GetData(DATA_HEIGAN_ERUPTION);
    if (section >= std::size(dance))
        return;

    Position const& center = dance[section];
    Position destination = center;
    float const z = player.GetMapHeight(center.GetPositionX(), center.GetPositionY(), center.GetPositionZ() + 3.0f);
    if (z > INVALID_HEIGHT)
        destination.m_positionZ = z;

    if (player.GetExactDist2d(destination) > 2.5f ||
        std::abs(player.GetPositionZ() - destination.GetPositionZ()) > 3.0f)
        plan.MoveTo = destination;

    plan.ControlsPosition = true;
    if (build.Role != BotRole::Healer && (boss.HasReactState(REACT_PASSIVE) ||
        (GetCombatBehavior(build).Style == CombatStyle::Melee && !player.IsWithinMeleeRange(&boss))))
    {
        plan.Target = nullptr;
        plan.Hold = true;
    }
}

void PlanNaxxLoatheb(Player& player, Player& owner, BotTalentBuild const& build, EncounterPlan& plan)
{
    if (build.Role == BotRole::Healer)
    {
        if (Aura const* aura = player.GetAura(55593); aura && aura->GetDuration() > 1200)
        {
            plan.Target = nullptr;
            plan.Hold = true;
        }
    }
    else if (build.Role == BotRole::Dps)
    {
        auto spores = RaidAttackableAdds(player, { 16286 });
        if (spores.empty() || HasEncounterAura(player, 29232))
            return;

        Unit* spore = spores.front();
        if (player.GetExactDist2d(*spore) > 7.0f)
        {
            plan.MoveTo = spore->GetPosition();
            return;
        }

        bool hasNearbyDamage = false;
        VisitHealingParty(player, owner, [&](Player const& ally)
        {
            if (&ally != &player && !(PartyRole(ally) & lfg::PLAYER_ROLE_TANK) && !HasEncounterAura(ally, 29232) &&
                ally.GetExactDist2d(*spore) < 8.0f)
                hasNearbyDamage = true;
        });
        if (hasNearbyDamage || spore->GetHealthPct() < 80.0f)
            plan.Target = spore;
    }
}

void PlanNaxxAnub(Player& player, Player& owner, BotTalentBuild const& build, Creature& boss, EncounterPlan& plan)
{
    bool const swarm = HasEncounterAura(boss, 28785) || IsCastingEncounterSpell(boss, 28785);
    SelectNaxxAdds(player, owner, build, boss, plan, RaidAttackableAdds(player, { NPC_CRYPT_GUARD, 16698 }),
        !swarm || build.Role == BotRole::Tank || GetCombatBehavior(build).Style == CombatStyle::Ranged);

    if (!swarm)
        return;

    AddCircle(plan.Hazards, boss, 25.0f + player.GetCombatReach(), boss.GetGUID());
    if (boss.GetVictim() == &player && player.GetHealthPct() < 65.0f)
        PlanRaidTankDefensive(player, plan);
}

bool CastControlledCreatureSpell(Creature& creature, Unit& target, uint32 spell)
{
    if (creature.HasSpellCooldown(spell) || creature.IsNonMeleeSpellCast(false) ||
        !creature.IsWithinLOSInMap(&target) || creature.CastSpell(&target, spell, false) != SPELL_CAST_OK)
        return false;

    creature.AddSpellCooldown(spell, 0, 0);
    return true;
}

bool PlanNaxxMindControl(Player& player, Player& owner, Creature& boss, uint32 entry, EncounterPlan& plan)
{
    if (player.getClass() != CLASS_PRIEST || !ReadySpell(player, 605))
        return false;

    auto adds = RaidAttackableAdds(player, { entry });
    auto candidate = std::ranges::find_if(adds, [&](Unit const* add)
    {
        return !add->GetCharmer() && boss.GetExactDist(*add) < 35.0f && player.IsWithinDistInMap(add, 27.0f) &&
            player.IsWithinLOSInMap(add);
    });
    if (candidate == adds.end())
        return false;

    bool anotherCasting = false;
    VisitHealingParty(player, owner, [&](Player const& ally)
    {
        if (&ally != &player)
            if (Spell const* cast = ally.GetCurrentSpell(CURRENT_GENERIC_SPELL);
                cast && sSpellMgr->GetFirstSpellInChain(cast->GetSpellInfo()->Id) == 605)
                anotherCasting = true;
    });
    if (anotherCasting)
        return false;

    plan.ActionTarget = *candidate;
    plan.PrioritySpell = 605;
    return true;
}

bool NaxxMindControlCasting(Player const& player)
{
    if (Spell const* spell = player.GetCurrentSpell(CURRENT_GENERIC_SPELL))
        return sSpellMgr->GetFirstSpellInChain(spell->GetSpellInfo()->Id) == 605;

    return false;
}

void HoldNaxxController(EncounterPlan& plan)
{
    plan.Target = nullptr;
    plan.Hold = true;
    plan.PreserveChannel = true;
}

void PlanNaxxFaerlina(Player& player, Player& owner, BotTalentBuild const& build, Creature& boss,
    EncounterPlan& plan)
{
    constexpr uint32 Worshipper = 16506;
    bool const frenzy = HasEncounterAura(boss, 28798);
    if (NaxxMindControlCasting(player))
    {
        HoldNaxxController(plan);
        return;
    }

    if (Unit* charm = player.GetCharm(); charm && charm->GetEntry() == Worshipper)
    {
        HoldNaxxController(plan);
        if (!frenzy)
            return;

        if (Creature* worshipper = charm->ToCreature())
        {
            if (worshipper->GetExactDist(boss) <= 10.0f)
                CastControlledCreatureSpell(*worshipper, *worshipper, 28732);
            else if (worshipper->GetMotionMaster()->GetMotionSlotType(MOTION_SLOT_ACTIVE) != CHASE_MOTION_TYPE)
                worshipper->GetMotionMaster()->MoveChase(&boss);
        }
        return;
    }

    if (player.GetMap()->Is25ManRaid() && frenzy && PlanNaxxMindControl(player, owner, boss, Worshipper, plan))
        return;

    auto adds = RaidAttackableAdds(player, { 16505 });
    if (!player.GetMap()->Is25ManRaid() && frenzy && build.Role == BotRole::Dps)
    {
        auto worshippers = RaidAttackableAdds(player, { Worshipper });
        auto const nearby = std::ranges::find_if(worshippers, [&](Unit const* add)
        {
            return boss.GetExactDist(*add) < 13.0f;
        });
        if (nearby != worshippers.end())
        {
            plan.Target = *nearby;
            return;
        }
    }

    SelectNaxxAdds(player, owner, build, boss, plan, std::move(adds));
    if (build.Role == BotRole::Tank && boss.GetVictim() == &player && frenzy)
        PlanRaidTankDefensive(player, plan);
}

void PlanNaxxMaexxna(Player& player, Player& owner, BotTalentBuild const& build, Creature& boss, EncounterPlan& plan)
{
    if (build.Role == BotRole::Dps)
    {
        auto wraps = RaidAttackableAdds(player, { 16486 });
        if (!wraps.empty())
        {
            plan.Target = wraps.front();
            return;
        }
    }

    SelectNaxxAdds(player, owner, build, boss, plan, RaidAttackableAdds(player, { 17055 }));
    if (build.Role == BotRole::Tank && boss.GetVictim() == &player &&
        (IsCastingEncounterSpell(boss, 29484) || (HasEncounterAura(boss, 54123) && player.GetHealthPct() < 65.0f)))
        PlanRaidTankDefensive(player, plan);
}

void PlanThaddiusJump(Player& player, Creature const& boss, EncounterPlan& plan)
{
    plan.Target = nullptr;
    plan.Hold = true;
    if (player.IsFalling() || player.HasUnitState(UNIT_STATE_JUMPING) ||
        (player.GetMotionMaster()->GetMotionSlotType(MOTION_SLOT_CONTROLLED) == EFFECT_MOTION_TYPE &&
         !player.movespline->Finalized()))
        return;

    float const upper = player.GetPositionZ();
    float const lower = boss.GetHomePosition().GetPositionZ();
    float const distance = player.GetExactDist2d(boss);
    float const direction = player.GetAbsoluteAngle(&boss);
    float best = 100.0f;
    for (float offset : { 0.0f, -0.18f, 0.18f, -0.36f, 0.36f })
    {
        float const dx = std::cos(direction + offset);
        float const dy = std::sin(direction + offset);
        float edge = 0.0f;
        for (float step = 1.5f; step < distance && step <= 46.0f; step += 1.5f)
        {
            float const x = player.GetPositionX() + step * dx;
            float const y = player.GetPositionY() + step * dy;
            float const height = player.GetMapHeight(x, y, upper + 2.0f);
            if (height > upper - 2.5f)
            {
                if (step - edge > 1.6f)
                    break;

                edge = step;
                continue;
            }

            if (step - edge > 23.0f)
                break;

            if (std::abs(height - lower) > 2.0f || !player.IsWithinLOS(x, y, height + 1.0f))
                continue;

            float const score = step + edge;
            if (score < best && HazardClearance(Position(x, y, height), plan.Hazards) >= 0.0f)
            {
                best = score;
                if (edge <= 2.0f)
                {
                    plan.MoveTo.reset();
                    plan.JumpTo.emplace(x, y, height);
                }
                else
                {
                    plan.JumpTo.reset();
                    plan.MoveTo.emplace(player.GetPositionX() + edge * dx, player.GetPositionY() + edge * dy, upper);
                }
            }
            break;
        }
    }
}

void PlanNaxxThaddius(Player& player, Player& owner, BotTalentBuild const& build, Creature& boss,
    EncounterPlan& plan)
{
    constexpr uint32 Positive = 28059, Negative = 28084;
    bool const positive = HasEncounterAura(player, Positive);
    bool const negative = HasEncounterAura(player, Negative);
    if (!CanAttack(player, boss))
    {
        auto adds = RaidAttackableAdds(player, { NPC_STALAGG, NPC_FEUGEN });
        std::erase_if(adds, [](Unit const* add) { return !add->IsEngaged(); });
        if (build.Role == BotRole::Dps && !adds.empty())
        {
            if (adds.size() == 2 && adds.front()->GetHealthPct() < 12.0f && adds.back()->GetHealthPct() > 17.0f)
                plan.Target = adds.back();
            else
            {
                auto const nearest = std::ranges::min_element(adds, {}, [&](Unit const* add)
                {
                    return std::tuple(!player.IsWithinLOSInMap(add), player.GetExactDistSq(*add));
                });
                plan.Target = *nearest;
            }
        }
        else
            SelectNaxxAdds(player, owner, build, boss, plan, std::move(adds), false);

        return;
    }

    if (player.GetPositionZ() > boss.GetHomePosition().GetPositionZ() + 5.0f &&
        player.GetExactDist2d(boss) < 65.0f)
    {
        PlanThaddiusJump(player, boss, plan);
        return;
    }

    if (build.Role == BotRole::Tank)
    {
        auto const tanks = RaidTanksNearBoss(player, owner, boss);
        Player const* main = RaidMainTank(boss, tanks);
        plan.Taunt = (!main || main == &player) && boss.GetVictim() != &player;
    }

    if (!positive && !negative)
        return;

    float const facing = boss.GetHomePosition().GetOrientation();
    float const desired = Position::NormalizeOrientation(facing + (positive ? float(M_PI) / 2 : -float(M_PI) / 2));
    float const current = boss.GetAbsoluteAngle(&player);
    float const turn = Position::NormalizeOrientation(desired - current);
    bool const aroundBoss = turn > 1.4f && turn < 4.8f && boss.GetExactDist2d(player) < 26.0f;
    float const radius = aroundBoss ? 14.0f : 8.0f;
    float const angle = aroundBoss ? current + 1.10f : desired;
    float const x = boss.GetPositionX() + radius * std::cos(angle);
    float const y = boss.GetPositionY() + radius * std::sin(angle);
    float const z = player.GetMapHeight(x, y, boss.GetPositionZ() + 4.0f);
    if (z > INVALID_HEIGHT && player.GetExactDist2d(x, y) > 2.5f)
        plan.MoveTo.emplace(x, y, z);

    plan.ControlsPosition = true;
}

void PlanNaxxRazuvious(Player& player, Player& owner, BotTalentBuild const& build, Creature& boss,
    EncounterPlan& plan)
{
    constexpr uint32 Understudy = 16803, Crystal = 29912, Barrier = 29061, Taunt = 29060, BloodStrike = 61696;
    if (NaxxMindControlCasting(player))
    {
        HoldNaxxController(plan);
        return;
    }

    if (Unit* charm = player.GetCharm(); charm && charm->GetEntry() == Understudy)
    {
        HoldNaxxController(plan);
        if (Creature* knight = charm->ToCreature())
        {
            Unit const* victim = boss.GetVictim();
            bool const business = victim == knight || !victim || victim->GetEntry() != Understudy ||
                !victim->HasAura(Barrier);
            if (business && (!knight->HasAura(Barrier) && CastControlledCreatureSpell(*knight, *knight, Barrier)))
                return;

            if (business && victim != knight && knight->HasAura(Barrier) &&
                knight->IsWithinDistInMap(&boss, 27.0f) && CastControlledCreatureSpell(*knight, boss, Taunt))
                return;

            if (knight->IsWithinMeleeRange(&boss))
                CastControlledCreatureSpell(*knight, boss, BloodStrike);
            else if (knight->GetMotionMaster()->GetMotionSlotType(MOTION_SLOT_ACTIVE) != CHASE_MOTION_TYPE)
                knight->GetMotionMaster()->MoveChase(&boss);

            if (knight->GetVictim() != &boss)
                knight->Attack(&boss, true);
        }
        return;
    }

    uint32 controlled = 0;
    for (Creature* knight : RaidCreatures(player, { Understudy }))
        if (knight->GetCharmer())
        {
            ++controlled;
            if (build.Role == BotRole::Healer && knight->GetHealthPct() < 85.0f &&
                (!plan.Target || knight->GetHealthPct() < plan.Target->GetHealthPct()))
                plan.Target = knight;
        }

    if (controlled < 2)
    {
        if (player.GetMap()->Is25ManRaid())
            PlanNaxxMindControl(player, owner, boss, Understudy, plan);
        else if (build.Role == BotRole::Tank)
        {
            auto crystals = RaidCreatures(player, { Crystal });
            if (!crystals.empty())
            {
                crystals.sort(Acore::ObjectDistanceOrderPred(&player));
                Creature* crystal = crystals.front();
                if (player.IsWithinDistInMap(crystal, 4.0f) && player.IsWithinLOSInMap(crystal))
                    plan.SpellClickTarget = crystal;
                else
                    plan.MoveTo = crystal->GetPosition();
            }
        }
    }

    if (build.Role == BotRole::Tank && boss.GetVictim() == &player)
        PlanRaidTankDefensive(player, plan);
}

void PlanNaxxGothik(Player& player, Player& owner, BotTalentBuild const& build, Creature& boss, EncounterPlan& plan)
{
    constexpr float GateY = -3360.78f;
    GameObject const* gate = player.GetInstanceScript()->GetGameObject(DATA_GOTHIK_INNER_GATE);
    bool const gateClosed = gate && gate->GetGoState() == GO_STATE_READY;
    auto sameSide = [&](Unit const& unit)
    {
        return !gateClosed || (unit.GetPositionY() < GateY) == (player.GetPositionY() < GateY);
    };

    auto adds = RaidAttackableAdds(player, { 16124, 16125, 16126, 16127, 16148, 16149, 16150 });
    std::erase_if(adds, [&](Unit const* add) { return !sameSide(*add) || !add->IsEngaged(); });
    std::ranges::stable_partition(adds, [](Unit const* add)
    {
        return add->GetEntry() == 16126 || add->GetEntry() == 16150;
    });
    SelectNaxxAdds(player, owner, build, boss, plan, std::move(adds), sameSide(boss) && CanAttack(player, boss));
    if (build.Role == BotRole::Healer && gateClosed)
        VisitHealingParty(player, owner, [&](Player& ally)
        {
            if (sameSide(ally) && (!plan.Target || ally.GetHealthPct() < plan.Target->GetHealthPct()) &&
                player.IsWithinLOSInMap(&ally))
                plan.Target = &ally;
        });

    if (IsCastingEncounterSpell(boss, 29317) && sameSide(boss))
        plan.InterruptTargets.push_back(&boss);
}

void PlanNaxxHorsemen(Player& player, Player& owner, BotTalentBuild const& build, EncounterPlan& plan)
{
    struct Corner
    {
        Creature* Boss;
        uint32 Mark;
    };
    InstanceScript* instance = player.GetInstanceScript();
    std::array const corners
    {
        Corner{ instance->GetCreature(DATA_BARON_RIVENDARE_BOSS), 28834 },
        Corner{ instance->GetCreature(DATA_THANE_KORTHAZZ_BOSS), 28832 },
        Corner{ instance->GetCreature(DATA_LADY_BLAUMEUX_BOSS), 28833 },
        Corner{ instance->GetCreature(DATA_SIR_ZELIEK_BOSS), 28835 },
    };
    std::vector<Player const*> soakers;
    VisitHealingParty(player, owner, [&](Player const& ally)
    {
        if (!(PartyRole(ally) & lfg::PLAYER_ROLE_TANK) &&
            (ally.getClass() == CLASS_MAGE || ally.getClass() == CLASS_HUNTER || ally.getClass() == CLASS_WARLOCK ||
             (PartyRole(ally) & lfg::PLAYER_ROLE_HEALER)))
            soakers.push_back(&ally);
    });

    std::ranges::sort(soakers, {}, [](Player const* ally)
    {
        return std::tuple(bool(PartyRole(*ally) & lfg::PLAYER_ROLE_HEALER), ally->GetGUID().GetRawValue());
    });
    auto const slot = std::ranges::find(soakers, &player) - soakers.begin();
    bool const soak = slot < 2 && std::size_t(slot) < soakers.size();
    auto const tanks = EncounterTanks(player, player);
    auto const tankSlot = std::ranges::find(tanks, &player) - tanks.begin();
    uint32 const preferred = soak ? 2 + uint32(slot) : build.Role == BotRole::Tank ? uint32(tankSlot % 2) : 1;
    Creature* target = nullptr;
    auto best = std::tuple(255, true, true, 100.0f);
    for (std::size_t i = 0; i < corners.size(); ++i)
    {
        Corner const& corner = corners[i];
        if (!corner.Boss || !corner.Boss->IsAlive() || !CanAttack(player, *corner.Boss) ||
            !player.IsWithinDistInMap(corner.Boss, CombatAssistRange))
            continue;

        uint8 const stacks = EncounterStacks(player, corner.Mark);
        bool const back = i >= 2;
        auto const score = std::tuple(stacks >= 3 ? int(stacks) : 0, back != soak, i != preferred,
            corner.Boss->GetHealthPct());
        if (!target || score < best)
        {
            target = corner.Boss;
            best = score;
        }
    }

    if (!target)
        return;

    if (build.Role != BotRole::Healer)
        plan.Target = target;

    if (build.Role == BotRole::Tank)
        plan.Taunt = target->GetVictim() != &player;

    if (soak && (target->GetEntry() == NPC_LADY_BLAUMEUX || target->GetEntry() == NPC_SIR_ZELIEK) &&
        player.GetExactDist2d(*target) > 23.0f)
    {
        float const angle = target->GetAbsoluteAngle(&player) - target->GetOrientation();
        plan.MoveTo = target->GetNearPosition(17.0f, angle);
        plan.ControlsPosition = true;
    }
    else if (build.Role == BotRole::Healer && player.GetExactDist2d(*target) > 34.0f)
    {
        float const angle = target->GetAbsoluteAngle(&player) - target->GetOrientation();
        plan.MoveTo = target->GetNearPosition(23.0f, angle);
    }
}

void PlanNaxxSapphiron(Player& player, Player& owner, BotTalentBuild const& build, Creature& boss,
    EncounterPlan& plan)
{
    for (Creature* blizzard : RaidCreatures(player, { 16474 }))
        AddCircle(plan.Hazards, *blizzard, 10.0f, blizzard->GetGUID());

    PlanNaxxDecurse(player, owner, 28542, plan);
    if (!boss.IsFlying() && !boss.HasReactState(REACT_PASSIVE))
    {
        if (build.Role != BotRole::Tank && player.IsWithinDistInMap(&boss, 40.0f))
        {
            PlanDragonGroundPosition(player, boss, plan, false, GetCombatBehavior(build).Style == CombatStyle::Melee);
            plan.ControlsPosition = true;
        }
        return;
    }

    if (HasEncounterAura(player, 28522))
    {
        HoldNaxxController(plan);
        return;
    }

    std::list<GameObject*> blocks;
    player.GetGameObjectListWithEntryInGrid(blocks, 181247, CombatAssistRange);
    float best = 150.0f;
    bool sheltered = false;
    for (GameObject const* block : blocks)
    {
        if (!block->isSpawned())
            continue;

        float const angle = boss.GetAbsoluteAngle(block);
        float const fromBlock = block->GetAbsoluteAngle(&player) - angle;
        if (player.GetExactDist2d(*block) < 7.0f && std::cos(fromBlock) > 0.88f &&
            HazardClearance(player, plan.Hazards) >= 0.0f)
        {
            sheltered = true;
            break;
        }

        float const x = block->GetPositionX() + 3.5f * std::cos(angle);
        float const y = block->GetPositionY() + 3.5f * std::sin(angle);
        float const z = player.GetMapHeight(x, y, block->GetPositionZ() + 3.0f);
        Position const destination(x, y, z);
        float const distance = player.GetExactDist(destination);
        if (z > INVALID_HEIGHT && distance < best && HazardClearance(destination, plan.Hazards) >= 0.0f)
        {
            best = distance;
            plan.MoveTo = destination;
        }
    }

    if (sheltered)
        plan.MoveTo.reset();

    if (build.Role != BotRole::Healer)
    {
        plan.Target = nullptr;
        plan.Hold = true;
    }
}

void PlanNaxxKelThuzad(Player& player, Player& owner, BotTalentBuild const& build, Creature& boss,
    EncounterPlan& plan)
{
    constexpr uint32 DetonateMana = 27819, FrostBlast = 27808, Chains = 28410;
    constexpr uint32 ShadowFissure = 16129, Guardian = 16441;
    for (Creature* fissure : RaidCreatures(player, { ShadowFissure }))
        AddCircle(plan.Hazards, *fissure, 4.0f + player.GetCombatReach());

    bool const marked = HasEncounterAura(player, DetonateMana);
    VisitHealingParty(player, owner, [&](Player& ally)
    {
        if (&ally != &player && HasEncounterAura(ally, DetonateMana))
            AddCircle(plan.Hazards, ally, 10.0f, ally.GetGUID());

        if (build.Role == BotRole::Healer && HasEncounterAura(ally, FrostBlast) &&
            (!plan.Target || ally.GetHealthPct() < plan.Target->GetHealthPct()))
            plan.Target = &ally;
    });

    if (!CanAttack(player, boss))
    {
        auto adds = RaidAttackableAdds(player, { 16427, 16428, 16429 });
        std::erase_if(adds, [](Unit const* add) { return !add->IsEngaged(); });
        SelectNaxxAdds(player, owner, build, boss, plan, std::move(adds), false);
        return;
    }

    if (build.Role == BotRole::Tank)
        PlanRaidTanks(player, owner, plan, &boss, RaidAttackableAdds(player, { Guardian }));

    if (IsCastingEncounterSpell(boss, 28478))
        plan.InterruptTargets.push_back(&boss);

    if (marked || (GetCombatBehavior(build).Style != CombatStyle::Melee &&
        (build.Role != BotRole::Healer || !plan.Target)))
        PlanRaidSpread(player, owner, boss, marked ? 11.0f : 9.0f, marked, plan);

    uint32 const control = player.getClass() == CLASS_MAGE ? 118 : player.getClass() == CLASS_WARLOCK ? 5782 : 0;
    if (!control || !ReadySpell(player, control))
        return;

    if (Group const* group = player.GetGroup())
        for (GroupReference const* ref = group->GetFirstMember(); ref; ref = ref->next())
            if (Player* ally = ref->GetSource(); ally && HasEncounterAura(*ally, Chains) &&
                !IsEncounterCrowdControlled(*ally) && player.IsValidAttackTarget(ally) &&
                player.IsWithinDistInMap(ally, 28.0f) && player.IsWithinLOSInMap(ally))
            {
                plan.PrioritySpell = control;
                plan.ActionTarget = ally;
                break;
            }
}

void PlanNaxxramas(Player& player, Player& owner, BotTalentBuild const& build, InstanceScript const& instance,
    EncounterPlan& plan)
{
    struct Encounter
    {
        uint32 Index;
        uint32 Entry;
    };
    static constexpr Encounter encounters[]
    {
        { BOSS_PATCHWERK, NPC_PATCHWERK }, { BOSS_GROBBULUS, 15931 }, { BOSS_GLUTH, 15932 },
        { BOSS_NOTH, 15954 }, { BOSS_HEIGAN, NPC_HEIGAN }, { BOSS_LOATHEB, 16011 },
        { BOSS_ANUB, 15956 }, { BOSS_FAERLINA, 15953 }, { BOSS_MAEXXNA, 15952 },
        { BOSS_THADDIUS, NPC_THADDIUS }, { BOSS_RAZUVIOUS, NPC_RAZUVIOUS }, { BOSS_GOTHIK, NPC_GOTHIK },
        { BOSS_HORSEMAN, NPC_BARON_RIVENDARE }, { BOSS_SAPPHIRON, NPC_SAPPHIRON }, { BOSS_KELTHUZAD, NPC_KELTHUZAD }
    };
    for (Encounter const& encounter : encounters)
    {
        if (instance.GetBossState(encounter.Index) != IN_PROGRESS)
            continue;

        if (encounter.Index == BOSS_HORSEMAN)
        {
            PlanNaxxHorsemen(player, owner, build, plan);
            return;
        }

        auto bosses = RaidCreatures(player, { encounter.Entry });
        if (bosses.empty())
            continue;

        Creature& boss = *bosses.front();
        if (build.Role != BotRole::Healer && CanAttack(player, boss))
            plan.Target = &boss;

        switch (encounter.Index)
        {
            case BOSS_PATCHWERK: PlanNaxxPatchwerk(player, owner, build, boss, plan); break;
            case BOSS_GROBBULUS: PlanNaxxGrobbulus(player, owner, build, boss, plan); break;
            case BOSS_GLUTH: PlanNaxxGluth(player, owner, build, boss, plan); break;
            case BOSS_NOTH: PlanNaxxNoth(player, owner, build, boss, plan); break;
            case BOSS_HEIGAN: PlanNaxxHeigan(player, build, boss, plan); break;
            case BOSS_LOATHEB: PlanNaxxLoatheb(player, owner, build, plan); break;
            case BOSS_ANUB: PlanNaxxAnub(player, owner, build, boss, plan); break;
            case BOSS_FAERLINA: PlanNaxxFaerlina(player, owner, build, boss, plan); break;
            case BOSS_MAEXXNA: PlanNaxxMaexxna(player, owner, build, boss, plan); break;
            case BOSS_THADDIUS: PlanNaxxThaddius(player, owner, build, boss, plan); break;
            case BOSS_RAZUVIOUS: PlanNaxxRazuvious(player, owner, build, boss, plan); break;
            case BOSS_GOTHIK: PlanNaxxGothik(player, owner, build, boss, plan); break;
            case BOSS_SAPPHIRON: PlanNaxxSapphiron(player, owner, build, boss, plan); break;
            case BOSS_KELTHUZAD: PlanNaxxKelThuzad(player, owner, build, boss, plan); break;
            default: break;
        }
        return;
    }
}

namespace Obsidian
{
constexpr uint32 Sartharion = 0, Tenebron = 1, Vesperon = 2, Shadron = 3;
constexpr uint32 EnterPortal = 193988, ReturnPortal = 193989, TwilightPhase = 16;
constexpr uint32 Egg = 30882, Whelp = 30890, Blaze = 30643, Fissure = 30641, Tsunami = 30616;
constexpr uint32 ShadronDisciple = 30688, VesperonDisciple = 30858;
constexpr uint32 ShadronAcolyte = 31218, VesperonAcolyte = 31219;
constexpr uint32 GiftOfFire = 58766, GiftOfShadow = 57835, MoltenFury = 60430;
constexpr uint32 FlameBreath = 56908, ShadowBreath = 57570;

bool IsTwilightObjective(uint32 entry)
{
    return entry == Egg || entry == ShadronDisciple || entry == VesperonDisciple ||
        entry == ShadronAcolyte || entry == VesperonAcolyte;
}

GameObject* FindPortal(Player& player, uint32 entry)
{
    std::list<GameObject*> portals;
    player.GetGameObjectListWithEntryInGrid(portals, entry, CombatAssistRange);
    GameObject* nearest = nullptr;
    for (GameObject* portal : portals)
        if (portal->isSpawned() && player.InSamePhase(portal) &&
            (!nearest || player.GetExactDistSq(*portal) < player.GetExactDistSq(*nearest)))
            nearest = portal;

    return nearest;
}

void ApproachPortal(Player& player, GameObject& portal, EncounterPlan& plan)
{
    plan.Hold = true;
    if (portal.IsAtInteractDistance(&player) && player.IsWithinLOSInMap(&portal))
        plan.UseObject = &portal;
    else
        plan.MoveTo = portal.GetPosition();
}

bool HasPortalObjectives(Player& player, GameObject const& portal)
{
    bool found = false;
    auto collect = [&](WorldObject* object)
    {
        Creature const* creature = object->ToCreature();
        if (creature && creature->IsAlive() && IsTwilightObjective(creature->GetEntry()) &&
            portal.GetExactDist(*creature) < 50.0f)
            found = true;
    };
    Acore::WorldObjectWorker<decltype(collect)> worker(&player, collect, GRID_MAP_TYPE_MASK_CREATURE);
    // Read objectives across phases for assignment. Movement and attacks still use the actual portal phase.
    worker.i_phaseMask = TwilightPhase;
    Cell::VisitObjects(&player, worker, CombatAssistRange);
    return found;
}

bool AssignedToPortal(Player& player, GameObject const& portal)
{
    Group const* group = player.GetGroup();
    if (!group)
        return false;

    std::vector<ObjectGuid> damage;
    std::vector<ObjectGuid> heals;
    uint32 healerCount = 0;
    for (GroupReference const* ref = group->GetFirstMember(); ref; ref = ref->next())
    {
        Player const* ally = ref->GetSource();
        if (!ally || !ally->IsAlive() || !ally->IsInMap(&player) || HasActiveDuel(*ally) ||
            portal.GetExactDist(*ally) > 70.0f)
            continue;

        uint8 const role = PartyRole(*ally);
        if (role & lfg::PLAYER_ROLE_HEALER)
        {
            if (!IsInObsidianTwilight(*ally))
            {
                ++healerCount;
                if (IsManagedBot(*ally))
                    heals.push_back(ally->GetGUID());
            }
        }
        else if ((role & lfg::PLAYER_ROLE_DAMAGE) && IsManagedBot(*ally))
            damage.push_back(ally->GetGUID());
    }

    if (damage.empty())
        return false;

    auto guidValue = [](ObjectGuid guid) { return guid.GetRawValue(); };
    std::ranges::sort(damage, {}, guidValue);
    std::ranges::sort(heals, {}, guidValue);
    std::size_t const cap = player.GetMap()->Is25ManRaid() ? 4 : 2;
    std::size_t const slots = std::min(cap, damage.size() == 1 ? damage.size() : damage.size() - 1);
    auto const assigned = std::ranges::find(damage, player.GetGUID()) - damage.begin();
    if (std::size_t(assigned) < slots)
        return true;

    return healerCount >= 2 && !heals.empty() && heals.front() == player.GetGUID();
}

void PlanTwilight(Player& player, Player& owner, BotTalentBuild const& build, EncounterPlan& plan)
{
    if (build.Role == BotRole::Healer)
        VisitHealingParty(player, owner, [&](Player& ally)
        {
            if (!plan.Target || ally.GetHealthPct() < plan.Target->GetHealthPct())
                plan.Target = &ally;
        });

    Creature* objective = nullptr;
    auto score = [](Creature const& creature)
    {
        uint32 const entry = creature.GetEntry();
        bool const shadron = entry == ShadronDisciple || entry == ShadronAcolyte;
        return std::tuple(entry == Egg, !shadron, creature.GetHealthPct(), creature.GetGUID().GetRawValue());
    };
    for (Creature* creature : RaidCreatures(player, { Egg, ShadronDisciple, VesperonDisciple,
        ShadronAcolyte, VesperonAcolyte }))
        if (player.InSamePhase(creature) && CanAttack(player, *creature) &&
            (!objective || score(*creature) < score(*objective)))
            objective = creature;

    if (objective)
    {
        if (build.Role != BotRole::Healer)
            plan.Target = objective;

        return;
    }

    plan.Target = nullptr;
    plan.Hold = true;
    if (GameObject* portal = FindPortal(player, ReturnPortal))
        ApproachPortal(player, *portal, plan);
}

bool CollectWaveAndFissureHazards(Player& player, EncounterPlan& plan)
{
    bool waveActive = false;
    SpellInfo const* waveDamage = sSpellMgr->GetSpellInfo(57491);
    SpellInfo const* voidBlast = sSpellMgr->GetSpellInfo(57581);
    for (Creature* trigger : RaidCreatures(player, { Tsunami, Fissure }))
    {
        if (trigger->GetEntry() == Fissure)
        {
            AddCircle(plan.Hazards, *trigger, voidBlast ? voidBlast->Effects[EFFECT_0].CalcRadius(trigger) : 4.0f);
            continue;
        }

        if (trigger->GetObjectScale() < 0.5f)
            continue;

        // Project each moving segment to its destination, including the warning before movement.
        Position const start = *trigger;
        float const endX = std::cos(trigger->GetOrientation()) > 0.0f ? 3286.0f : 3211.0f;
        Position const end(endX, start.GetPositionY(), start.GetPositionZ());
        float const radius = waveDamage ? waveDamage->Effects[EFFECT_0].CalcRadius(trigger) : 7.0f;
        plan.Hazards.push_back({ start, end, radius + 1.0f, trigger->GetGUID() });
        waveActive = true;
    }
    return waveActive;
}

bool IsBreathing(Creature const& dragon)
{
    return IsCastingEncounterSpell(dragon, FlameBreath) || IsCastingEncounterSpell(dragon, ShadowBreath);
}

void PlanTanks(Player& player, Player& owner, Creature& boss, std::vector<Unit*> const& adds,
    std::size_t drakeCount, EncounterPlan& plan)
{
    auto tanks = RaidTanksNearBoss(player, owner, boss);
    Player const* main = RaidMainTank(boss, tanks);
    auto coverLooseAdds = [&]
    {
        if (!plan.Target || plan.Target->GetVictim() != &player)
            return;

        for (Unit* add : adds)
            if (AllyUnderAttack(player, owner, *add) && player.IsWithinDistInMap(add, 28.0f) &&
                player.IsWithinLOSInMap(add))
            {
                plan.ExtraTaunt = add;
                return;
            }
    };

    if (!main || main == &player)
    {
        plan.Target = &boss;
        plan.Taunt = boss.GetVictim() != &player;
        if (boss.GetVictim() == &player && (player.GetHealthPct() < 45.0f ||
            (IsBreathing(boss) && player.GetHealthPct() < 80.0f)))
            PlanRaidTankDefensive(player, plan);

        if (tanks.size() < 2)
            coverLooseAdds();

        return;
    }

    std::erase(tanks, main);
    plan.Target = AssignTankTarget(player, tanks, adds, drakeCount);
    plan.Taunt = plan.Target && plan.Target->GetVictim() != &player;
    if (plan.Target && plan.Target->GetVictim() == &player)
        if (Creature const* target = plan.Target->ToCreature(); target && (player.GetHealthPct() < 55.0f ||
            (IsBreathing(*target) && player.GetHealthPct() < 70.0f)))
            PlanRaidTankDefensive(player, plan);

    if (!tanks.empty() && tanks.front() == &player)
        coverLooseAdds();

    if (!plan.Target && boss.GetVictim() == main && (PartyRole(*main) & lfg::PLAYER_ROLE_TANK))
        plan.Target = &boss;

    plan.Hold = !plan.Target;
}

void Plan(Player& player, Player& owner, BotTalentBuild const& build, InstanceScript& instance,
    EncounterPlan& plan)
{
    if (IsInObsidianTwilight(player))
    {
        PlanTwilight(player, owner, build, plan);
        return;
    }

    Creature* boss = instance.GetBossState(Sartharion) == IN_PROGRESS ? instance.GetCreature(Sartharion) : nullptr;
    bool const mainFight = boss && boss->IsAlive();
    std::vector<Unit*> adds;
    for (uint32 id : { Tenebron, Shadron, Vesperon })
        if (Creature* drake = instance.GetCreature(id);
            (mainFight || instance.GetBossState(id) == IN_PROGRESS) && drake && drake->IsAlive() &&
            drake->IsEngaged() && !drake->IsFlying() && !drake->HasUnitFlag(UNIT_FLAG_NOT_SELECTABLE) &&
            player.IsWithinDistInMap(drake, CombatAssistRange) && CanAttack(player, *drake))
        {
            if (!mainFight && (!boss || player.GetExactDistSq(*drake) < player.GetExactDistSq(*boss)))
                boss = drake;
            else if (mainFight)
                adds.push_back(drake);
        }

    if (!boss || !boss->IsAlive() || !player.IsWithinDistInMap(boss, CombatAssistRange))
        return;

    bool const waveActive = CollectWaveAndFissureHazards(player, plan);
    if (build.Role != BotRole::Tank)
        if (GameObject* portal = FindPortal(player, EnterPortal);
            portal && AssignedToPortal(player, *portal) && HasPortalObjectives(player, *portal))
        {
            ApproachPortal(player, *portal, plan);
            return;
        }

    std::size_t const drakeCount = adds.size();
    Creature* enraged = nullptr;
    for (Creature* creature : RaidCreatures(player, { Whelp, Blaze }))
    {
        if (!creature->IsEngaged() || !CanAttack(player, *creature))
            continue;

        adds.push_back(creature);
        if (!enraged && creature->GetEntry() == Blaze && HasEncounterAura(*creature, MoltenFury))
            enraged = creature;
    }

    if (build.Role == BotRole::Tank)
        PlanTanks(player, owner, *boss, adds, drakeCount, plan);
    else if (build.Role == BotRole::Dps)
    {
        bool const shielded = HasEncounterAura(*boss, GiftOfFire) || HasEncounterAura(*boss, GiftOfShadow);
        if (drakeCount || !adds.empty())
            plan.Target = drakeCount ? adds.front() : enraged ? enraged : adds.front();
        else if (!shielded && CanAttack(player, *boss))
            plan.Target = boss;
        else
            plan.Hold = true;

        if (enraged && player.getClass() == CLASS_HUNTER)
        {
            plan.PrioritySpell = TranquilizingShot;
            plan.ActionTarget = enraged;
        }
    }

    auto const drakes = std::span<Unit* const>(adds).first(drakeCount);
    if (build.Role == BotRole::Healer)
    {
        auto checkTank = [&](Creature const& dragon)
        {
            Unit* victim = dragon.GetVictim();
            if (victim && victim->IsPlayer() && victim->IsAlive() && victim->GetHealthPct() < 85.0f &&
                (!plan.Target || victim->GetHealthPct() < plan.Target->GetHealthPct()) &&
                player.IsWithinDistInMap(victim, 38.0f) && player.IsWithinLOSInMap(victim) && IsBreathing(dragon))
                plan.Target = victim;
        };
        checkTank(*boss);
        for (Unit* drake : drakes)
            if (Creature const* dragon = drake->ToCreature())
                checkTank(*dragon);
    }

    if (build.Role != BotRole::Tank && (build.Role == BotRole::Healer || plan.Target == boss ||
        std::ranges::find(drakes, plan.Target) != drakes.end()))
    {
        Creature* dragon = build.Role == BotRole::Healer || !plan.Target ? boss : plan.Target->ToCreature();
        if (dragon && player.IsWithinDistInMap(dragon, 38.0f))
        {
            bool const melee = GetCombatBehavior(build).Style == CombatStyle::Melee;
            PlanDragonGroundPosition(player, *dragon, plan, false, melee);
            plan.ControlsPosition = build.Role == BotRole::Dps;
        }
    }

    // Let the tank or the moving wave clear the approach before melee resumes chasing.
    if (waveActive && plan.Target && GetCombatBehavior(build).Style == CombatStyle::Melee &&
        !player.IsWithinMeleeRange(plan.Target) && HazardClearance(*plan.Target, plan.Hazards) < 0.0f &&
        !(plan.Taunt && plan.Target->GetVictim() != &player))
    {
        plan.Target = nullptr;
        plan.Hold = true;
    }
}
}

namespace Eye
{
constexpr uint32 Malygos = 0, PhaseData = 9, DeepBreathData = 10, SurgeSequenceData = 11;
constexpr uint32 SurgeAgeData = 12;
constexpr int32 FirstSurgeTarget = 14, LastSurgeTarget = 16;
constexpr uint32 Vortex = 30090, Spark = 30084, NexusLord = 30245, Scion = 30249;
constexpr uint32 Disk = 30248, Bubble = 30282, StaticField = 30592, Skytalon = 30161;
constexpr uint32 ArcaneBreath = 56272, SparkGroundBuff = 55852, BubbleAura = 56432, BubbleProtection = 56438;
constexpr uint32 FlameSpike = 56091, EngulfInFlames = 56092, Revivify = 57090, LifeBurst = 57143;
constexpr uint32 FlameShield = 57108, BlazingSpeed = 57092, Surge10 = 57407, Surge25 = 60936;
constexpr uint32 GroundPhase = 1, DiskPhase = 2, DrakePhase = 3;

Creature* FindAdd(Player& player, uint32 entry, WorldObject const& anchor)
{
    Creature* closest = nullptr;
    for (Creature* creature : RaidCreatures(player, { entry }))
        if (CanAttack(player, *creature) &&
            (!closest || anchor.GetExactDistSq(*creature) < anchor.GetExactDistSq(*closest)))
            closest = creature;

    return closest;
}

Creature* FindDisk(Player& player)
{
    Creature* closest = nullptr;
    for (Creature* disk : RaidCreatures(player, { Disk }))
    {
        Vehicle const* kit = disk->GetVehicleKit();
        if (kit && kit->HasEmptySeat(0) && !disk->HasUnitFlag(UNIT_FLAG_NOT_SELECTABLE) &&
            std::abs(player.GetPositionZ() - disk->GetPositionZ()) < 4.0f &&
            (!closest || player.GetExactDistSq(*disk) < player.GetExactDistSq(*closest)))
            closest = disk;
    }
    return closest;
}

Creature* FindBubble(Player& player)
{
    Creature* closest = nullptr;
    float best = 100.0f;
    for (Creature* bubble : RaidCreatures(player, { Bubble }))
    {
        AuraEffect const* effect = bubble->GetAuraEffect(BubbleAura, EFFECT_1);
        if (!effect)
            continue;

        float const radius = 12.0f * (1.0f - 0.02f * float(effect->GetTickNumber() + 1));
        if (radius < 3.0f)
            continue;

        float const distance = player.GetExactDist(*bubble);
        if (distance - radius < best && player.IsWithinLOSInMap(bubble))
        {
            best = distance - radius;
            closest = bubble;
        }
    }
    return closest;
}

void PlanGround(Player& player, Player& owner, BotTalentBuild const& build, Creature& boss, EncounterPlan& plan)
{
    if (build.Role == BotRole::Tank)
    {
        auto const tanks = RaidTanksNearBoss(player, owner, boss);
        Player const* main = RaidMainTank(boss, tanks);
        plan.Target = &boss;
        plan.Taunt = (!main || main == &player) && boss.GetVictim() != &player;
        if (boss.GetVictim() == &player && (player.GetHealthPct() < 50.0f ||
            (IsCastingEncounterSpell(boss, ArcaneBreath) && player.GetHealthPct() < 80.0f)))
            PlanRaidTankDefensive(player, plan);

        return;
    }

    if (build.Role == BotRole::Dps)
    {
        if (Creature* spark = FindAdd(player, Spark, boss))
        {
            plan.Target = spark;
            if (player.getClass() == CLASS_DEATH_KNIGHT && !spark->HasDecreaseSpeedAura())
            {
                plan.ActionTarget = spark;
                plan.PrioritySpell = 45524; // Chains of Ice
            }
            return;
        }

        plan.Target = CanAttack(player, boss) ? &boss : nullptr;
        if (!plan.Target)
            return;

        if (!HasEncounterAura(player, 55849))
        {
            bool const melee = GetCombatBehavior(build).Style == CombatStyle::Melee;
            for (Creature* spark : RaidCreatures(player, { Spark }))
                if (spark->HasAura(SparkGroundBuff) && player.IsWithinDistInMap(spark, 23.0f) &&
                    player.IsWithinLOSInMap(spark) && std::abs(player.GetPositionZ() - spark->GetPositionZ()) < 3.0f &&
                    (!melee || boss.IsWithinMeleeRange(spark)) && !boss.isInFront(spark))
                {
                    if (player.GetExactDist2d(*spark) > 2.0f)
                        plan.MoveTo = spark->GetPosition();

                    return;
                }
        }
    }

    if (player.IsWithinDistInMap(&boss, 38.0f))
    {
        bool const melee = GetCombatBehavior(build).Style == CombatStyle::Melee;
        PlanDragonGroundPosition(player, boss, plan, false, melee);
        plan.ControlsPosition = plan.Target != nullptr;
    }
}

void PlanPlatform(Player& player, BotTalentBuild const& build, Creature& boss, EncounterPlan& plan)
{
    bool const deepBreath = boss.AI() && boss.AI()->GetData(DeepBreathData);
    if (Creature* bubble = FindBubble(player); bubble && !player.HasAura(BubbleProtection) &&
        player.GetExactDist2d(*bubble) > 2.0f)
    {
        plan.MoveTo = bubble->GetPosition();
        return;
    }

    Creature* lord = FindAdd(player, NexusLord, player);
    Creature* scion = FindAdd(player, Scion, player);
    bool const melee = GetCombatBehavior(build).Style == CombatStyle::Melee;
    if (build.Role == BotRole::Dps && melee && !deepBreath && scion)
        if (Creature* disk = FindDisk(player))
        {
            plan.Hold = true;
            if (player.GetExactDist(*disk) < 4.0f && player.IsWithinLOSInMap(disk))
                plan.SpellClickTarget = disk;
            else
                plan.MoveTo = disk->GetPosition();

            // SpellClick is executed after movement, while the plan holds normal attacks.
            if (plan.SpellClickTarget)
                plan.Hold = false;

            return;
        }

    if (build.Role == BotRole::Tank && lord && (!deepBreath || player.IsWithinMeleeRange(lord)))
    {
        plan.Target = lord;
        plan.Taunt = lord->GetVictim() != &player;
    }
    else if (build.Role == BotRole::Dps && (lord || (!melee && scion)))
    {
        Creature* target = lord ? lord : scion;
        if (!deepBreath || (melee ? player.IsWithinMeleeRange(target) : player.IsWithinDistInMap(target, 29.0f)))
        {
            plan.Target = target;
            plan.ControlsPosition = deepBreath;
        }
    }

    if (build.Role != BotRole::Healer && !plan.Target)
        plan.Hold = true;

    if (lord && lord->HasAura(57060))
    {
        if (player.getClass() == CLASS_MAGE)
            plan.PrioritySpell = 30449; // Spellsteal
        else if (player.getClass() == CLASS_SHAMAN)
            plan.PrioritySpell = 370; // Purge
        else if (player.getClass() == CLASS_PRIEST)
            plan.PrioritySpell = DispelMagic;

        if (plan.PrioritySpell)
            plan.ActionTarget = lord;
    }
}

void Plan(Player& player, Player& owner, BotTalentBuild const& build, InstanceScript& instance,
    EncounterPlan& plan)
{
    if (instance.GetBossState(Malygos) != IN_PROGRESS)
        return;

    Creature* boss = instance.GetCreature(Malygos);
    if (!boss || !boss->IsAlive() || !boss->AI())
        return;

    switch (boss->AI()->GetData(PhaseData))
    {
        case GroundPhase: PlanGround(player, owner, build, *boss, plan); break;
        case DiskPhase: PlanPlatform(player, build, *boss, plan); break;
        case DrakePhase: plan.Hold = true; break; // The encounter boards living players through the native summon.
        default: break;
    }
}

void FlyTo(Creature& mount, Position const& destination, float tolerance = 3.0f)
{
    MotionMaster* motion = mount.GetMotionMaster();
    if (mount.GetExactDist(destination) < tolerance)
    {
        if (motion->GetMotionSlotType(MOTION_SLOT_ACTIVE) == POINT_MOTION_TYPE)
            motion->MovementExpiredOnSlot(MOTION_SLOT_ACTIVE);

        return;
    }

    float x, y, z;
    if (motion->GetMotionSlotType(MOTION_SLOT_ACTIVE) == POINT_MOTION_TYPE &&
        motion->GetDestination(x, y, z) && destination.GetExactDist(x, y, z) < tolerance)
        return;

    motion->MovePoint(CombatPositionPoint, destination, FORCED_MOVEMENT_FLY, 0.0f, false, true, AnimTier::Fly);
}

void FlyDisk(Player& player, Player& owner, BotTalentBuild const& build, Creature& disk, BotEyeVehicleState& state)
{
    Creature* target = ObjectAccessor::GetCreature(disk, state.DiskTarget);
    if (!target || target->GetEntry() != Scion || !CanAttack(player, *target))
        target = FindAdd(player, Scion, disk);

    if (!target)
        target = FindAdd(player, NexusLord, disk);

    if (!target)
    {
        state.DiskTarget.Clear();
        return;
    }

    state.DiskTarget = target->GetGUID();

    CombatBehavior const& behavior = GetCombatBehavior(build);
    bool const melee = behavior.Style == CombatStyle::Melee;
    if ((melee ? player.IsWithinMeleeRange(target) : player.IsWithinDistInMap(target, 25.0f)) &&
        player.IsWithinLOSInMap(target))
    {
        FlyTo(disk, disk.GetPosition());
        player.SetInFront(target);
        if (melee && player.GetVictim() != target)
            player.Attack(target, true);

        if (behavior.Act && !player.IsNonMeleeSpellCast(false))
            behavior.Act(player, owner, *target);

        return;
    }

    float const range = melee ? std::max(1.5f, player.GetMeleeRange(target) - 2.0f) : 17.0f;
    float const angle = target->GetAbsoluteAngle(&disk);
    Position const destination(target->GetPositionX() + range * std::cos(angle),
        target->GetPositionY() + range * std::sin(angle), target->GetPositionZ(), angle + float(M_PI));
    FlyTo(disk, destination, 0.9f);
}

bool CastDrakeSpell(Creature& drake, Unit& target, uint32 spell)
{
    SpellInfo const* info = sSpellMgr->GetSpellInfo(spell);
    CharmInfo* charm = drake.GetCharmInfo();
    return info && drake.HasSpell(spell) && (!charm || !charm->GetGlobalCooldownMgr().HasGlobalCooldown(info)) &&
        CastControlledCreatureSpell(drake, target, spell);
}

float FlightClearance(Position const& position, Creature const& boss, std::list<Creature*> const& fields)
{
    float clearance = position.GetExactDist(boss) - (31.0f + boss.GetCombatReach());
    for (Creature const* field : fields)
        clearance = std::min(clearance, position.GetExactDist(*field) - 33.0f);

    return clearance;
}

bool PositionDrake(Player& player, Creature& drake, Creature& boss)
{
    auto const fields = RaidCreatures(player, { StaticField });
    float const current = FlightClearance(drake, boss, fields);
    std::optional<Position> fallback;
    for (uint32 step = 0; step < 24; ++step)
    {
        float const angle = boss.GetHomePosition().GetOrientation() + float(step) * float(M_PI) / 12.0f;
        Position const destination(boss.GetPositionX() + 48.0f * std::cos(angle),
            boss.GetPositionY() + 48.0f * std::sin(angle), boss.GetPositionZ(), angle + float(M_PI));
        if (FlightClearance(destination, boss, fields) < 1.0f)
            continue;

        if (!fallback)
            fallback = destination;

        bool safeRoute = true;
        for (float fraction : { 0.25f, 0.5f, 0.75f })
        {
            Position const sample(std::lerp(drake.GetPositionX(), destination.GetPositionX(), fraction),
                std::lerp(drake.GetPositionY(), destination.GetPositionY(), fraction),
                std::lerp(drake.GetPositionZ(), destination.GetPositionZ(), fraction));
            if (FlightClearance(sample, boss, fields) < std::min(0.0f, current) - 1.0f)
                safeRoute = false;
        }

        if (safeRoute)
        {
            FlyTo(drake, destination);
            return current < 0.0f || drake.GetExactDist(destination) > 27.0f;
        }
    }

    if (current < 0.0f && fallback)
        FlyTo(drake, *fallback);

    return current < 0.0f;
}

bool HandleSurge(Creature& drake, Creature& boss, BotEyeVehicleState& state)
{
    uint32 const sequence = boss.AI()->GetData(SurgeSequenceData);
    if (sequence != state.SurgeSequence)
    {
        state.SurgeSequence = sequence;
        state.ShieldedForSurge = false;
    }

    bool marked = false;
    for (int32 slot = FirstSurgeTarget; slot <= LastSurgeTarget; ++slot)
        marked |= boss.AI()->GetGUID(slot) == drake.GetGUID();

    bool const burning = drake.HasAura(Surge10) || drake.HasAura(Surge25);
    Milliseconds const warningAge{boss.AI()->GetData(SurgeAgeData)};
    if (!marked || state.ShieldedForSurge || (!burning && warningAge > Seconds{4}))
        return false;

    uint8 const points = drake.GetComboPoints();
    auto const delay = points >= 3 ? Milliseconds{2300} : Milliseconds{2800};
    if (points && (burning || warningAge >= delay))
        state.ShieldedForSurge = CastDrakeSpell(drake, drake, FlameShield);

    if (state.ShieldedForSurge)
        return true;

    if (points < 3 && drake.GetPower(POWER_ENERGY) >= 35)
    {
        if (Unit* target = drake.GetComboTarget(); target && target != &boss && target->IsAlive())
            CastDrakeSpell(drake, *target, Revivify);
        else
            CastDrakeSpell(drake, boss, FlameSpike);
    }

    // Hold both energy and combo points until Flame Shield can cover the damaging aura.
    return true;
}

void HealDrakes(Player& player, Player& owner, Creature& drake)
{
    Unit* lowest = &drake;
    uint32 injured = 0;
    VisitHealingParty(player, owner, [&](Player& ally)
    {
        Unit* mount = ally.GetVehicleBase();
        if (mount && mount->GetEntry() == Skytalon && mount->IsAlive() && drake.IsWithinDistInMap(mount, 53.0f) &&
            drake.IsWithinLOSInMap(mount))
        {
            if (mount->GetHealthPct() < 83.0f)
                ++injured;

            if (mount->GetHealthPct() < lowest->GetHealthPct())
                lowest = mount;
        }
    });

    uint8 const points = drake.GetComboPoints();
    bool const burst = (points >= 3 && (injured >= 2 || lowest->GetHealthPct() < 45.0f)) ||
        (points >= 5 && lowest->GetHealthPct() < 90.0f);
    if (burst)
    {
        if (drake.GetPower(POWER_ENERGY) >= 75)
            CastDrakeSpell(drake, drake, LifeBurst);

        return;
    }

    if (points >= 5 && drake.GetPower(POWER_ENERGY) < 75)
        return;

    if (Unit* target = drake.GetComboTarget(); points && target && target->GetEntry() == Skytalon &&
        target->IsAlive() && drake.IsWithinDistInMap(target, 50.0f) && drake.IsWithinLOSInMap(target) &&
        lowest->GetHealthPct() >= 40.0f)
        lowest = target;

    if (drake.GetPower(POWER_ENERGY) >= 35)
        CastDrakeSpell(drake, *lowest, Revivify);
}

void FlyDrake(Player& player, Player& owner, BotTalentBuild const& build, Creature& drake, Creature& boss,
    BotEyeVehicleState& state)
{
    bool const escaping = PositionDrake(player, drake, boss);
    if (!boss.AI() || boss.AI()->GetData(PhaseData) != DrakePhase)
        return;

    if (HandleSurge(drake, boss, state))
        return;

    if (escaping && CastDrakeSpell(drake, drake, BlazingSpeed))
        return;

    if (build.Role == BotRole::Healer)
    {
        HealDrakes(player, owner, drake);
        return;
    }

    if (drake.GetHealthPct() < 25.0f && (!drake.HasAura(Revivify, drake.GetGUID()) || !drake.GetComboPoints()) &&
        CastDrakeSpell(drake, drake, Revivify))
        return;

    if (!drake.IsValidAttackTarget(&boss) || !drake.IsWithinDistInMap(&boss, 57.0f))
        return;

    if (drake.GetComboPoints(&boss) >= 2)
    {
        if (drake.GetPower(POWER_ENERGY) >= 75)
            CastDrakeSpell(drake, boss, EngulfInFlames);

        return;
    }

    if (drake.GetPower(POWER_ENERGY) >= 35)
        CastDrakeSpell(drake, boss, FlameSpike);
}

void HealInVortex(Player& player, Player& owner)
{
    Unit* target = nullptr;
    VisitHealingParty(player, owner, [&](Player& ally)
    {
        if (ally.GetHealthPct() < 78.0f && (!target || ally.GetHealthPct() < target->GetHealthPct()))
            target = &ally;
    });
    if (!target)
        return;

    switch (player.getClass())
    {
        case CLASS_PRIEST:
            if (!target->HasAura(6788) && TryCombatSpell(player, *target, 17))
                return;

            TryCombatSpell(player, *target, 139);
            break;
        case CLASS_DRUID: TryCombatSpell(player, *target, 774); break;
        case CLASS_PALADIN: TryCombatSpell(player, *target, 20473); break;
        case CLASS_SHAMAN: TryCombatSpell(player, *target, 61295); break;
        default: break;
    }
}
}
namespace Ulduar
{
constexpr uint32 Leviathan = 0;
constexpr uint32 Razorscale = 2;
constexpr uint32 SiegeEngine = 33060;
constexpr uint32 SiegeTurret = 33067;
constexpr uint32 Demolisher = 33109;
constexpr uint32 DemolisherMechanic = 33167;
constexpr uint32 Chopper = 33062;
constexpr uint32 LeviathanSeat = 33114;
constexpr uint32 Mechanolift = 33214;
constexpr uint32 LiquidPyrite = 33189;
constexpr uint32 Pursued = 62374;
constexpr uint32 FlameVents = 62396;
constexpr uint32 Shutdown = 62475;
constexpr uint32 Hookshot = 62336;
constexpr uint32 Tar = 62286;
constexpr uint32 BurningTar = 62292;
constexpr uint32 SpeedBoost = 62299;
constexpr uint32 HurlBoulder = 62306;
constexpr uint32 ThrowPassenger = 62324;
constexpr uint32 Ram = 62345;
constexpr uint32 SteamRush = 62346;
constexpr uint32 FireCannon = 62358;
constexpr uint32 SiegeAntiAirRocket = 62359;
constexpr uint32 IncreasedSpeed = 62471;
constexpr uint32 GrabCrate = 62479;
constexpr uint32 HurlPyrite = 62490;
constexpr uint32 Electroshock = 62522;
constexpr uint32 Mortar = 62634;
constexpr uint32 SonicHorn = 62974;
constexpr uint32 FlameBreath = 63317;
constexpr uint32 LoadCatapult = 64414;
constexpr uint32 FirstAidKit = 64660;
constexpr uint32 ShieldGenerator = 64677;
constexpr uint32 ChainLightning = 64758;
constexpr uint32 DemolisherAntiAirRocket = 64979;
constexpr uint32 FlameStalker = 34188;
constexpr uint32 RuneGuardian = 33388;
constexpr uint32 RuneWatcher = 33453;
constexpr uint32 RuneSentinel = 33846;
constexpr uint32 Whirlwind = 63808;
constexpr uint32 FuseArmor = 64821;
constexpr uint32 FusedArmor = 64774;
constexpr uint32 RazorscalePermanentGround = 4;
constexpr float VehicleBoardingRange = 4.0f;

Unit* GroundVehicle(Unit& rider)
{
    Unit* base = rider.GetVehicleBase();
    if (base && base->GetVehicleBase())
        base = base->GetVehicleBase();

    if (base && (base->GetEntry() == SiegeEngine || base->GetEntry() == Demolisher || base->GetEntry() == Chopper))
        return base;

    return nullptr;
}

void CollectLeviathanHazards(Player& player, std::vector<GroundHazard>& hazards)
{
    // Tower markers precede the impact. Dark-green tar only hurts vehicles after it catches fire.
    for (Creature* marker : RaidCreatures(player, { 33364, 33365, 33369, 33370, 33108, 33212, 33090 }))
    {
        if (marker->GetEntry() == 33090 && !marker->HasAura(BurningTar))
            continue;

        AddCircle(hazards, *marker, marker->GetEntry() == 33090 ? 5.0f : 10.0f, marker->GetGUID());
    }
}

struct BoardingSeat
{
    Creature* Mount;
    int8 Index;
    bool Driver;
};

std::optional<BoardingSeat> AssignVehicle(Player& player, Player& owner, EncounterPlan const& plan)
{
    std::vector<BoardingSeat> seats;
    for (Creature* mount : RaidCreatures(owner, { SiegeEngine, SiegeTurret, Demolisher, DemolisherMechanic, Chopper }))
    {
        Vehicle const* kit = mount->GetVehicleKit();
        if (!kit || !mount->HasNpcFlag(UNIT_NPC_FLAG_SPELLCLICK) || mount->HasUnitFlag(UNIT_FLAG_NOT_SELECTABLE))
            continue;

        Unit const* parent = mount->GetVehicleBase();
        if (!parent && kit->HasEmptySeat(0))
            seats.push_back({ mount, 0, true });
        else if (parent && parent->GetVehicleKit() && parent->GetVehicleKit()->GetPassenger(0) &&
                 kit->HasEmptySeat(0) && (mount->GetEntry() != DemolisherMechanic ||
                                         !parent->GetVehicleKit()->GetPassenger(3)))
            seats.push_back({ mount, 0, false });
        else if (mount->GetEntry() == Chopper && kit->HasEmptySeat(1))
            seats.push_back({ mount, 1, false });
    }

    std::vector<Player*> riders;
    VisitHealingParty(owner, owner, [&](Player& ally)
    {
        if (IsManagedBot(ally) && !ally.GetVehicle() && !ally.IsMounted() && !ally.IsFalling() &&
            !HasEncounterAura(ally, Hookshot))
            riders.push_back(&ally);
    });

    // Tanks get first pick of the siege engines, DPS of the demolishers, and healers of occupied turrets.
    std::ranges::sort(riders, {}, [](Player const* rider)
    {
        uint8 const role = PartyRole(*rider);
        return std::tuple((role & lfg::PLAYER_ROLE_TANK) ? 0 : (role & lfg::PLAYER_ROLE_HEALER) ? 2 : 1,
            rider->GetGUID().GetRawValue());
    });

    for (Player const* rider : riders)
    {
        uint8 const role = PartyRole(*rider);
        auto best = seats.end();
        std::tuple<int, float, uint64> bestRank;
        for (auto it = seats.begin(); it != seats.end(); ++it)
        {
            Creature const& mount = *it->Mount;
            float const distance = rider->GetExactDist(mount);
            if (distance > 55.0f || !rider->InSamePhase(&mount) || !rider->IsWithinLOSInMap(&mount) ||
                HazardClearance(mount, plan.Hazards) < 0.0f)
                continue;

            int const priority = it->Driver
                ? ((role & lfg::PLAYER_ROLE_HEALER) ? 2 :
                   ((role & lfg::PLAYER_ROLE_TANK) ? mount.GetEntry() != SiegeEngine : mount.GetEntry() != Demolisher))
                : (mount.GetEntry() == Chopper ? 4 : (role & lfg::PLAYER_ROLE_HEALER) ? 0 : 3);
            auto const rank = std::tuple(priority, distance, mount.GetGUID().GetRawValue());
            if (best == seats.end() || rank < bestRank)
            {
                best = it;
                bestRank = rank;
            }
        }

        if (rider == &player)
            return best == seats.end() ? std::nullopt : std::optional<BoardingSeat>{ *best };

        if (best != seats.end())
            seats.erase(best);
    }

    return std::nullopt;
}

void PlanLeviathan(Player& player, Player& owner, EncounterPlan& plan)
{
    if (HasEncounterAura(player, Hookshot) || player.IsFalling())
    {
        plan.Hold = true;
        plan.PreserveChannel = true;
        return;
    }

    CollectLeviathanHazards(player, plan.Hazards);
    auto const seat = AssignVehicle(player, owner, plan);
    if (!seat)
        return;

    if (player.GetExactDist(*seat->Mount) <= VehicleBoardingRange)
    {
        plan.SpellClickTarget = seat->Mount;
        plan.SpellClickSeat = seat->Index;
    }
    else
    {
        plan.MoveTo = seat->Mount->GetPosition();
        plan.Hold = true;
    }
}

bool CastVehicle(Creature& caster, uint32 id, Unit& target, bool ground = false, bool trajectory = false)
{
    SpellInfo const* spell = sSpellMgr->GetSpellInfo(id);
    if (!spell || !caster.HasSpell(id) || caster.IsNonMeleeSpellCast(false) || caster.IsCrowdControlled())
        return false;

    SpellCastTargets targets;
    if (ground)
        targets.SetDst(target.GetPosition());
    else
        targets.SetUnitTarget(&target);

    if (trajectory)
    {
        targets.SetSrc(caster.GetPosition());
        float const range = std::max(caster.GetExactDist2d(target), 5.0f);
        float const horizontal = 24.0f;
        float const vertical = static_cast<float>(Movement::gravity) * range / (2.0f * horizontal);
        targets.SetElevation(std::atan2(vertical, horizontal));
        targets.SetSpeed(std::hypot(horizontal, vertical));
    }

    return caster.CastSpell(targets, spell, nullptr) == SPELL_CAST_OK;
}

Creature* FindLaunchSeat(Creature& boss, Unit& vehicle)
{
    Vehicle const* kit = boss.GetVehicleKit();
    if (!kit || boss.HasAura(Shutdown) || boss.GetExactDist(vehicle) > 45.0f)
        return nullptr;

    int8 const partner = boss.GetMap()->Is25ManRaid() ? 2 : 1;
    for (int8 index = 0; index < 4; ++index)
    {
        Unit* seat = kit->GetPassenger(index);
        Unit* pairedSeat = kit->GetPassenger(static_cast<int8>(index ^ partner));
        Vehicle const* seatKit = seat ? seat->GetVehicleKit() : nullptr;
        Vehicle const* pairedKit = pairedSeat ? pairedSeat->GetVehicleKit() : nullptr;
        if (!seatKit || !seatKit->HasEmptySeat(0) || (pairedKit && !pairedKit->HasEmptySeat(0)))
            continue;

        Unit const* device = seatKit->GetPassenger(2);
        if (device && !device->GetCurrentSpell(CURRENT_CHANNELED_SPELL))
            return seat->ToCreature();
    }

    return nullptr;
}

void OverloadLeviathan(Player& player, Player& owner, Creature& seat, BotTalentBuild const& build)
{
    Vehicle const* kit = seat.GetVehicleKit();
    if (!kit)
        return;

    // The native script activates both turrets in the pair and triggers Overload Circuit on each turret death.
    Unit* turret = kit->GetPassenger(1);
    if (!turret || !CanAttack(player, *turret))
    {
        int8 const partner = player.GetMap()->Is25ManRaid() ? 2 : 1;
        int8 const index = static_cast<int8>(seat.GetTransSeat() ^ partner);
        Unit* pairedSeat = seat.GetVehicle() ? seat.GetVehicle()->GetPassenger(index) : nullptr;
        Vehicle const* pairedKit = pairedSeat ? pairedSeat->GetVehicleKit() : nullptr;
        turret = pairedKit ? pairedKit->GetPassenger(1) : nullptr;
    }

    if (!turret || !CanAttack(player, *turret))
        return;

    player.SetInFront(turret);
    player.Attack(turret, true);
    auto const& behavior = GetCombatBehavior(build);
    if (behavior.Act && behavior.Style != CombatStyle::Healing && !player.IsNonMeleeSpellCast(false))
        behavior.Act(player, owner, *turret);
}

void DriveTo(Creature& vehicle, std::optional<Position> const& destination, BotRaidVehicleState& state)
{
    if (!destination)
    {
        if (state.Destination && !vehicle.movespline->Finalized())
            vehicle.StopMoving();

        state.Destination.reset();
        return;
    }

    if (state.Destination && state.Destination->GetExactDist2d(*destination) < 4.0f &&
        !vehicle.movespline->Finalized())
        return;

    state.Destination = destination;
    vehicle.GetMotionMaster()->MovePoint(CombatPositionPoint, *destination, FORCED_MOVEMENT_RUN, 0.0f, true, false);
}

std::optional<Position> VehicleRoute(Creature& vehicle, Unit const& target, float range, bool fleeing,
    Creature const* boss, std::vector<GroundHazard> const& hazards)
{
    if (HazardClearance(vehicle, hazards) < 0.0f)
        return EscapeHazards(vehicle, hazards, 3.0f);

    float const distance = vehicle.GetExactDist2d(target);
    if (!fleeing && distance <= range + 3.0f)
        return std::nullopt;

    float const direction = vehicle.GetRelativeAngle(&target) + (fleeing ? float(M_PI) : 0.0f);
    float const step = fleeing ? 25.0f : std::clamp(distance - range, 4.0f, 25.0f);
    std::optional<Position> route;
    float best = 0.0f;
    for (float turn : { 0.0f, 0.55f, -0.55f, 1.1f, -1.1f, 1.65f, -1.65f })
    {
        Position candidate = vehicle.GetPosition();
        vehicle.MovePositionToFirstCollision(candidate, step, direction + turn);
        float const clearance = HazardClearance(candidate, hazards);
        Position midpoint = vehicle.GetPosition();
        midpoint.Relocate((midpoint.GetPositionX() + candidate.GetPositionX()) * 0.5f,
            (midpoint.GetPositionY() + candidate.GetPositionY()) * 0.5f,
            (midpoint.GetPositionZ() + candidate.GetPositionZ()) * 0.5f);
        if (vehicle.GetExactDist2d(candidate) < 3.0f || clearance < 0.0f ||
            HazardClearance(midpoint, hazards) < 0.0f ||
            std::abs(candidate.GetPositionZ() - vehicle.GetPositionZ()) > 4.0f ||
            (boss && boss->IsAIEnabled && !boss->AI()->IsInBoundary(&candidate)))
            continue;

        float const remaining = candidate.GetExactDist2d(target);
        float const progress = fleeing ? remaining - distance : distance - remaining;
        float const score = progress + std::min(clearance, 8.0f) * 0.25f;
        if (score > best)
        {
            best = score;
            route = candidate;
        }
    }

    return route;
}

Creature* VehicleEnemy(Player& player, Player& owner, Creature* boss)
{
    if (boss && CanAttack(player, *boss))
        return boss;

    Creature* target = nullptr;
    float best = 55.0f;
    for (Creature* enemy : RaidCreatures(player, { 33237, 33236, 33572, 33264, 33571, 34234 }))
    {
        float const distance = player.GetExactDist(*enemy);
        if (distance < best && (enemy->IsInCombat() || distance < 20.0f ||
            (GroundVehicle(owner) && owner.GetExactDist(*enemy) < 20.0f)) && CanAttack(player, *enemy))
        {
            best = distance;
            target = enemy;
        }
    }

    return target;
}

void ControlTurret(Player& rider, Creature& mount, Unit& base, Creature* target, Creature* boss)
{
    bool const siege = mount.GetEntry() == SiegeTurret;
    if (siege && (base.GetHealthPct() < 45.0f ||
        (boss && boss->GetExactDist2d(base) < 20.0f && IsCastingEncounterSpell(*boss, FlameVents))) &&
        CastVehicle(mount, ShieldGenerator, mount))
        return;

    if (base.GetEntry() == Demolisher && base.GetPower(POWER_ENERGY) <= 35)
    {
        if (Creature* pyrite = mount.FindNearestCreature(LiquidPyrite, 40.0f);
            pyrite && CastVehicle(mount, GrabCrate, *pyrite))
            return;
    }

    if (boss && (!target || (!siege && base.GetPower(POWER_ENERGY) <= 35)))
        if (Creature* lift = mount.FindNearestCreature(Mechanolift, 70.0f);
            lift && CastVehicle(mount, siege ? SiegeAntiAirRocket : DemolisherAntiAirRocket, *lift, true))
            return;

    if (!siege && boss && !(PartyRole(rider) & lfg::PLAYER_ROLE_HEALER) && rider.GetHealthPct() > 60.0f &&
        base.GetVehicleKit() && !base.GetVehicleKit()->GetPassenger(3) && FindLaunchSeat(*boss, base) &&
        CastVehicle(mount, LoadCatapult, base))
        return;

    if (!siege && HasEncounterAura(base, Pursued) && CastVehicle(mount, IncreasedSpeed, mount))
        return;

    if (target)
        CastVehicle(mount, siege ? FireCannon : Mortar, *target, true);
}

void ControlDriver(Player& owner, Creature& vehicle, Creature* target, Creature* boss,
    std::vector<GroundHazard> const& hazards, BotRaidVehicleState& state)
{
    uint32 const entry = vehicle.GetEntry();
    bool const pursued = boss && (boss->GetVictim() == &vehicle || HasEncounterAura(vehicle, Pursued)) &&
        !boss->HasAura(Shutdown);
    Unit* const chased = boss ? boss->GetVictim() : nullptr;
    Unit* const lead = GroundVehicle(owner);
    Unit& heading = entry == Chopper && chased && chased != &vehicle && chased->GetVehicleKit()
        ? *chased : target ? static_cast<Unit&>(*target) : lead ? *lead : owner;
    float const range = !target ? 12.0f : entry == SiegeEngine ? 10.0f : entry == Demolisher ? 30.0f : 12.0f;
    auto const route = VehicleRoute(vehicle, heading, range, pursued, boss, hazards);
    DriveTo(vehicle, route, state);

    if (!target)
        return;

    if (entry == SiegeEngine)
    {
        float const distance = vehicle.GetExactDist2d(*target);
        if (distance <= 24.0f && IsCastingEncounterSpell(*target, FlameVents))
        {
            vehicle.SetInFront(target);
            if (CastVehicle(vehicle, Electroshock, *target))
                return;
        }

        if (pursued && route && distance < 25.0f && HazardClearance(vehicle, hazards) >= 0.0f)
        {
            float const bearing = vehicle.GetRelativeAngle(&*route);
            Position endpoint = vehicle.GetPosition();
            vehicle.MovePositionToFirstCollision(endpoint, 35.0f, bearing);
            if (HazardClearance(endpoint, hazards) >= 0.0f &&
                (!boss->IsAIEnabled || boss->AI()->IsInBoundary(&endpoint)))
            {
                vehicle.SetOrientation(vehicle.GetAbsoluteAngle(&*route));
                CastVehicle(vehicle, SteamRush, vehicle);
            }
        }
        else if (!pursued && distance <= 16.0f)
        {
            vehicle.SetInFront(target);
            CastVehicle(vehicle, Ram, *target);
        }
    }
    else if (entry == Demolisher)
    {
        if (boss && vehicle.GetVehicleKit() && vehicle.GetVehicleKit()->GetPassenger(3))
        {
            bool launchInProgress = false;
            VisitHealingParty(owner, owner, [&](Player const& ally)
            {
                launchInProgress |= HasEncounterAura(ally, Hookshot);
            });
            if (!launchInProgress)
                if (Creature* seat = FindLaunchSeat(*boss, vehicle);
                    seat && CastVehicle(vehicle, ThrowPassenger, *seat, true, true))
                    return;
        }

        if (!CastVehicle(vehicle, HurlPyrite, *target, true))
            CastVehicle(vehicle, HurlBoulder, *target, true);
    }
    else
    {
        if (pursued && CastVehicle(vehicle, SpeedBoost, vehicle))
            return;

        if (Vehicle const* kit = vehicle.GetVehicleKit())
            if (Unit* passenger = kit->GetPassenger(1); passenger && passenger->IsPlayer() &&
                passenger->GetHealthPct() < 65.0f && CastVehicle(vehicle, FirstAidKit, *passenger))
                return;

        if (chased && vehicle.GetExactDist2d(*chased) <= 13.0f && CastVehicle(vehicle, Tar, vehicle))
            return;

        if (!pursued && vehicle.GetExactDist2d(*target) <= 30.0f)
        {
            vehicle.SetInFront(target);
            CastVehicle(vehicle, SonicHorn, *target);
        }
    }
}

bool UpdateVehicle(Player& player, Player& owner, BotTalentBuild const& build, BotRaidVehicleState& state,
    TimePoint now)
{
    Unit* base = player.GetVehicleBase();
    Creature* mount = base ? base->ToCreature() : nullptr;
    Unit* groundVehicle = GroundVehicle(player);
    if (!mount || (!groundVehicle && mount->GetEntry() != LeviathanSeat))
    {
        state = {};
        return false;
    }

    InstanceScript* instance = player.GetInstanceScript();
    if (!instance)
        return false;

    if (state.Seat != mount->GetGUID())
    {
        state = {};
        state.Seat = mount->GetGUID();
        player.AttackStop();
        StopCombatPet(player);
    }

    if (now < state.NextUpdate || !mount->IsAlive())
        return true;

    state.NextUpdate = now + Milliseconds{350};
    if (instance->GetBossState(Leviathan) == DONE || instance->GetBossState(Razorscale) == IN_PROGRESS)
    {
        // The instance normally removes the vehicles. Leave a surviving vehicle only when it is safe to dismount.
        if (groundVehicle && !groundVehicle->IsFalling() && !player.IsFalling())
        {
            if (groundVehicle->IsStopped() && !groundVehicle->isMoving() && groundVehicle->movespline->Finalized())
                player.ExitVehicle();
            else if (groundVehicle == mount && player.GetTransSeat() == 0)
                DriveTo(*mount, std::nullopt, state);
        }

        return true;
    }

    Creature* boss = instance->GetBossState(Leviathan) == IN_PROGRESS ? instance->GetCreature(Leviathan) : nullptr;
    if (mount->GetEntry() == LeviathanSeat)
    {
        if (boss)
            OverloadLeviathan(player, owner, *mount, build);

        return true;
    }

    if (player.GetTransSeat() != 0 || !groundVehicle || !groundVehicle->IsAlive())
        return true;

    Creature* target = VehicleEnemy(player, owner, boss);
    if (mount->GetEntry() == SiegeTurret || mount->GetEntry() == DemolisherMechanic)
        ControlTurret(player, *mount, *groundVehicle, target, boss);
    else
    {
        std::vector<GroundHazard> hazards;
        if (boss)
            CollectLeviathanHazards(player, hazards);

        ControlDriver(owner, *mount, target, boss, hazards, state);
    }

    return true;
}

GameObject* AssignHarpoon(Player& player, Player& owner, EncounterPlan const& plan)
{
    std::list<GameObject*> harpoons;
    owner.GetGameObjectListWithEntryInGrid(harpoons, { 194519, 194541, 194542, 194543 }, CombatAssistRange);
    harpoons.sort([](GameObject const* left, GameObject const* right)
    {
        return left->GetGUID().GetRawValue() < right->GetGUID().GetRawValue();
    });

    std::vector<Player*> operators;
    VisitHealingParty(owner, owner, [&](Player& ally)
    {
        if (IsManagedBot(ally) && !ally.GetVehicle() && !ally.IsMounted() && !ally.IsImmobilizedState())
            operators.push_back(&ally);
    });

    for (GameObject* harpoon : harpoons)
    {
        if (!harpoon->isSpawned() || harpoon->HasGameObjectFlag(GO_FLAG_NOT_SELECTABLE) ||
            HazardClearance(*harpoon, plan.Hazards) < 0.0f)
            continue;

        auto selected = operators.end();
        std::tuple<int, float, uint64> best;
        for (auto it = operators.begin(); it != operators.end(); ++it)
        {
            Player const& ally = **it;
            if (!ally.IsWithinDistInMap(harpoon, 45.0f) || !ally.IsWithinLOSInMap(harpoon))
                continue;

            uint8 const role = PartyRole(ally);
            auto const rank = std::tuple((role & lfg::PLAYER_ROLE_TANK) ? 2 : (role & lfg::PLAYER_ROLE_HEALER) ? 1 : 0,
                ally.GetExactDistSq(*harpoon), ally.GetGUID().GetRawValue());
            if (selected == operators.end() || rank < best)
            {
                selected = it;
                best = rank;
            }
        }

        if (selected == operators.end())
            continue;

        if (*selected == &player)
            return harpoon;

        operators.erase(selected);
    }

    return nullptr;
}

void PlanRazorscale(Player& player, Player& owner, BotTalentBuild const& build, Creature& boss, EncounterPlan& plan)
{
    for (Creature* flare : RaidCreatures(player, { FlameStalker }))
        AddCircle(plan.Hazards, *flare, 6.0f, flare->GetGUID());

    bool const permanent = boss.IsAIEnabled && boss.AI()->GetData(RazorscalePermanentGround);
    bool const airborne = !permanent && boss.HasUnitMovementFlag(MOVEMENTFLAG_DISABLE_GRAVITY);
    auto adds = RaidAttackableAdds(player, { RuneGuardian, RuneWatcher, RuneSentinel });
    for (Unit* add : adds)
    {
        if (add->GetEntry() == RuneSentinel && HasEncounterAura(*add, Whirlwind))
            AddCircle(plan.Hazards, *add, 8.0f, add->GetGUID());

        if (add->GetEntry() == RuneWatcher && IsCastingEncounterSpell(*add, ChainLightning))
            plan.InterruptTargets.push_back(add);
    }

    bool const tank = build.Role == BotRole::Tank;
    if (airborne)
    {
        if (GameObject* harpoon = AssignHarpoon(player, owner, plan))
        {
            if (harpoon->IsAtInteractDistance(&player) && player.IsWithinLOSInMap(harpoon))
                plan.UseObject = harpoon;
            else
                plan.MoveTo = harpoon->GetPosition();

            plan.Hold = true;
            return;
        }

        if (tank)
            PlanRaidTanks(player, owner, plan, nullptr, std::move(adds));
        else if (build.Role == BotRole::Dps)
        {
            auto const watcher = std::ranges::find_if(adds,
                [](Unit const* add) { return add->GetEntry() == RuneWatcher; });
            plan.Target = watcher != adds.end() ? *watcher : adds.empty() ? nullptr : adds.front();
        }

        plan.Hold = !plan.Target && build.Role != BotRole::Healer;
        return;
    }

    if (tank && !permanent && !adds.empty())
    {
        PlanRaidTanks(player, owner, plan, nullptr, std::move(adds));
        return;
    }

    if (build.Role != BotRole::Healer && CanAttack(player, boss))
        plan.Target = &boss;

    if (permanent && tank)
    {
        PlanRaidTankSwap(player, owner, boss, 4, [](Player const& ally) -> uint8
        {
            return HasEncounterAura(ally, FusedArmor) ? 5 : EncounterStacks(ally, FuseArmor);
        }, plan);

        if (boss.GetVictim() == &player)
        {
            if (player.GetHealthPct() < 45.0f || IsCastingEncounterSpell(boss, FlameBreath))
                PlanRaidTankDefensive(player, plan);

            if (HazardClearance(boss, plan.Hazards) < 0.0f)
                plan.MoveTo = EscapeHazards(player, plan.Hazards, 5.0f);
        }
    }

    if (!tank || boss.GetVictim() == &player)
    {
        if (!plan.MoveTo)
            PlanDragonGroundPosition(player, boss, plan, tank, GetCombatBehavior(build).Style == CombatStyle::Melee);

        plan.ControlsPosition = plan.Target == &boss;
    }
}

std::list<DynamicObject*> GroundEffects(Player& player, std::initializer_list<uint32> spells)
{
    std::list<DynamicObject*> effects;
    auto collect = [&](WorldObject* object)
    {
        DynamicObject* ground = object->ToDynObject();
        if (ground && player.IsWithinDistInMap(ground, 45.0f) &&
            std::ranges::find(spells, ground->GetSpellId()) != spells.end())
            effects.push_back(ground);
    };
    Acore::WorldObjectWorker<decltype(collect)> worker(&player, collect, GRID_MAP_TYPE_MASK_DYNAMICOBJECT);
    Cell::VisitObjects(&player, worker, 45.0f);
    effects.sort([&](DynamicObject const* a, DynamicObject const* b)
    {
        return player.GetExactDistSq(*a) < player.GetExactDistSq(*b);
    });
    return effects;
}

bool IsMelee(BotTalentBuild const& build)
{
    return GetCombatBehavior(build).Style == CombatStyle::Melee;
}

void WaitForMechanic(EncounterPlan& plan)
{
    plan.Target = nullptr;
    plan.Hold = true;
}

void PlanEnemy(Player& player, BotTalentBuild const& build, Unit& enemy, EncounterPlan& plan)
{
    if (build.Role == BotRole::Healer || !CanAttack(player, enemy))
        return;

    plan.Target = &enemy;
    plan.Taunt = build.Role == BotRole::Tank;
}

void AddHazards(Player& player, EncounterPlan& plan, std::initializer_list<uint32> entries, float radius)
{
    for (Creature* marker : RaidCreatures(player, entries))
        AddCircle(plan.Hazards, *marker, radius, marker->GetGUID());
}

bool ApproachPoint(Player& player, Position const& point, EncounterPlan& plan, float tolerance = 2.0f)
{
    float const x = point.GetPositionX();
    float const y = point.GetPositionY();
    float const z = player.GetMapHeight(x, y, point.GetPositionZ() + 3.0f);
    Position const ground(x, y, z);
    if (z <= INVALID_HEIGHT || player.GetExactDist(ground) <= tolerance ||
        HazardClearance(ground, plan.Hazards) < 0.0f)
        return false;

    plan.MoveTo = ground;
    return true;
}

void FleeRaid(Player& player, Player& owner, BotTalentBuild const& build, EncounterPlan& plan, float range)
{
    VisitHealingParty(player, owner, [&](Player const& ally)
    {
        if (&ally != &player && player.IsWithinDistInMap(&ally, 35.0f))
            AddCircle(plan.Hazards, ally, range);
    });
    if (build.Role == BotRole::Healer)
        plan.ControlsPosition = true;
    else
        WaitForMechanic(plan);
}

void PlanMagicCleanse(Player& player, Player& owner, EncounterPlan& plan, uint32 aura)
{
    uint32 spell;
    switch (player.getClass())
    {
        case CLASS_PALADIN: spell = 4987; break; // Cleanse
        case CLASS_PRIEST: spell = 527; break; // Dispel Magic
        default: return;
    }

    if (!ReadySpell(player, spell))
        return;

    VisitHealingParty(player, owner, [&](Player& ally)
    {
        if (!plan.ActionTarget && HasEncounterAura(ally, aura) && player.IsWithinDistInMap(&ally, 30.0f) &&
            player.IsWithinLOSInMap(&ally))
        {
            plan.PrioritySpell = spell;
            plan.ActionTarget = &ally;
        }
    });
}

void PlanIgnis(Player& player, Player& owner, BotTalentBuild const& build, Creature& boss, EncounterPlan& plan)
{
    constexpr uint32 Construct = 33121, Scorch = 33123, Water = 22515, Molten = 62373, Brittle = 62382;
    auto const scorch = RaidCreatures(player, { Scorch });
    for (Creature* patch : scorch)
        if (patch->HasAura(62548))
            AddCircle(plan.Hazards, *patch, 10.0f, patch->GetGUID());

    auto const constructs = RaidAttackableAdds(player, { Construct });
    PlanEnemy(player, build, boss, plan);
    if (build.Role == BotRole::Tank)
    {
        if (RaidTanksNearBoss(player, owner, boss).size() > 1)
            PlanRaidTanks(player, owner, plan, &boss, constructs);

        if (plan.Target && plan.Target->GetEntry() == Construct)
        {
            Unit& add = *plan.Target;
            if (add.GetVictim() != &player || HasEncounterAura(add, Brittle))
                return;

            if (HasEncounterAura(add, Molten))
            {
                if (Creature* water = player.FindNearestCreature(Water, 60.0f))
                    ApproachPoint(player, *water, plan, 6.0f);
            }
            else
            {
                Creature* patch = nullptr;
                float best = 40.0f;
                for (Creature* candidate : scorch)
                {
                    float const distance = add.GetExactDist2d(*candidate);
                    if (candidate->HasAura(62548) && distance < best)
                    {
                        best = distance;
                        patch = candidate;
                    }
                }

                // Lead the construct through the middle while standing on the other side of the fire.
                if (patch && best > 3.0f)
                {
                    Position farSide = patch->GetPosition();
                    float const angle = add.GetAbsoluteAngle(patch);
                    farSide.Relocate(farSide.GetPositionX() + std::cos(angle) * 14.0f,
                        farSide.GetPositionY() + std::sin(angle) * 14.0f, farSide.GetPositionZ());
                    ApproachPoint(player, farSide, plan, 3.0f);
                }

                plan.ControlsPosition = true;
            }

            return;
        }

        if (boss.GetVictim() == &player && player.GetHealthPct() < 50.0f)
            PlanRaidTankDefensive(player, plan);
    }
    else if (build.Role == BotRole::Healer)
    {
        VisitHealingParty(player, owner, [&](Player& ally)
        {
            if (HasEncounterAura(ally, 62717) && ally.GetHealthPct() < 85.0f &&
                (!plan.Target || ally.GetHealthPct() < plan.Target->GetHealthPct()))
                plan.Target = &ally;
        });
    }
    else
    {
        auto const brittle = std::ranges::find_if(constructs, [](Unit const* add)
        {
            return HasEncounterAura(*add, Brittle);
        });
        if (brittle != constructs.end())
            plan.Target = *brittle;
    }

    if (IsCastingEncounterSpell(boss, 62680) && player.IsNonMeleeSpellCast(false, false, true))
        plan.CancelCast = true;
}

void PlanDeconstructor(Player& player, Player& owner, BotTalentBuild const& build, Creature& boss,
    EncounterPlan& plan)
{
    constexpr uint32 Scrapbot = 33343, Pummeller = 33344, Boombot = 33346, Heart = 33329, LifeSpark = 34004;
    constexpr uint32 SearingLight = 63018, GravityBomb = 63024, Tantrum = 62776;
    AddHazards(player, plan, { 34001 }, 8.0f);
    VisitHealingParty(player, owner, [&](Player const& ally)
    {
        if (&ally != &player && (HasEncounterAura(ally, GravityBomb) || HasEncounterAura(ally, SearingLight)))
            AddCircle(plan.Hazards, ally, 11.0f);
    });

    if (HasEncounterAura(player, GravityBomb) || HasEncounterAura(player, SearingLight))
    {
        FleeRaid(player, owner, build, plan, 12.0f);
        return;
    }

    bool const exposed = boss.HasUnitFlag(UNIT_FLAG_NOT_SELECTABLE);
    auto const scrap = RaidAttackableAdds(player, { Scrapbot });
    auto const bombs = RaidAttackableAdds(player, { Boombot });
    if (IsMelee(build))
        for (Unit* bomb : bombs)
            AddCircle(plan.Hazards, *bomb, 10.0f, bomb->GetGUID());

    if (build.Role == BotRole::Tank)
    {
        auto adds = RaidAttackableAdds(player, { LifeSpark, Pummeller });
        PlanRaidTanks(player, owner, plan, exposed ? nullptr : &boss, std::move(adds));
        if (IsCastingEncounterSpell(boss, Tantrum) || HasEncounterAura(boss, Tantrum))
            PlanRaidTankDefensive(player, plan);

        if (exposed && !plan.Target)
            WaitForMechanic(plan);

        return;
    }

    if (build.Role != BotRole::Dps)
        return;

    auto const sparks = RaidAttackableAdds(player, { LifeSpark });
    if (!sparks.empty())
    {
        plan.Target = sparks.front();
        return;
    }

    if (!IsMelee(build))
        for (Unit* bomb : bombs)
            if (std::ranges::any_of(scrap, [&](Unit const* bot) { return bomb->GetExactDist2d(*bot) < 9.0f; }))
            {
                plan.Target = bomb;
                return;
            }

    if (!scrap.empty())
    {
        plan.Target = *std::ranges::min_element(scrap, {}, [&](Unit const* bot) { return boss.GetExactDistSq(*bot); });
        return;
    }

    if (exposed)
    {
        auto const hearts = RaidAttackableAdds(player, { Heart });
        // Destroying the heart activates hard mode. Leave a health buffer during a normal pull.
        if (!hearts.empty() && hearts.front()->GetHealthPct() > 30.0f)
            plan.Target = hearts.front();
        else
            WaitForMechanic(plan);
    }
    else
        PlanEnemy(player, build, boss, plan);
}

void PlanIronAssembly(Player& player, Player& owner, BotTalentBuild const& build, InstanceScript& instance,
    EncounterPlan& plan)
{
    constexpr uint32 Steelbreaker = 20, Molgeim = 21, Brundir = 22;
    constexpr uint32 FusionPunch = 61903, Overload = 61869, Tendrils = 61887, LightningWhirl = 61915;
    constexpr uint32 ChainLightning = 61879, OverwhelmingPower = 64637, RunePower = 33705;
    std::vector<Unit*> council;
    for (uint32 data : { Steelbreaker, Molgeim, Brundir })
        if (Creature* member = instance.GetCreature(data);
            member && player.IsWithinDistInMap(member, CombatAssistRange) && CanAttack(player, *member))
            council.push_back(member);

    if (council.empty())
        return;

    AddHazards(player, plan, { 32958 }, 9.0f);
    Unit& focus = *council.front();
    for (Unit* member : council)
    {
        if (IsCastingEncounterSpell(*member, Overload) || HasEncounterAura(*member, Overload))
            AddCircle(plan.Hazards, *member, 30.0f, member->GetGUID());
        else if (HasEncounterAura(*member, Tendrils))
            AddCircle(plan.Hazards, *member, 12.0f, member->GetGUID());

        if (IsCastingEncounterSpell(*member, ChainLightning) || IsCastingEncounterSpell(*member, LightningWhirl))
            plan.InterruptTargets.push_back(member);
    }

    plan.PrioritizeInterrupts = true;
    PlanMagicCleanse(player, owner, plan, FusionPunch);

    Aura const* power = player.GetAura(sSpellMgr->GetSpellIdForDifficulty(OverwhelmingPower, &player));
    if (power && power->GetDuration() <= 6000)
    {
        FleeRaid(player, owner, build, plan, 18.0f);
        return;
    }

    if (build.Role == BotRole::Tank)
    {
        std::vector<Unit*> offTargets(council.begin() + 1, council.end());
        PlanRaidTanks(player, owner, plan, &focus, std::move(offTargets));
        if (focus.IsCreature() && council.size() == 1 && focus.GetEntry() == 32867)
            PlanRaidTankSwap(player, owner, *focus.ToCreature(), 1, [](Player const& tank) -> uint8
            {
                Aura const* aura = tank.GetAura(sSpellMgr->GetSpellIdForDifficulty(OverwhelmingPower, &tank));
                return aura && aura->GetDuration() < 10000 ? 1 : 0;
            }, plan);

        if (plan.Target && plan.Target->GetVictim() == &player)
        {
            for (Creature* rune : RaidCreatures(player, { RunePower }))
                if (rune->GetExactDist2d(*plan.Target) < 6.0f)
                    AddCircle(plan.Hazards, *rune, 11.0f, rune->GetGUID());

            if (!plan.PrioritySpell && IsCastingEncounterSpell(*plan.Target, FusionPunch))
                PlanRaidTankDefensive(player, plan);
        }
    }
    else if (build.Role == BotRole::Dps)
    {
        if (IsMelee(build) && HazardClearance(focus, plan.Hazards) < 0.0f)
            WaitForMechanic(plan);
        else
            plan.Target = &focus;

        if (!IsMelee(build))
            if (Creature* rune = player.FindNearestCreature(RunePower, 30.0f);
                rune && rune->IsWithinDistInMap(&focus, 34.0f) && !HasEncounterAura(player, 64320))
                ApproachPoint(player, *rune, plan, 2.0f);
    }
}

void PlanKologarn(Player& player, Player& owner, BotTalentBuild const& build, Creature& boss, EncounterPlan& plan)
{
    constexpr uint32 RightArm = 32934, Rubble = 33768, Armor = 63355, EyeLeft = 33632, EyeRight = 33802;
    auto const arms = RaidAttackableAdds(player, { RightArm });
    auto const adds = RaidAttackableAdds(player, { Rubble });
    for (Creature* beam : RaidCreatures(player, { EyeLeft, EyeRight }))
    {
        AddCircle(plan.Hazards, *beam, 5.0f, beam->GetGUID());
        if (beam->GetVictim() == &player || HasEncounterAura(player, 63702) || HasEncounterAura(player, 63676))
        {
            PlanFlee(player, *beam, plan);
            WaitForMechanic(plan);
        }
    }

    if (plan.Hold)
        return;

    PlanEnemy(player, build, boss, plan);
    if (build.Role == BotRole::Tank)
    {
        if (!adds.empty() && RaidTanksNearBoss(player, owner, boss).size() > 1)
            PlanRaidTanks(player, owner, plan, &boss, adds);

        if (plan.Target == &boss)
            PlanRaidTankSwap(player, owner, boss, 2, [](Player const& tank) { return EncounterStacks(tank, Armor); },
                plan);
    }
    else if (build.Role == BotRole::Dps)
    {
        if (!arms.empty())
            plan.Target = arms.front();
        else if (!adds.empty())
            plan.Target = adds.front();
    }

    if (plan.Target == &boss && build.Role == BotRole::Tank && boss.GetVictim() == &player)
        plan.ControlsPosition = true;
}

void PlanAuriaya(Player& player, Player& owner, BotTalentBuild const& build, Creature& boss, EncounterPlan& plan)
{
    constexpr uint32 Sentry = 34014, Defender = 34035, Guardian = 34034, Essence = 34098;
    constexpr uint32 TerrifyingScreech = 64386, SentinelBlast = 64389;
    AddHazards(player, plan, { Essence }, 6.0f);
    auto const adds = RaidAttackableAdds(player, { Sentry, Defender, Guardian });
    if (build.Role == BotRole::Tank)
        PlanRaidTanks(player, owner, plan, &boss, adds);
    else if (build.Role == BotRole::Dps)
    {
        auto const sentry = std::ranges::find_if(adds, [](Unit const* add) { return add->GetEntry() == Sentry; });
        plan.Target = sentry == adds.end() ? &boss : *sentry;
    }

    if (IsCastingEncounterSpell(boss, SentinelBlast))
    {
        plan.InterruptTargets.push_back(&boss);
        plan.PrioritizeInterrupts = true;
    }

    if (Unit const* tank = boss.GetVictim(); tank && tank != &player && player.GetExactDist2d(*tank) > 5.0f &&
        ((!plan.Target || plan.Target == &boss) || IsCastingEncounterSpell(boss, 64422)))
        ApproachPoint(player, *tank, plan, 4.0f);

    if (plan.Target == &boss)
        plan.ControlsPosition = true;

    PlanRaidFear(player, boss, false, plan, TerrifyingScreech);
}

void PlanHodir(Player& player, Player& owner, BotTalentBuild const& build, Creature& boss, EncounterPlan& plan)
{
    constexpr uint32 FlashFreeze = 61968, Sheltered = 62464, Snowdrift = 33174, FrozenBlows = 62478;
    constexpr uint32 BitingCold = 62039, ToastyFire = 33342, Warmth = 62821, Starlight = 62807;
    AddHazards(player, plan, { 33169, 33173 }, 5.0f);
    if (IsCastingEncounterSpell(boss, FlashFreeze))
    {
        WaitForMechanic(plan);
        if (!HasEncounterAura(player, Sheltered))
            if (Creature* drift = player.FindNearestCreature(Snowdrift, 50.0f))
            {
                std::erase_if(plan.Hazards, [&](GroundHazard const& hazard)
                {
                    return hazard.MovingSource && drift->GetExactDist2d(hazard.Start) < 3.0f;
                });
                ApproachPoint(player, *drift, plan, 1.5f);
            }

        return;
    }

    PlanMagicCleanse(player, owner, plan, 62469); // Freeze
    PlanEnemy(player, build, boss, plan);
    if (build.Role == BotRole::Tank && boss.GetVictim() == &player &&
        (HasEncounterAura(boss, FrozenBlows) || IsCastingEncounterSpell(boss, FrozenBlows)))
    {
        if (!plan.PrioritySpell)
            PlanRaidTankDefensive(player, plan);
    }
    else if (build.Role == BotRole::Dps)
    {
        auto const ice = RaidAttackableAdds(player, { 32926, 32938 });
        if (!ice.empty())
            plan.Target = ice.front();
    }

    if (IsMelee(build))
    {
        if (!HasEncounterAura(player, Warmth) && EncounterStacks(player, BitingCold) >= 2 &&
            player.IsWithinMeleeRange(&boss) && !player.isMoving())
        {
            Position step = player.GetPosition();
            float const around = player.GetRelativeAngle(&boss) + float(M_PI) / 2.0f;
            player.MovePositionToFirstCollision(step, 4.0f, around);
            ApproachPoint(player, step, plan);
        }

        return;
    }

    if (HasEncounterAura(player, Warmth) && HasEncounterAura(player, Starlight))
        return;

    if (!HasEncounterAura(player, Warmth))
        if (Creature* fire = player.FindNearestCreature(ToastyFire, 24.0f);
            fire && fire->IsWithinDistInMap(&boss, 28.0f) && ApproachPoint(player, *fire, plan, 3.0f))
            return;

    if (!HasEncounterAura(player, Starlight))
        for (DynamicObject* light : GroundEffects(player, { Starlight }))
            if (light->IsWithinDistInMap(&boss, 28.0f) && ApproachPoint(player, *light, plan, 3.0f))
                break;
}

bool InThorimArena(Position const& position)
{
    return position.GetPositionX() < 2180.0f && position.GetPositionX() > 2085.0f &&
        position.GetPositionY() > -305.0f && position.GetPositionY() < -214.0f && position.GetPositionZ() < 425.0f;
}

bool ThorimHallway(Player& player, Player& owner)
{
    if (!player.GetGroup())
        return false;

    std::vector<Player const*> team;
    for (GroupReference const* ref = player.GetGroup()->GetFirstMember(); ref; ref = ref->next())
        if (Player const* member = ref->GetSource(); member && member->IsInMap(&player) && IsManagedBot(*member) &&
            (PartyRole(*member) & PartyRole(player) &
             (lfg::PLAYER_ROLE_TANK | lfg::PLAYER_ROLE_HEALER | lfg::PLAYER_ROLE_DAMAGE)))
            team.push_back(member);

    std::ranges::sort(team, {}, [](Player const* member) { return member->GetGUID().GetRawValue(); });
    auto const seat = std::ranges::find(team, &player);
    if (seat == team.end())
        return false;

    bool const damage = PartyRole(player) & lfg::PLAYER_ROLE_DAMAGE;
    if (team.size() == 1)
        return damage || (PartyRole(player) & lfg::PLAYER_ROLE_TANK && owner.HasTankSpec());

    return (seat - team.begin()) % 2 == 1;
}

void PlanThorim(Player& player, Player& owner, BotTalentBuild const& build, Creature& boss, EncounterPlan& plan)
{
    constexpr uint32 Sheath = 62276, UnbalancingStrike = 62130, LightningPillar = 32892;
    constexpr uint32 RunicColossus = 32872, RuneGiant = 32873, Evoker = 32878;
    constexpr uint32 LeverGate = 500, Lever = 501, FirstDoor = 503, SecondDoor = 504;
    bool const arena = InThorimArena(player);
    Position const center(2134.68f, -263.13f, 419.44f);
    if (!HasEncounterAura(boss, Sheath))
    {
        if (!arena && player.GetPositionZ() > 430.0f && player.GetPositionY() > -326.0f &&
            player.GetExactDist2d(center) < 70.0f)
        {
            plan.JumpTo = center;
            WaitForMechanic(plan);
            return;
        }

        AddHazards(player, plan, { 32879 }, 10.0f); // Sif's blizzard trigger
        for (Creature* pillar : RaidCreatures(player, { LightningPillar }))
        {
            if (!HasEncounterAura(*pillar, 62976))
                continue;

            float const angle = boss.GetAbsoluteAngle(pillar);
            Position const end(boss.GetPositionX() + 52.0f * std::cos(angle),
                boss.GetPositionY() + 52.0f * std::sin(angle), boss.GetPositionZ());
            plan.Hazards.push_back({ boss.GetPosition(), end, 7.0f, pillar->GetGUID() });
        }

        PlanEnemy(player, build, boss, plan);
        if (build.Role == BotRole::Tank && plan.Target)
            PlanRaidTankSwap(player, owner, boss, 1, [](Player const& tank) -> uint8
            {
                return HasEncounterAura(tank, UnbalancingStrike) ? 1 : 0;
            }, plan);
        else if (build.Role != BotRole::Tank && !IsMelee(build))
            PlanRaidSpread(player, owner, boss, 9.0f, false, plan);

        return;
    }

    InstanceScript& instance = *player.GetInstanceScript();
    GameObject* gate = instance.GetGameObject(LeverGate);
    GameObject* lever = instance.GetGameObject(Lever);
    bool const leverReady = lever && !lever->HasGameObjectFlag(GO_FLAG_NOT_SELECTABLE) &&
        !lever->HasGameObjectFlag(GO_FLAG_INTERACT_COND);
    bool const open = gate && gate->GetGoState() == GO_STATE_ACTIVE;

    auto initial = RaidAttackableAdds(player, { 32886, 32885, 32883, 32908, 32907, 32882 });
    bool const hallway = ThorimHallway(player, owner);
    if (hallway && (initial.empty() || !arena) && (open || leverReady))
    {
        if (!open && lever)
        {
            WaitForMechanic(plan);
            if (lever->IsAtInteractDistance(&player) && player.IsWithinLOSInMap(lever))
                plan.UseObject = lever;
            else
                ApproachPoint(player, *lever, plan);

            return;
        }

        if (arena && gate)
        {
            Position const entrance(gate->GetPositionX() + 10.0f, gate->GetPositionY(), player.GetPositionZ());
            ApproachPoint(player, entrance, plan);
            WaitForMechanic(plan);
            return;
        }

        auto hall = RaidAttackableAdds(player, { 32874, 32875, 33110, RunicColossus, RuneGiant });
        std::erase_if(hall, [&](Unit const* add) { return !player.IsWithinLOSInMap(add); });
        auto const colossus = RaidCreatures(player, { RunicColossus });
        for (Creature* guard : colossus)
        {
            if (IsCastingEncounterSpell(*guard, 62057))
                AddHazards(player, plan, { 33140 }, 10.0f);
            else if (IsCastingEncounterSpell(*guard, 62058))
                AddHazards(player, plan, { 33141 }, 10.0f);
        }

        if (!hall.empty())
        {
            for (Unit* add : hall)
                if (IsCastingEncounterSpell(*add, 62334))
                    plan.InterruptTargets.push_back(add);

            plan.PrioritizeInterrupts = true;
            if (build.Role == BotRole::Tank)
            {
                plan.Target = hall.front();
                plan.Taunt = true;
            }
            else if (build.Role == BotRole::Dps)
            {
                auto medic = std::ranges::find_if(hall, [](Unit const* add) { return add->GetEntry() == 33110; });
                plan.Target = medic != hall.end() ? *medic : hall.front();
            }

            if (plan.Target || build.Role == BotRole::Healer)
                return;
        }

        GameObject* first = instance.GetGameObject(FirstDoor);
        GameObject* second = instance.GetGameObject(SecondDoor);
        GameObject* next = first && first->GetGoState() == GO_STATE_READY ? first :
            second && second->GetGoState() == GO_STATE_READY ? second : nullptr;
        if (next)
        {
            ApproachPoint(player, *next, plan, 4.0f);
            WaitForMechanic(plan);
        }
        else if (player.GetPositionZ() > 430.0f && CanAttack(player, boss))
        {
            plan.Target = &boss;
            plan.Taunt = false;
        }
        else
        {
            ApproachPoint(player, boss, plan);
            WaitForMechanic(plan);
        }

        return;
    }

    auto adds = RaidAttackableAdds(player, { 32877, Evoker, 32876, 32904 });
    if (!initial.empty())
        adds = std::move(initial);

    std::erase_if(adds, [](Unit const* add) { return !InThorimArena(*add); });
    for (Unit* add : adds)
    {
        if (IsCastingEncounterSpell(*add, 62328) || IsCastingEncounterSpell(*add, 61965))
            plan.InterruptTargets.push_back(add);

        if (IsCastingEncounterSpell(*add, 15578) || HasEncounterAura(*add, 15578))
            AddCircle(plan.Hazards, *add, 8.0f, add->GetGUID());
    }

    plan.PrioritizeInterrupts = true;
    if (build.Role == BotRole::Tank)
    {
        if (!adds.empty())
        {
            auto victim = std::ranges::find_if(adds, [&](Unit const* add)
            {
                return AllyUnderAttack(player, owner, *add);
            });
            plan.Target = victim != adds.end() ? *victim : adds.front();
            plan.Taunt = true;
        }
    }
    else if (build.Role == BotRole::Dps && !adds.empty())
    {
        auto caster = std::ranges::find_if(adds, [](Unit const* add)
        {
            return add->GetEntry() == Evoker || add->GetEntry() == 32886;
        });
        plan.Target = caster != adds.end() ? *caster : adds.front();
    }

    if (!plan.Target && (player.GetExactDist2d(center) > 22.0f || build.Role != BotRole::Healer))
    {
        if (player.GetExactDist2d(center) > 22.0f)
            ApproachPoint(player, center, plan, 12.0f);

        WaitForMechanic(plan);
    }
}

void PlanFreya(Player& player, Player& owner, BotTalentBuild const& build, Creature& boss, EncounterPlan& plan)
{
    constexpr uint32 Gift = 33228, IronRoots = 33088, StrengthenedRoots = 33168, Conservator = 33203, Spore = 33215;
    constexpr uint32 WaterSpirit = 33202, StormLasher = 32919, Snaplasher = 32916, Lasher = 32918, Bark = 62664;
    constexpr uint32 NatureFury = 62589, Grip = 62532, SporeBuff = 64321;
    plan.CancelCast = IsCastingEncounterSpell(boss, 62437); // Ground Tremor
    AddHazards(player, plan, { 34129 }, 10.0f);
    AddHazards(player, plan, { 33170 }, 5.0f);
    if (HasEncounterAura(player, NatureFury))
    {
        FleeRaid(player, owner, build, plan, 10.0f);
        return;
    }

    VisitHealingParty(player, owner, [&](Player const& ally)
    {
        if (&ally != &player && HasEncounterAura(ally, NatureFury))
            AddCircle(plan.Hazards, ally, 10.0f);
    });

    auto const conservators = RaidAttackableAdds(player, { Conservator });
    if ((!conservators.empty() || HasEncounterAura(player, Grip)) && !HasEncounterAura(player, SporeBuff))
    {
        if (Creature* spore = player.FindNearestCreature(Spore, 45.0f);
            spore && ApproachPoint(player, *spore, plan, 2.0f))
        {
            WaitForMechanic(plan);
            return;
        }
    }

    auto trio = RaidAttackableAdds(player, { WaterSpirit, StormLasher, Snaplasher });
    for (Unit* elemental : trio)
    {
        if (IsCastingEncounterSpell(*elemental, 62648) || IsCastingEncounterSpell(*elemental, 62649))
            plan.InterruptTargets.push_back(elemental);

        if (elemental->GetEntry() == Snaplasher && elemental->GetVictim() == &player &&
            EncounterStacks(*elemental, Bark) >= 12)
            AddCircle(plan.Hazards, *elemental, 11.0f, elemental->GetGUID());
    }

    plan.PrioritizeInterrupts = true;
    auto lashers = RaidAttackableAdds(player, { Lasher });
    for (Unit* lasher : lashers)
        if (lasher->GetHealthPct() <= 20.0f)
            AddCircle(plan.Hazards, *lasher, 15.0f, lasher->GetGUID());

    if (build.Role == BotRole::Tank)
    {
        trio.insert(trio.end(), conservators.begin(), conservators.end());
        PlanRaidTanks(player, owner, plan, &boss, std::move(trio));
        return;
    }

    if (build.Role != BotRole::Dps)
        return;

    auto const roots = RaidAttackableAdds(player, { IronRoots, StrengthenedRoots });
    auto const gifts = RaidAttackableAdds(player, { Gift });
    if (!gifts.empty())
        plan.Target = gifts.front();
    else if (!roots.empty())
        plan.Target = roots.front();
    else if (!conservators.empty())
        plan.Target = conservators.front();
    else if (!trio.empty())
    {
        auto const health = [](Unit const* elemental) { return elemental->GetHealthPct(); };
        auto const healthiest = std::ranges::max_element(trio, {}, health);
        bool const startedFinishing = trio.size() < 3 || health(*healthiest) <= 20.0f;
        plan.Target = startedFinishing ? *std::ranges::min_element(trio, {}, health) : *healthiest;
        if (IsMelee(build) && HazardClearance(*plan.Target, plan.Hazards) < 0.0f)
            WaitForMechanic(plan);
    }
    else if (!lashers.empty())
    {
        if (IsMelee(build))
            std::erase_if(lashers, [&](Unit const* lasher) { return HazardClearance(*lasher, plan.Hazards) < 0.0f; });

        if (lashers.empty())
            WaitForMechanic(plan);
        else
            plan.Target = lashers.front();
    }
    else
        PlanEnemy(player, build, boss, plan);
}

constexpr uint32 MagneticCoreItem = 46029, MagneticCoreUse = 64444;

std::optional<uint8> MagneticCoreSlot(Player& player, Creature& wreck)
{
    if (wreck.IsAlive() || !player.isAllowedToLoot(&wreck) ||
        (player.GetGroup() && player.GetGroup()->GetLootMethod() == MASTER_LOOT))
        return std::nullopt;

    Loot& loot = wreck.loot;
    uint32 const slots = loot.GetMaxSlotInLootFor(&player);
    for (uint32 slot = 0; slot < slots && slot <= 255; ++slot)
        if (LootItem const* item = loot.LootItemInSlot(slot, &player);
            item && item->itemid == MagneticCoreItem && !item->is_blocked && !item->is_looted)
            return static_cast<uint8>(slot);

    return std::nullopt;
}

void PlanMagneticCore(Player& player, Creature& head, EncounterPlan& plan)
{
    constexpr uint32 AssaultBot = 34057, MagneticCoreAura = 64436;
    if (head.HasAura(MagneticCoreAura))
        return;

    if (Item* core = player.GetItemByEntry(MagneticCoreItem))
    {
        if (player.CanUseItem(core) != EQUIP_ERR_OK || player.HasSpellCooldown(MagneticCoreUse))
            return;

        if (player.GetExactDist2d(head) < 12.0f && player.IsWithinLOSInMap(&head))
            plan.UseItem = core;
        else
            ApproachPoint(player, head, plan, 6.0f);

        return;
    }

    std::list<Creature*> wrecks;
    player.GetCreatureListWithEntryInGrid(wrecks, AssaultBot, 28.0f);
    for (Creature* wreck : wrecks)
    {
        auto const slot = MagneticCoreSlot(player, *wreck);
        if (!slot)
            continue;

        if (player.IsWithinDistInMap(wreck, INTERACTION_DISTANCE) && player.IsWithinLOSInMap(wreck))
        {
            plan.LootCreature = wreck;
            plan.LootSlot = *slot;
            return;
        }

        if (ApproachPoint(player, *wreck, plan))
            return;
    }
}

void PlanMimiron(Player& player, Player& owner, BotTalentBuild const& build, Creature& /*boss*/, EncounterPlan& plan)
{
    constexpr uint32 Chassis = 301, Torso = 302, Head = 303, BarrageTarget = 304;
    constexpr uint32 ShockBlast = 63631, PlasmaBlast = 62997, SpinningUp = 63414, Barrage = 63274;
    constexpr uint32 AssaultBot = 34057, BombBot = 33836, JunkBot = 33855;
    AddHazards(player, plan, { 34362, 34047 }, 4.0f); // Proximity mines and rocket markers
    AddHazards(player, plan, { 34363, 34121, BombBot }, 7.0f);
    AddHazards(player, plan, { 34149 }, 30.0f);

    InstanceScript& instance = *player.GetInstanceScript();
    Creature* chassis = instance.GetCreature(Chassis);
    Creature* torso = instance.GetCreature(Torso);
    Creature* head = instance.GetCreature(Head);
    if (chassis && IsCastingEncounterSpell(*chassis, ShockBlast))
        AddCircle(plan.Hazards, *chassis, 16.0f, chassis->GetGUID());

    if (torso && (IsCastingEncounterSpell(*torso, SpinningUp) || HasEncounterAura(*torso, Barrage)))
    {
        Creature* target = instance.GetCreature(BarrageTarget);
        float const bearing = target ? torso->GetAbsoluteAngle(target) : torso->GetOrientation();
        Position const beam(torso->GetPositionX() + std::cos(bearing) * 65.0f,
            torso->GetPositionY() + std::sin(bearing) * 65.0f, torso->GetPositionZ());
        plan.Hazards.push_back({ torso->GetPosition(), beam, 8.0f, torso->GetGUID(), true });
    }

    std::vector<Unit*> sections;
    bool repair = false;
    for (Creature* section : { chassis, torso, head })
        if (section && section->IsAlive())
        {
            repair |= IsCastingEncounterSpell(*section, 64383);
            if (CanAttack(player, *section))
                sections.push_back(section);
        }

    if (sections.empty())
    {
        if (build.Role != BotRole::Healer)
            WaitForMechanic(plan);

        return;
    }

    bool const combined = sections.size() > 1 || repair;
    bool const flyingHead = head && sections.size() == 1 && sections.front() == head && head->IsFlying();
    auto const adds = RaidAttackableAdds(player, { AssaultBot, JunkBot });
    auto const bombs = RaidAttackableAdds(player, { BombBot });
    if (build.Role == BotRole::Tank)
    {
        Unit* primary = flyingHead ? nullptr : sections.front();
        PlanRaidTanks(player, owner, plan, primary, adds);
        if (chassis && chassis->GetVictim() == &player)
        {
            Creature* cannon = chassis->FindNearestCreature(34071, 12.0f);
            if (player.GetHealthPct() < 40.0f || (cannon && IsCastingEncounterSpell(*cannon, PlasmaBlast)))
                PlanRaidTankDefensive(player, plan);
        }

        if (!plan.Target && flyingHead)
            WaitForMechanic(plan);
        else if (combined && !repair && plan.Target && std::ranges::find(sections, plan.Target) != sections.end() &&
            plan.Target->GetHealthPct() < 12.0f && std::ranges::any_of(sections, [](Unit const* part)
            {
                return part->GetHealthPct() > 22.0f;
            }))
            WaitForMechanic(plan);

        return;
    }

    if (build.Role != BotRole::Dps)
        return;

    if (!IsMelee(build) && !bombs.empty())
    {
        plan.Target = bombs.front();
        return;
    }

    if (flyingHead)
    {
        PlanMagneticCore(player, *head, plan);
        if (plan.MoveTo || plan.UseItem || plan.LootCreature)
            return;

        auto const assault = std::ranges::find_if(adds, [](Unit const* bot) { return bot->GetEntry() == AssaultBot; });
        if (assault != adds.end())
            plan.Target = *assault;
        else if (!IsMelee(build))
            plan.Target = head;
        else if (!adds.empty())
            plan.Target = adds.front();
        else
            WaitForMechanic(plan);

        return;
    }

    if (combined)
    {
        auto const health = [](Unit const* part) { return part->GetHealthPct(); };
        bool const headNeedsDamage = head && head->GetHealthPct() > 22.0f &&
            std::ranges::find(sections, head) != sections.end();
        if (IsMelee(build) && sections.size() > 1)
            std::erase_if(sections, [&](Unit const* part) { return part == head && !player.IsWithinMeleeRange(part); });

        if (sections.empty() || (!repair && IsMelee(build) && headNeedsDamage &&
            std::ranges::find(sections, head) == sections.end() &&
            health(*std::ranges::max_element(sections, {}, health)) < 16.0f))
            WaitForMechanic(plan);
        else if (repair || health(*std::ranges::max_element(sections, {}, health)) <= 22.0f)
            plan.Target = *std::ranges::min_element(sections, {}, health);
        else
            plan.Target = *std::ranges::max_element(sections, {}, health);

        return;
    }

    PlanEnemy(player, build, *sections.front(), plan);
}

void PlanVezax(Player& player, Player& owner, BotTalentBuild const& build, Creature& boss, EncounterPlan& plan,
    BotCombatState& state, TimePoint now)
{
    constexpr uint32 Animus = 33524, Vapor = 33488, SearingFlames = 62661, Surge = 62662, Mark = 63276;
    constexpr uint32 ShadowCrash = 62660, ShadowPool = 63277, ShadowBuff = 65269, VaporStacks = 63322;
    Unit* const victim = boss.GetVictim();
    Unit* impact = nullptr;
    if (Spell const* cast = boss.GetCurrentSpell(CURRENT_GENERIC_SPELL);
        cast && cast->GetSpellInfo()->Id == ShadowCrash)
        impact = cast->m_targets.GetUnitTarget();

    if (!impact && victim && boss.GetTarget() && boss.GetTarget() != victim->GetGUID())
        impact = ObjectAccessor::GetUnit(boss, boss.GetTarget());

    if (impact && impact->IsPlayer() && now >= state.UlduarVezaxCrashUntil)
    {
        state.UlduarVezaxCrash = impact->GetPosition();
        state.UlduarVezaxCrashUntil = now + Milliseconds{ 2800 };
    }

    if (state.UlduarVezaxCrash && now < state.UlduarVezaxCrashUntil)
        AddCircle(plan.Hazards, *state.UlduarVezaxCrash, 9.0f);

    if (HasEncounterAura(player, Mark))
    {
        FleeRaid(player, owner, build, plan, 12.0f);
        return;
    }

    VisitHealingParty(player, owner, [&](Player const& ally)
    {
        if (&ally != &player && HasEncounterAura(ally, Mark))
            AddCircle(plan.Hazards, ally, 11.0f);
    });

    if (IsCastingEncounterSpell(boss, SearingFlames))
    {
        plan.InterruptTargets.push_back(&boss);
        plan.PrioritizeInterrupts = true;
    }

    auto const animus = RaidAttackableAdds(player, { Animus });
    if (!animus.empty())
    {
        if (build.Role == BotRole::Tank)
            PlanRaidTanks(player, owner, plan, &boss, animus);
        else if (build.Role == BotRole::Dps)
            plan.Target = animus.front();

        return;
    }

    PlanEnemy(player, build, boss, plan);
    if (build.Role == BotRole::Tank && victim == &player && HasEncounterAura(boss, Surge))
    {
        AddCircle(plan.Hazards, boss, boss.GetCombatReach() + 5.0f, boss.GetGUID());
        PlanRaidTankDefensive(player, plan);
        return;
    }

    std::list<Creature*> vapors;
    player.GetCreatureListWithEntryInGrid(vapors, Vapor, CombatAssistRange);
    constexpr uint32 VaporArea = 63323;
    bool hasPool = false;
    for (Creature* cloud : vapors)
    {
        if (cloud->IsAlive() || !HasEncounterAura(*cloud, VaporArea))
            continue;

        hasPool = true;
        if (player.GetMaxPower(POWER_MANA) && player.GetPowerPct(POWER_MANA) < 65.0f &&
            player.GetHealthPct() > 65.0f && EncounterStacks(player, VaporStacks) < 5)
        {
            if (player.GetExactDist2d(*cloud) > 4.0f)
                ApproachPoint(player, *cloud, plan, 3.0f);

            plan.ControlsPosition = true;
            return;
        }

        AddCircle(plan.Hazards, *cloud, 8.0f, cloud->GetGUID());
    }

    bool restoreMana = false;
    VisitHealingParty(player, owner, [&](Player const& ally)
    {
        if ((PartyRole(ally) & lfg::PLAYER_ROLE_HEALER) && ally.GetMaxPower(POWER_MANA) &&
            ally.GetPowerPct(POWER_MANA) < 25.0f)
            restoreMana = true;
    });
    if (restoreMana && !hasPool && build.Role == BotRole::Dps)
    {
        auto const alive = RaidAttackableAdds(player, { Vapor });
        if (!alive.empty())
            plan.Target = alive.front();
    }

    if (build.Role == BotRole::Dps && !IsMelee(build) && player.getClass() != CLASS_HUNTER &&
        plan.Target == &boss && !HasEncounterAura(player, ShadowBuff))
        for (DynamicObject* area : GroundEffects(player, { ShadowPool }))
            if (area->IsWithinDistInMap(&boss, 33.0f) && ApproachPoint(player, *area, plan, 2.0f))
                break;
}

bool InAlgalonPhase(Player const& player)
{
    return player.GetMapId() == MAP_ULDUAR &&
        (player.HasAura(62168) || player.HasAura(62169) || player.HasAura(64417) || player.HasAura(65250));
}

void PlanAlgalon(Player& player, Player& owner, BotTalentBuild const& build, Creature& boss, EncounterPlan& plan)
{
    constexpr uint32 PhasePunch = 64412, BigBang = 64443, Star = 32955, Hole = 32953, DarkMatter = 34097;
    AddHazards(player, plan, { 33104 }, 13.0f);
    auto const holes = RaidCreatures(player, { Hole });
    if (InAlgalonPhase(player))
    {
        auto const adds = RaidAttackableAdds(player, { 33089, DarkMatter });
        if (!adds.empty() && build.Role != BotRole::Healer)
            PlanEnemy(player, build, *adds.front(), plan);
        else
            WaitForMechanic(plan);

        return;
    }

    auto const tanks = RaidTanksNearBoss(player, owner, boss);
    Player const* survivor = RaidMainTank(boss, tanks);
    if (!survivor && owner.IsAlive() && owner.IsInMap(&player))
        survivor = &owner;

    if (IsCastingEncounterSpell(boss, BigBang))
    {
        Player const* priest = nullptr;
        VisitHealingParty(player, owner, [&](Player& ally)
        {
            if (IsManagedBot(ally) && ally.getClass() == CLASS_PRIEST &&
                ((ally.HasSpell(Dispersion) && !ally.HasSpellCooldown(Dispersion)) || ally.HasAura(Dispersion)) &&
                (!priest || ally.GetGUID().GetRawValue() < priest->GetGUID().GetRawValue()))
                priest = &ally;
        });
        if (priest)
            survivor = priest;

        if (survivor == &player)
        {
            PlanEnemy(player, build, boss, plan);
            if (Spell* cast = boss.GetCurrentSpell(CURRENT_GENERIC_SPELL); cast && cast->GetCastTimeRemaining() < 2200)
            {
                if (priest == &player)
                {
                    plan.PrioritySpell = Dispersion;
                    plan.ActionTarget = &player;
                }
                else
                    PlanRaidTankDefensive(player, plan);

                plan.CancelCast = plan.PrioritySpell && ReadySpell(player, plan.PrioritySpell);
            }

            return;
        }

        WaitForMechanic(plan);
        for (Creature* hole : holes)
            if (ApproachPoint(player, *hole, plan, 0.5f))
                break;

        return;
    }

    for (Creature* hole : holes)
        AddCircle(plan.Hazards, *hole, 5.0f, hole->GetGUID());

    PlanEnemy(player, build, boss, plan);
    auto const darkMatter = RaidAttackableAdds(player, { DarkMatter });
    if (build.Role == BotRole::Tank)
    {
        if (boss.GetVictim() != &player && !darkMatter.empty())
            plan.ExtraTaunt = darkMatter.front();

        PlanRaidTankSwap(player, owner, boss, 4, [](Player const& tank)
        {
            return EncounterStacks(tank, PhasePunch);
        }, plan);
        if (boss.GetVictim() == &player && player.GetHealthPct() < 42.0f)
            PlanRaidTankDefensive(player, plan);
    }
    else if (build.Role == BotRole::Dps && boss.GetHealthPct() > 20.0f)
    {
        auto const stars = RaidAttackableAdds(player, { Star });
        // Let the stars finish collapsing in sequence as soon as there is shelter in the room.
        if (!stars.empty() && (holes.empty() || stars.front()->GetHealthPct() < 35.0f) &&
            (!IsMelee(build) || stars.front()->GetHealthPct() > 15.0f))
            plan.Target = stars.front();
    }
}

void PlanFreyaElder(Player& player, BotTalentBuild const& build, InstanceScript& instance,
    EncounterPlan& plan)
{
    for (uint32 data : { 750u, 751u, 752u })
    {
        Creature* elder = instance.GetCreature(data);
        if (!elder || !elder->IsEngaged() || !player.IsWithinDistInMap(elder, 55.0f) || !CanAttack(player, *elder))
            continue;

        AddHazards(player, plan, { 33170 }, 5.0f);
        plan.CancelCast = IsCastingEncounterSpell(*elder, 62325); // Ground Tremor
        PlanEnemy(player, build, *elder, plan);
        if (build.Role == BotRole::Dps)
        {
            auto const roots = RaidAttackableAdds(player, { 33088, 33168 });
            if (!roots.empty())
                plan.Target = roots.front();
        }

        if (build.Role == BotRole::Tank && elder->GetVictim() == &player && HasEncounterAura(*elder, 62344))
            PlanRaidTankDefensive(player, plan);

        return;
    }
}

namespace Yogg
{
constexpr uint32 Encounter = 12, SaraData = 760, BrainData = 761;
constexpr uint32 SaraSecondPhase = 3, BrainIllusion = 2, KeeperMask = 0;
constexpr uint32 Freya = 1u << 0, Hodir = 1u << 1, Mimiron = 1u << 2, Thorim = 1u << 3;
constexpr uint32 AllKeepers = Freya | Hodir | Mimiron | Thorim;
constexpr uint32 Sanity = 63050, Insane = 63120, ProtectiveFreeze = 64175, SanityWell = 33991;
constexpr uint32 ShadowBarrier = 63894, InduceMadness = 64059, IllusionAura = 63988;
constexpr uint32 DescendPortal = 34072, FleePortal = 194625, FirstIllusionDoor = 194635;
constexpr uint32 Cloud = 33292, Guardian = 33136, DarkVolley = 63038;
constexpr uint32 Crusher = 33966, Constrictor = 33983, Corruptor = 33985;
constexpr uint32 DeathRay = 33881;
constexpr uint32 Malady = 63830, BrainLink = 63802, DiminishPower = 64145, Matrix = 65210;
constexpr uint32 LaughingSkull = 33990, Influence = 33943, GrimReprisal = 63305;
constexpr uint32 Gaze = 64163, SkullGaze = 64167, DeafeningRoar = 64189;
constexpr uint32 ImmortalGuardian = 33988, MarkedGuardian = 36064, ShadowBeacon = 64465;
constexpr uint32 Weakened = 64162, DrainLife = 64159;
constexpr float SurfaceHeight = 300.0f;
Position const ArenaCenter(1980.28f, -25.5868f, 325.0f);

bool UpdateConstricted(Player& player)
{
    Unit const* mount = player.GetVehicleBase();
    if (!mount || mount->GetEntry() != Constrictor)
        return false;

    if (player.GetHealthPct() < 65.0f)
    {
        if (player.getClass() == CLASS_PALADIN)
            TryCombatSpell(player, player, 642); // Divine Shield
        else if (player.getClass() == CLASS_MAGE)
            TryCombatSpell(player, player, 45438); // Ice Block
    }

    return true;
}

bool InIllusion(Player const& player)
{
    if (player.GetMapId() != MAP_ULDUAR || player.GetPositionZ() >= SurfaceHeight)
        return false;

    InstanceScript const* instance = player.GetInstanceScript();
    return player.HasAura(IllusionAura) || (instance && instance->GetBossState(Encounter) == IN_PROGRESS &&
        player.GetExactDist2d(ArenaCenter) < 195.0f && player.GetPositionZ() > 210.0f);
}

bool SafeGroundNear(Player& player, Position const& center, float radius, EncounterPlan& plan)
{
    float best = player.GetExactDistSq(center) + radius * radius * 2.0f;
    for (uint8 slot = 0; slot < 12; ++slot)
    {
        float const angle = float(slot) * float(M_PI) / 6.0f;
        float const x = center.GetPositionX() + radius * std::cos(angle);
        float const y = center.GetPositionY() + radius * std::sin(angle);
        float const z = player.GetMapHeight(x, y, center.GetPositionZ() + 3.0f);
        Position const point(x, y, z);
        float const distance = player.GetExactDistSq(point);
        Position const midpoint((player.GetPositionX() + x) * 0.5f, (player.GetPositionY() + y) * 0.5f,
            (player.GetPositionZ() + z) * 0.5f);
        if (z <= INVALID_HEIGHT || distance >= best || HazardClearance(point, plan.Hazards) < 0.0f ||
            HazardClearance(midpoint, plan.Hazards) < 0.0f || !player.IsWithinLOS(x, y, z))
            continue;

        best = distance;
        plan.MoveTo = point;
    }

    return plan.MoveTo.has_value();
}

void PlanSara(Player& player, Player& owner, BotTalentBuild const& build, Creature& sara, EncounterPlan& plan)
{
    for (Creature* cloud : RaidCreatures(player, { Cloud }))
        if (cloud->HasAura(63084))
            AddCircle(plan.Hazards, *cloud, 7.0f, cloud->GetGUID());

    auto guardians = RaidAttackableAdds(player, { Guardian });
    std::erase_if(guardians, [](Unit const* guardian) { return guardian->GetPositionZ() < SurfaceHeight; });
    for (Unit* guardian : guardians)
        if (IsCastingEncounterSpell(*guardian, DarkVolley))
            plan.InterruptTargets.push_back(guardian);

    plan.PrioritizeInterrupts = true;
    auto const atSara = [&](Unit const* guardian)
    {
        return guardian->GetExactDist2d(sara) < 12.5f &&
            std::abs(guardian->GetPositionZ() - sara.GetPositionZ()) < 8.0f;
    };

    if (build.Role == BotRole::Tank && !guardians.empty())
    {
        PlanRaidTanks(player, owner, plan, nullptr, guardians);
        if (plan.Target && !atSara(plan.Target))
        {
            plan.HoldTaunt = plan.Target;
            if (player.GetExactDist2d(sara) > 8.0f)
                SafeGroundNear(player, sara, 6.0f, plan);

            WaitForMechanic(plan);
        }

        return;
    }

    if (build.Role == BotRole::Healer)
        return;

    auto const ready = std::ranges::find_if(guardians, atSara);
    if (ready != guardians.end())
    {
        plan.Target = *ready;
        return;
    }

    if (player.GetExactDist2d(sara) > 27.0f)
        SafeGroundNear(player, sara, 20.0f, plan);

    WaitForMechanic(plan);
}

bool RecoverSanity(Player& player, BotTalentBuild const& build, uint32 keepers, BotCombatState& state,
    EncounterPlan& plan)
{
    uint8 const sanity = EncounterStacks(player, Sanity);
    if (!(keepers & Freya) || !sanity || sanity >= 80)
    {
        state.UlduarYoggRecovering = false;
        return false;
    }

    if (sanity > 40 && !state.UlduarYoggRecovering)
        return false;

    if (build.Role == BotRole::Tank && !player.getAttackers().empty() && sanity > 22)
        return false;

    Creature* well = nullptr;
    float nearest = CombatAssistRange;
    for (Creature* candidate : RaidCreatures(player, { SanityWell }))
    {
        float const distance = player.GetExactDist(*candidate);
        if (distance < nearest && HazardClearance(*candidate, plan.Hazards) >= 0.0f)
        {
            nearest = distance;
            well = candidate;
        }
    }

    if (!well)
        return false;

    state.UlduarYoggRecovering = true;
    ApproachPoint(player, *well, plan, 4.0f);
    if (build.Role == BotRole::Healer)
        plan.ControlsPosition = true;
    else
        WaitForMechanic(plan);

    return true;
}

void PlanSpreadMalady(Player& player, Player& owner, EncounterPlan& plan)
{
    VisitHealingParty(player, owner, [&](Player const& ally)
    {
        if (&ally != &player && HasEncounterAura(ally, Malady))
            AddCircle(plan.Hazards, ally, 10.0f);
    });
}

void PlanBrainLink(Player& player, Player& owner, EncounterPlan& plan)
{
    if (!HasEncounterAura(player, BrainLink))
        return;

    std::vector<Player const*> allies;
    VisitHealingParty(player, owner, [&](Player const& ally)
    {
        if (&ally != &player && ally.GetPositionZ() > SurfaceHeight && !HasEncounterAura(ally, Malady) &&
            !HasEncounterAura(ally, Insane))
            allies.push_back(&ally);
    });

    auto countNearby = [&](Position const& position)
    {
        return std::ranges::count_if(allies,
            [&](Player const* ally) { return position.GetExactDist2d(*ally) < 16.0f; });
    };

    auto best = countNearby(player);
    Player const* group = nullptr;
    for (Player const* ally : allies)
    {
        auto const nearby = countNearby(*ally);
        if (nearby > best && HazardClearance(*ally, plan.Hazards) >= 0.0f)
        {
            best = nearby;
            group = ally;
        }
    }

    if (group)
        ApproachPoint(player, *group, plan, 2.0f);

    plan.ControlsPosition = true;
}

void PlanDispels(Player& player, Player& owner, EncounterPlan& plan)
{
    constexpr uint32 BlackPlague = 64153, DrainingPoison = 64152, CurseOfDoom = 64157, Apathy = 64156;
    uint32 toxin = 0;
    switch (player.getClass())
    {
        case CLASS_PALADIN: toxin = player.HasSpell(Cleanse) ? Cleanse : Purify; break;
        case CLASS_PRIEST: toxin = player.HasSpell(AbolishDisease) ? AbolishDisease : CureDisease; break;
        case CLASS_SHAMAN: toxin = player.HasSpell(CleanseSpirit) ? CleanseSpirit : CureToxins; break;
        case CLASS_DRUID: toxin = player.HasSpell(AbolishPoison) ? AbolishPoison : CurePoison; break;
        default: break;
    }

    if (toxin && ReadySpell(player, toxin))
        for (uint32 aura : { BlackPlague, DrainingPoison })
        {
            if ((aura == BlackPlague && player.getClass() == CLASS_DRUID) ||
                (aura == DrainingPoison && player.getClass() == CLASS_PRIEST))
                continue;

            VisitHealingParty(player, owner, [&](Player& ally)
            {
                if (!plan.ActionTarget && HasEncounterAura(ally, aura) && player.IsWithinDistInMap(&ally, 30.0f) &&
                    player.IsWithinLOSInMap(&ally))
                {
                    plan.PrioritySpell = toxin;
                    plan.ActionTarget = &ally;
                }
            });
        }

    if (!plan.ActionTarget)
        PlanNaxxDecurse(player, owner, CurseOfDoom, plan);

    if (!plan.ActionTarget)
        PlanMagicCleanse(player, owner, plan, Apathy);
}

bool PortalMelee(Player const& player)
{
    switch (player.getClass())
    {
        case CLASS_WARRIOR:
        case CLASS_PALADIN:
        case CLASS_ROGUE:
        case CLASS_DEATH_KNIGHT:
        case CLASS_DRUID:
        case CLASS_SHAMAN:
            return true;
        default:
            return false;
    }
}

Creature* AssignPortal(Player& player, Player& owner, uint32 keepers, EncounterPlan const& plan)
{
    auto portals = RaidCreatures(player, { DescendPortal });
    portals.remove_if([&](Creature const* portal)
    {
        return !portal->HasNpcFlag(UNIT_NPC_FLAG_SPELLCLICK) || HazardClearance(*portal, plan.Hazards) < 0.0f;
    });
    if (portals.empty())
        return nullptr;

    std::vector<Player*> damage;
    std::vector<Player*> healers;
    uint32 surfaceHealers = 0;
    bool healerInside = false;
    uint8 const entrySanity = (keepers & Freya) ? 42 : 52;
    auto const consider = [&](Player& ally)
    {
        if (!ally.IsAlive() || !ally.IsInMap(&player) || ally.GetExactDist2d(ArenaCenter) > 195.0f)
            return;

        bool const healer = PartyRole(ally) & lfg::PLAYER_ROLE_HEALER;
        if (ally.GetPositionZ() < SurfaceHeight)
        {
            healerInside |= healer && InIllusion(ally);
            return;
        }

        if (ally.GetExactDist2d(ArenaCenter) > 67.0f || HasEncounterAura(ally, Insane))
            return;

        surfaceHealers += healer ? 1u : 0u;
        if (!IsManagedBot(ally))
        {
            portals.remove_if([&](Creature const* portal) { return ally.GetTarget() == portal->GetGUID(); });
            return;
        }

        if (ally.GetVehicle() || ally.IsMounted() || ally.IsImmobilizedState() ||
            EncounterStacks(ally, Sanity) < entrySanity)
            return;

        if (healer)
            healers.push_back(&ally);
        else if (PartyRole(ally) & lfg::PLAYER_ROLE_DAMAGE)
            damage.push_back(&ally);
    };
    consider(player);
    if (&owner != &player)
        consider(owner);

    if (Group const* group = player.GetGroup())
        for (GroupReference const* ref = group->GetFirstMember(); ref; ref = ref->next())
            if (Player* member = ref->GetSource(); member && member != &owner && member != &player)
                consider(*member);

    auto const order = [](Player const* rider)
    {
        return std::tuple(!PortalMelee(*rider), rider->GetGUID().GetRawValue());
    };
    std::ranges::sort(damage, {}, order);
    std::ranges::sort(healers, {}, order);
    if (!healerInside && surfaceHealers > 1 && !healers.empty() && damage.size() >= 2 && portals.size() >= 3)
        damage.insert(damage.begin(), healers.front());

    for (Player const* rider : damage)
    {
        auto best = portals.end();
        float nearest = 55.0f;
        for (auto it = portals.begin(); it != portals.end(); ++it)
        {
            Creature const& portal = **it;
            float const distance = rider->GetExactDist(portal);
            if (distance < nearest && rider->IsWithinLOSInMap(&portal))
            {
                nearest = distance;
                best = it;
            }
        }

        if (rider == &player)
            return best == portals.end() ? nullptr : *best;

        if (best != portals.end())
            portals.erase(best);
    }

    return nullptr;
}

void PlanSurface(Player& player, Player& owner, BotTalentBuild const& build, uint32 keepers,
    EncounterPlan& plan, BotCombatState& state, TimePoint now)
{
    AddHazards(player, plan, { DeathRay }, 5.0f);

    PlanSpreadMalady(player, owner, plan);
    if (RecoverSanity(player, build, keepers, state, plan))
        return;

    auto const rescue = RaidAttackableAdds(player, { Constrictor });
    // Rescue a grabbed party member even when a portal is available.
    if (rescue.empty() && now >= state.UlduarYoggPortalReady && player.HasAura(Sanity))
        if (Creature* portal = AssignPortal(player, owner, keepers, plan))
        {
            if (player.GetExactDist(*portal) <= 4.5f)
                plan.SpellClickTarget = portal;
            else if (ApproachPoint(player, *portal, plan, 2.0f))
                WaitForMechanic(plan);

            if (plan.MoveTo || plan.SpellClickTarget)
                return;
        }

    PlanBrainLink(player, owner, plan);
    auto const adds = RaidAttackableAdds(player, { Crusher, Corruptor, Guardian });
    for (Unit* add : adds)
        if (IsCastingEncounterSpell(*add, DarkVolley) || IsCastingEncounterSpell(*add, DiminishPower) ||
            IsCastingEncounterSpell(*add, 64152) || IsCastingEncounterSpell(*add, 64153) ||
            IsCastingEncounterSpell(*add, 64156) || IsCastingEncounterSpell(*add, 64157))
            plan.InterruptTargets.push_back(add);

    plan.PrioritizeInterrupts = true;
    PlanDispels(player, owner, plan);
    if (build.Role == BotRole::Healer)
        return;

    if (!rescue.empty())
    {
        PlanEnemy(player, build, *rescue.front(), plan);
        return;
    }

    Unit* focus = nullptr;
    for (Unit* add : adds)
    {
        if (add->GetEntry() == Crusher && IsMelee(build) && build.Role != BotRole::Tank &&
            !HasEncounterAura(*add, 64173) && !((keepers & Mimiron) && HasEncounterAura(*add, Matrix)) &&
            (EncounterStacks(*add, 57688) >= 10 || add->GetVictim() == &player))
        {
            if (player.IsWithinMeleeRange(add))
                AddCircle(plan.Hazards, *add, 8.0f, add->GetGUID());

            continue;
        }

        if (!focus || (add->GetEntry() == Crusher &&
            ((keepers & Mimiron) && HasEncounterAura(*add, Matrix))) ||
            (IsMelee(build) && build.Role != BotRole::Tank && focus->GetEntry() == Crusher &&
             add->GetEntry() == Corruptor && !HasEncounterAura(*focus, Matrix)))
            focus = add;
    }

    if (focus)
        PlanEnemy(player, build, *focus, plan);
    else
        WaitForMechanic(plan);
}

bool LeaveIllusion(Player& player, GameObject* door, EncounterPlan& plan)
{
    auto* portal = player.FindNearestGameObject(FleePortal, 110.0f, true);
    if (portal && portal->IsAtInteractDistance(&player) && player.IsWithinLOSInMap(portal))
    {
        plan.UseObject = portal;
        WaitForMechanic(plan);
        return true;
    }

    if (door && door->GetGoState() == GO_STATE_READY)
        return false;

    if (portal && (player.IsWithinLOSInMap(portal) || !door || player.GetExactDist2d(*door) <= 6.0f) &&
        ApproachPoint(player, *portal, plan, 2.0f))
    {
        WaitForMechanic(plan);
        return true;
    }

    if (door && ApproachPoint(player, *door, plan, 2.0f))
    {
        WaitForMechanic(plan);
        return true;
    }

    return false;
}

unsigned SkullExposure(Position const& position, float facing, std::list<Creature*> const& skulls)
{
    unsigned count = 0;
    for (Creature const* skull : skulls)
        if (position.GetExactDist2d(*skull) < 31.0f &&
            std::abs(position.GetPositionZ() - skull->GetPositionZ()) < 9.0f &&
            std::cos(facing - position.GetAbsoluteAngle(skull)) > 0.0f)
            ++count;

    return count;
}

void PlanSkullPosition(Player& player, Unit& target, bool melee, EncounterPlan& plan)
{
    auto skulls = RaidCreatures(player, { LaughingSkull });
    skulls.remove_if([&](Creature const* skull)
    {
        return !skull->HasAura(SkullGaze) || !player.IsWithinLOSInMap(skull);
    });
    unsigned exposure = SkullExposure(player, player.GetAbsoluteAngle(&target), skulls);
    if (!exposure)
        return;

    float best = 38.0f * 38.0f;
    float const radius = melee ? std::max(1.5f, player.GetMeleeRange(&target) - 2.5f) : 12.0f;
    for (uint8 index = 0; index < 12; ++index)
    {
        float const angle = float(index) * float(M_PI) / 6.0f;
        float const x = target.GetPositionX() + radius * std::cos(angle);
        float const y = target.GetPositionY() + radius * std::sin(angle);
        float const z = player.GetMapHeight(x, y, target.GetPositionZ() + 3.0f);
        Position const point(x, y, z);
        if (z <= INVALID_HEIGHT || std::abs(z - target.GetPositionZ()) > 5.0f ||
            HazardClearance(point, plan.Hazards) < 0.0f || !player.IsWithinLOS(x, y, z))
            continue;

        unsigned const risk = SkullExposure(point, point.GetAbsoluteAngle(&target), skulls);
        float const distance = player.GetExactDistSq(point);
        if ((risk < exposure || (plan.MoveTo && risk == exposure && distance < best)) && distance <= 38.0f * 38.0f)
        {
            exposure = risk;
            best = distance;
            plan.MoveTo = point;
            plan.ControlsPosition = true;
        }
    }
}

void PlanIllusion(Player& player, Player& owner, BotTalentBuild const& build, Creature* brain, bool phaseThree,
    EncounterPlan& plan, BotCombatState& state, TimePoint now)
{
    // The portals last for 25s. An early return must not spend another portal in the same wave.
    state.UlduarYoggPortalReady = now + Seconds{ 27 };
    GameObject* door = nullptr;
    Spell* deadline = nullptr;
    if (brain && brain->IsAlive() && brain->IsAIEnabled)
    {
        uint32 const illusion = brain->AI()->GetData(BrainIllusion);
        if (illusion >= 1 && illusion <= 3)
            door = player.FindNearestGameObject(FirstIllusionDoor + illusion - 1, 140.0f, true);

        if (Spell* cast = brain->GetCurrentSpell(CURRENT_GENERIC_SPELL); cast &&
            cast->GetSpellInfo()->Id == InduceMadness && cast->getState() != SPELL_STATE_FINISHED)
            deadline = cast;
    }

    bool const retreat = phaseThree || !deadline || deadline->GetCastTimeRemaining() < 14000 ||
        EncounterStacks(player, Sanity) <= 20;
    if (retreat && LeaveIllusion(player, phaseThree ? nullptr : door, plan))
        return;

    auto disguises = RaidAttackableAdds(player, { Influence, 33716, 33717, 33718, 33719, 33720, 33567, 33433 });
    std::erase_if(disguises, [](Unit const* enemy) { return enemy->GetPositionZ() >= SurfaceHeight; });
    if (!phaseThree && build.Role == BotRole::Healer)
    {
        if (Unit* ally = SelectHealingTarget(player, owner);
            ally && ally->IsPlayer() && InIllusion(*ally->ToPlayer()))
            plan.Target = ally;

        if (!plan.Target)
        {
            // Follow the combat team deeper into the vision, without following a summoner who is upstairs.
            Player* partner = nullptr;
            float distance = 90.0f;
            VisitHealingParty(player, owner, [&](Player& ally)
            {
                float const range = player.GetExactDist(ally);
                if (&ally != &player && InIllusion(ally) && range < distance)
                {
                    distance = range;
                    partner = &ally;
                }
            });
            if (partner && distance > 18.0f)
                ApproachPoint(player, *partner, plan, 15.0f);
        }

        if (!plan.Target)
            WaitForMechanic(plan);

        return;
    }

    if (!phaseThree && !disguises.empty())
    {
        auto const nearest = std::ranges::min_element(disguises, {}, [&](Unit const* tentacle)
        {
            return std::tuple(!player.IsWithinLOSInMap(tentacle), tentacle->GetHealthPct() > 80.0f,
                player.GetExactDistSq(*tentacle));
        });
        PlanEnemy(player, build, **nearest, plan);
        plan.Taunt = false;
        PlanSkullPosition(player, **nearest, IsMelee(build), plan);
        if (player.GetHealthPct() < 28.0f && HasEncounterAura(**nearest, GrimReprisal))
            PlanRaidTankDefensive(player, plan);

        return;
    }

    if (!retreat && brain && door && door->GetGoState() == GO_STATE_ACTIVE && CanAttack(player, *brain))
    {
        PlanEnemy(player, build, *brain, plan);
        plan.Taunt = false;
        if (!player.IsWithinLOSInMap(brain) && player.GetExactDist(*door) > 5.0f)
            ApproachPoint(player, *door, plan, 3.0f);

        return;
    }

    WaitForMechanic(plan);
}

void PlanFinalPhase(Player& player, Player& owner, BotTalentBuild const& build, Creature& yogg,
    uint32 keepers, EncounterPlan& plan, BotCombatState& state)
{
    PlanSpreadMalady(player, owner, plan);
    bool const gaze = HasEncounterAura(yogg, Gaze);
    if (gaze && player.HasInArc(float(M_PI), &yogg))
        plan.FaceDirection = Position::NormalizeOrientation(player.GetAbsoluteAngle(&yogg) + float(M_PI));

    auto guardians = RaidAttackableAdds(player, { ImmortalGuardian, MarkedGuardian });
    for (Unit* guardian : guardians)
        if (IsCastingEncounterSpell(*guardian, DrainLife))
            plan.InterruptTargets.push_back(guardian);

    plan.PrioritizeInterrupts = true;
    if (build.Role == BotRole::Tank)
    {
        Unit* marked = nullptr;
        for (Unit* guardian : guardians)
            if (guardian->GetVictim() == &player && guardian->GetEntry() == MarkedGuardian)
            {
                marked = guardian;
                break;
            }

        if (marked)
        {
            auto separation = plan.Hazards;
            AddCircle(separation, yogg, 21.0f);
            for (Unit* guardian : guardians)
                if (guardian != marked && guardian->GetVictim() != &player)
                    AddCircle(separation, *guardian, 22.0f);

            if (auto safe = EscapeHazards(player, separation); safe && safe->GetExactDist2d(ArenaCenter) < 63.0f)
            {
                plan.MoveTo = safe;
                WaitForMechanic(plan);
                return;
            }
        }
    }

    if (RecoverSanity(player, build, keepers, state, plan))
        return;

    bool const roar = player.GetMap()->Is25ManRaid() && (keepers & AllKeepers) != AllKeepers &&
        IsCastingEncounterSpell(yogg, DeafeningRoar);
    if ((roar || player.GetHealthPct() < 36.0f) && build.Role == BotRole::Tank)
        PlanRaidTankDefensive(player, plan);

    if (gaze)
    {
        if (build.Role == BotRole::Healer)
            plan.ControlsPosition = true;
        else
            WaitForMechanic(plan);

        return;
    }

    bool const canExecute = keepers & Thorim;
    auto const needsDamage = [&](Unit const* guardian)
    {
        return canExecute ? !HasEncounterAura(*guardian, Weakened) && guardian->GetHealthPct() >= 10.0f :
            guardian->GetHealthPct() > 9.0f;
    };

    if (build.Role == BotRole::Tank && !guardians.empty())
    {
        PlanRaidTanks(player, owner, plan, nullptr, guardians);
        if (plan.Target && !needsDamage(plan.Target))
        {
            plan.HoldTaunt = plan.Target;
            WaitForMechanic(plan);
        }

        return;
    }

    if (build.Role != BotRole::Dps)
        return;

    // Immortal Guardians survive normal damage. Thorim finishes the weakened ones when present.
    std::erase_if(guardians, [&](Unit const* guardian)
    {
        return !needsDamage(guardian) || guardian->GetEntry() == MarkedGuardian ||
            HasEncounterAura(*guardian, ShadowBeacon);
    });
    if (!guardians.empty() && yogg.GetHealthPct() > 5.0f)
        plan.Target = guardians.front();
    else
        PlanEnemy(player, build, yogg, plan);
}

void Plan(Player& player, Player& owner, BotTalentBuild const& build, InstanceScript& instance,
    EncounterPlan& plan, BotCombatState& state, TimePoint now)
{
    bool const active = instance.GetBossState(Encounter) == IN_PROGRESS;
    if (InIllusion(player))
    {
        Creature* brain = active ? instance.GetCreature(BrainData) : nullptr;
        Creature* body = active ? instance.GetCreature(Encounter) : nullptr;
        bool const finished = !active || (body && body->IsVisible() && !body->HasAura(ShadowBarrier));
        if (player.HasAura(Insane))
            WaitForMechanic(plan);
        else
            PlanIllusion(player, owner, build, brain, finished, plan, state, now);

        return;
    }

    if (!active || player.GetExactDist2d(ArenaCenter) > 100.0f)
    {
        state.UlduarYoggRecovering = false;
        state.UlduarYoggPortalReady = {};
        return;
    }

    if (player.HasAura(Insane))
    {
        WaitForMechanic(plan);
        return;
    }

    uint32 const keepers = instance.GetPersistentData(KeeperMask);
    if ((keepers & Hodir) && player.HasAura(ProtectiveFreeze))
    {
        WaitForMechanic(plan);
        return;
    }

    if (Creature* body = instance.GetCreature(Encounter);
        body && body->IsAlive() && body->IsVisible() && !body->HasAura(ShadowBarrier))
    {
        PlanFinalPhase(player, owner, build, *body, keepers, plan, state);
        return;
    }

    if (Creature* sara = instance.GetCreature(SaraData); sara && sara->IsAIEnabled)
    {
        if (sara->AI()->GetData(SaraSecondPhase))
            PlanSurface(player, owner, build, keepers, plan, state, now);
        else if (sara->IsVisible())
            PlanSara(player, owner, build, *sara, plan);
    }
}
}

void Plan(Player& player, Player& owner, BotTalentBuild const& build, InstanceScript& instance, EncounterPlan& plan,
    BotCombatState& state, TimePoint now)
{
    if (instance.GetBossState(Yogg::Encounter) == IN_PROGRESS || Yogg::InIllusion(player))
    {
        Yogg::Plan(player, owner, build, instance, plan, state, now);
        return;
    }

    state.UlduarYoggRecovering = false;
    state.UlduarYoggPortalReady = {};
    constexpr uint32 Ignis = 1, Deconstructor = 3, Assembly = 4, Kologarn = 5, Auriaya = 6;
    constexpr uint32 Hodir = 7, Thorim = 8, Freya = 9, Mimiron = 10, Vezax = 11, Algalon = 13;
    struct Strategy
    {
        uint32 Encounter;
        void (*Apply)(Player&, Player&, BotTalentBuild const&, Creature&, EncounterPlan&);
    };
    static constexpr Strategy strategies[] =
    {
        { Ignis, PlanIgnis },
        { Razorscale, PlanRazorscale },
        { Deconstructor, PlanDeconstructor },
        { Kologarn, PlanKologarn },
        { Auriaya, PlanAuriaya },
        { Hodir, PlanHodir },
        { Thorim, PlanThorim },
        { Freya, PlanFreya },
        { Mimiron, PlanMimiron },
        { Algalon, PlanAlgalon },
    };

    if (instance.GetBossState(Assembly) == IN_PROGRESS)
    {
        PlanIronAssembly(player, owner, build, instance, plan);
        return;
    }

    if (instance.GetBossState(Vezax) == IN_PROGRESS)
    {
        if (Creature* boss = instance.GetCreature(Vezax); boss && boss->IsAlive() &&
            player.IsWithinDistInMap(boss, CombatAssistRange))
            PlanVezax(player, owner, build, *boss, plan, state, now);

        return;
    }

    for (Strategy const& strategy : strategies)
    {
        if (instance.GetBossState(strategy.Encounter) != IN_PROGRESS)
            continue;

        if (Creature* boss = instance.GetCreature(strategy.Encounter); boss && boss->IsAlive() &&
            player.GetExactDist(*boss) < (strategy.Encounter == Thorim ? 220.0f : CombatAssistRange))
            strategy.Apply(player, owner, build, *boss, plan);

        return;
    }

    if (instance.GetBossState(Leviathan) != DONE)
        PlanLeviathan(player, owner, plan);
    else if (instance.GetBossState(Freya) != DONE)
        PlanFreyaElder(player, build, instance, plan);
}
}

namespace Icecrown
{
using Ulduar::AddHazards;
using Ulduar::ApproachPoint;
using Ulduar::IsMelee;
using Ulduar::PlanEnemy;
using Ulduar::WaitForMechanic;

constexpr uint32 Marrowgar = 0, Deathwhisper = 1, Gunship = 2, Saurfang = 3, Festergut = 4, Rotface = 5;
constexpr uint32 Putricide = 6, Council = 7, BloodQueen = 8, Svalna = 9, Valithria = 10, Sindragosa = 11;
constexpr uint32 EnemyShipData = 40, InstanceTeamData = 27;
constexpr uint32 BloodBeast = 38508, DarkNucleus = 38369;

void AddFrontal(EncounterPlan& plan, Unit& caster, float angle, float length, float halfWidth)
{
    for (float offset : { -halfWidth, 0.0f, halfWidth })
    {
        Position const end(caster.GetPositionX() + length * std::cos(angle + offset),
            caster.GetPositionY() + length * std::sin(angle + offset), caster.GetPositionZ());
        plan.Hazards.push_back({ caster.GetPosition(), end, 5.0f, caster.GetGUID() });
    }
}

bool PlanClick(Player& player, Creature& object, EncounterPlan& plan)
{
    if (!object.HasNpcFlag(UNIT_NPC_FLAG_SPELLCLICK) || !player.IsWithinLOSInMap(&object))
        return false;

    if (player.GetExactDist(object) < 4.5f)
    {
        plan.SpellClickTarget = &object;
        return true;
    }

    if (!ApproachPoint(player, object, plan))
        return false;

    WaitForMechanic(plan);
    return true;
}

void SelectPriorityAdds(Player& player, Player& owner, BotTalentBuild const& build, Unit* boss,
    EncounterPlan& plan, std::vector<Unit*> const& adds)
{
    if (build.Role == BotRole::Tank)
        PlanRaidTanks(player, owner, plan, boss, adds);
    else if (build.Role == BotRole::Dps)
    {
        if (!adds.empty())
            plan.Target = adds.front();
        else if (boss)
            plan.Target = boss;
        else
            WaitForMechanic(plan);
    }
}

void PlanMarrowgar(Player& player, Player& owner, BotTalentBuild const& build, Creature& boss,
    EncounterPlan& plan)
{
    constexpr uint32 BoneStorm = 69076, Spike = 36619, Coldflame = 36672;
    AddHazards(player, plan, { Coldflame }, 3.5f);
    auto const spikes = RaidAttackableAdds(player, { Spike });
    bool const storm = HasEncounterAura(boss, BoneStorm) || IsCastingEncounterSpell(boss, BoneStorm);
    if (storm)
        AddCircle(plan.Hazards, boss, 12.0f, boss.GetGUID());

    PlanEnemy(player, build, boss, plan);
    if (!spikes.empty() && build.Role == BotRole::Dps)
        plan.Target = spikes.front();
    else if (storm && IsMelee(build))
        WaitForMechanic(plan);

    if (storm || build.Role != BotRole::Tank)
        return;

    if (Unit const* victim = boss.GetVictim(); victim && victim != &player && victim->IsPlayer() &&
        player.GetExactDist2d(*victim) > 3.5f)
        ApproachPoint(player, *victim, plan, 2.5f);

    if (boss.GetVictim() == &player || boss.GetVictim() == &owner)
        plan.Taunt = false;

    if (boss.GetVictim() == &player && player.GetHealthPct() < 45.0f)
        PlanRaidTankDefensive(player, plan);
}

void PlanDeathwhisper(Player& player, Player& owner, BotTalentBuild const& build, Creature& boss,
    EncounterPlan& plan)
{
    constexpr uint32 ManaBarrier = 70842, DominateMind = 71289, Touch = 71204, Torpor = 71237;
    constexpr uint32 Deformed = 38135, Empowered = 38136, ReanimatedFanatic = 38009, ReanimatedAdherent = 38010;
    constexpr uint32 Frostbolt = 71420, FrostboltVolley = 72905, Shade = 38222;
    AddHazards(player, plan, { Shade }, 8.0f);
    if (HasEncounterAura(player, DominateMind))
    {
        WaitForMechanic(plan);
        return;
    }

    PlanNaxxDecurse(player, owner, Torpor, plan);
    bool const barrier = HasEncounterAura(boss, ManaBarrier);
    auto adds = RaidAttackableAdds(player,
        { 37890, 37949, Deformed, Empowered, ReanimatedFanatic, ReanimatedAdherent });
    if (build.Role == BotRole::Dps)
    {
        std::erase_if(adds, [&](Unit const* add)
        {
            bool const physical = IsMelee(build) || build.Class == CLASS_HUNTER;
            return physical ? add->GetEntry() == ReanimatedFanatic : add->GetEntry() == ReanimatedAdherent;
        });
        std::ranges::stable_sort(adds, {}, [](Unit const* add)
        {
            return add->GetEntry() == Deformed ? 0 : add->GetEntry() == Empowered ? 1 : 2;
        });
    }

    SelectPriorityAdds(player, owner, build, barrier && build.Role == BotRole::Tank ? nullptr : &boss, plan, adds);
    if (!barrier && build.Role == BotRole::Tank && (!plan.Target || plan.Target == &boss))
    {
        if (player.GetMap()->IsHeroic())
        {
            // Heroic Deathwhisper is immune to taunts. The free tank builds threat before the active tank holds.
            if (boss.GetVictim() == &player && EncounterStacks(player, Touch) >= 4 &&
                RaidTanksNearBoss(player, owner, boss).size() > 1)
                WaitForMechanic(plan);
            else
            {
                plan.Target = &boss;
                plan.Hold = false;
                plan.Taunt = false;
            }
        }
        else if (plan.Target == &boss)
            PlanRaidTankSwap(player, owner, boss, 3, [](Player const& tank) { return EncounterStacks(tank, Touch); },
                plan);
    }

    uint32 const control = player.getClass() == CLASS_MAGE ? 118 :
        player.getClass() == CLASS_SHAMAN ? 51514 : player.getClass() == CLASS_DRUID ? 33786 : 0;
    if (control && ReadySpell(player, control))
        if (Group const* group = player.GetGroup())
            for (GroupReference const* ref = group->GetFirstMember(); ref; ref = ref->next())
                if (Player* ally = ref->GetSource(); ally && ally != &player && ally->IsAlive() &&
                    HasEncounterAura(*ally, DominateMind) && player.IsValidAttackTarget(ally) &&
                    !ally->HasAuraType(SPELL_AURA_MOD_CONFUSE) && !ally->HasAuraType(SPELL_AURA_MOD_STUN) &&
                    player.IsWithinDistInMap(ally, 28.0f) && player.IsWithinLOSInMap(ally))
                {
                    plan.ActionTarget = ally;
                    plan.PrioritySpell = control;
                    plan.Hold = false;
                    break;
                }

    if (IsCastingEncounterSpell(boss, Frostbolt) || IsCastingEncounterSpell(boss, FrostboltVolley))
    {
        plan.InterruptTargets.push_back(&boss);
        plan.PrioritizeInterrupts = true;
    }

    for (Unit* add : adds)
        if (IsCastingEncounterSpell(*add, 70594) || IsCastingEncounterSpell(*add, 70906))
            plan.InterruptTargets.push_back(add);
}

void PlanSaurfang(Player& player, Player& owner, BotTalentBuild const& build, Creature& boss, EncounterPlan& plan)
{
    constexpr uint32 RuneOfBlood = 72410, Mark = 72293;
    auto const beasts = RaidAttackableAdds(player, { BloodBeast });
    for (Unit* beast : beasts)
        if (beast->GetVictim() == &player || IsMelee(build))
            AddCircle(plan.Hazards, *beast, 7.0f, beast->GetGUID());

    PlanEnemy(player, build, boss, plan);
    if (build.Role == BotRole::Tank)
        PlanRaidTankSwap(player, owner, boss, 1, [](Player const& tank) -> uint8
        {
            return HasEncounterAura(tank, RuneOfBlood) ? 1 : 0;
        }, plan);
    else if (build.Role == BotRole::Dps && !beasts.empty() && !IsMelee(build))
        plan.Target = beasts.front();
    else if (build.Role == BotRole::Healer)
        VisitHealingParty(player, owner, [&](Player& ally)
        {
            if (HasEncounterAura(ally, Mark) && ally.GetHealthPct() < 65.0f &&
                (!plan.Target || ally.GetHealthPct() < plan.Target->GetHealthPct()))
                plan.Target = &ally;
        });

    if (!IsMelee(build) && (build.Role == BotRole::Healer || (build.Role == BotRole::Dps && beasts.empty())))
        PlanRaidSpread(player, owner, boss, 12.0f, false, plan);
}

void PlanFestergut(Player& player, Player& owner, BotTalentBuild const& build, Creature& boss, EncounterPlan& plan)
{
    constexpr uint32 GasSpore = 69278, Inoculated = 69291, GastricBloat = 72219, PungentBlight = 69195;
    std::vector<Player*> spores;
    VisitHealingParty(player, owner, [&](Player& ally)
    {
        if (HasEncounterAura(ally, GasSpore))
            spores.push_back(&ally);
    });

    PlanEnemy(player, build, boss, plan);
    if (build.Role == BotRole::Tank)
    {
        PlanRaidTankSwap(player, owner, boss, 8, [](Player const& tank) { return EncounterStacks(tank, GastricBloat); },
            plan);
        if (boss.GetVictim() == &player &&
            (IsCastingEncounterSpell(boss, PungentBlight) || player.GetHealthPct() < 45.0f))
            PlanRaidTankDefensive(player, plan);
    }

    if (!spores.empty())
    {
        auto const nearBoss = [&](Player const* ally) { return boss.GetExactDist2dSq(*ally); };
        std::ranges::sort(spores, {}, nearBoss);
        Player* const meleeSpore = spores.front();
        Player* const rangedSpore = spores.back();
        Position melee = boss.GetPosition();
        float const angle = boss.GetOrientation() + float(M_PI) / 2.0f;
        melee.Relocate(melee.GetPositionX() + std::cos(angle) * 6.0f,
            melee.GetPositionY() + std::sin(angle) * 6.0f, melee.GetPositionZ());
        if (meleeSpore == &player && build.Role != BotRole::Tank)
            ApproachPoint(player, melee, plan, 3.0f);
        else if (rangedSpore == &player && spores.size() > 1 && player.GetExactDist2d(boss) < 17.0f)
            PlanFlee(player, boss, plan);
        else if (!HasEncounterAura(player, GasSpore) && EncounterStacks(player, Inoculated) < 3)
        {
            Player* const spore = (IsMelee(build) || build.Role == BotRole::Tank) ? meleeSpore : rangedSpore;
            if (boss.GetVictim() != &player && player.GetExactDist2d(*spore) > 5.0f)
                ApproachPoint(player, *spore, plan, 4.0f);
        }

        if (build.Role != BotRole::Tank)
            plan.ControlsPosition = true;

        return;
    }

    if (build.Role != BotRole::Tank && !IsMelee(build))
        PlanRaidSpread(player, owner, boss, 9.0f, false, plan);
}

void PlanRotface(Player& player, Player& owner, BotTalentBuild const& build, Creature& boss, EncounterPlan& plan)
{
    constexpr uint32 Infection = 69674, Spray = 69508, BigOoze = 36899, LittleOoze = 36897;
    constexpr uint32 OozeFlood = 69788, Explosion = 69839;
    AddHazards(player, plan, { 37006, 38107 }, 7.0f);
    for (Creature* puddle : RaidCreatures(player, { 37013 }))
        if (HasEncounterAura(*puddle, OozeFlood) || HasEncounterAura(*puddle, 69785))
            AddCircle(plan.Hazards, *puddle, 8.0f, puddle->GetGUID());

    if (HasEncounterAura(boss, Spray) || IsCastingEncounterSpell(boss, Spray))
        AddFrontal(plan, boss, boss.GetOrientation(), 36.0f, 0.45f);

    auto const big = RaidAttackableAdds(player, { BigOoze });
    for (Unit* ooze : big)
        if (IsCastingEncounterSpell(*ooze, Explosion))
            AddCircle(plan.Hazards, *ooze, 14.0f, ooze->GetGUID());

    bool const infected = HasEncounterAura(player, Infection);
    if (infected)
    {
        auto const little = RaidAttackableAdds(player, { LittleOoze });
        Unit* merge = !big.empty() ? big.front() : !little.empty() ? little.front() : nullptr;
        if (merge && player.GetExactDist2d(*merge) > 5.0f)
        {
            ApproachPoint(player, *merge, plan, 4.0f);
            WaitForMechanic(plan);
            return;
        }

        if (!merge && player.GetExactDist2d(boss.GetHomePosition()) < 19.0f && boss.GetVictim() != &player)
        {
            PlanFlee(player, boss.GetHomePosition(), plan);
            WaitForMechanic(plan);
            return;
        }
    }

    // A dispel creates a small ooze at the infected player's feet.
    if (player.getClass() == CLASS_PALADIN || player.getClass() == CLASS_PRIEST || player.getClass() == CLASS_SHAMAN)
        VisitHealingParty(player, owner, [&](Player& ally)
        {
            if (plan.ActionTarget || !HasEncounterAura(ally, Infection) ||
                !std::ranges::any_of(big, [&](Unit const* ooze) { return ally.GetExactDist2d(*ooze) < 6.0f; }))
                return;

            uint32 const spell = player.getClass() == CLASS_PALADIN ? Cleanse :
                player.getClass() == CLASS_PRIEST ? CureDisease : player.HasSpell(CleanseSpirit) ? CleanseSpirit :
                CureToxins;
            if (ReadySpell(player, spell) && player.IsWithinDistInMap(&ally, 30.0f) &&
                player.IsWithinLOSInMap(&ally))
            {
                plan.PrioritySpell = spell;
                plan.ActionTarget = &ally;
            }
        });

    PlanEnemy(player, build, boss, plan);
    if (build.Role != BotRole::Tank || big.empty())
        return;

    PlanRaidTanks(player, owner, plan, &boss, big);
    if (plan.Target && plan.Target->GetEntry() == BigOoze && plan.Target->GetVictim() == &player)
    {
        Position const& center = boss.GetHomePosition();
        float const fromCenter = center.GetAbsoluteAngle(&player);
        float const direction = fromCenter + 0.48f;
        Position const kite(center.GetPositionX() + std::cos(direction) * 22.0f,
            center.GetPositionY() + std::sin(direction) * 22.0f, center.GetPositionZ());
        if (player.GetExactDist2d(*plan.Target) < 12.0f)
            ApproachPoint(player, kite, plan, 2.0f);

        plan.HoldTaunt = plan.Target;
        WaitForMechanic(plan);
    }
}

constexpr uint32 GasCloud = 37562, VolatileOoze = 37697, SlimePuddle = 37690;
constexpr uint32 Abomination10 = 37672, Abomination25 = 38285, ProfessorPhase = 2, ProfessorHasVehicle = 3;
constexpr uint32 Plague = 70911, PlagueSickness = 70953, PlagueProtection = 70955, MutatedPlague = 72451;
constexpr uint32 OozeAdhesive = 70447, GasBloat = 70672, GreenVariable = 74118, OrangeVariable = 74119;

Player* AssignedAbomination(Player& observer, Player& owner, Creature& boss)
{
    auto const tanks = RaidTanksNearBoss(observer, owner, boss);
    Player const* main = RaidMainTank(boss, tanks);
    Player* candidate = nullptr;
    std::tuple<int, uint64> best;
    VisitHealingParty(observer, owner, [&](Player& ally)
    {
        if (!IsManagedBot(ally) || &ally == main || boss.GetVictim() == &ally || ally.GetVehicle())
            return;

        uint8 const role = PartyRole(ally);
        if (!(role & (lfg::PLAYER_ROLE_TANK | lfg::PLAYER_ROLE_DAMAGE)))
            return;

        auto const rank = std::tuple((role & lfg::PLAYER_ROLE_TANK) ? 0 : 1, ally.GetGUID().GetRawValue());
        if (!candidate || rank < best)
        {
            candidate = &ally;
            best = rank;
        }
    });
    return candidate;
}

void PlanUnboundPlague(Player& player, Player& owner, EncounterPlan& plan)
{
    Aura const* plague = player.GetAura(sSpellMgr->GetSpellIdForDifficulty(Plague, &player));
    if (!plague)
        plague = player.GetAura(Plague);

    if (!plague)
    {
        VisitHealingParty(player, owner, [&](Player const& ally)
        {
            if (&ally != &player && HasEncounterAura(ally, Plague))
                AddCircle(plan.Hazards, ally, 4.0f);
        });
        return;
    }

    if (GameTime::GetGameTime().count() - plague->GetApplyTime() < 9)
    {
        VisitHealingParty(player, owner, [&](Player const& ally)
        {
            if (&ally != &player)
                AddCircle(plan.Hazards, ally, 4.0f);
        });
        return;
    }

    Player* next = nullptr;
    float nearest = 26.0f;
    VisitHealingParty(player, owner, [&](Player& ally)
    {
        float const distance = player.GetExactDist(ally);
        if (&ally != &player && distance < nearest && ally.GetHealthPct() >= 70.0f &&
            !(PartyRole(ally) & lfg::PLAYER_ROLE_TANK) && !HasEncounterAura(ally, PlagueSickness) &&
            !HasEncounterAura(ally, PlagueProtection) && !HasEncounterAura(ally, OozeAdhesive) &&
            !HasEncounterAura(ally, GasBloat) && HazardClearance(ally, plan.Hazards) >= 0.0f)
        {
            nearest = distance;
            next = &ally;
        }
    });
    if (next && ApproachPoint(player, *next, plan, 0.9f))
        WaitForMechanic(plan);
}

void PlanProfessor(Player& player, Player& owner, BotTalentBuild const& build, Creature& boss, EncounterPlan& plan)
{
    for (Creature* sludge : RaidCreatures(player, { SlimePuddle }))
        AddCircle(plan.Hazards, *sludge, std::clamp(4.0f * sludge->GetObjectScale(), 4.0f, 15.0f), sludge->GetGUID());

    AddHazards(player, plan, { 38159 }, 11.0f);
    PlanEnemy(player, build, boss, plan);

    if (player.GetMap()->IsHeroic())
    {
        PlanUnboundPlague(player, owner, plan);
        if (plan.Hold)
            return;
    }

    if (boss.IsAIEnabled && boss.AI()->GetData(ProfessorPhase) < 3 &&
        !boss.AI()->GetData(ProfessorHasVehicle) && AssignedAbomination(player, owner, boss) == &player)
    {
        if (GameObject* table = player.GetInstanceScript()->GetGameObject(16))
        {
            if (table->isSpawned() && !table->HasGameObjectFlag(GO_FLAG_NOT_SELECTABLE))
            {
                if (table->IsAtInteractDistance(&player) && player.IsWithinLOSInMap(table))
                {
                    plan.UseObject = table;
                    WaitForMechanic(plan);
                    return;
                }

                if (ApproachPoint(player, *table, plan))
                {
                    WaitForMechanic(plan);
                    return;
                }
            }
        }
    }

    auto adds = RaidAttackableAdds(player, { GasCloud, VolatileOoze });
    for (Unit* add : adds)
    {
        if (add->GetEntry() == GasCloud && (add->GetVictim() == &player || HasEncounterAura(player, GasBloat)))
        {
            AddCircle(plan.Hazards, *add, 13.0f, add->GetGUID());
            PlanFlee(player, *add, plan);
            WaitForMechanic(plan);
            return;
        }
    }

    if (std::ranges::any_of(adds, [](Unit const* add) { return add->GetEntry() == VolatileOoze; }) &&
        boss.GetVictim() != &player && !HasEncounterAura(player, Plague))
    {
        Player const* stuck = nullptr;
        VisitHealingParty(player, owner, [&](Player const& ally)
        {
            if (&ally != &player && HasEncounterAura(ally, OozeAdhesive))
                stuck = &ally;
        });
        if (stuck && player.GetExactDist2d(*stuck) > 6.0f)
            ApproachPoint(player, *stuck, plan, 4.5f);
    }

    if (build.Role == BotRole::Tank && boss.IsAIEnabled && boss.AI()->GetData(ProfessorPhase) == 3)
    {
        PlanRaidTankSwap(player, owner, boss, 2,
            [](Player const& tank) { return EncounterStacks(tank, MutatedPlague); }, plan);
        if (boss.GetVictim() == &player)
        {
            if (HazardClearance(boss, plan.Hazards) < 0.0f)
                if (auto clear = EscapeHazards(player, plan.Hazards, 5.0f))
                    plan.MoveTo = clear;

            if (player.GetHealthPct() < 45.0f)
                PlanRaidTankDefensive(player, plan);
        }
    }
    else if (build.Role == BotRole::Dps)
    {
        bool const green = HasEncounterAura(player, GreenVariable);
        bool const orange = HasEncounterAura(player, OrangeVariable);
        std::erase_if(adds, [&](Unit const* add)
        {
            return (green && add->GetEntry() == GasCloud) || (orange && add->GetEntry() == VolatileOoze);
        });
        if (!adds.empty())
            plan.Target = adds.front();
    }
}

bool UpdateAbomination(Player& player, Creature& mount, InstanceScript& instance, BotRaidVehicleState& state)
{
    Creature* boss = instance.GetCreature(Putricide);
    if (!boss || instance.GetBossState(Putricide) != IN_PROGRESS ||
        (boss->IsAIEnabled && boss->AI()->GetData(ProfessorPhase) == 3))
    {
        player.ExitVehicle();
        return true;
    }

    uint32 const eat = mount.GetEntry() == Abomination25 ? 72527 : 70360;
    auto const adds = RaidAttackableAdds(player, { GasCloud, VolatileOoze });
    for (Unit* add : adds)
        if (mount.GetPower(POWER_ENERGY) >= 45 && !HasEncounterAura(*add, 70539) &&
            mount.IsWithinDistInMap(add, 48.0f) && Ulduar::CastVehicle(mount, 70539, *add))
            return true;

    if (Creature* slime = mount.FindNearestCreature(SlimePuddle, 65.0f))
    {
        if (mount.GetExactDist2d(*slime) < 6.0f)
        {
            Ulduar::DriveTo(mount, std::nullopt, state);
            Ulduar::CastVehicle(mount, eat, *slime, true);
        }
        else
            Ulduar::DriveTo(mount, slime->GetPosition(), state);

        return true;
    }

    Unit* target = adds.empty() ? boss : adds.front();
    if (mount.IsWithinMeleeRange(target))
    {
        Ulduar::DriveTo(mount, std::nullopt, state);
        mount.SetInFront(target);
        Ulduar::CastVehicle(mount, 70542, *target);
    }
    else
        Ulduar::DriveTo(mount, target->GetPosition(), state);

    return true;
}

void PlanCouncil(Player& player, Player& owner, BotTalentBuild const& build, InstanceScript& instance,
    EncounterPlan& plan)
{
    constexpr uint32 KelesethData = 19, TaldaramData = 20, ValanarData = 21, Bomb = 38454;
    constexpr uint32 Resonance = 71822, Vortex = 72039, ShadowPrison = 72999;
    struct Prince
    {
        uint32 Data;
        uint32 Invocation;
    };
    static constexpr Prince princes[] = { { KelesethData, 70981 }, { TaldaramData, 70982 }, { ValanarData, 70952 } };
    std::vector<Unit*> targets;
    Creature* empowered = nullptr;
    Creature* keleseth = nullptr;
    for (Prince const& prince : princes)
        if (Creature* actor = instance.GetCreature(prince.Data);
            actor && player.IsWithinDistInMap(actor, CombatAssistRange) && CanAttack(player, *actor))
        {
            targets.push_back(actor);
            if (HasEncounterAura(*actor, prince.Invocation) || HasEncounterAura(*actor, 71596))
                empowered = actor;

            if (prince.Data == KelesethData)
                keleseth = actor;
        }

    if (targets.empty())
        return;

    AddHazards(player, plan, { 38422, 38332, 38451 }, 10.0f);
    if (Creature* valanar = instance.GetCreature(ValanarData); valanar && IsCastingEncounterSpell(*valanar, Vortex))
        PlanRaidSpread(player, owner, *valanar, 13.0f, false, plan);

    Player const* shadowTank = nullptr;
    if (keleseth)
    {
        auto const tanks = RaidTanksNearBoss(player, owner, *keleseth);
        if (Unit* victim = keleseth->GetVictim(); victim && victim->IsPlayer() &&
            (victim->getClass() == CLASS_WARLOCK || std::ranges::find(tanks, victim->ToPlayer()) != tanks.end()))
            shadowTank = victim->ToPlayer();
        else if (tanks.size() >= 3)
            shadowTank = tanks.back();
        else
            VisitHealingParty(player, owner, [&](Player const& ally)
            {
                if (IsManagedBot(ally) && ally.getClass() == CLASS_WARLOCK &&
                    (!shadowTank || ally.GetGUID().GetRawValue() < shadowTank->GetGUID().GetRawValue()))
                    shadowTank = &ally;
            });
    }

    if (shadowTank == &player)
    {
        auto nuclei = RaidAttackableAdds(player, { DarkNucleus });
        std::erase_if(nuclei, [&](Unit const* orb) { return orb->GetVictim() == &player; });
        uint32 activeOrbs = 0;
        for (Creature* orb : RaidCreatures(player, { DarkNucleus }))
            activeOrbs += orb->GetVictim() == &player ? 1u : 0u;

        if (!nuclei.empty() && activeOrbs < 3)
            plan.Target = *std::ranges::min_element(nuclei, {},
                [&](Unit const* orb) { return player.GetExactDistSq(*orb); });
        else
        {
            plan.Target = keleseth;
            plan.Taunt = build.Role == BotRole::Tank;
        }

        if (EncounterStacks(player, Resonance) < 2 && player.GetHealthPct() < 55.0f && build.Role == BotRole::Tank)
            PlanRaidTankDefensive(player, plan);

        return;
    }

    if (build.Role == BotRole::Tank)
    {
        if (shadowTank && keleseth)
            std::erase(targets, keleseth);

        PlanRaidTanks(player, owner, plan, nullptr, std::move(targets));
        return;
    }

    if (build.Role == BotRole::Dps)
    {
        if (!IsMelee(build))
        {
            auto bombs = RaidAttackableAdds(player, { Bomb });
            for (Unit* bomb : bombs)
                if (bomb->GetPositionZ() - player.GetPositionZ() < 17.0f && player.IsWithinLOSInMap(bomb))
                {
                    plan.Target = bomb;
                    return;
                }
        }

        plan.Target = empowered;
        if (!empowered)
            WaitForMechanic(plan);
    }

    if (player.GetMap()->IsHeroic() && EncounterStacks(player, ShadowPrison) >= 7 && !plan.MoveTo &&
        HazardClearance(player, plan.Hazards) >= 0.0f)
        plan.ControlsPosition = true;
}

constexpr uint32 Bloodthirst = 70877, Bite = 71726, Uncontrollable = 70923;
constexpr uint32 QueenEssence = 70867, PlayerEssence = 70879, Pact = 71340, Shadows = 71264;

Player* BloodBiteTarget(Player& player, Player& owner)
{
    std::vector<Player*> vampires;
    std::vector<Player*> victims;
    VisitHealingParty(player, owner, [&](Player& ally)
    {
        if (HasEncounterAura(ally, Bloodthirst))
            vampires.push_back(&ally);
        else if (!HasEncounterAura(ally, QueenEssence) && !HasEncounterAura(ally, PlayerEssence) &&
                 !HasEncounterAura(ally, Uncontrollable) && ally.GetHealthPct() >= 45.0f)
            victims.push_back(&ally);
    });
    std::ranges::sort(vampires, {}, [](Player const* ally) { return ally->GetGUID().GetRawValue(); });
    std::ranges::sort(victims, {}, [](Player const* ally)
    {
        return std::tuple(!(PartyRole(*ally) & lfg::PLAYER_ROLE_DAMAGE), ally->GetGUID().GetRawValue());
    });

    for (Player const* vampire : vampires)
    {
        auto target = std::ranges::find_if(victims, [&](Player const* ally)
        {
            return vampire->IsWithinDistInMap(ally, 45.0f) && vampire->IsWithinLOSInMap(ally);
        });
        if (vampire == &player)
            return target == victims.end() ? nullptr : *target;

        if (target != victims.end())
            victims.erase(target);
    }

    return nullptr;
}

void PlanBloodQueen(Player& player, Player& owner, BotTalentBuild const& build, Creature& boss,
    EncounterPlan& plan)
{
    constexpr uint32 BloodboltWhirl = 71772, InciteTerror = 73070, ShadowTrail = 38163;
    for (Creature* trail : RaidCreatures(player, { ShadowTrail }))
        if (!HasEncounterAura(player, Shadows) || player.GetExactDist2d(*trail) > 3.0f)
            AddCircle(plan.Hazards, *trail, 4.0f, trail->GetGUID());

    if (HasEncounterAura(player, Uncontrollable))
    {
        WaitForMechanic(plan);
        return;
    }

    if (HasEncounterAura(player, Bloodthirst))
    {
        if (Player* target = BloodBiteTarget(player, owner))
        {
            if (player.IsWithinDistInMap(target, 5.0f) && player.IsWithinLOSInMap(target))
            {
                plan.PrioritySpell = Bite;
                plan.EncounterGrantedSpell = true;
                plan.CancelCast = true;
                plan.ActionTarget = target;
            }
            else if (ApproachPoint(player, *target, plan, 3.5f))
                WaitForMechanic(plan);

            return;
        }
    }

    PlanEnemy(player, build, boss, plan);
    if (HasEncounterAura(player, Shadows))
    {
        if (player.GetExactDist2d(boss.GetHomePosition()) < 29.0f)
            PlanFlee(player, boss.GetHomePosition(), plan);
        else
        {
            Position const& center = boss.GetHomePosition();
            float const around = center.GetAbsoluteAngle(&player) + 0.40f;
            Position const wall(center.GetPositionX() + 30.0f * std::cos(around),
                center.GetPositionY() + 30.0f * std::sin(around), player.GetPositionZ());
            ApproachPoint(player, wall, plan);
        }

        WaitForMechanic(plan);
        return;
    }

    if (HasEncounterAura(player, Pact))
    {
        Player* anchor = &player;
        VisitHealingParty(player, owner, [&](Player& ally)
        {
            if (HasEncounterAura(ally, Pact) && ally.GetGUID().GetRawValue() < anchor->GetGUID().GetRawValue())
                anchor = &ally;
        });
        if (anchor != &player && player.GetExactDist2d(*anchor) > 3.5f)
            ApproachPoint(player, *anchor, plan, 2.5f);

        if (build.Role == BotRole::Healer)
            plan.ControlsPosition = true;
        else
            WaitForMechanic(plan);

        return;
    }

    bool const airborne = boss.IsFlying() || IsCastingEncounterSpell(boss, BloodboltWhirl);
    PlanRaidFear(player, boss, airborne, plan, InciteTerror);
    if (airborne)
    {
        PlanRaidSpread(player, owner, boss, 10.0f, false, plan);
        if (IsMelee(build) && !plan.PrioritySpell)
            WaitForMechanic(plan);

        return;
    }

    if (build.Role == BotRole::Tank)
    {
        plan.Taunt = !boss.GetVictim();
        if (Unit const* tank = boss.GetVictim(); tank && tank != &player && tank->IsPlayer() &&
            player.GetExactDist2d(*tank) > 3.5f)
            ApproachPoint(player, *tank, plan, 2.5f);
    }
}

void PlanSvalna(Player& player, Player& owner, BotTalentBuild const& build, Creature& boss, EncounterPlan& plan)
{
    constexpr uint32 Spear = 38248, RemoveSpear = 71462, Shield = 71463;
    if (HasEncounterAura(boss, Shield))
    {
        SpellInfo const* remove = sSpellMgr->GetSpellInfo(RemoveSpear);
        uint32 const itemId = remove ? remove->Effects[EFFECT_1].ItemType : 0;
        if (Item* spear = itemId ? player.GetItemByEntry(itemId) : nullptr)
        {
            if (player.IsWithinDistInMap(&boss, 35.0f) && player.IsWithinLOSInMap(&boss))
            {
                plan.UseItem = spear;
                plan.ItemTargets.emplace().SetUnitTarget(&boss);
            }
            else
                ApproachPoint(player, boss, plan);

            return;
        }
    }

    for (Creature* spear : RaidCreatures(player, { Spear }))
        if (build.Role == BotRole::Dps && PlanClick(player, *spear, plan))
            return;

    auto const captains = RaidAttackableAdds(player, { 37491, 37493, 37494, 37495 });
    SelectPriorityAdds(player, owner, build, CanAttack(player, boss) ? &boss : nullptr, plan, captains);
    for (Unit* captain : captains)
        if (captain->HasUnitState(UNIT_STATE_CASTING) && captain->GetEntry() == 37491)
            plan.InterruptTargets.push_back(captain);
}

constexpr uint32 DreamState = 70766, EmeraldVigor = 70873, TwistedNightmares = 71941;

bool InDream(Player const& player)
{
    return player.GetMapId() == MAP_ICECROWN_CITADEL && player.HasAura(DreamState);
}

void PlanDream(Player& player, EncounterPlan& plan)
{
    Creature* cloud = nullptr;
    float nearest = 80.0f;
    for (Creature* candidate : RaidCreatures(player, { 37985, 38421 }))
    {
        float const distance = player.GetExactDist(*candidate);
        if (distance < nearest && player.InSamePhase(candidate) && player.IsWithinLOSInMap(candidate))
        {
            nearest = distance;
            cloud = candidate;
        }
    }

    WaitForMechanic(plan);
    if (cloud && nearest > 2.5f)
    {
        plan.MoveTo = cloud->GetPosition();
        plan.Fly = true;
    }
}

Creature* AssignedDreamPortal(Player& player, Player& owner, Creature& boss, EncounterPlan const& plan)
{
    auto entries = RaidCreatures(player, { 37945, 38430 });
    entries.remove_if([&](Creature const* portal)
    {
        return !portal->HasNpcFlag(UNIT_NPC_FLAG_SPELLCLICK) || HazardClearance(*portal, plan.Hazards) < 0.0f;
    });
    if (entries.empty())
        return nullptr;

    std::vector<Player*> healers;
    size_t surfaceHealers = 0;
    bool danger = false;
    VisitHealingParty(player, owner, [&](Player& ally)
    {
        if (InDream(ally))
            return;

        danger |= ally.GetHealthPct() < 35.0f;
        bool const healer = (PartyRole(ally) & lfg::PLAYER_ROLE_HEALER) || (&ally == &owner && ally.HasHealSpec());
        if (healer)
        {
            ++surfaceHealers;
            if (IsManagedBot(ally) && !ally.IsImmobilizedState() && ally.GetHealthPct() > 55.0f)
                healers.push_back(&ally);
        }

        if (!IsManagedBot(ally))
            entries.remove_if([&](Creature const* portal) { return ally.GetTarget() == portal->GetGUID(); });
    });

    if (boss.GetHealthPct() >= 95.0f || danger || healers.empty())
        return nullptr;

    std::ranges::sort(healers, {}, [](Player const* healer)
    {
        int const stacks = EncounterStacks(*healer, EmeraldVigor) + EncounterStacks(*healer, TwistedNightmares);
        return std::tuple(-stacks, healer->GetGUID().GetRawValue());
    });

    size_t const travelers = surfaceHealers > 1 ? std::min(healers.size(), surfaceHealers - 1) : 1;
    healers.resize(travelers);
    for (Player const* healer : healers)
    {
        auto best = entries.end();
        float nearest = 32.0f;
        for (auto it = entries.begin(); it != entries.end(); ++it)
        {
            float const distance = healer->GetExactDist(**it);
            if (distance < nearest && healer->IsWithinLOSInMap(*it))
            {
                nearest = distance;
                best = it;
            }
        }

        if (healer == &player)
            return best == entries.end() ? nullptr : *best;

        if (best != entries.end())
            entries.erase(best);
    }

    return nullptr;
}

void PlanValithria(Player& player, Player& owner, BotTalentBuild const& build, Creature& boss, EncounterPlan& plan)
{
    constexpr uint32 Skeleton = 36791, Suppresser = 37863, Archmage = 37868, Zombie = 37934;
    constexpr uint32 Abomination = 37886, Worm = 37907, LayWaste = 69325, Volley = 70759, AcidBurst = 70744;
    AddHazards(player, plan, { 38068, 37918 }, 7.0f);
    auto adds = RaidAttackableAdds(player, { Skeleton, Suppresser, Archmage, Zombie, Abomination, Worm });
    std::ranges::stable_sort(adds, {}, [](Unit const* enemy)
    {
        switch (enemy->GetEntry())
        {
            case Skeleton: return 0;
            case Suppresser: return 1;
            case Archmage: return 2;
            case Zombie: return 3;
            default: return 4;
        }
    });
    for (Unit* add : adds)
    {
        if (IsCastingEncounterSpell(*add, Volley) || IsCastingEncounterSpell(*add, LayWaste))
            plan.InterruptTargets.push_back(add);

        if (add->GetEntry() == Zombie && (add->GetHealthPct() < 20.0f || IsCastingEncounterSpell(*add, AcidBurst)))
            AddCircle(plan.Hazards, *add, 11.0f, add->GetGUID());
    }

    plan.PrioritizeInterrupts = true;
    if (build.Role != BotRole::Healer)
    {
        if (IsMelee(build) && build.Role != BotRole::Tank)
            std::erase_if(adds, [&](Unit const* add) { return HazardClearance(*add, plan.Hazards) < 0.0f; });

        SelectPriorityAdds(player, owner, build, nullptr, plan, adds);
        return;
    }

    if (Creature* portal = AssignedDreamPortal(player, owner, boss, plan); portal && PlanClick(player, *portal, plan))
        return;

    if (Unit* emergency = SelectHealingTarget(player, owner); emergency && emergency->GetHealthPct() < 35.0f)
    {
        plan.Target = emergency;
        return;
    }

    plan.Target = &boss;
    if (!player.IsWithinDistInMap(&boss, 36.0f) || !player.IsWithinLOSInMap(&boss))
    {
        ApproachPoint(player, boss, plan, 10.0f);
        return;
    }

    // Explicit heals complete the encounter even when ordinary raid healing would stop at a high health threshold.
    switch (player.getClass())
    {
        case CLASS_PALADIN: plan.PrioritySpell = 635; break;     // Holy Light
        case CLASS_PRIEST: plan.PrioritySpell = 2060; break;    // Greater Heal
        case CLASS_DRUID: plan.PrioritySpell = 5185; break;     // Healing Touch
        case CLASS_SHAMAN: plan.PrioritySpell = 331; break;     // Healing Wave
        default: break;
    }
    plan.ActionTarget = &boss;
    plan.ControlsPosition = true;
}

bool BehindTomb(Player& player, Unit& source, std::list<Creature*> const& tombs, EncounterPlan& plan)
{
    if (tombs.empty())
        return false;

    float nearest = 70.0f * 70.0f;
    std::optional<Position> cover;
    for (Creature* tomb : tombs)
    {
        float const bearing = source.GetAbsoluteAngle(tomb);
        float const x = tomb->GetPositionX() + 4.4f * std::cos(bearing);
        float const y = tomb->GetPositionY() + 4.4f * std::sin(bearing);
        float const z = player.GetMapHeight(x, y, tomb->GetPositionZ() + 3.0f);
        Position const point(x, y, z);
        float const distance = player.GetExactDistSq(point);
        if (z <= INVALID_HEIGHT || distance >= nearest || HazardClearance(point, plan.Hazards) < 0.0f)
            continue;

        nearest = distance;
        cover = point;
    }

    if (!cover)
        return false;

    if (nearest > 2.5f * 2.5f)
        plan.MoveTo = cover;

    WaitForMechanic(plan);
    return true;
}

void PlanSindragosa(Player& player, Player& owner, BotTalentBuild const& build, Creature& boss, EncounterPlan& plan)
{
    constexpr uint32 Beacon = 70126, IceTomb = 36980, FrostBomb = 37186, FrostBombVisual = 70022;
    constexpr uint32 BlisteringCold = 70123, Instability = 69766, UnchainedMagic = 69762;
    constexpr uint32 PermeatingChill = 70109, ChilledToTheBone = 70106, MysticBuffet = 70127;
    bool const air = boss.HasUnitMovementFlag(MOVEMENTFLAG_DISABLE_GRAVITY) || boss.IsFlying();
    bool const last = boss.GetHealthPct() <= 35.0f;
    auto const tombs = RaidCreatures(player, { IceTomb });
    AddHazards(player, plan, { 38223 }, 6.0f);

    if (IsCastingEncounterSpell(boss, BlisteringCold))
        AddCircle(plan.Hazards, boss, 26.0f, boss.GetGUID());

    if (HasEncounterAura(player, Beacon))
    {
        PlanRaidSpread(player, owner, boss, 12.0f, true, plan);
        WaitForMechanic(plan);
        return;
    }

    VisitHealingParty(player, owner, [&](Player const& ally)
    {
        if (&ally != &player && HasEncounterAura(ally, Beacon))
            AddCircle(plan.Hazards, ally, 11.0f);
    });

    if (air)
    {
        Creature* bomb = nullptr;
        float nearest = CombatAssistRange;
        for (Creature* candidate : RaidCreatures(player, { FrostBomb }))
        {
            float const distance = player.GetExactDist(*candidate);
            if (HasEncounterAura(*candidate, FrostBombVisual) && distance < nearest)
            {
                nearest = distance;
                bomb = candidate;
            }
        }

        if (bomb && BehindTomb(player, *bomb, tombs, plan))
            return;

        if (build.Role != BotRole::Healer)
            WaitForMechanic(plan); // Preserve air-phase cover for the next Frost Bomb.

        return;
    }

    bool const tank = build.Role == BotRole::Tank;
    uint8 const instability = EncounterStacks(player, Instability);
    if (HasEncounterAura(player, UnchainedMagic) && instability >= (player.GetMap()->IsHeroic() ? 3 : 5))
    {
        if (player.GetMap()->IsHeroic())
            Ulduar::FleeRaid(player, owner, build, plan, 20.0f);

        WaitForMechanic(plan);
        return;
    }

    if (last && EncounterStacks(player, MysticBuffet) >= (tank ? 4 : 5) && boss.GetVictim() != &player &&
        BehindTomb(player, boss, tombs, plan))
        return;

    PlanEnemy(player, build, boss, plan);
    if (tank)
    {
        if (last)
            PlanRaidTankSwap(player, owner, boss, 4,
                [](Player const& ally) { return EncounterStacks(ally, MysticBuffet); }, plan);

        if (boss.GetVictim() == &player &&
            (player.GetHealthPct() < 46.0f || IsCastingEncounterSpell(boss, last ? 73061 : 69649)))
            PlanRaidTankDefensive(player, plan);
    }
    else if (build.Role == BotRole::Dps)
    {
        bool coverNeeded = false;
        bool rescueUrgent = false;
        if (last && tombs.size() == 1)
            VisitHealingParty(player, owner, [&](Player const& ally)
            {
                coverNeeded |= boss.GetVictim() != &ally && EncounterStacks(ally, MysticBuffet) >= 4;
                rescueUrgent |= ally.GetHealthPct() < 30.0f && HasEncounterAura(ally, 69700);
            });

        if (!coverNeeded || rescueUrgent)
            for (Creature* tomb : tombs)
                if (CanAttack(player, *tomb))
                {
                    plan.Target = tomb;
                    break;
                }

        if (IsMelee(build) && HasEncounterAura(boss, PermeatingChill) && EncounterStacks(player, ChilledToTheBone) >= 6)
            WaitForMechanic(plan);
    }

    if (plan.Target == &boss && (!tank || boss.GetVictim() == &player))
    {
        PlanDragonGroundPosition(player, boss, plan, tank, IsMelee(build));
        plan.ControlsPosition = true;
    }
}

constexpr uint32 AllianceCannon = 36838, HordeCannon = 36839, BelowZero = 69705, Overheat = 69487;
constexpr uint32 RocketPack = 49278, RocketUse = 68645, RocketUsable = 70348, Zafod = 37184;
constexpr uint32 Sorcerer = 37116, BattleMage = 37117, Skybreaker = 37540, OrgrimsHammer = 37215;

bool HordeShip(InstanceScript& instance)
{
    return instance.GetData(InstanceTeamData) == TEAM_HORDE;
}

Transport* RaidShip(Player& player, InstanceScript& instance)
{
    return player.GetMap()->GetTransport(instance.GetGuidData(Gunship));
}

bool PlanRocketPack(Player& player, Transport& ship, EncounterPlan& plan, BotCombatState& state)
{
    if (Item* pack = player.GetItemByEntry(RocketPack))
    {
        if (pack->IsEquipped())
            return false;

        Item* shirt = player.GetItemByPos(INVENTORY_SLOT_BAG_0, EQUIPMENT_SLOT_BODY);
        ObjectGuid const saved = shirt ? shirt->GetGUID() : ObjectGuid::Empty;
        uint16 constexpr slot = (uint16(INVENTORY_SLOT_BAG_0) << 8) | EQUIPMENT_SLOT_BODY;
        uint16 const packPosition = pack->GetPos();
        player.SwapItem(packPosition, slot);
        if (Item* equipped = player.GetItemByPos(INVENTORY_SLOT_BAG_0, EQUIPMENT_SLOT_BODY);
            equipped && equipped->GetEntry() == RocketPack)
        {
            state.IcecrownSavedShirt = saved;
            WaitForMechanic(plan);
            return true;
        }

        return false;
    }

    if (Creature* vendor = player.FindNearestCreature(Zafod, 48.0f); vendor && vendor->GetTransport() == &ship)
    {
        if (player.GetExactDist(*vendor) < 4.5f && player.IsWithinLOSInMap(vendor))
        {
            plan.GossipTarget = vendor;
            WaitForMechanic(plan);
            return true;
        }

        if (ApproachPoint(player, *vendor, plan))
        {
            WaitForMechanic(plan);
            return true;
        }
    }

    return false;
}

void PlanDeckJump(Player& player, WorldObject& landing, EncounterPlan& plan)
{
    Item* pack = player.GetItemByEntry(RocketPack);
    if (!pack || !pack->IsEquipped() || !player.HasAura(RocketUsable) || player.HasSpellCooldown(RocketUse) ||
        player.IsFalling() || player.HasUnitState(UNIT_STATE_JUMPING))
        return;

    if (player.GetExactDist(landing) > 56.0f)
    {
        Position const origin = player.GetPosition();
        Position edge = origin;
        player.MovePositionToFirstCollision(edge, 7.0f, player.GetRelativeAngle(&landing));
        if (origin.GetExactDist2d(edge) > 2.0f && std::abs(origin.GetPositionZ() - edge.GetPositionZ()) < 2.0f)
        {
            plan.MoveTo = edge;
            WaitForMechanic(plan);
        }

        return;
    }

    plan.UseItem = pack;
    plan.ItemTargets.emplace().SetDst(landing);
    plan.CancelCast = true;
}

Creature* FindCannon(Player& player, Player& owner, Transport& ship, uint32 entry, EncounterPlan const& plan)
{
    auto cannons = RaidCreatures(player, { entry });
    cannons.remove_if([&](Creature* cannon)
    {
        Vehicle* kit = cannon->GetVehicleKit();
        return cannon->GetTransport() != &ship || !kit || !kit->HasEmptySeat(0) ||
            HasEncounterAura(*cannon, BelowZero) || !cannon->HasNpcFlag(UNIT_NPC_FLAG_SPELLCLICK) ||
            HazardClearance(*cannon, plan.Hazards) < 0.0f;
    });
    if (cannons.empty())
        return nullptr;

    std::vector<Player*> gunners;
    VisitHealingParty(player, owner, [&](Player& ally)
    {
        if (ally.GetTransport() == &ship && IsManagedBot(ally) && !ally.GetVehicle() &&
            (PartyRole(ally) & lfg::PLAYER_ROLE_DAMAGE))
            gunners.push_back(&ally);
    });

    std::ranges::sort(gunners, {}, [](Player const* ally) { return ally->GetGUID().GetRawValue(); });
    for (Player const* gunner : gunners)
    {
        auto assigned = cannons.end();
        float best = 50.0f;
        for (auto it = cannons.begin(); it != cannons.end(); ++it)
        {
            float const distance = gunner->GetExactDist(**it);
            if (distance < best && gunner->IsWithinLOSInMap(*it))
            {
                best = distance;
                assigned = it;
            }
        }

        if (gunner == &player)
            return assigned == cannons.end() ? nullptr : *assigned;

        if (assigned != cannons.end())
            cannons.erase(assigned);
    }

    return nullptr;
}

bool BoardingParty(Player& player, Player& owner, Transport& ship)
{
    std::vector<Player const*> boarders;
    VisitHealingParty(player, owner, [&](Player const& ally)
    {
        if (ally.GetTransport() != &ship || ally.GetVehicle() || !IsManagedBot(ally))
            return;

        uint8 const role = PartyRole(ally);
        if (role & (lfg::PLAYER_ROLE_DAMAGE | lfg::PLAYER_ROLE_TANK))
            boarders.push_back(&ally);
    });
    std::ranges::sort(boarders, {}, [](Player const* ally)
    {
        return std::tuple(!(PartyRole(*ally) & lfg::PLAYER_ROLE_TANK), ally->GetGUID().GetRawValue());
    });
    size_t const limit = player.GetMap()->Is25ManRaid() ? 6 : 3;
    auto const it = std::ranges::find(boarders, &player);
    return it != boarders.end() && static_cast<size_t>(it - boarders.begin()) < limit;
}

void PlanGunship(Player& player, Player& owner, BotTalentBuild const& build, InstanceScript& instance,
    EncounterPlan& plan, BotCombatState& state)
{
    Transport* own = RaidShip(player, instance);
    Transport* enemy = player.GetMap()->GetTransport(instance.GetGuidData(EnemyShipData));
    if (!own)
        return;

    EncounterState const progress = instance.GetBossState(Gunship);
    Transport* deck = player.GetTransport();
    if (!deck && progress != DONE && owner.GetTransport() == own && player.GetExactDist(owner) < 5.0f &&
        player.IsWithinLOSInMap(&owner))
    {
        own->AddPassenger(&player, true);
        return;
    }

    if (deck != own && (!enemy || deck != enemy))
        return;

    if (progress != IN_PROGRESS)
    {
        if ((progress == NOT_STARTED || progress == FAIL) && deck == own && build.Role != BotRole::Healer)
            PlanRocketPack(player, *own, plan, state);
        return;
    }

    if (!enemy)
        return;

    bool const horde = HordeShip(instance);
    bool frozen = false;
    Creature* friendlyLanding = nullptr;
    for (Creature* cannon : RaidCreatures(player, { horde ? HordeCannon : AllianceCannon }))
        if (cannon->GetTransport() == own)
        {
            frozen |= HasEncounterAura(*cannon, BelowZero);
            if (!friendlyLanding || player.GetExactDistSq(*cannon) < player.GetExactDistSq(*friendlyLanding))
                friendlyLanding = cannon;
        }

    Creature* mage = nullptr;
    for (Creature* candidate : RaidCreatures(player, { horde ? Sorcerer : BattleMage }))
    {
        if (candidate->GetTransport() != enemy || !CanAttack(player, *candidate))
            continue;

        if (IsCastingEncounterSpell(*candidate, BelowZero))
        {
            mage = candidate;
            break;
        }

        if (frozen && (!mage || player.GetExactDistSq(*candidate) < player.GetExactDistSq(*mage)))
            mage = candidate;
    }

    if (deck == enemy)
    {
        constexpr uint32 Muradin = 36948, SaurfangCaptain = 36939;
        if (mage && player.GetHealthPct() >= 34.0f)
        {
            if (build.Role == BotRole::Tank)
            {
                Creature* captain = player.FindNearestCreature(horde ? Muradin : SaurfangCaptain, 32.0f);
                if (captain && captain->GetTransport() == enemy && CanAttack(player, *captain))
                    PlanEnemy(player, build, *captain, plan);
                else
                    PlanEnemy(player, build, *mage, plan);
            }
            else
                PlanEnemy(player, build, *mage, plan);

            return;
        }

        if (friendlyLanding)
            PlanDeckJump(player, *friendlyLanding, plan);

        if (!plan.UseItem)
            WaitForMechanic(plan);

        return;
    }

    auto boarders = RaidAttackableAdds(player, { 36950, 36961, 36957, 36960 });
    std::erase_if(boarders, [&](Unit const* add) { return add->GetTransport() != own; });
    if (mage && BoardingParty(player, owner, *own))
    {
        if (PlanRocketPack(player, *own, plan, state))
            return;

        PlanDeckJump(player, *mage, plan);
        if (plan.UseItem || plan.MoveTo)
            return;
    }

    if (build.Role == BotRole::Dps && !mage && !frozen)
        if (Creature* cannon = FindCannon(player, owner, *own, horde ? HordeCannon : AllianceCannon, plan);
            cannon && PlanClick(player, *cannon, plan))
            return;

    SelectPriorityAdds(player, owner, build, nullptr, plan, boarders);
    if (build.Role == BotRole::Dps && boarders.empty() && !IsMelee(build))
    {
        auto shooters = RaidAttackableAdds(player, { 36969, 36978, 36968, 36982 });
        auto const shot = std::ranges::find_if(shooters, [&](Unit const* target)
        {
            return target->GetTransport() == enemy && player.IsWithinDistInMap(target, 38.0f) &&
                player.IsWithinLOSInMap(target);
        });
        if (shot != shooters.end())
        {
            plan.Hold = false;
            plan.Target = *shot;
            plan.ControlsPosition = true;
        }
    }
}

bool UpdateCannon(Player& player, Creature& cannon, InstanceScript& instance, TimePoint now,
    BotRaidVehicleState& state)
{
    if (instance.GetBossState(Gunship) != IN_PROGRESS || HasEncounterAura(cannon, BelowZero))
    {
        player.ExitVehicle();
        return true;
    }

    if (now < state.NextUpdate || HasEncounterAura(cannon, Overheat))
        return true;

    state.NextUpdate = now + Milliseconds{ 400 };
    bool const horde = cannon.GetEntry() == HordeCannon;
    Transport* enemy = player.GetMap()->GetTransport(instance.GetGuidData(EnemyShipData));
    Creature* target = nullptr;
    for (Creature* candidate : RaidCreatures(player, { horde ? Skybreaker : OrgrimsHammer }))
        if (candidate->GetTransport() == enemy)
        {
            target = candidate;
            break;
        }

    if (target)
    {
        if (cannon.GetPower(POWER_ENERGY) >= 82 &&
            Ulduar::CastVehicle(cannon, horde ? 69401 : 70174, *target, true))
            return true;

        Ulduar::CastVehicle(cannon, horde ? 70172 : 69399, *target, true);
    }

    return true;
}

namespace LichKing
{
using namespace IcecrownLichKing;

Position const ThroneCenter{ 503.6282f, -2124.655f, 840.8569f };
Position const SwordCenter{ 495.708f, -2523.760f, 1050.0f };
constexpr float OuterRadius = 54.0f, WinterRadius = 47.0f, InnerRadius = 40.0f;
constexpr float PlagueJumpRange = 10.0f;
constexpr uint32 Horror = 37698, Ghoul = 37695, IceSphere = 36633, RagingSpirit = 36701;
constexpr uint32 Defile = 72762, DefilePool = 38757, ShadowTrap = 73539, TrapTrigger = 39137;
constexpr uint32 SoulReaper = 69409, Infest = 70541, HarvestSoul = 68980, Quake = 72262;
constexpr uint32 Shockwave = 72149, SoulShriek = 69242, Enrage = 72143, Frenzy = 28747;
constexpr uint32 VileSpirit = 37799, WickedSpirit = 39190, SpiritBomb = 39189, SpiritDamageSearch = 70502;
constexpr uint32 Terenas = 36823, Warden = 36824, SoulRip = 69397;

bool InFrostmourne(Player const& player)
{
    return player.GetMapId() == MAP_ICECROWN_CITADEL &&
        (player.GetAreaId() == AREA_FROSTMOURNE || player.GetExactDist(SwordCenter) < 80.0f);
}

std::optional<Position> FindPosition(Player& player, EncounterPlan const& plan, Position const& center,
    float inner, float outer, float bearing, std::vector<Position> const& allies = {}, float spacing = 0.0f)
{
    std::optional<Position> best;
    float bestScore = -10000.0f;
    for (float radius : { outer, (outer + inner) * 0.5f, inner })
    {
        for (int step = -12; step < 12; ++step)
        {
            float const angle = bearing + float(step) * float(M_PI) / 12.0f;
            float const x = center.GetPositionX() + radius * std::cos(angle);
            float const y = center.GetPositionY() + radius * std::sin(angle);
            Position point(x, y, center.GetPositionZ());
            if (HazardClearance(point, plan.Hazards) < 0.0f ||
                (plan.MovementBounds && !plan.MovementBounds->Contains(point)))
                continue;

            float nearest = spacing;
            for (Position const& ally : allies)
                nearest = std::min(nearest, point.GetExactDist2d(ally));

            float const score = 3.0f * nearest - player.GetExactDist2d(point) -
                std::abs(float(step)) * 0.5f;
            if (score <= bestScore)
                continue;

            float const z = player.GetMapHeight(x, y, center.GetPositionZ() + 3.0f);
            if (std::abs(z - center.GetPositionZ()) > 3.0f || !player.IsWithinLOS(x, y, z))
                continue;

            point.Relocate(x, y, z);
            bestScore = score;
            best = point;
        }
    }

    return best;
}

void MoveAndStop(EncounterPlan& plan, std::optional<Position> destination)
{
    if (!destination)
        return;

    plan.MoveTo = destination;
    WaitForMechanic(plan);
}

Creature* PlagueReceiver(Player const& carrier, std::vector<Unit*> const& adds)
{
    Creature* best = nullptr;
    for (Unit* add : adds)
        if (!best || std::tuple{ add->GetEntry() != Horror, carrier.GetExactDist2d(add) } <
            std::tuple{ best->GetEntry() != Horror, carrier.GetExactDist2d(best) })
            best = add->ToCreature();

    return best;
}

bool ReadyToDispelPlague(Player& carrier, Player& owner, std::vector<Unit*> const& adds)
{
    float nearestAdd = PlagueJumpRange;
    for (Unit const* add : adds)
        nearestAdd = std::min(nearestAdd, carrier.GetExactDist(*add));

    bool safe = true;
    VisitHealingParty(carrier, owner, [&](Player const& ally)
    {
        if (&ally != &carrier && carrier.GetExactDist(&ally) <= nearestAdd + 1.0f)
            safe = false;
    });

    return safe && (nearestAdd < PlagueJumpRange || adds.empty());
}

void PlanPlague(Player& player, Player& owner, EncounterPlan& plan, std::vector<Unit*> const& adds)
{
    if (HasLichKingPlague(player) && !ReadyToDispelPlague(player, owner, adds))
    {
        std::vector<Position> allies;
        VisitHealingParty(player, owner, [&](Player const& ally)
        {
            if (&ally != &player)
                allies.push_back(ally.GetPosition());
        });
        if (Creature* receiver = PlagueReceiver(player, adds))
            if (auto point = FindPosition(player, plan, *receiver, 2.0f, 5.0f,
                receiver->GetAbsoluteAngle(player.GetPosition()), allies, 10.0f))
            {
                if (player.GetExactDist2d(*point) > 1.5f)
                    plan.MoveTo = point;

                WaitForMechanic(plan);
                return;
            }

        auto const& bounds = *plan.MovementBounds;
        auto point = FindPosition(player, plan, ThroneCenter, std::max(26.0f, bounds.InnerRadius + 0.5f),
            bounds.Radius - 2.0f, ThroneCenter.GetAbsoluteAngle(player.GetPosition()), allies, 13.0f);
        if (point && player.GetExactDist2d(*point) > 1.5f)
            plan.MoveTo = point;

        WaitForMechanic(plan);
        return;
    }

    uint32 spell = 0;
    switch (player.getClass())
    {
        case CLASS_PALADIN: spell = player.HasSpell(Cleanse) ? Cleanse : Purify; break;
        case CLASS_PRIEST: spell = CureDisease; break;
        case CLASS_SHAMAN: spell = player.HasSpell(CleanseSpirit) ? CleanseSpirit : CureToxins; break;
        default: break;
    }

    SpellInfo const* dispel = spell ? ReadySpell(player, spell) : nullptr;
    if (!dispel)
        return;

    Player* carrier = nullptr;
    VisitHealingParty(player, owner, [&](Player& ally)
    {
        if (HasLichKingPlague(ally) && ReadyToDispelPlague(ally, owner, adds) &&
            player.IsWithinDistInMap(&ally, dispel->GetMaxRange(true, &player)) &&
            player.IsWithinLOSInMap(&ally) && (!carrier || ally.GetHealth() < carrier->GetHealth()))
            carrier = &ally;
    });

    if (carrier)
    {
        plan.PrioritySpell = spell;
        plan.ActionTarget = carrier;
    }
}

Unit* CastTarget(Creature const& boss, uint32 ability)
{
    Spell const* spell = boss.GetCurrentSpell(CURRENT_GENERIC_SPELL);
    return spell && spell->getState() != SPELL_STATE_FINISHED &&
        (spell->GetSpellInfo()->Id == ability ||
         spell->GetSpellInfo()->Id == sSpellMgr->GetSpellIdForDifficulty(ability, &boss))
        ? spell->m_targets.GetUnitTarget() : nullptr;
}

bool PlanGroundCast(Player& player, Player& owner, Creature const& boss, EncounterPlan& plan, uint32 ability,
    float radius)
{
    Unit const* target = CastTarget(boss, ability);
    if (!target)
        return false;

    if (target != &player)
    {
        AddCircle(plan.Hazards, *target, radius, target->GetGUID());
        return false;
    }

    bool separated = true;
    std::vector<Position> allies;
    VisitHealingParty(player, owner, [&](Player const& ally)
    {
        if (&ally == &player)
            return;

        allies.push_back(ally.GetPosition());
        if (player.GetExactDist2d(ally) < radius + 2.0f)
            separated = false;
    });
    allies.push_back(boss.GetPosition());

    if (!separated || player.GetExactDist2d(ThroneCenter) < 23.0f ||
        player.GetExactDist2d(ThroneCenter) >= InnerRadius)
        plan.MoveTo = FindPosition(player, plan, ThroneCenter, 24.0f, InnerRadius - 3.0f,
            ThroneCenter.GetAbsoluteAngle(player.GetPosition()), allies, radius + 4.0f);

    WaitForMechanic(plan);
    return true;
}

void PlanHealing(Player& player, Player& owner, EncounterPlan& plan)
{
    if (plan.ActionTarget)
        return;

    Unit* injured = nullptr;
    float bestScore = 0.0f;
    VisitHealingParty(player, owner, [&](Player& ally)
    {
        float const health = ally.GetHealthPct();
        float score = 0.0f;
        if (health < 90.0f && HasEncounterAura(ally, Infest))
            score = 105.0f - health;

        if (health < 85.0f && (HasEncounterAura(ally, SoulReaper) || HasEncounterAura(ally, HarvestSoul)))
            score = 130.0f - health;

        if (health < 30.0f)
            score = 145.0f - health;

        if (score > bestScore && player.IsWithinDistInMap(&ally, 40.0f) && player.IsWithinLOSInMap(&ally))
        {
            injured = &ally;
            bestScore = score;
        }
    });
    plan.Target = injured;
}

bool PlanTankAdds(Player& player, Player& owner, Creature& boss, EncounterPlan& plan,
    std::vector<Unit*> const& adds, bool transition)
{
    auto const tanks = RaidTanksNearBoss(player, owner, boss);
    Player const* main = RaidMainTank(boss, tanks);
    if (!transition && (main == &player || adds.empty()))
        return false;

    std::vector<Player const*> offtanks = tanks;
    if (!transition)
        std::erase(offtanks, main);

    Unit* assigned = AssignTankTarget(player, offtanks, adds);
    if (!assigned)
        return false;

    plan.Target = assigned;
    plan.Taunt = assigned->GetVictim() != &player;
    if (!plan.Taunt && assigned->GetEntry() == Horror && boss.GetExactDist2d(player) < 13.0f)
    {
        float const bearing = boss.GetAbsoluteAngle(player.GetPosition());
        if (auto point = FindPosition(player, plan, boss, 14.0f, 20.0f, bearing))
            plan.MoveTo = point;
    }

    // Pick up nearby loose adds while holding the assigned target.
    for (Unit* add : adds)
        if (add != assigned && AllyUnderAttack(player, owner, *add) &&
            add->GetExactDist2d(player) < 25.0f && !plan.ExtraTaunt)
            plan.ExtraTaunt = add;

    if (player.GetHealthPct() < 45.0f ||
        (assigned->GetEntry() == Horror && (assigned->HasAura(Frenzy) || assigned->HasAura(Enrage))))
        PlanRaidTankDefensive(player, plan);

    return true;
}

void AddFrontalHazards(Player& player, EncounterPlan& plan, std::vector<Unit*> const& adds)
{
    for (Unit* add : adds)
    {
        uint32 const spell = add->GetEntry() == Horror ? Shockwave : SoulShriek;
        Unit const* victim = add->GetVictim();
        if (victim && victim != &player && IsCastingEncounterSpell(*add, spell))
            AddFrontal(plan, *add, add->GetAbsoluteAngle(victim), add->GetEntry() == Horror ? 20.0f : 15.0f, 0.4f);
    }
}

void PlanFirstPhase(Player& player, Player& owner, BotTalentBuild const& build, Creature& boss, EncounterPlan& plan)
{
    auto adds = RaidAttackableAdds(player, { Horror, Ghoul });
    std::ranges::stable_sort(adds, {}, [](Unit const* add) { return add->GetEntry() != Horror; });
    AddFrontalHazards(player, plan, adds);
    if (boss.GetMap()->IsHeroic())
    {
        AddHazards(player, plan, { TrapTrigger }, 10.0f);
        if (PlanGroundCast(player, owner, boss, plan, ShadowTrap, 10.0f))
            return;
    }

    PlanPlague(player, owner, plan, adds);
    if (plan.Hold)
        return;

    if (build.Role == BotRole::Tank)
    {
        auto const tanks = RaidTanksNearBoss(player, owner, boss);
        Player const* main = RaidMainTank(boss, tanks);
        if (!main || main == &player)
            PlanEnemy(player, build, boss, plan);
        else if (!PlanTankAdds(player, owner, boss, plan, adds, false) && !plan.PrioritySpell)
            WaitForMechanic(plan);
    }
    else if (build.Role == BotRole::Dps)
    {
        PlanEnemy(player, build, boss, plan);
        if (player.getClass() == CLASS_HUNTER && !plan.PrioritySpell && ReadySpell(player, TranquilizingShot))
        {
            auto const enraged = std::ranges::find_if(adds, [&](Unit const* add)
            {
                return add->GetEntry() == Horror && HasEncounterAura(*add, Enrage) &&
                    player.IsWithinDistInMap(add, 30.0f) && player.IsWithinLOSInMap(add);
            });
            if (enraged != adds.end())
            {
                plan.PrioritySpell = TranquilizingShot;
                plan.ActionTarget = *enraged;
            }
        }
    }
}

void PlanTransition(Player& player, Player& owner, BotTalentBuild const& build, Creature& boss, EncounterPlan& plan)
{
    plan.MovementBounds = EncounterMovementBounds{ ThroneCenter, OuterRadius, WinterRadius };
    auto raging = RaidAttackableAdds(player, { RagingSpirit, Horror, Ghoul });
    AddFrontalHazards(player, plan, raging);
    AddHazards(player, plan, { IceSphere }, 10.0f);

    float const radius = player.GetExactDist2d(ThroneCenter);
    bool const needsRim = radius < WinterRadius || radius > OuterRadius;
    std::vector<Position> allies;
    float const spacing = boss.GetMap()->Is25ManRaid() ? 5.0f : 7.0f;
    if (needsRim || build.Role != BotRole::Tank)
        VisitHealingParty(player, owner, [&](Player const& ally)
        {
            if (&ally != &player && (needsRim || ally.GetGUID().GetRawValue() < player.GetGUID().GetRawValue()))
                allies.push_back(ally.GetPosition());
        });

    if (needsRim || std::ranges::any_of(allies, [&](Position const& ally)
        { return player.GetExactDist2d(ally) < spacing; }))
    {
        auto point = FindPosition(player, plan, ThroneCenter, WinterRadius + 0.5f, OuterRadius - 1.0f,
            ThroneCenter.GetAbsoluteAngle(player.GetPosition()), allies, spacing);
        if (point && player.GetExactDist2d(*point) > 2.0f)
        {
            MoveAndStop(plan, point);
            return;
        }
    }

    plan.ControlsPosition = true;
    PlanPlague(player, owner, plan, RaidAttackableAdds(player, { Horror, Ghoul }));
    if (plan.Hold)
        return;

    if (build.Role == BotRole::Tank)
    {
        PlanTankAdds(player, owner, boss, plan, raging, true);
        // Taunt a newly spawned spirit from the rim without chasing into Remorseless Winter.
        if (plan.Target && plan.Target->GetExactDist2d(ThroneCenter) < WinterRadius)
        {
            if (plan.Taunt)
                plan.HoldTaunt = plan.Target;

            WaitForMechanic(plan);
        }
    }
    else if (build.Role == BotRole::Dps)
    {
        auto spheres = RaidAttackableAdds(player, { IceSphere });
        if (!IsMelee(build))
        {
            std::erase_if(spheres, [&](Unit const* sphere)
            {
                return !player.IsWithinDistInMap(sphere, 35.0f) || !player.IsWithinLOSInMap(sphere);
            });
            std::ranges::sort(spheres, {}, [&](Unit const* sphere) { return player.GetExactDistSq(*sphere); });
            if (!spheres.empty())
                plan.Target = spheres.front();
        }

        if (!plan.Target)
            for (Unit* spirit : raging)
                if (IsMelee(build) ? spirit->GetExactDist2d(ThroneCenter) >= WinterRadius &&
                    player.GetExactDist2d(spirit) < 13.0f : player.IsWithinDistInMap(spirit, 35.0f))
                {
                    plan.Target = spirit;
                    break;
                }
    }

    if (build.Role != BotRole::Healer && !plan.Target && !plan.PrioritySpell)
        WaitForMechanic(plan);
}

bool HasPassenger(Unit const& valkyr)
{
    Vehicle const* kit = valkyr.GetVehicleKit();
    return kit && kit->GetPassenger(0);
}

void PlanValkyr(Player& player, Player& owner, BotTalentBuild const& build, EncounterPlan& plan)
{
    auto targets = RaidAttackableAdds(player, { Valkyr });
    bool const heroic = player.GetMap()->IsHeroic();
    std::erase_if(targets, [&](Unit const* valkyr)
    {
        return (heroic && valkyr->GetHealthPct() < 50.0f && !HasPassenger(*valkyr)) ||
            valkyr->GetExactDist2d(ThroneCenter) > InnerRadius - 1.0f ||
            !player.IsWithinLOSInMap(valkyr) ||
            !player.IsWithinDistInMap(valkyr, IsMelee(build) ? 24.0f : 45.0f);
    });
    if (targets.empty())
        return;

    std::ranges::sort(targets, {}, [](Unit const* valkyr)
    {
        return std::tuple{ !HasPassenger(*valkyr), -valkyr->GetExactDist2d(ThroneCenter),
            valkyr->GetGUID().GetRawValue() };
    });

    std::size_t slot = 0;
    if (player.GetMap()->Is25ManRaid())
        VisitHealingParty(player, owner, [&](Player const& ally)
        {
            if (ally.GetGUID().GetRawValue() < player.GetGUID().GetRawValue() &&
                (PartyRole(ally) & lfg::PLAYER_ROLE_DAMAGE) && !ally.GetVehicle() &&
                ally.GetExactDist2d(ThroneCenter) <= InnerRadius)
                ++slot;
        });

    Unit* valkyr = targets[slot % targets.size()];
    plan.Target = valkyr;

    if (valkyr->HasAuraType(SPELL_AURA_MOD_STUN))
        return;

    uint32 stun = 0;
    switch (player.getClass())
    {
        case CLASS_PALADIN: stun = HammerOfJustice; break;
        case CLASS_WARRIOR: stun = 12809; break; // Concussion Blow
        case CLASS_DRUID: stun = 5211; break; // Bash
        default: break;
    }
    if (stun && ReadySpell(player, stun))
        plan.PrioritySpell = stun;
    else if (!valkyr->HasAuraType(SPELL_AURA_MOD_DECREASE_SPEED))
    {
        if (player.getClass() == CLASS_DEATH_KNIGHT)
            plan.PrioritySpell = 45524; // Chains of Ice
        else if (player.getClass() == CLASS_HUNTER)
            plan.PrioritySpell = 5116; // Concussive Shot
    }
}

void PlanPlatformPhase(Player& player, Player& owner, BotTalentBuild const& build, Creature& boss,
    EncounterPlan& plan, Phase phase)
{
    for (Creature* pool : RaidCreatures(player, { DefilePool }))
        AddCircle(plan.Hazards, *pool, 10.0f * pool->GetObjectScale(), pool->GetGUID());

    bool const quake = IsCastingEncounterSpell(boss, Quake);
    if (quake || player.GetExactDist2d(ThroneCenter) > InnerRadius)
    {
        if (player.GetExactDist2d(ThroneCenter) > InnerRadius - 5.0f)
        {
            auto point = FindPosition(player, plan, ThroneCenter, InnerRadius - 16.0f, InnerRadius - 6.0f,
                ThroneCenter.GetAbsoluteAngle(player.GetPosition()));
            MoveAndStop(plan, point);
            if (plan.Hold)
                return;
        }
    }

    if (PlanGroundCast(player, owner, boss, plan, Defile, 10.0f))
        return;

    auto raging = RaidAttackableAdds(player, { RagingSpirit });
    AddFrontalHazards(player, plan, raging);

    if (build.Role == BotRole::Tank)
    {
        auto const tanks = RaidTanksNearBoss(player, owner, boss);
        Player const* main = RaidMainTank(boss, tanks);
        Player const* assigned = main;
        if (main && HasEncounterAura(*main, SoulReaper))
            for (Player const* tank : tanks)
                if (!HasEncounterAura(*tank, SoulReaper) && !tank->GetVehicle() && !tank->IsCrowdControlled() &&
                    tank->IsWithinDistInMap(&boss, 30.0f) && tank->IsWithinLOSInMap(&boss))
                {
                    assigned = tank;
                    break;
                }

        if (!assigned || assigned == &player)
            PlanEnemy(player, build, boss, plan);
        else if (main == &player)
            plan.Target = &boss; // Keep the boss until the assigned tank's taunt actually lands.
        else if (!PlanTankAdds(player, owner, boss, plan, raging, false))
            WaitForMechanic(plan);

        if (HasEncounterAura(player, SoulReaper) || (plan.Target == &boss && player.GetHealthPct() < 45.0f))
        {
            PlanRaidTankDefensive(player, plan);
            if (plan.PrioritySpell)
                plan.Hold = false;
        }
    }
    else if (build.Role == BotRole::Dps)
    {
        PlanEnemy(player, build, boss, plan);
        for (Unit* spirit : raging)
            if (spirit->GetExactDist2d(ThroneCenter) < InnerRadius - 2.0f)
            {
                plan.Target = spirit;
                break;
            }

        if (phase == PHASE_TWO)
            PlanValkyr(player, owner, build, plan);
    }

    if (phase == PHASE_THREE)
    {
        for (Creature* spirit : RaidCreatures(player, { VileSpirit }))
            if (spirit->HasAura(SpiritDamageSearch) && std::abs(spirit->GetPositionZ() - player.GetPositionZ()) < 8.0f)
                AddCircle(plan.Hazards, *spirit, 6.0f, spirit->GetGUID());

        if (build.Role == BotRole::Dps && !IsMelee(build))
            for (Unit* spirit : RaidAttackableAdds(player, { VileSpirit }))
                if (player.IsWithinDistInMap(spirit, 34.0f) && player.IsWithinLOSInMap(spirit))
                {
                    plan.Target = spirit;
                    break;
                }
    }

    if (plan.Target && IsMelee(build) && !player.IsWithinMeleeRange(plan.Target) &&
        (plan.Target->GetExactDist2d(ThroneCenter) > InnerRadius ||
         HazardClearance(plan.Target->GetPosition(), plan.Hazards) < 0.0f))
    {
        if (plan.Taunt)
            plan.HoldTaunt = plan.Target;

        WaitForMechanic(plan);
    }
}

void PlanFrostmourne(Player& player, Player& owner, BotTalentBuild const& build, EncounterPlan& plan)
{
    plan.Hazards.clear();
    if (player.GetMap()->IsHeroic())
    {
        plan.MovementBounds = EncounterMovementBounds{ SwordCenter, 24.0f };
        plan.ControlsPosition = true;
        for (Creature* bomb : RaidCreatures(player, { SpiritBomb }))
        {
            Position const landing(bomb->GetPositionX(), bomb->GetPositionY(), SwordCenter.GetPositionZ());
            AddCircle(plan.Hazards, landing, 10.0f);
        }

        for (Creature* spirit : RaidCreatures(player, { WickedSpirit }))
            if (spirit->HasAura(SpiritDamageSearch) && std::abs(spirit->GetPositionZ() - player.GetPositionZ()) < 8.0f)
                AddCircle(plan.Hazards, *spirit, 6.0f, spirit->GetGUID());

        if (build.Role == BotRole::Healer)
        {
            VisitHealingParty(player, owner, [&](Player& ally)
            {
                if (InFrostmourne(ally) && ally.GetHealthPct() < 95.0f &&
                    (!plan.Target || ally.GetHealthPct() < plan.Target->GetHealthPct()))
                    plan.Target = &ally;
            });
            if (plan.Target)
                return;
        }

        if (build.Role == BotRole::Dps && !IsMelee(build))
            for (Unit* spirit : RaidAttackableAdds(player, { WickedSpirit }))
                if (player.IsWithinDistInMap(spirit, 34.0f) && player.IsWithinLOSInMap(spirit))
                {
                    plan.Target = spirit;
                    return;
                }

        WaitForMechanic(plan);
        return;
    }

    Creature* terenas = player.FindNearestCreature(Terenas, 65.0f);
    Creature* warden = player.FindNearestCreature(Warden, 65.0f);
    if (!warden || !CanAttack(player, *warden))
    {
        WaitForMechanic(plan);
        return;
    }

    if (IsCastingEncounterSpell(*warden, SoulRip))
        plan.InterruptTargets.push_back(warden);

    plan.PrioritizeInterrupts = true;
    if (build.Role != BotRole::Healer)
    {
        plan.Target = warden;
        return;
    }

    if (terenas && player.IsValidAssistTarget(terenas))
    {
        if (player.getClass() == CLASS_PRIEST && terenas->HasAura(SoulRip))
        {
            plan.PrioritySpell = DispelMagic;
            plan.ActionTarget = terenas;
        }

        plan.Target = player.GetHealthPct() < 50.0f ? &player : static_cast<Unit*>(terenas);
        return;
    }

    // Keep healing inside the sword while the room NPCs are being summoned.
    plan.Target = &player;
}

void Plan(Player& player, Player& owner, BotTalentBuild const& build, InstanceScript& instance,
    EncounterPlan& plan)
{
    if (InFrostmourne(player))
    {
        PlanFrostmourne(player, owner, build, plan);
        return;
    }

    Creature* boss = instance.GetCreature(Encounter);
    if (!boss || !boss->IsAlive() || !boss->IsAIEnabled ||
        player.GetExactDist2d(ThroneCenter) > OuterRadius + 4.0f ||
        std::abs(player.GetPositionZ() - ThroneCenter.GetPositionZ()) > 6.0f)
        return;

    auto const phase = static_cast<Phase>(boss->AI()->GetData(PhaseData));
    if (phase == PHASE_TRANSITION)
        PlanTransition(player, owner, build, *boss, plan);
    else if (phase == PHASE_ONE || phase == PHASE_TWO || phase == PHASE_THREE)
    {
        plan.MovementBounds = EncounterMovementBounds{ ThroneCenter, InnerRadius };
        if (phase == PHASE_ONE)
            PlanFirstPhase(player, owner, build, *boss, plan);
        else
            PlanPlatformPhase(player, owner, build, *boss, plan, phase);
    }
    else
    {
        // The native script controls Harvest Souls and Tirion's resurrection and execution.
        if (phase == PHASE_FROSTMOURNE || phase == PHASE_OUTRO)
            WaitForMechanic(plan);

        return;
    }

    if (build.Role == BotRole::Healer && !plan.Hold)
        PlanHealing(player, owner, plan);
}
}

bool UpdateVehicle(Player& player, BotRaidVehicleState& state, TimePoint now)
{
    Creature* mount = player.GetVehicleCreatureBase();
    InstanceScript* instance = player.GetInstanceScript();
    if (!mount || !instance)
    {
        state = {};
        return false;
    }

    uint32 const entry = mount->GetEntry();
    bool const grabbed = entry == IcecrownLichKing::Valkyr || entry == IcecrownLichKing::Strangulate;
    if (!grabbed && entry != AllianceCannon && entry != HordeCannon && entry != Abomination10 &&
        entry != Abomination25)
        return false;

    if (state.Seat != mount->GetGUID())
    {
        state = {};
        state.Seat = mount->GetGUID();
        player.AttackStop();
        StopCombatPet(player);
    }

    if (grabbed)
        return true;

    if (entry == AllianceCannon || entry == HordeCannon)
        return UpdateCannon(player, *mount, *instance, now, state);

    if (now < state.NextUpdate)
        return true;

    state.NextUpdate = now + Milliseconds{ 300 };
    return UpdateAbomination(player, *mount, *instance, state);
}

bool FinishDeckJump(Player& player, BotCombatState& state, TimePoint now)
{
    if (!state.IcecrownLandingShip)
        return false;

    if (now < state.IcecrownLandingUntil && !player.movespline->Finalized())
        return true;

    ObjectGuid const ship = std::exchange(state.IcecrownLandingShip, ObjectGuid::Empty);
    Transport* landing = player.GetMap()->GetTransport(ship);
    if (!landing || landing == player.GetTransport() || now >= state.IcecrownLandingUntil)
        return false;

    float x, y, z, orientation;
    state.IcecrownLandingOffset.GetPosition(x, y, z, orientation);
    landing->CalculatePassengerPosition(x, y, z, &orientation);
    // Real clients report the new transport on landing. A server-driven bot has no such packet.
    if (player.GetExactDist(x, y, z) <= 7.0f)
        landing->AddPassenger(&player, true);

    return false;
}

void Plan(Player& player, Player& owner, BotTalentBuild const& build, InstanceScript& instance,
    EncounterPlan& plan, BotCombatState& state, TimePoint now)
{
    if (FinishDeckJump(player, state, now))
    {
        plan.Hazards.clear();
        WaitForMechanic(plan);
        return;
    }

    if (InDream(player))
    {
        PlanDream(player, plan);
        return;
    }

    if (instance.GetBossState(IcecrownLichKing::Encounter) == IN_PROGRESS)
    {
        LichKing::Plan(player, owner, build, instance, plan);
        return;
    }

    if (instance.GetBossState(Gunship) == DONE && state.IcecrownSavedShirt && !player.IsInCombat())
    {
        if (Item* shirt = player.GetItemByGuid(state.IcecrownSavedShirt))
        {
            Item* equipped = player.GetItemByPos(INVENTORY_SLOT_BAG_0, EQUIPMENT_SLOT_BODY);
            if (!equipped || equipped->GetEntry() == RocketPack)
                player.SwapItem(shirt->GetPos(), (uint16(INVENTORY_SLOT_BAG_0) << 8) | EQUIPMENT_SLOT_BODY);
        }

        state.IcecrownSavedShirt.Clear();
    }

    if (instance.GetBossState(Gunship) == IN_PROGRESS ||
        (owner.GetTransport() && owner.GetTransport() == RaidShip(player, instance)) ||
        (player.GetTransport() && player.GetTransport() == RaidShip(player, instance)))
    {
        PlanGunship(player, owner, build, instance, plan, state);
        if (instance.GetBossState(Gunship) == IN_PROGRESS || plan.Hold || plan.UseItem)
            return;
    }

    if (instance.GetBossState(Council) == IN_PROGRESS)
    {
        PlanCouncil(player, owner, build, instance, plan);
        return;
    }

    struct Strategy
    {
        uint32 Encounter;
        void (*Apply)(Player&, Player&, BotTalentBuild const&, Creature&, EncounterPlan&);
    };
    static constexpr Strategy strategies[] =
    {
        { Marrowgar, PlanMarrowgar },
        { Deathwhisper, PlanDeathwhisper },
        { Saurfang, PlanSaurfang },
        { Festergut, PlanFestergut },
        { Rotface, PlanRotface },
        { Putricide, PlanProfessor },
        { BloodQueen, PlanBloodQueen },
        { Svalna, PlanSvalna },
        { Valithria, PlanValithria },
        { Sindragosa, PlanSindragosa },
    };
    for (Strategy const& strategy : strategies)
        if (instance.GetBossState(strategy.Encounter) == IN_PROGRESS)
            if (Creature* boss = instance.GetCreature(strategy.Encounter); boss && boss->IsAlive() &&
                player.IsWithinDistInMap(boss, CombatAssistRange))
            {
                strategy.Apply(player, owner, build, *boss, plan);
                return;
            }
}
}

}

bool IsInFrostmourne(Player const& player)
{
    return Icecrown::LichKing::InFrostmourne(player);
}

bool HasEncounterPhase(Player const& player)
{
    return IsInObsidianTwilight(player) || Ulduar::InAlgalonPhase(player) || Ulduar::Yogg::InIllusion(player) ||
        Icecrown::InDream(player) || IsInFrostmourne(player);
}

bool IsHeroicChampionFocus(Player const& player, Unit const& attacker)
{
    return HasHeroicChampionFocus(player, attacker);
}

bool UpdateEncounterVehicle(Player& player, Player& owner, BotTalentBuild const& build, BotCombatState& state,
    TimePoint now)
{
    if (player.GetMapId() == MAP_ICECROWN_CITADEL)
        return Icecrown::UpdateVehicle(player, state.IcecrownVehicle, now);

    if (player.GetMapId() == MAP_ULDUAR)
        return Ulduar::Yogg::UpdateConstricted(player) ||
            Ulduar::UpdateVehicle(player, owner, build, state.UlduarVehicle, now);

    if (player.GetMapId() != MAP_THE_EYE_OF_ETERNITY)
        return false;

    Unit* base = player.GetVehicleBase();
    Creature* mount = base ? base->ToCreature() : nullptr;
    if (!mount)
    {
        state.EyeVehicle = {};
        return false;
    }

    uint32 const entry = mount->GetEntry();
    if (entry != Eye::Vortex && entry != Eye::Disk && entry != Eye::Skytalon)
        return false;

    InstanceScript* instance = player.GetInstanceScript();
    Creature* boss = instance ? instance->GetCreature(Eye::Malygos) : nullptr;
    if (!mount->IsAlive() || !boss || !boss->IsAlive() || instance->GetBossState(Eye::Malygos) != IN_PROGRESS)
        return true;

    auto& vehicle = state.EyeVehicle;
    if (vehicle.Mount != mount->GetGUID())
    {
        vehicle = {};
        vehicle.Mount = mount->GetGUID();
        player.AttackStop();
        StopCombatPet(player);
    }

    if (now < vehicle.NextUpdate)
        return true;

    vehicle.NextUpdate = now + Milliseconds{150};
    if (entry == Eye::Vortex)
    {
        if (build.Role == BotRole::Healer)
            Eye::HealInVortex(player, owner);

        return true;
    }

    if (Vehicle const* kit = mount->GetVehicleKit(); !kit || kit->GetPassenger(0) != &player)
        return true;

    if (entry == Eye::Disk)
        Eye::FlyDisk(player, owner, build, *mount, vehicle);
    else
        Eye::FlyDrake(player, owner, build, *mount, *boss, vehicle);

    return true;
}

BotEncounterDecision UpdateEncounter(Player& player, Player& owner, BotTalentBuild const& build,
    BotCombatState& state, TimePoint now)
{
    if (now < state.NextEncounterCheck)
        return state.Encounter;

    state.NextEncounterCheck = now + Milliseconds{250};
    EncounterPlan plan;
    if (player.IsInCombat() || owner.IsInCombat() || !player.IsStopped() || player.GetMap()->IsDungeon())
        CollectHazards(player, plan);

    struct Strategy
    {
        uint32 Boss;
        void (*Plan)(Player&, Player&, BotTalentBuild const&, EncounterPlan&);
    };
    static constexpr Strategy strategies[] =
    {
        { NorthrendBeasts, PlanNorthrendBeasts },
        { Jaraxxus, PlanJaraxxus },
        { FactionChampions, Champions::Plan },
        { TwinValkyr, PlanTwinValkyr },
        { Anubarak, AnubarakStrategy::Plan },
    };
    InstanceScript* instance = player.GetInstanceScript();
    state.Encounter.ArenaTank = false;
    if (instance && player.GetMapId() == TrialOfTheCrusader)
    {
        for (Strategy const& strategy : strategies)
            if (instance->GetBossState(strategy.Boss) == IN_PROGRESS)
            {
                strategy.Plan(player, owner, build, plan);
                PlanTrialShamanHaste(player, owner, *instance, strategy.Boss, plan);
                if (build.Role == BotRole::Tank && strategy.Boss != Anubarak)
                {
                    state.Encounter.ArenaTank = true;
                    plan.ControlsPosition = true;
                    plan.MovementBounds = EncounterMovementBounds{ Worms::ArenaCenter, Worms::ArenaRadius };
                    Position const& desired = plan.MoveTo ? *plan.MoveTo : player.GetPosition();
                    if (!plan.MovementBounds->Contains(desired))
                    {
                        float const a = Worms::ArenaCenter.GetAbsoluteAngle(desired);
                        float const r = Worms::ArenaRadius - 6.0f;
                        plan.MoveTo = Position(Worms::ArenaCenter.GetPositionX() + r * std::cos(a),
                            Worms::ArenaCenter.GetPositionY() + r * std::sin(a), Worms::ArenaCenter.GetPositionZ());
                    }
                }
                break;
            }
    }

    if (instance && player.GetMapId() == MAP_ONYXIAS_LAIR && instance->GetBossState(OnyxiaData) == IN_PROGRESS)
        PlanOnyxia(player, owner, build, plan, state.Onyxia, now);
    else
        state.Onyxia = {};

    if (instance && player.GetMapId() == MAP_VAULT_OF_ARCHAVON)
        PlanVaultOfArchavon(player, owner, build, *instance, plan);

    if (instance && player.GetMapId() == MAP_NAXXRAMAS)
        PlanNaxxramas(player, owner, build, *instance, plan);

    if (instance && player.GetMapId() == MAP_THE_OBSIDIAN_SANCTUM)
        Obsidian::Plan(player, owner, build, *instance, plan);

    if (instance && player.GetMapId() == MAP_THE_EYE_OF_ETERNITY)
        Eye::Plan(player, owner, build, *instance, plan);

    if (instance && player.GetMapId() == MAP_ULDUAR)
        Ulduar::Plan(player, owner, build, *instance, plan, state, now);

    if (instance && player.GetMapId() == MAP_ICECROWN_CITADEL)
        Icecrown::Plan(player, owner, build, *instance, plan, state, now);

    if (!plan.Target && !plan.Hold && build.Role == BotRole::Tank && player.GetMap()->IsDungeon())
    {
        plan.Target = FindTankTarget(player, owner, true);
        plan.Taunt = plan.Target != nullptr;
    }

    state.Encounter.Target = plan.Target ? plan.Target->GetGUID() : ObjectGuid::Empty;
    state.Encounter.ControlsPosition = plan.ControlsPosition;
    if (plan.CancelCast)
        player.InterruptNonMeleeSpells(false);

    auto castPriority = [&]()
    {
        Unit* target = plan.ActionTarget ? plan.ActionTarget : plan.Target;
        if (!plan.PrioritySpell || !target)
            return false;

        if (player.IsNonMeleeSpellCast(false, false, true))
        {
            if (!plan.UrgentAction || !ReadySpell(player, plan.PrioritySpell))
                return false;

            player.InterruptNonMeleeSpells(false);
        }

        if (plan.PrioritySpell == OnyxiaTremorTotem)
            return CastShamanTotem(player, SUMMON_SLOT_TOTEM_EARTH, OnyxiaTremorTotem);

        if (plan.EncounterGrantedSpell)
            return player.CastSpell(target, plan.PrioritySpell, false) == SPELL_CAST_OK;

        return TryCombatSpell(player, *target, plan.PrioritySpell);
    };
    bool const acted = plan.UrgentAction && castPriority();
    bool const moved = MoveForEncounter(player, state, plan);
    state.Encounter.Pause = acted || moved || plan.Hold;
    state.Encounter.StopCombat = state.Encounter.Pause && !plan.Target && !plan.PreserveChannel;
    if (!moved && plan.FaceDirection && !player.HasUnitState(UNIT_STATE_CANNOT_TURN))
    {
        MotionMaster* motion = player.GetMotionMaster();
        MovementGeneratorType const active = motion->GetMotionSlotType(MOTION_SLOT_ACTIVE);
        if (active == CHASE_MOTION_TYPE || active == FOLLOW_MOTION_TYPE)
            motion->MovementExpiredOnSlot(MOTION_SLOT_ACTIVE);

        player.SetFacingTo(*plan.FaceDirection);
        player.SetOrientation(*plan.FaceDirection);
    }

    if (plan.HoldTaunt && (!moved || plan.TauntWhileMoving))
    {
        Unit& target = *plan.HoldTaunt;
        if (!TauntAssignedTarget(player, target) && target.GetEntry() == AnubarakBurrower &&
            player.GetMapId() == TrialOfTheCrusader && player.GetMap()->IsHeroic())
            AnubarakStrategy::TryBurrowerPickup(player, target);
    }

    if (!moved && plan.GossipTarget && plan.GossipTarget->IsAIEnabled && !player.IsImmobilizedState())
    {
        player.StopMoving();
        plan.GossipTarget->AI()->sGossipSelect(&player, 0, 0);
        return state.Encounter;
    }

    if (!moved && plan.UseObject && !player.IsImmobilizedState())
    {
        player.InterruptNonMeleeSpells(false);
        player.AttackStop();
        player.StopMoving();
        StopCombatPet(player);
        plan.UseObject->Use(&player);
        return state.Encounter;
    }

    if (!state.Encounter.Pause && plan.LootCreature)
    {
        InventoryResult result;
        player.StopMoving();
        state.Encounter.Pause = player.StoreLootItem(plan.LootSlot, &plan.LootCreature->loot, result) != nullptr;
        return state.Encounter;
    }

    if (!state.Encounter.Pause && plan.UseItem && !player.IsNonMeleeSpellCast(false, false, true))
    {
        player.StopMoving();
        if (plan.ItemTargets && plan.UseItem->GetEntry() == Icecrown::RocketPack)
            if (SpellDestination const* landing = plan.ItemTargets->GetDst())
            {
                state.IcecrownLandingShip = landing->_transportGUID;
                state.IcecrownLandingOffset = landing->_transportOffset;
                state.IcecrownLandingUntil = now + Seconds{ 7 };
            }

        player.CastItemUseSpell(plan.UseItem, plan.ItemTargets.value_or(SpellCastTargets{}), 0, 0);
        state.Encounter.Pause = true;
        return state.Encounter;
    }

    if (!state.Encounter.Pause)
    {
        state.Encounter.Pause =
            (plan.SpellClickTarget && plan.SpellClickTarget->HandleSpellClick(&player, plan.SpellClickSeat)) ||
            std::ranges::any_of(plan.InterruptTargets, [&](Unit* target)
            {
                return TryEncounterInterrupt(player, *target, plan.PrioritizeInterrupts);
            }) ||
            (plan.Taunt && plan.Target && TauntAssignedTarget(player, *plan.Target)) ||
            (plan.ExtraTaunt && TauntAssignedTarget(player, *plan.ExtraTaunt)) ||
            (!plan.UrgentAction && castPriority());
    }

    return state.Encounter;
}

void UpdateCombat(Player& player, Player& owner, BotTalentBuild const& build, ObjectGuid targetGuid,
    BotCombatState& state, TimePoint now)
{
    Unit* target = ObjectAccessor::GetUnit(player, targetGuid);
    if (!target || player.IsCrowdControlled())
        return;

    bool const duel = HasActiveDuel(player);
    if (duel && target != player.duel->Opponent)
        return;

    CombatBehavior const& behavior = GetCombatBehavior(build, duel);
    if (state.Encounter.ArenaTank && Worms::ArenaCenter.GetExactDist2d(target) > Worms::ArenaRadius)
    {
        MotionMaster* motion = player.GetMotionMaster();
        if (motion->GetMotionSlotType(MOTION_SLOT_ACTIVE) == CHASE_MOTION_TYPE)
            motion->MovementExpiredOnSlot(MOTION_SLOT_ACTIVE);
        if (!player.IsWithinMeleeRange(target))
        {
            if (target->GetVictim() != &player)
                TauntAssignedTarget(player, *target);
            return;
        }
    }
    if (behavior.Style != CombatStyle::Healing && IsUnprotectedBurrower(*target))
    {
        if (player.GetVictim() == target)
            player.AttackStop();

        return;
    }

    bool const useClassPosition = behavior.Position &&
        !(state.Encounter.ControlsPosition && (!state.Encounter.Target || state.Encounter.Target == targetGuid));
    bool const hunter = build.Class == CLASS_HUNTER;
    bool const hunterMelee = hunter &&
        (!player.GetWeaponForAttack(RANGED_ATTACK, true) || player.IsWithinMeleeRange(target));
    CombatStyle const style = hunterMelee ? CombatStyle::Melee : behavior.Style;
    if (hunter)
        if (Spell const* shot = player.GetCurrentSpell(CURRENT_AUTOREPEAT_SPELL);
            shot && (hunterMelee || shot->m_targets.GetUnitTargetGUID() != targetGuid))
            player.InterruptSpell(CURRENT_AUTOREPEAT_SPELL);

    bool const validTarget = duel
        ? CombatManager::CanBeginCombat(&player, target) && player.IsValidAttackTarget(target)
        : style == CombatStyle::Healing ? target->IsAlive() && player.IsValidAssistTarget(target)
                                       : CanAttack(player, *target);
    if (!validTarget)
        return;

    bool const healingPriest = behavior.Style == CombatStyle::Healing && build.Class == CLASS_PRIEST;
    bool const usesGuardian = player.GetGuardianPet() && (healingPriest || build.Class == CLASS_DEATH_KNIGHT);
    if (now >= state.NextPetCommandCheck &&
        (behavior.Style == CombatStyle::Ranged || usesGuardian))
    {
        state.NextPetCommandCheck = now + Seconds{1};
        Unit* petTarget = healingPriest ? SelectDamageTarget(player, owner) : target;
        if (petTarget && player.GetMapId() == MAP_ICECROWN_CITADEL &&
            (petTarget->GetEntry() == Icecrown::BloodBeast || petTarget->GetEntry() == Icecrown::DarkNucleus))
            StopCombatPet(player);
        else if (petTarget && DirectCasterPet(player, *petTarget))
            return;
    }

    if (player.IsNonMeleeSpellCast(false, false, hunter))
        return;

    bool const sameTarget = player.GetVictim() == target;
    if (player.GetVictim() && (style != CombatStyle::Melee || !sameTarget))
    {
        state.NextPositionCheck = {};
        MotionMaster* motion = player.GetMotionMaster();
        MovementGeneratorType const movement = motion->GetMotionSlotType(MOTION_SLOT_ACTIVE);
        if (movement == CHASE_MOTION_TYPE || movement == POINT_MOTION_TYPE)
            motion->MovementExpiredOnSlot(MOTION_SLOT_ACTIVE);

        player.AttackStop();
        return;
    }

    if (style != CombatStyle::Melee)
    {
        if ((!useClassPosition || !behavior.Position(player, owner, *target, state, now)) && behavior.Act)
            behavior.Act(player, owner, *target);

        return;
    }

    if (!sameTarget)
        state.NextPositionCheck = {};

    MotionMaster* motion = player.GetMotionMaster();
    bool const holdMeleePosition = (state.Encounter.ArenaTank || (state.Encounter.ControlsPosition &&
        player.GetMapId() == TrialOfTheCrusader &&
        (target->GetEntry() == Worms::Acidmaw || target->GetEntry() == Worms::Dreadscale))) &&
        player.IsWithinMeleeRange(target) && player.IsWithinLOSInMap(target);
    if (holdMeleePosition)
    {
        if (motion->GetMotionSlotType(MOTION_SLOT_ACTIVE) == CHASE_MOTION_TYPE)
            motion->MovementExpiredOnSlot(MOTION_SLOT_ACTIVE);

        if (!player.isInFront(target))
            player.SetFacingToObject(target);
    }

    if (behavior.Act && behavior.Act(player, owner, *target))
        return;

    if (sameTarget && player.HasUnitState(UNIT_STATE_MELEE_ATTACKING))
    {
        if (useClassPosition && behavior.Position(player, owner, *target, state, now))
            return;

        if (holdMeleePosition || motion->GetMotionSlotType(MOTION_SLOT_ACTIVE) == CHASE_MOTION_TYPE)
            return;

        motion->MoveChase(target);
        return;
    }

    ObjectGuid const playerGuid = player.GetGUID();
    if (!player.Attack(target, true) || holdMeleePosition)
        return;

    if (Player* attacker = ObjectAccessor::FindPlayer(playerGuid))
        if (Unit* victim = attacker->GetVictim(); victim && victim->GetGUID() == targetGuid)
            attacker->GetMotionMaster()->MoveChase(victim);
}

uint32 GetRefreshmentSpell(Player const& player, bool drink)
{
    SpellSpecificType const type = drink ? SPELL_SPECIFIC_DRINK : SPELL_SPECIFIC_FOOD;
    std::span<uint32 const> const items = drink ? std::span<uint32 const>(DrinkItems)
                                               : std::span<uint32 const>(FoodItems);
    for (uint32 entry : items)
    {
        ItemTemplate const* item = sObjectMgr->GetItemTemplate(entry);
        if (!item || item->RequiredLevel > player.GetLevel())
            continue;

        for (auto const& effect : item->Spells)
            if (effect.SpellTrigger == ITEM_SPELLTRIGGER_ON_USE && effect.SpellId > 0)
                if (SpellInfo const* spell = sSpellMgr->GetSpellInfo(effect.SpellId))
                    if (spell->GetSpellSpecific() == type)
                        return spell->Id;
    }

    return 0;
}
}
