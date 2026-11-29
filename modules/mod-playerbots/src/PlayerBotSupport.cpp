#include "PlayerBotSupport.h"
#include "CellImpl.h"
#include "CombatManager.h"
#include "Creature.h"
#include "GridNotifiersImpl.h"
#include "Group.h"
#include "GroupReference.h"
#include "ItemTemplate.h"
#include "LFGMgr.h"
#include "MotionMaster.h"
#include "ObjectAccessor.h"
#include "ObjectMgr.h"
#include "Player.h"
#include "PlayerBotTalents.h"
#include "SharedDefines.h"
#include "SpellAuras.h"
#include "SpellInfo.h"
#include "SpellMgr.h"
#include "WorldSession.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <initializer_list>
#include <span>
#include <tuple>
#include <vector>

namespace PlayerBots
{
namespace
{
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
constexpr uint32 TankPositionPoint = 1;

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

bool CanAttack(Player const& player, Unit const& target)
{
    if (!CombatManager::CanBeginCombat(&player, &target) || !player.IsValidAttackTarget(&target) ||
        target.HasBreakableByDamageCrowdControlAura())
        return false;

    Creature const* creature = target.ToCreature();
    return !creature || !creature->IsEvadingAttacks();
}

template <typename Visitor>
void VisitOpponents(Player const& player, Player const& fighter, Visitor&& visit)
{
    if (!fighter.IsAlive() || !fighter.IsInCombat())
        return;

    auto consider = [&](CombatReference const* reference)
    {
        Unit* target = reference->GetOther(&fighter);
        if (!reference->IsSuppressedFor(&fighter) && CanAttack(player, *target))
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
        if (!nearest || &target == current ||
            (nearest != current && player.GetExactDistSq(target.GetPosition()) <
                                   player.GetExactDistSq(nearest->GetPosition())))
            nearest = &target;
    });
    return nearest;
}

Unit* SelectAssistTarget(Player const& player, Player const& owner)
{
    if (player.IsInCombat())
        return NearestOpponent(player, player);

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

Unit* SelectTankTarget(Player const& player, Player const& owner)
{
    Unit* best = nullptr;
    auto bestScore = std::tuple(0, false, 0.0f);
    auto consider = [&](Unit& enemy)
    {
        if (!player.IsWithinDistInMap(&enemy, CombatAssistRange))
            return;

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

    return best;
}

enum ProtectionSpell : uint32
{
    RighteousFury = 25780,
    SealOfVengeance = 31801,
    SealOfCorruption = 53736,
    SealOfRighteousness = 21084,
    StartingSealOfRighteousness = 20154,
    HolyShield = 20925,
    DivineProtection = 498,
    LayOnHands = 633,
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
        float const range = spell->GetMaxRange(spell->IsPositive(), &player);
        if ((range > 0.0f && !player.IsWithinDistInMap(&target, range)) || !player.IsWithinLOSInMap(&target))
            return false;
    }

    return player.CastSpell(&target, spell, false) == SPELL_CAST_OK;
}

bool PrepareProtectionPaladin(Player& player)
{
    if (!player.HasAura(RighteousFury) && TryCombatSpell(player, player, RighteousFury))
        return true;

    // The faction-specific seals replace Righteousness when learned.
    for (uint32 seal : { SealOfVengeance, SealOfCorruption, SealOfRighteousness, StartingSealOfRighteousness })
        if (player.HasSpell(seal))
            return !player.HasAura(seal) && TryCombatSpell(player, player, seal);

    return false;
}

bool IsFightingParty(Player const& player, Player const& owner, Unit const& enemy)
{
    if (enemy.IsInCombatWith(&player) || enemy.IsInCombatWith(&owner))
        return true;

    if (Group const* group = player.GetGroup())
        for (GroupReference const* ref = group->GetFirstMember(); ref; ref = ref->next())
            if (Player const* member = ref->GetSource(); member && enemy.IsInCombatWith(member))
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

        if (!IsFightingParty(player, owner, *enemy) || enemy->HasBreakableByDamageCrowdControlAura())
            return true;

        ++count;
        return false;
    };
    Unit* blocker = nullptr;
    Acore::UnitSearcher<decltype(check)> searcher(&center, blocker, check);
    Cell::VisitObjects(&center, searcher, radius);
    return !blocker && count >= minimum;
}

bool UseProtectionPaladinAction(Player& player, Player const& owner, Unit& target)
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

    if (ReadySpell(player, Consecration) && SafeDamageArea(player, owner, player, 8.0f, 2) &&
        TryCombatSpell(player, player, Consecration))
        return true;

    // Both chain abilities can make two 10-yard jumps from the primary target.
    return ReadySpell(player, HammerOfTheRighteous) && SafeDamageArea(player, owner, target, 20.0f, 1) &&
           TryCombatSpell(player, target, HammerOfTheRighteous);
}

