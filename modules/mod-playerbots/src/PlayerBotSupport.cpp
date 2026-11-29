#include "PlayerBotSupport.h"
#include "Group.h"
#include "GroupReference.h"
#include "ItemTemplate.h"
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