bool PositionTank(Player& player, Player const& owner, Unit& enemy, BotCombatState& state, TimePoint now)
{
    MotionMaster* motion = player.GetMotionMaster();
    if (!enemy.ToCreature() || enemy.GetVictim() != &player || !player.IsWithinMeleeRange(&enemy))
        return false;

    if (motion->GetMotionSlotType(MOTION_SLOT_ACTIVE) == POINT_MOTION_TYPE && !player.IsStopped())
        return true;

    if (now < state.NextPositionCheck || !owner.IsAlive() || !enemy.IsWithinDistInMap(&owner, 15.0f) ||
        !enemy.isInFront(&owner) || !enemy.IsStopped() || player.IsImmobilizedState())
        return false;

    state.NextPositionCheck = now + Seconds{2};

    // Step around the nearer flank, keeping melee range and moving the enemy's front away from the summoner.
    float const ownerAngle = enemy.GetAbsoluteAngle(&owner);
    float const side = std::sin(enemy.GetAbsoluteAngle(&player) - ownerAngle) < 0.0f ? -1.0f : 1.0f;
    float const angle = ownerAngle + side * (float(M_PI) * 2.0f / 3.0f);
    float x, y, z;
    enemy.GetNearPoint(&player, x, y, z, player.GetCombatReach(), 0.0f, angle);
    Position const destination(x, y, z);
    if (enemy.GetExactDist(destination) >= player.GetMeleeRange(&enemy) ||
        std::abs(player.GetPositionZ() - z) > 2.0f || !player.IsWithinLOS(x, y, z) ||
        player.GetExactDist(destination) < 1.0f)
        return false;

    motion->MovePoint(TankPositionPoint, destination, FORCED_MOVEMENT_NONE, 0.0f, true, false);
    return true;
}

struct CombatBehavior
{
    Unit* (*Select)(Player const&, Player const&);
    bool (*Prepare)(Player&);
    bool (*Act)(Player&, Player const&, Unit&);
    bool (*Position)(Player&, Player const&, Unit&, BotCombatState&, TimePoint);
};

CombatBehavior const& GetCombatBehavior(BotTalentBuild const& build)
{
    static constexpr CombatBehavior assist{ SelectAssistTarget, nullptr, nullptr, nullptr };
    static constexpr CombatBehavior protectionPaladin
    {
        SelectTankTarget, PrepareProtectionPaladin, UseProtectionPaladinAction, PositionTank
    };
    if (build.Class == CLASS_PALADIN && build.Role == BotRole::Tank && build.Abbreviation == "prot")
        return protectionPaladin;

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
            if (!fighting)
                return 0;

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
        case CLASS_WARLOCK:
            return fighting && build.PrimaryTree == 1 ? FirstKnownMode(player, { Metamorphosis }) : 0;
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
    if (!caster.CanNoReagentCast(&spell))
    {
        for (std::size_t i = 0; i < spell.Reagent.size(); ++i)
        {
            if (spell.Reagent[i] <= 0)
                continue;

            uint32 const item = uint32(spell.Reagent[i]);
            uint32 const count = caster.GetItemCount(item);
            if (count < spell.ReagentCount[i] && !caster.AddItem(item, spell.ReagentCount[i] - count))
                return false;
        }
    }

    return caster.CastSpell(&target, &spell, false) == SPELL_CAST_OK;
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

bool UpdateClassMode(Player& player, BotTalentBuild const& build, bool fighting)
{
    uint32 const spell = PreferredMode(player, build, fighting);
    if (spell && (player.HasAura(spell) || player.HasSpellCooldown(spell)))
        return false;

    // Return to caster form for buffing and drinking, or before switching to a different combat form.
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

ObjectGuid SelectCombatTarget(Player const& player, Player const& owner, BotTalentBuild const& build)
{
    if (Unit const* target = GetCombatBehavior(build).Select(player, owner))
        return target->GetGUID();

    return ObjectGuid::Empty;
}

void UpdateCombat(Player& player, Player const& owner, BotTalentBuild const& build, ObjectGuid targetGuid,
    BotCombatState& state, TimePoint now)
{
    Unit* target = ObjectAccessor::GetUnit(player, targetGuid);
    if (!target || !CanAttack(player, *target) || player.IsCrowdControlled() ||
        player.IsNonMeleeSpellCast(false))
        return;

    bool const sameTarget = player.GetVictim() == target;
    if (!sameTarget)
    {
        state.NextPositionCheck = {};
        if (player.GetVictim())
        {
            MotionMaster* motion = player.GetMotionMaster();
            MovementGeneratorType const movement = motion->GetMotionSlotType(MOTION_SLOT_ACTIVE);
            if (movement == CHASE_MOTION_TYPE || movement == POINT_MOTION_TYPE)
                motion->MovementExpiredOnSlot(MOTION_SLOT_ACTIVE);

            player.AttackStop();
            return;
        }
    }

    CombatBehavior const& behavior = GetCombatBehavior(build);
    if (behavior.Act && behavior.Act(player, owner, *target))
        return;

    MotionMaster* motion = player.GetMotionMaster();
    if (sameTarget && player.HasUnitState(UNIT_STATE_MELEE_ATTACKING))
    {
        if (behavior.Position && behavior.Position(player, owner, *target, state, now))
            return;

        if (motion->GetMotionSlotType(MOTION_SLOT_ACTIVE) == CHASE_MOTION_TYPE)
            return;

        motion->MoveChase(target);
        return;
    }

    ObjectGuid const playerGuid = player.GetGUID();
    if (!player.Attack(target, true))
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
