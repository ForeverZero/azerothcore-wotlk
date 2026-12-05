/*
 * This file is part of the AzerothCore Project. See AUTHORS file for Copyright information
 *
 * This program is free software; you can redistribute it and/or modify it
 * under the terms of the GNU General Public License as published by the
 * Free Software Foundation; either version 2 of the License, or (at your
 * option) any later version.
 *
 * This program is distributed in the hope that it will be useful, but WITHOUT
 * ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or
 * FITNESS FOR A PARTICULAR PURPOSE. See the GNU General Public License for
 * more details.
 *
 * You should have received a copy of the GNU General Public License along
 * with this program. If not, see <http://www.gnu.org/licenses/>.
 */

#include "CharacterCache.h"
#include "AllSpellScript.h"
#include "Chat.h"
#include "CommandScript.h"
#include "Common.h"
#include "Config.h"
#include "Creature.h"
#include "DBCStores.h"
#include "GameTime.h"
#include "Group.h"
#include "GroupMgr.h"
#include "GroupReference.h"
#include "GroupScript.h"
#include "Item.h"
#include "LFGMgr.h"
#include "Log.h"
#include "Map.h"
#include "MotionMaster.h"
#include "MoveSpline.h"
#include "ObjectAccessor.h"
#include "ObjectMgr.h"
#include "Opcodes.h"
#include "Player.h"
#include "PlayerBotEquipment.h"
#include "PlayerBotSupport.h"
#include "PlayerBotTalents.h"
#include "PlayerScript.h"
#include "QueryPackets.h"
#include "QuestDef.h"
#include "Random.h"
#include "SharedDefines.h"
#include "Spell.h"
#include "SpellInfo.h"
#include "SpellMgr.h"
#include "StringConvert.h"
#include "TC9Sidecar.h"
#include "Trainer.h"
#include "UnitScript.h"
#include "WorldPacket.h"
#include "WorldScript.h"
#include "WorldSession.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cmath>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace
{
using namespace Acore::ChatCommands;
using PlayerBots::BotRole;
using PlayerBots::BotTalentBuild;
std::atomic<bool> HealerBattleResurrection{true};
std::atomic<bool> HealerLayOnHands{true};
std::atomic<bool> JormungarDamageReduction{true};
constexpr uint32 DefaultChampionFocusReduction = 30;
std::atomic<uint32> ChampionFocusReduction{DefaultChampionFocusReduction};
constexpr float DefaultTankThreatMultiplier = 2.0f;
std::atomic<float> TankThreatMultiplier{DefaultTankThreatMultiplier};

struct ClassName
{
    Classes Id;
    std::string_view English;
    std::string_view SimplifiedChinese;
    std::string_view TraditionalChinese;
};

constexpr ClassName ClassNames[] =
{
    { CLASS_WARRIOR, "Warrior", "战士", "戰士" },
    { CLASS_PALADIN, "Paladin", "圣骑士", "聖騎士" },
    { CLASS_HUNTER, "Hunter", "猎人", "獵人" },
    { CLASS_ROGUE, "Rogue", "潜行者", "盜賊" },
    { CLASS_PRIEST, "Priest", "牧师", "牧師" },
    { CLASS_DEATH_KNIGHT, "Death Knight", "死亡骑士", "死亡騎士" },
    { CLASS_SHAMAN, "Shaman", "萨满祭司", "薩滿" },
    { CLASS_MAGE, "Mage", "法师", "法師" },
    { CLASS_WARLOCK, "Warlock", "术士", "術士" },
    { CLASS_DRUID, "Druid", "德鲁伊", "德魯伊" }
};

enum class BotState
{
    Follow,
    Combat,
    Duel
};

constexpr float MinFollowTriggerDistance = 8.0f;
constexpr float MaxFollowTriggerDistance = 12.0f;
constexpr float FollowArrivalDistance = 5.0f;
constexpr float MinBotOffsetDistance = 1.5f;

struct PlayerBot
{
    PlayerBot(std::unique_ptr<WorldSession> session, BotTalentBuild const& build)
        : Session(std::move(session)), Build(&build) { }

    std::unique_ptr<WorldSession> Session;
    BotTalentBuild const* Build;
    BotState State = BotState::Follow;
    float FollowTriggerDistance = frand(MinFollowTriggerDistance, MaxFollowTriggerDistance);
    std::optional<TimePoint> OutOfRangeSince;
    TimePoint NextBuffCheck{};
    TimePoint NextModeCheck{};
    TimePoint NextEquipmentCheck{};
    TimePoint NextPetCheck{};
    uint32 HunterPetEntry = 0;
    PlayerBots::BotCombatState CombatState;
    uint32 FoodSpell = 0;
    uint32 DrinkSpell = 0;
};

struct PartyBots
{
    ObjectGuid GroupGuid;
    ObjectGuid PremadeGuid;
    bool ReturningFromLfg = false;
    std::vector<PlayerBot> Members;
};

struct LfgPremade
{
    ObjectGuid Leader;
    ObjectGuid DungeonGroup;
    ObjectGuid RestoredGroup;
    uint32 DungeonMap = 0;
    uint32 DungeonInstance = 0;
    Difficulty DungeonDifficulty = DUNGEON_DIFFICULTY_NORMAL;
    LootMethod Loot = GROUP_LOOT;
    ItemQualities LootThreshold = ITEM_QUALITY_UNCOMMON;
    bool Raid = false;
    std::vector<ObjectGuid> PendingPlayers;
};

std::unordered_map<ObjectGuid, PartyBots> BotsByOwner;
std::unordered_map<ObjectGuid, LfgPremade> LfgPremades;
std::vector<std::unique_ptr<WorldSession>> PendingLogout;
std::shared_mutex RegisteredBotSessionsMutex;
std::unordered_map<WorldSession const*, BotRole> RegisteredBotSessions;

std::optional<BotRole> RegisteredBotRole(Player const& player)
{
    WorldSession const* session = player.GetSession();
    if (!session || !session->IsTransient() || session->GetPlayer() != &player)
        return std::nullopt;

    std::shared_lock lock(RegisteredBotSessionsMutex);
    auto const it = RegisteredBotSessions.find(session);
    return it == RegisteredBotSessions.end() ? std::nullopt : std::optional{it->second};
}

bool IsRegisteredBot(Player const& player)
{
    return RegisteredBotRole(player).has_value();
}

PlayerBot* FindOwnedBot(ObjectGuid ownerGuid, ObjectGuid botGuid)
{
    auto party = BotsByOwner.find(ownerGuid);
    if (party == BotsByOwner.end())
        return nullptr;

    auto& members = party->second.Members;
    auto member = std::ranges::find_if(members, [botGuid](PlayerBot const& bot)
    {
        Player const* player = bot.Session->GetPlayer();
        return player && player->GetGUID() == botGuid;
    });
    return member == members.end() ? nullptr : &*member;
}

bool CanAddBot(ChatHandler& handler, Player const& owner, Group const* group)
{
    if (!group || !group->IsFull())
        return true;

    if (group->isRaidGroup())
        handler.SendErrorMessage("PlayerBots: your raid is full.");
    else if (!group->IsLeader(owner.GetGUID()))
        handler.SendErrorMessage("PlayerBots: only the party leader can convert a full party to a raid.");
    else
        return true;

    return false;
}

uint8 FindRace(Player const& owner, Classes playerClass)
{
    uint8 const ownerRace = owner.getRace(true);
    if (sObjectMgr->GetPlayerInfo(ownerRace, playerClass))
        return ownerRace;

    constexpr uint8 races[] =
    {
        RACE_HUMAN, RACE_ORC, RACE_DWARF, RACE_NIGHTELF, RACE_UNDEAD_PLAYER,
        RACE_TAUREN, RACE_GNOME, RACE_TROLL, RACE_BLOODELF, RACE_DRAENEI
    };

    for (uint8 race : races)
        if (Player::TeamIdForRace(race) == owner.GetTeamId(true) && sObjectMgr->GetPlayerInfo(race, playerClass))
            return race;

    return 0;
}

BotTalentBuild const* SelectRandomBuild(Classes playerClass, BotRole role)
{
    std::vector<BotTalentBuild const*> choices;
    for (BotTalentBuild const& build : PlayerBots::TalentBuilds)
        if (build.Class == playerClass && build.Role == role)
            choices.push_back(&build);

    if (choices.empty())
        return nullptr;

    return choices[urand(0, static_cast<uint32>(choices.size() - 1))];
}

uint8 GetLfgRole(BotRole role)
{
    switch (role)
    {
        case BotRole::Tank:
            return lfg::PLAYER_ROLE_TANK;
        case BotRole::Healer:
            return lfg::PLAYER_ROLE_HEALER;
        case BotRole::Dps:
            return lfg::PLAYER_ROLE_DAMAGE;
    }

    return lfg::PLAYER_ROLE_NONE;
}

std::string_view GetRoleAbbreviation(BotRole role)
{
    switch (role)
    {
        case BotRole::Dps:
            return "Dps";
        case BotRole::Healer:
            return "Heal";
        case BotRole::Tank:
            return "Tank";
    }

    return {};
}

std::string GenerateBotName(BotTalentBuild const& build)
{
    std::string prefix(GetRoleAbbreviation(build.Role));
    prefix += build.Abbreviation;
    for (uint8 attempt = 0; attempt < 32; ++attempt)
    {
        std::string name = prefix;
        while (name.size() < MAX_PLAYER_NAME)
            name += static_cast<char>('a' + urand(0, 25));

        if (!sCharacterCache->GetCharacterGuidByName(name) && !ObjectAccessor::FindPlayerByName(name, false) &&
            !sObjectMgr->IsReservedName(name))
            return name;
    }

    return {};
}

std::optional<Position> FindNearbyBotPosition(Player const& owner, float radius)
{
    constexpr uint8 maxAttempts = 12;
    Position const center = owner.GetPosition();
    Map const* map = owner.GetMap();
    for (uint8 attempt = 0; attempt < maxAttempts; ++attempt)
    {
        float const angle = frand(0.0f, 2.0f * float(M_PI));
        float const distance = frand(MinBotOffsetDistance, radius);
        float x = center.GetPositionX() + distance * std::cos(angle);
        float y = center.GetPositionY() + distance * std::sin(angle);
        float z = center.GetPositionZ();
        Acore::NormalizeMapCoord(x);
        Acore::NormalizeMapCoord(y);
        if (!map->CheckCollisionAndGetValidCoords(&owner, center.GetPositionX(), center.GetPositionY(),
                                                  center.GetPositionZ(), x, y, z, false))
            continue;

        Position candidate(x, y, z, center.GetOrientation());
        if (center.GetExactDist(candidate) <= radius && center.GetExactDist2d(candidate) >= MinBotOffsetDistance)
            return candidate;
    }

    return std::nullopt;
}

bool InitBot(Player& bot, uint8 level, BotTalentBuild const& build);

bool AddBot(ChatHandler& handler, ClassName const* requestedClass, BotRole role)
{
    Player* owner = handler.GetPlayer();
    if (!owner)
        return false;

    ObjectGuid const ownerGuid = owner->GetGUID();
    Map* map = owner->FindMap();
    Group* group = owner->GetGroup();
    if (sToCloud9Sidecar->ClusterModeEnabled() || !map || !owner->IsInWorld() || map->IsBattlegroundOrArena() ||
        owner->GetTransport() || owner->GetVehicle() || owner->IsInFlight() || owner->IsFlying())
    {
        handler.SendErrorMessage("PlayerBots: cannot create a bot at your current location.");
        return false;
    }

    if (!CanAddBot(handler, *owner, group))
        return false;

    if ((group && (group->isBGGroup() || group->isBFGroup() || group->isLFGGroup() ||
                   sLFGMgr->GetState(group->GetGUID()) != lfg::LFG_STATE_NONE)) ||
        sLFGMgr->GetState(ownerGuid) != lfg::LFG_STATE_NONE)
    {
        handler.SendErrorMessage("PlayerBots: your group is unavailable for temporary players.");
        return false;
    }

    struct SummonChoice
    {
        ClassName const* Class;
        BotTalentBuild const* Build;
        uint8 Race;
    };
    std::vector<SummonChoice> choices;
    for (ClassName const& candidate : ClassNames)
    {
        if (requestedClass && requestedClass != &candidate)
            continue;

        uint8 const race = FindRace(*owner, candidate.Id);
        if (race)
            if (BotTalentBuild const* build = SelectRandomBuild(candidate.Id, role))
                choices.push_back({ &candidate, build, race });
    }

    if (choices.empty())
    {
        handler.SendErrorMessage("PlayerBots: no available class on your faction supports the requested role.");
        return false;
    }

    auto const& [className, build, race] = choices[urand(0, static_cast<uint32>(choices.size() - 1))];
    std::string const name = GenerateBotName(*build);
    if (name.empty())
    {
        handler.SendErrorMessage("PlayerBots: could not initialize the requested character.");
        return false;
    }

    auto session = std::make_unique<WorldSession>(0, std::string{}, 0, nullptr, SEC_PLAYER,
        EXPANSION_WRATH_OF_THE_LICH_KING, 0, owner->GetSession()->GetSessionDbcLocale(), 0, false, false, 0);
    auto bot = std::make_unique<Player>(session.get());
    CharacterCreateInfo createInfo(name, race, className->Id, urand(0, 1) ? GENDER_MALE : GENDER_FEMALE);
    ObjectGuid::LowType const lowGuid = sObjectMgr->GetGenerator<HighGuid::Player>().Generate();
    Position position = FindNearbyBotPosition(*owner, 10.0f).value_or(owner->GetPosition());
    position.SetOrientation(frand(0.0f, 2.0f * float(M_PI)));
    // The character is linked into the map's player list by Create, as in normal login.
    if (!bot->Create(lowGuid, &createInfo, map, &position) || map->CannotEnter(bot.get(), true) != Map::CAN_ENTER)
    {
        handler.SendErrorMessage("PlayerBots: could not create the character on this map.");
        return false;
    }

    bot->SetPhaseMask(owner->GetPhaseMask(), false);
    bot->SetPassOnGroupLoot(true);
    bot->GetMotionMaster()->Initialize();
    session->SetPlayer(bot.get());
    ObjectAccessor::AddObject(bot.get());
    if (!map->AddPlayerToMap(bot.get()))
    {
        ObjectAccessor::RemoveObject(bot.get());
        session->SetPlayer(nullptr);
        handler.SendErrorMessage("PlayerBots: could not enter the map.");
        return false;
    }

    Player* botPlayer = bot.release();
    ObjectGuid const botGuid = botPlayer->GetGUID();
    owner = ObjectAccessor::FindPlayer(ownerGuid);
    if (!owner)
    {
        session->LogoutPlayer(false);
        return false;
    }

    uint8 const ownerLevel = owner->GetLevel();
    if (!InitBot(*botPlayer, ownerLevel, *build))
    {
        session->LogoutPlayer(false);
        handler.SendErrorMessage("PlayerBots: could not initialize the summoned bot.");
        return false;
    }

    owner = ObjectAccessor::FindPlayer(ownerGuid);
    botPlayer = ObjectAccessor::FindPlayer(botGuid);
    if (!owner || !botPlayer)
    {
        session->LogoutPlayer(false);
        return false;
    }

    group = owner->GetGroup();
    if (!CanAddBot(handler, *owner, group))
    {
        session->LogoutPlayer(false);
        return false;
    }

    bool const createGroup = !group;
    if (createGroup)
    {
        group = owner->GetGroupInvite();
        if (group && !group->IsLeader(ownerGuid))
        {
            owner->UninviteFromGroup();
            group = nullptr;
        }

        if (!group)
            group = new Group();

        group->Create(owner);
        sGroupMgr->AddGroup(group);
    }

    if (group->IsFull())
        group->ConvertToRaid();

    if (group->IsFull() || !group->AddMember(botPlayer, GetLfgRole(build->Role)))
    {
        if (createGroup)
            group->Disband();

        session->LogoutPlayer(false);
        handler.SendErrorMessage("PlayerBots: could not join your group.");
        return false;
    }

    PartyBots& party = BotsByOwner[ownerGuid];
    party.GroupGuid = group->GetGUID();
    party.Members.emplace_back(std::move(session), *build);
    {
        std::unique_lock lock(RegisteredBotSessionsMutex);
        RegisteredBotSessions.emplace(party.Members.back().Session.get(), build->Role);
    }
    group->BroadcastGroupUpdate();
    handler.PSendSysMessage("PlayerBots: {} ({} {}) joined your group.", name, build->Name, className->English);
    return true;
}

void ResetBotTalents(Player& bot)
{
    uint8 const activeSpec = bot.GetActiveSpec();
    for (uint8 spec = 0; spec < bot.GetSpecsCount(); ++spec)
    {
        if (spec == activeSpec)
            continue;

        bot.ActivateSpec(spec);
        bot.resetTalents(true);
    }

    bot.ActivateSpec(activeSpec);
    bot.resetTalents(true);
    bot.InitTalentForLevel();
}

void SpendBotTalentPoints(Player& bot, BotTalentBuild const& build)
{
    if (!bot.GetFreeTalentPoints())
        return;

    uint32 const* tabs = GetTalentTabPages(bot.getClass());
    std::array<uint8, MAX_TALENT_TABS> order{ build.PrimaryTree };
    std::size_t next = 1;
    for (uint8 page = 0; page < MAX_TALENT_TABS; ++page)
        if (page != build.PrimaryTree)
            order[next++] = page;

    for (uint8 page : order)
    {
        std::string_view const ranks = build.TreeRanks[page];
        if (ranks.empty())
            continue;

        std::vector<TalentEntry const*> talents;
        for (TalentEntry const* talent : sTalentStore)
            if (talent->TalentTab == tabs[page])
                talents.push_back(talent);

        std::ranges::sort(talents, [](TalentEntry const* left, TalentEntry const* right)
        {
            return std::tie(left->Row, left->Col, left->TalentID) < std::tie(right->Row, right->Col, right->TalentID);
        });

        std::vector<uint8> learned(std::min(ranks.size(), talents.size()), 0);
        uint32 before;
        // A prerequisite can appear after its dependent talent in the same row.
        do
        {
            before = bot.GetFreeTalentPoints();
            for (std::size_t index = 0; index < learned.size(); ++index)
            {
                TalentEntry const& talent = *talents[index];
                uint8 const targetRanks = ranks[index] - '0';
                for (uint8& rank = learned[index]; rank < targetRanks; ++rank)
                {
                    if (!bot.GetFreeTalentPoints())
                        return;

                    bot.LearnTalent(talent.TalentID, rank);
                    if (!bot.HasTalent(talent.RankID[rank], bot.GetActiveSpec()))
                        break;
                }
            }
        } while (bot.GetFreeTalentPoints() != before);
    }
}

using BotSpellLevels = std::unordered_map<uint32, uint32>;

void RecordTaughtSpellLevels(BotSpellLevels& levels, uint32 spellId, uint32 level)
{
    auto record = [&levels, level](uint32 taughtSpell)
    {
        auto [entry, inserted] = levels.try_emplace(taughtSpell, level);
        if (!inserted)
            entry->second = std::min(entry->second, level);
    };

    record(spellId);
    for (SpellEffectInfo const& effect : sSpellMgr->AssertSpellInfo(spellId)->GetEffects())
        if (effect.IsEffect(SPELL_EFFECT_LEARN_SPELL) && effect.TriggerSpell)
            record(effect.TriggerSpell);
}

void ForgetOverlevelSpells(Player& bot, BotSpellLevels const& levels)
{
    auto fitsLevel = [&bot, &levels](uint32 spellId)
    {
        auto const entry = levels.find(spellId);
        if (entry != levels.end())
            return entry->second <= bot.GetLevel();

        return sSpellMgr->AssertSpellInfo(spellId)->SpellLevel <= bot.GetLevel();
    };

    std::vector<uint32> spellsToForget;
    std::set<uint32> ranksToRestore;
    for (auto const& [spellId, spell] : bot.GetSpellMap())
    {
        if (spell->State == PLAYERSPELL_REMOVED || fitsLevel(spellId))
            continue;

        spellsToForget.push_back(spellId);
        for (uint32 rank = sSpellMgr->GetPrevSpellInChain(spellId); rank; rank = sSpellMgr->GetPrevSpellInChain(rank))
        {
            if (bot.HasSpell(rank) && fitsLevel(rank))
            {
                ranksToRestore.insert(rank);
                break;
            }
        }
    }

    for (uint32 spellId : spellsToForget)
    {
        if (bot.HasSpell(spellId) && sSpellMgr->AssertSpellInfo(spellId)->HasEffect(SPELL_EFFECT_DUAL_WIELD))
            bot.SetCanDualWield(false);

        bot.removeSpell(spellId, SPEC_MASK_ALL, false, true, true);
    }

    // Lower ranks stay in the spell map when superseded, but must be reactivated after losing the higher rank.
    for (uint32 spellId : ranksToRestore)
    {
        if (bot.HasActiveSpell(spellId))
            continue;

        bot.removeSpell(spellId, SPEC_MASK_ALL, false);
        bot.learnSpell(spellId);
    }
}

void TrainBotSpells(Player& bot, std::vector<Trainer::Trainer const*> const& trainers)
{
    // A spell from one trainer may unlock another trainer's spell or the next rank.
    bool learned;
    do
    {
        learned = false;
        for (Trainer::Trainer const* trainer : trainers)
        {
            for (Trainer::Spell const& spell : trainer->GetSpells())
            {
                if (spell.ReqLevel > bot.GetLevel() || !trainer->CanTeachSpell(&bot, &spell))
                    continue;

                if (spell.IsCastable())
                    bot.CastSpell(&bot, spell.SpellId, true);
                else
                    bot.learnSpell(spell.SpellId);

                learned |= !trainer->CanTeachSpell(&bot, &spell);
            }
        }
    } while (learned);
}

void RestoreBotSpells(Player& bot, BotTalentBuild const& build)
{
    BotSpellLevels levels;
    std::vector<Trainer::Trainer const*> trainers;
    for (Trainer::Trainer const* trainer : sObjectMgr->GetClassTrainers(bot.getClass()))
    {
        if (!trainer->IsTrainerValidForPlayer(&bot))
            continue;

        trainers.push_back(trainer);
        for (Trainer::Spell const& spell : trainer->GetSpells())
            if (bot.IsSpellFitByClassAndRace(spell.SpellId))
                RecordTaughtSpellLevels(levels, spell.SpellId, spell.ReqLevel);
    }

    std::vector<Quest const*> classQuests;
    for (auto const& [questId, quest] : sObjectMgr->GetQuestTemplates())
    {
        if (!quest->GetRequiredClasses() || !bot.SatisfyQuestClass(quest, false) || !bot.SatisfyQuestRace(quest, false))
            continue;

        SpellInfo const* reward = sSpellMgr->GetSpellInfo(quest->GetRewSpellCast());
        if (!reward || !reward->HasEffect(SPELL_EFFECT_LEARN_SPELL))
            continue;

        RecordTaughtSpellLevels(levels, reward->Id, quest->GetMinLevel());
        if (quest->GetMinLevel() <= bot.GetLevel())
            classQuests.push_back(quest);
    }

    bot.LearnDefaultSkills();
    bot.LearnCustomSpells();
    ForgetOverlevelSpells(bot, levels);
    for (Quest const* quest : classQuests)
        bot.learnQuestRewardedSpells(quest);

    TrainBotSpells(bot, trainers);
    SpendBotTalentPoints(bot, build);
    // The talents can unlock spells and further ranks that were unavailable on the first trainer pass.
    TrainBotSpells(bot, trainers);
}

std::size_t GetEquipmentLevelIndex(uint8 level)
{
    auto const& levels = PlayerBots::EquipmentLevels;
    auto const upper = std::ranges::upper_bound(levels, level);
    return upper == levels.begin() ? 0 : static_cast<std::size_t>(upper - levels.begin() - 1);
}

PlayerBots::EquipmentItems const* FindBotEquipment(BotTalentBuild const& build, uint8 level)
{
    auto const entry = std::ranges::find_if(PlayerBots::EquipmentTemplates, [&](PlayerBots::BotEquipment const& gear)
    {
        return gear.Class == build.Class && gear.Specialization == build.Abbreviation;
    });
    if (entry == std::ranges::end(PlayerBots::EquipmentTemplates))
        return nullptr;

    return &entry->Levels[GetEquipmentLevelIndex(level)];
}

Item* EquipBotItem(Player& bot, uint8 slot, ItemTemplate const& itemTemplate)
{
    if (itemTemplate.Class == ITEM_CLASS_WEAPON)
        if (uint32 skill = itemTemplate.GetSkill(); skill && !bot.HasSkill(skill))
            bot.LearnDefaultSkill(skill, 0);

    uint32 const quantity = itemTemplate.InventoryType == INVTYPE_THROWN ? itemTemplate.GetMaxStackSize() : 1;
    std::unique_ptr<Item> item(Item::CreateItem(itemTemplate.ItemId, quantity, &bot));
    if (!item)
        return nullptr;

    uint16 destination = 0;
    if (bot.CanEquipItem(slot, destination, item.get(), false, false) != EQUIP_ERR_OK)
    {
        item->RemoveFromUpdateQueueOf(&bot);
        return nullptr;
    }

    return bot.EquipItem(destination, item.release(), true);
}

uint32 GetBotAmmo(Player const& bot, Item const* ranged)
{
    if (!ranged || ranged->GetTemplate()->Class != ITEM_CLASS_WEAPON)
        return 0;

    auto const& ammo = PlayerBots::AmmoTemplates[GetEquipmentLevelIndex(bot.GetLevel())];
    switch (ranged->GetTemplate()->SubClass)
    {
        case ITEM_SUBCLASS_WEAPON_BOW:
        case ITEM_SUBCLASS_WEAPON_CROSSBOW:
            return ammo.Arrow;
        case ITEM_SUBCLASS_WEAPON_GUN:
            return ammo.Bullet;
        default:
            return 0;
    }
}

void RestockBotRanged(Player& bot, BotTalentBuild const& build)
{
    if (!bot.IsAlive())
        return;

    Item* ranged = bot.GetItemByPos(INVENTORY_SLOT_BAG_0, EQUIPMENT_SLOT_RANGED);
    if (!ranged)
    {
        // An empty stack of thrown weapons disappears from the ranged slot.
        if (PlayerBots::EquipmentItems const* gear = FindBotEquipment(build, bot.GetLevel()))
            if (ItemTemplate const* item = sObjectMgr->GetItemTemplate((*gear)[EQUIPMENT_SLOT_RANGED]);
                item && item->InventoryType == INVTYPE_THROWN)
                EquipBotItem(bot, EQUIPMENT_SLOT_RANGED, *item);

        return;
    }

    if (ranged->GetTemplate()->InventoryType == INVTYPE_THROWN)
    {
        uint32 const stack = ranged->GetMaxStackCount();
        if (stack > 1 && ranged->GetCount() <= stack / 4)
        {
            ranged->SetCount(stack);
            ranged->SetState(ITEM_CHANGED, &bot);
        }
        else if (stack == 1)
        {
            uint32 const maxDurability = ranged->GetUInt32Value(ITEM_FIELD_MAXDURABILITY);
            if (maxDurability && ranged->GetUInt32Value(ITEM_FIELD_DURABILITY) <= maxDurability / 4)
                bot.DurabilityRepair(ranged->GetPos(), false, 1.0f, false);
        }

        return;
    }

    uint32 const entry = GetBotAmmo(bot, ranged);
    ItemTemplate const* ammo = entry ? sObjectMgr->GetItemTemplate(entry) : nullptr;
    if (!ammo || ammo->Class != ITEM_CLASS_PROJECTILE)
        return;

    uint32 const count = bot.GetItemCount(entry);
    uint32 const stack = ammo->GetMaxStackSize();
    bool const ammoSelected = bot.GetUInt32Value(PLAYER_AMMO_ID) == entry;
    if ((ammoSelected && count > stack / 4) || bot.CanUseAmmo(entry) != EQUIP_ERR_OK)
        return;

    if (count <= stack / 4 && count < stack)
    {
        ItemPosCountVec destination;
        if (bot.CanStoreNewItem(NULL_BAG, NULL_SLOT, destination, entry, stack - count) == EQUIP_ERR_OK)
            bot.StoreNewItem(destination, entry, true);
    }

    if (!ammoSelected && bot.HasItemCount(entry))
        bot.SetAmmo(entry);
}

bool InitBot(Player& bot, uint8 level, BotTalentBuild const& build)
{
    // Equipping while dead skips item modifiers, and passive talent spells may fail to apply.
    if (!bot.IsAlive())
        return false;

    PlayerBots::EquipmentItems const* gear = FindBotEquipment(build, level);
    if (!gear)
        return false;

    // Resetting talents can move an offhand item from its equipped slot into inventory.
    uint32 const oldAmmo = bot.GetUInt32Value(PLAYER_AMMO_ID);
    std::array<ObjectGuid, EQUIPMENT_SLOT_END> equipment{};
    for (uint8 slot = EQUIPMENT_SLOT_START; slot < EQUIPMENT_SLOT_END; ++slot)
        if (Item const* item = bot.GetItemByPos(INVENTORY_SLOT_BAG_0, slot))
            equipment[slot] = item->GetGUID();

    if (bot.GetLevel() != level)
    {
        bot.GiveLevel(level);
        if (bot.GetLevel() != level)
            return false;

        bot.SetUInt32Value(PLAYER_XP, 0);
    }

    for (ObjectGuid guid : equipment)
        if (guid)
            if (Item const* item = bot.GetItemByGuid(guid))
                bot.DestroyItem(item->GetBagSlot(), item->GetSlot(), true);

    ResetBotTalents(bot);
    RestoreBotSpells(bot, build);
    for (uint8 slot = EQUIPMENT_SLOT_START; slot < EQUIPMENT_SLOT_END; ++slot)
        if (uint32 entry = (*gear)[slot])
            if (ItemTemplate const* item = sObjectMgr->GetItemTemplate(entry))
                EquipBotItem(bot, slot, *item);

    // Template weapons can introduce a new weapon skill after the level change.
    bot.UpdateSkillsToMaxSkillsForLevel();
    bot.UpdateAllStats();

    if (oldAmmo && oldAmmo != GetBotAmmo(bot, bot.GetItemByPos(INVENTORY_SLOT_BAG_0, EQUIPMENT_SLOT_RANGED)))
    {
        bot.RemoveAmmo();
        bot.DestroyItemCount(oldAmmo, bot.GetItemCount(oldAmmo), true);
    }

    RestockBotRanged(bot, build);
    PlayerBots::RestockReincarnation(bot);

    if (bot.IsSitState())
        bot.SetStandState(UNIT_STAND_STATE_STAND);

    if (!bot.IsInCombat() && !bot.duel && !bot.IsMounted() && !bot.GetVehicle() &&
        !bot.IsInFlight() && !bot.IsNonMeleeSpellCast(false))
        PlayerBots::UpdateClassMode(bot, build, false, true);

    // Equipment and forms can alter maximum health and mana after the level update.
    bot.SetFullHealth();
    bot.SetPower(POWER_MANA, bot.GetMaxPower(POWER_MANA));
    bot.SetPower(POWER_ENERGY, bot.GetMaxPower(POWER_ENERGY));
    return true;
}

void RenameBot(Player& bot, std::string const& name)
{
    std::string const oldName = bot.GetName();
    bot.SetName(name);
    ObjectAccessor::UpdatePlayerNameMapReference(oldName, &bot);

    WorldPackets::Query::NameQueryResponse response;
    response.Guid = bot.GetGUID().WriteAsPacked();
    response.Name = bot.GetName();
    response.Race = bot.getRace();
    response.Sex = bot.getGender();
    response.Class = bot.getClass();
    bot.SendMessageToSet(response.Write(), false);

    if (Group* group = bot.GetGroup())
        group->SetTransientMemberName(bot.GetGUID(), name);
}

void StopBotMovement(Player& player)
{
    MotionMaster* motion = player.GetMotionMaster();
    MovementGeneratorType const movement = motion->GetMotionSlotType(MOTION_SLOT_ACTIVE);
    if (movement == FOLLOW_MOTION_TYPE || movement == CHASE_MOTION_TYPE || movement == POINT_MOTION_TYPE)
        motion->MovementExpiredOnSlot(MOTION_SLOT_ACTIVE);

    player.StopMoving();
}

void UpdateFollow(PlayerBot& bot, Player& player, Player& owner, TimePoint now)
{
    constexpr float teleportDistance = 200.0f;
    constexpr Seconds teleportDelay{30};

    Map& ownerMap = *owner.GetMap();
    if (player.GetPhaseMask() != owner.GetPhaseMask() &&
        (!player.IsInMap(&owner) ||
         (!PlayerBots::HasEncounterPhase(player) && !PlayerBots::HasEncounterPhase(owner))))
        player.SetPhaseMask(owner.GetPhaseMask(), true);

    if (player.GetMap() != &ownerMap)
    {
        bot.OutOfRangeSince.reset();
        StopBotMovement(player);
        Position const position = FindNearbyBotPosition(owner, FollowArrivalDistance).value_or(owner.GetPosition());
        player.TeleportTo(ownerMap, position);
        return;
    }

    // Harvest Soul may send only the summoner or only the bot to a different room on this map.
    if (PlayerBots::IsInFrostmourne(player) != PlayerBots::IsInFrostmourne(owner))
    {
        bot.OutOfRangeSince.reset();
        if (player.GetMotionMaster()->GetMotionSlotType(MOTION_SLOT_ACTIVE) == FOLLOW_MOTION_TYPE)
            StopBotMovement(player);

        return;
    }

    float const distance = player.GetExactDist(owner.GetPosition());
    if (distance <= teleportDistance)
        bot.OutOfRangeSince.reset();
    else if (!bot.OutOfRangeSince)
        bot.OutOfRangeSince = now;
    else if (now - *bot.OutOfRangeSince >= teleportDelay)
    {
        bot.OutOfRangeSince.reset();
        Position const position = FindNearbyBotPosition(owner, FollowArrivalDistance).value_or(owner.GetPosition());
        player.TeleportTo(ownerMap, position);
        return;
    }

    MotionMaster* motion = player.GetMotionMaster();
    bool const following = motion->GetMotionSlotType(MOTION_SLOT_ACTIVE) == FOLLOW_MOTION_TYPE;
    if (following)
    {
        if (!player.movespline->Finalized() || player.HasUnitState(UNIT_STATE_NOT_MOVE))
            return;

        if (distance <= FollowArrivalDistance)
        {
            bot.FollowTriggerDistance = frand(MinFollowTriggerDistance, MaxFollowTriggerDistance);
            StopBotMovement(player);
            return;
        }
    }
    else if (distance <= bot.FollowTriggerDistance)
        return;

    std::optional<Position> const destination = FindNearbyBotPosition(owner, FollowArrivalDistance);
    float const radius = destination ? owner.GetExactDist2d(*destination)
                                     : frand(MinBotOffsetDistance, FollowArrivalDistance);
    float const angle = destination ? owner.GetRelativeAngle(&*destination) : frand(0.0f, 2.0f * float(M_PI));
    // The follow generator adds the follower's combat reach to this offset.
    motion->MoveFollow(&owner, radius - player.GetCombatReach(), angle, MOTION_SLOT_ACTIVE, false);
}

void LeaveBotCombat(PlayerBot& bot, Player& player)
{
    bot.State = BotState::Follow;
    bot.OutOfRangeSince.reset();
    bot.NextModeCheck = {};
    bot.CombatState = {};
    StopBotMovement(player);
    PlayerBots::StopCombatPet(player);
    if (bot.Build->Class == CLASS_HUNTER)
        player.InterruptSpell(CURRENT_AUTOREPEAT_SPELL);

    player.AttackStop();
}

bool StopBotRest(PlayerBot& bot, Player& player)
{
    if (!bot.FoodSpell && !bot.DrinkSpell)
        return false;

    bot.FoodSpell = 0;
    bot.DrinkSpell = 0;
    if (player.IsAlive() && player.IsSitState())
        player.SetStandState(UNIT_STAND_STATE_STAND);

    return true;
}

bool UpdateBotRest(PlayerBot& bot, Player& player)
{
    constexpr float restThreshold = 90.0f;
    bool const usesMana = (player.getPowerType() == POWER_MANA || bot.Build->Class == CLASS_DRUID) &&
                         player.GetMaxPower(POWER_MANA) > 0;
    if (bot.FoodSpell || bot.DrinkSpell)
    {
        bool const eating = bot.FoodSpell && !player.IsFullHealth() && player.HasAura(bot.FoodSpell);
        bool const drinking = bot.DrinkSpell && usesMana && player.GetPowerPct(POWER_MANA) < 100.0f &&
                              player.HasAura(bot.DrinkSpell);
        if (!eating && !drinking)
            return StopBotRest(bot, player);
    }

    if (!bot.FoodSpell && player.GetHealthPct() < restThreshold)
    {
        if (uint32 const food = PlayerBots::GetRefreshmentSpell(player, false))
        {
            bot.FoodSpell = food;
            StopBotMovement(player);
            player.SetStandState(UNIT_STAND_STATE_SIT);
            player.CastSpell(&player, food, true);
            return true;
        }
    }

    if (!bot.DrinkSpell && usesMana && player.GetPowerPct(POWER_MANA) < restThreshold)
    {
        if (uint32 const drink = PlayerBots::GetRefreshmentSpell(player, true))
        {
            bot.DrinkSpell = drink;
            StopBotMovement(player);
            player.SetStandState(UNIT_STAND_STATE_SIT);
            player.CastSpell(&player, drink, true);
            return true;
        }
    }

    return bot.FoodSpell || bot.DrinkSpell;
}

bool UpdateBotMode(PlayerBot& bot, Player& player, TimePoint now, bool fighting)
{
    if (now < bot.NextModeCheck || player.IsNonMeleeSpellCast(false))
        return false;

    bot.NextModeCheck = now + Seconds{1};
    return PlayerBots::UpdateClassMode(player, *bot.Build, fighting);
}

void UpdateBotFollowing(PlayerBot& bot, Player& player, Player& owner, TimePoint now)
{
    bool const canAct = player.IsInMap(&owner) && player.InSamePhase(&owner) && !player.IsMounted() &&
                        !player.GetVehicle() && !player.IsInFlight() && !player.HasUnitState(UNIT_STATE_NOT_MOVE);
    if (canAct && !owner.IsInCombat() && PlayerBots::ResurrectNearbyParty(player))
        return;

    if (Spell const* cast = player.GetCurrentSpell(CURRENT_GENERIC_SPELL);
        cast && cast->GetSpellInfo()->HasEffect(SPELL_EFFECT_RESURRECT_NEW) && player.IsNonMeleeSpellCast(false))
        return;

    bool const druid = bot.Build->Class == CLASS_DRUID;
    if (druid && canAct && !bot.FoodSpell && !bot.DrinkSpell && UpdateBotMode(bot, player, now, false))
        return;

    bool const idle = canAct && !player.IsInCombat() && !owner.IsInCombat() && player.movespline->Finalized() &&
                      player.GetExactDist(owner.GetPosition()) <= bot.FollowTriggerDistance;
    if (!idle)
    {
        if (!StopBotRest(bot, player))
            UpdateFollow(bot, player, owner, now);

        return;
    }

    if (player.IsNonMeleeSpellCast(false))
        return;

    if (now >= bot.NextEquipmentCheck)
    {
        bot.NextEquipmentCheck = now + Seconds{10};
        for (uint8 slot = EQUIPMENT_SLOT_START; slot < EQUIPMENT_SLOT_END; ++slot)
        {
            Item const* item = player.GetItemByPos(INVENTORY_SLOT_BAG_0, slot);
            if (item && item->IsBroken())
            {
                player.DurabilityRepairAll(false, 1.0f, false);
                break;
            }
        }
    }

    if (!bot.FoodSpell && !bot.DrinkSpell)
    {
        if (!druid && UpdateBotMode(bot, player, now, false))
            return;

        if (now < bot.NextBuffCheck)
        {
            UpdateFollow(bot, player, owner, now);
            return;
        }

        bot.NextBuffCheck = now + Milliseconds{1500};
        if (bot.Build->Class == CLASS_SHAMAN)
            PlayerBots::RestockReincarnation(player);

        if ((bot.Build->Class == CLASS_HUNTER && PlayerBots::PrepareHunterPet(player, bot.HunterPetEntry)) ||
            PlayerBots::PrepareSoulstone(player) || PlayerBots::PrepareForCombat(player, *bot.Build) ||
            PlayerBots::BuffNearbyParty(player))
            return;
    }

    if (!UpdateBotRest(bot, player))
        UpdateFollow(bot, player, owner, now);
}

void UpdateBotState(PlayerBot& bot, Player& player, Player* owner, TimePoint now)
{
    if (player.duel && player.duel->State != DUEL_STATE_COMPLETED)
    {
        if (bot.State != BotState::Duel)
        {
            StopBotRest(bot, player);
            LeaveBotCombat(bot, player);
            player.InterruptNonMeleeSpells(false);
            bot.State = BotState::Duel;
        }

        if (player.duel && player.duel->State == DUEL_STATE_IN_PROGRESS && player.IsAlive() &&
            !player.IsBeingTeleported())
        {
            ObjectGuid const opponent = player.duel->Opponent->GetGUID();
            if (!UpdateBotMode(bot, player, now, true))
                PlayerBots::UpdateCombat(player, player, *bot.Build, opponent, bot.CombatState, now);
        }

        return;
    }

    if (bot.State == BotState::Duel)
        LeaveBotCombat(bot, player);

    if (owner && owner->IsBeingTeleportedFar())
    {
        StopBotRest(bot, player);
        return;
    }

    if (player.isDead() && !player.IsBeingTeleported())
    {
        if (player.isResurrectRequested())
        {
            player.ResurectUsingRequestData();
            return;
        }

        if (PlayerBots::TryBattleSelfResurrection(player))
            return;
    }

    if (owner && owner->GetGroup() && player.GetGroup() == owner->GetGroup() && player.GetMap() != owner->GetMap())
    {
        if (StopBotRest(bot, player))
            return;

        LeaveBotCombat(bot, player);
        UpdateFollow(bot, player, *owner, now);
        return;
    }

    if (!owner || !player.IsAlive())
    {
        if (!StopBotRest(bot, player))
            LeaveBotCombat(bot, player);

        return;
    }

    ObjectGuid target;
    if (player.IsInMap(owner) &&
        PlayerBots::UpdateEncounterVehicle(player, *owner, *bot.Build, bot.CombatState, now))
    {
        StopBotRest(bot, player);
        return;
    }

    bool const compatiblePhase = player.InSamePhase(owner) || PlayerBots::HasEncounterPhase(player) ||
        PlayerBots::HasEncounterPhase(*owner);
    if (player.IsInMap(owner) && compatiblePhase && !player.IsMounted() && !player.GetVehicle())
    {
        PlayerBots::BotEncounterDecision const encounter =
            PlayerBots::UpdateEncounter(player, *owner, *bot.Build, bot.CombatState, now);
        if (encounter.Pause)
        {
            StopBotRest(bot, player);
            if (encounter.StopCombat)
            {
                MotionMaster* motion = player.GetMotionMaster();
                MovementGeneratorType const active = motion->GetMotionSlotType(MOTION_SLOT_ACTIVE);
                if (active == CHASE_MOTION_TYPE || active == FOLLOW_MOTION_TYPE)
                    StopBotMovement(player);

                player.InterruptNonMeleeSpells(false);
                PlayerBots::StopCombatPet(player);
                player.AttackStop();
            }
            return;
        }

        target = encounter.Target ? encounter.Target : PlayerBots::SelectCombatTarget(player, *owner, *bot.Build);
        if (!bot.FoodSpell && !bot.DrinkSpell && PlayerBots::ResurrectNearbyParty(player, true,
            bot.Build->Role == BotRole::Healer && HealerBattleResurrection.load(std::memory_order_relaxed)))
            return;
    }

    if (!target)
    {
        if (bot.State == BotState::Combat)
            LeaveBotCombat(bot, player);
        else
            UpdateBotFollowing(bot, player, *owner, now);

        return;
    }

    if (StopBotRest(bot, player))
        return;

    if (bot.State != BotState::Combat)
    {
        bot.NextModeCheck = {};
        StopBotMovement(player);
        if (Spell const* cast = player.GetCurrentSpell(CURRENT_GENERIC_SPELL);
            cast && cast->GetSpellInfo()->HasEffect(SPELL_EFFECT_RESURRECT_NEW))
            player.InterruptSpell(CURRENT_GENERIC_SPELL);
    }

    bot.State = BotState::Combat;
    bot.OutOfRangeSince.reset();
    if (bot.Build->Role == BotRole::Healer && HealerLayOnHands.load(std::memory_order_relaxed) &&
        PlayerBots::TryHealerLayOnHands(player, *owner))
        return;

    if (UpdateBotMode(bot, player, now, true))
        return;

    if (bot.Build->Class == CLASS_HUNTER && now >= bot.NextPetCheck)
    {
        bot.NextPetCheck = now + Seconds{1};
        if (PlayerBots::PrepareHunterPet(player, bot.HunterPetEntry))
            return;
    }

    PlayerBots::UpdateCombat(player, *owner, *bot.Build, target, bot.CombatState, now);
}

void QueueBotLogout(std::unique_ptr<WorldSession> session)
{
    {
        std::unique_lock lock(RegisteredBotSessionsMutex);
        RegisteredBotSessions.erase(session.get());
    }
    PendingLogout.push_back(std::move(session));
}

void QueueOwnerLogout(ObjectGuid owner)
{
    auto party = BotsByOwner.extract(owner);
    if (party.empty())
        return;

    for (PlayerBot& bot : party.mapped().Members)
        QueueBotLogout(std::move(bot.Session));
}

void LogOutPendingBots()
{
    while (!PendingLogout.empty())
    {
        auto session = std::move(PendingLogout.back());
        PendingLogout.pop_back();
        session->LogoutPlayer(false);
    }
}

void TrackDungeonGroup(PartyBots& party, Group const& group, Player const* owner = nullptr)
{
    auto premade = LfgPremades.find(party.PremadeGuid);
    if (premade == LfgPremades.end())
        return;

    party.GroupGuid = group.GetGUID();
    LfgPremade& snapshot = premade->second;
    snapshot.DungeonGroup = group.GetGUID();
    if (uint32 map = sLFGMgr->GetDungeonMapId(group.GetGUID()); map && map != snapshot.DungeonMap)
    {
        snapshot.DungeonMap = map;
        snapshot.DungeonInstance = 0;
    }

    if (owner && owner->GetMapId() == snapshot.DungeonMap && owner->GetMap()->IsDungeon())
        snapshot.DungeonInstance = owner->GetInstanceId();
}

bool ReadyToRestore(Player& player, LfgPremade const& premade)
{
    if (player.IsBeingTeleportedFar())
        return false;

    if (premade.DungeonMap && player.GetMapId() == premade.DungeonMap && player.GetMap()->IsDungeon() &&
        (!premade.DungeonInstance || player.GetInstanceId() == premade.DungeonInstance))
    {
        if (player.GetGroup() && player.GetGroup()->GetGUID() == premade.DungeonGroup)
            return false;

        player.TeleportToEntryPoint();
        return false;
    }

    return true;
}

void RestoreLfgPremades()
{
    // Group teardown hooks only mark members. Recreate or rejoin parties after the LFG operation has finished.
    for (auto& [ownerGuid, party] : BotsByOwner)
    {
        Player* owner = ObjectAccessor::FindPlayer(ownerGuid);
        if (!owner || !party.PremadeGuid)
            continue;

        auto entry = LfgPremades.find(party.PremadeGuid);
        if (entry == LfgPremades.end())
            continue;

        LfgPremade& premade = entry->second;
        Group* current = owner->GetGroup();
        if (current && current->isLFGGroup() && !party.ReturningFromLfg)
        {
            TrackDungeonGroup(party, *current, owner);
            continue;
        }

        if (!party.ReturningFromLfg || !ReadyToRestore(*owner, premade))
            continue;

        Group* restored = sGroupMgr->GetGroupByGUID(premade.RestoredGroup.GetCounter());
        if ((current && current != restored) || (restored && restored->isLFGGroup()))
            continue;

        if (!restored)
        {
            restored = new Group();
            if (!restored->Create(owner))
            {
                delete restored;
                continue;
            }

            sGroupMgr->AddGroup(restored);
            premade.RestoredGroup = restored->GetGUID();
            if (premade.Raid)
                restored->ConvertToRaid();

            restored->SetDungeonDifficulty(premade.DungeonDifficulty);
            restored->SetLootMethod(premade.Loot);
            restored->SetLootThreshold(premade.LootThreshold);
        }
        else if (!current && !restored->AddMember(owner))
            continue;

        bool allRestored = true;
        for (PlayerBot& bot : party.Members)
        {
            Player* player = bot.Session->GetPlayer();
            if (!player || player->GetGroup() == restored)
                continue;

            if (Group* group = player->GetGroup(); group && group->GetGUID() == premade.DungeonGroup)
            {
                ObjectGuid const guid = player->GetGUID();
                player->RemoveFromGroup();
                player = ObjectAccessor::FindPlayer(guid);
                if (!player)
                    continue;
            }

            if (player->GetGroup() || !restored->AddMember(player, GetLfgRole(bot.Build->Role)))
                allRestored = false;
        }

        if (allRestored)
        {
            party.GroupGuid = restored->GetGUID();
            party.PremadeGuid.Clear();
            party.ReturningFromLfg = false;
        }
    }

    for (auto it = LfgPremades.begin(); it != LfgPremades.end();)
    {
        LfgPremade& premade = it->second;
        Group* restored = sGroupMgr->GetGroupByGUID(premade.RestoredGroup.GetCounter());
        if (restored && !restored->isLFGGroup())
        {
            std::erase_if(premade.PendingPlayers, [&](ObjectGuid guid)
            {
                Player* player = ObjectAccessor::FindPlayer(guid);
                if (!player)
                    return !sGroupMgr->GetGroupByGUID(premade.DungeonGroup.GetCounter());

                Group* group = player->GetGroup();
                if (group)
                    return group->GetGUID() != premade.DungeonGroup;

                return ReadyToRestore(*player, premade) && !restored->IsFull() && restored->AddMember(player);
            });
            if (premade.Leader && restored->IsMember(premade.Leader))
            {
                if (!restored->IsLeader(premade.Leader))
                    restored->ChangeLeader(premade.Leader);

                premade.Leader.Clear();
            }
        }

        bool const hasPendingBots = std::ranges::any_of(BotsByOwner, [&](auto const& owned)
        {
            return owned.second.PremadeGuid == it->first;
        });
        if (!hasPendingBots && (!restored || restored->isLFGGroup() || premade.PendingPlayers.empty()))
            it = LfgPremades.erase(it);
        else
            ++it;
    }
}

class PlayerBotsOwnerEvents final : public PlayerScript
{
public:
    PlayerBotsOwnerEvents() : PlayerScript("PlayerBotsOwnerEvents",
        { PLAYERHOOK_ON_BEFORE_LOGOUT, PLAYERHOOK_CAN_JOIN_LFG,
          PLAYERHOOK_ON_DUEL_REQUEST, PLAYERHOOK_ON_DUEL_END }) { }

    void OnPlayerDuelRequest(Player* target, Player*) override
    {
        if (!IsRegisteredBot(*target))
            return;

        WorldPacket response(CMSG_DUEL_ACCEPTED, 8);
        response << target->GetGuidValue(PLAYER_DUEL_ARBITER);
        target->GetSession()->HandleDuelAcceptedOpcode(response);
    }

    void OnPlayerDuelEnd(Player* winner, Player* loser, DuelCompleteType) override
    {
        for (Player* player : { winner, loser })
            if (IsRegisteredBot(*player) && player->GetUInt32Value(PLAYER_DUEL_TEAM))
            {
                StopBotMovement(*player);
                player->InterruptNonMeleeSpells(true);
                PlayerBots::StopCombatPet(*player);
                player->AttackStop();
            }
    }

    void OnPlayerBeforeLogout(Player* player) override
    {
        QueueOwnerLogout(player->GetGUID());
    }

    bool OnPlayerCanJoinLfg(Player* player, uint8, std::set<uint32>& dungeons, std::string const&) override
    {
        Group* group = player->GetGroup();
        if (!group || !std::ranges::any_of(group->GetMemberSlots(), &Group::MemberSlot::Transient))
            return true;

        for (uint32 dungeonId : dungeons)
        {
            lfg::LFGDungeonData const* dungeon = sLFGMgr->GetLFGDungeon(dungeonId);
            if (dungeon && dungeon->type == lfg::LFG_TYPE_RAID)
            {
                ChatHandler(player->GetSession()).SendSysMessage("PlayerBots: bots cannot queue for the Raid Browser.");
                return false;
            }
        }

        if (!group->isLFGGroup() && sLFGMgr->GetState(group->GetGUID()) != lfg::LFG_STATE_PROPOSAL)
        {
            ObjectGuid const groupGuid = group->GetGUID();
            LfgPremade premade;
            premade.Leader = group->GetLeaderGUID();
            premade.DungeonDifficulty = group->GetDungeonDifficulty();
            premade.Loot = group->GetLootMethod();
            premade.LootThreshold = group->GetLootThreshold();
            premade.Raid = group->isRaidGroup();
            for (Group::MemberSlot const& member : group->GetMemberSlots())
                if (!member.Transient)
                    premade.PendingPlayers.push_back(member.guid);

            LfgPremades[groupGuid] = std::move(premade);
            for (auto& [guid, party] : BotsByOwner)
                if (party.GroupGuid == groupGuid)
                    party.PremadeGuid = groupGuid;
        }

        return true;
    }
};

class PlayerBotsGroupEvents final : public GroupScript
{
public:
    PlayerBotsGroupEvents() : GroupScript("PlayerBotsGroupEvents",
        { GROUPHOOK_ON_ADD_MEMBER, GROUPHOOK_ON_REMOVE_MEMBER, GROUPHOOK_ON_DISBAND }) { }

    void OnAddMember(Group* group, ObjectGuid guid) override
    {
        if (group->isLFGGroup())
            if (auto party = BotsByOwner.find(guid); party != BotsByOwner.end())
                TrackDungeonGroup(party->second, *group);
    }

    void OnRemoveMember(Group* group, ObjectGuid guid, RemoveMethod method, ObjectGuid, char const*) override
    {
        for (auto party = BotsByOwner.begin(); party != BotsByOwner.end(); ++party)
        {
            if (party->second.GroupGuid != group->GetGUID())
                continue;

            if (party->second.PremadeGuid && !group->isLFGGroup() && method == GROUP_REMOVEMETHOD_DEFAULT &&
                sLFGMgr->GetState(guid) == lfg::LFG_STATE_DUNGEON)
                continue;

            if (party->first == guid)
            {
                if (group->isLFGGroup() && party->second.PremadeGuid)
                {
                    TrackDungeonGroup(party->second, *group, ObjectAccessor::FindPlayer(guid));
                    party->second.ReturningFromLfg = true;
                    return;
                }

                QueueOwnerLogout(guid);
                return;
            }

            auto& members = party->second.Members;
            auto removed = std::ranges::find_if(members, [guid](PlayerBot const& bot)
            {
                Player const* player = bot.Session->GetPlayer();
                return player && player->GetGUID() == guid;
            });
            if (removed == members.end())
                continue;

            if (party->second.ReturningFromLfg)
                return;

            QueueBotLogout(std::move(removed->Session));
            members.erase(removed);
            if (members.empty())
                BotsByOwner.erase(party);

            return;
        }
    }

    void OnDisband(Group* group) override
    {
        for (auto it = BotsByOwner.begin(); it != BotsByOwner.end();)
        {
            auto current = it++;
            PartyBots& party = current->second;
            if (party.GroupGuid != group->GetGUID())
                continue;

            if (party.PremadeGuid)
            {
                if (group->isLFGGroup())
                {
                    TrackDungeonGroup(party, *group, ObjectAccessor::FindPlayer(current->first));
                    party.ReturningFromLfg = true;
                    continue;
                }

                if (sLFGMgr->GetState(current->first) == lfg::LFG_STATE_DUNGEON)
                    continue;
            }

            QueueOwnerLogout(current->first);
        }
    }
};

constexpr uint32 MaxBotDamageLevel = 80;

constexpr float DefaultBotDamageMultiplier(uint32 level)
{
    return level == MaxBotDamageLevel ? 1.5f : 1.0f;
}

struct BotDamageSettings
{
    BotDamageSettings()
    {
        for (uint32 level = 1; level <= MaxBotDamageLevel; ++level)
            Multipliers[level - 1].store(DefaultBotDamageMultiplier(level), std::memory_order_relaxed);
    }

    std::array<std::atomic<float>, MaxBotDamageLevel> Multipliers{};
};

BotDamageSettings BotDamageScale;

constexpr float DefaultHealerManaCostMultiplier = 0.5f;
std::atomic<float> HealerManaCostMultiplier{DefaultHealerManaCostMultiplier};

float ReadBotMultiplier(std::string const& key, float fallback, float minimum)
{
    std::string const raw = sConfigMgr->GetOption<std::string>(key, {}, false);
    if (raw.empty())
        return fallback;

    auto const value = Acore::StringTo<float>(raw);
    if (value && std::isfinite(*value) && *value >= minimum && *value <= 10.0f)
        return *value;

    LOG_ERROR("module.playerbots", "{} must be between {} and 10. Using {}.", key, minimum, fallback);
    return fallback;
}

class PlayerBotsCombatModifiers final : public UnitScript
{
public:
    PlayerBotsCombatModifiers() : UnitScript("PlayerBotsCombatModifiers", true,
        { UNITHOOK_MODIFY_MELEE_DAMAGE, UNITHOOK_MODIFY_SPELL_DAMAGE_TAKEN,
          UNITHOOK_MODIFY_PERIODIC_DAMAGE_AURAS_TICK, UNITHOOK_MODIFY_SPELL_MANA_COST,
          UNITHOOK_MODIFY_GENERATED_THREAT }) { }

    void ModifyGeneratedThreat(Unit const& owner, Unit const& source, float& amount) override
    {
        float const multiplier = TankThreatMultiplier.load(std::memory_order_relaxed);
        Player const* player = source.ToPlayer();
        if (multiplier != 1.0f && player && owner.IsCreature() && !owner.IsControlledByPlayer() &&
            RegisteredBotRole(*player) == BotRole::Tank)
            amount *= multiplier;
    }

    void ModifySpellManaCost(Player const& caster, SpellInfo const&, int32& cost) override
    {
        float const multiplier = HealerManaCostMultiplier.load(std::memory_order_relaxed);
        if (multiplier == 1.0f || RegisteredBotRole(caster) != BotRole::Healer)
            return;

        double const scaled = std::round(cost * double(multiplier));
        cost = static_cast<int32>(std::min(scaled, double(std::numeric_limits<int32>::max())));
    }

    void ModifyMeleeDamage(Unit* target, Unit* attacker, uint32& damage) override
    {
        ReduceChampionFocusDamage(target, attacker, damage);
        ScaleDamage(target, attacker, damage);
    }

    void ModifySpellDamageTaken(Unit* target, Unit* attacker, int32& damage, SpellInfo const* spell) override
    {
        if (damage > 0 && ReduceJormungarDamage(target, spell))
            damage /= 10;
        ReduceChampionFocusDamage(target, attacker, damage);
        ScaleDamage(target, attacker, damage);
    }

    void ModifyPeriodicDamageAurasTick(Unit* target, Unit* attacker, uint32& damage, SpellInfo const* spell) override
    {
        // The core also calls this hook for periodic healing.
        if (spell && !spell->IsPositive() && !spell->HasAura(SPELL_AURA_PERIODIC_DAMAGE_PERCENT))
        {
            if (ReduceJormungarDamage(target, spell))
                damage /= 10;
            ReduceChampionFocusDamage(target, attacker, damage);
            ScaleDamage(target, attacker, damage);
        }
    }

private:
    template <typename Damage>
    static void ReduceChampionFocusDamage(Unit const* target, Unit const* attacker, Damage& damage)
    {
        uint32 const percent = ChampionFocusReduction.load(std::memory_order_relaxed);
        if (!percent || damage <= 0 || !target || !attacker || target->GetMapId() != MAP_TRIAL_OF_THE_CRUSADER)
            return;

        Player const* bot = target->ToPlayer();
        if (bot && RegisteredBotRole(*bot) == BotRole::Dps && PlayerBots::IsHeroicChampionFocus(*bot, *attacker))
            damage = static_cast<Damage>(uint64(damage) * (100 - percent) / 100);
    }

    static bool ReduceJormungarDamage(Unit const* target, SpellInfo const* spell)
    {
        if (!spell || !target || !target->IsPlayer() || target->GetMapId() != 649 ||
            !JormungarDamageReduction.load(std::memory_order_relaxed))
            return false;

        uint32 const id = spell->Id;
        bool const jormungarDamage = id == 66823 || id == 66869 || id == 66870 || id == 66881 || id == 66882 ||
            (id >= 67618 && id <= 67623) || (id >= 67638 && id <= 67643);
        return jormungarDamage && IsRegisteredBot(*target->ToPlayer());
    }

    template <typename Damage>
    static void ScaleDamage(Unit const* target, Unit const* attacker, Damage& damage)
    {
        if (damage <= 0 || !attacker || !target || !target->IsCreature() || !attacker->IsInWorld())
            return;

        // Identify player attacks directly. Only a creature's actual owner can qualify it for scaling.
        Player const* bot = attacker->ToPlayer();
        if (!bot && attacker->IsCreature() && !attacker->GetCharmerGUID())
            if (Unit const* owner = attacker->GetOwner())
                bot = owner->ToPlayer();

        if (!bot || !IsRegisteredBot(*bot) || attacker->GetMap()->IsBattlegroundOrArena() ||
            target->GetAffectingPlayer() || !attacker->IsValidAttackTarget(target))
            return;

        uint32 const level = std::clamp<uint32>(bot->GetLevel(), 1, MaxBotDamageLevel);
        float const multiplier = BotDamageScale.Multipliers[level - 1].load(std::memory_order_relaxed);
        if (multiplier == 1.0f)
            return;

        double const scaled = std::round(damage * double(multiplier));
        // Leave room for later critical-hit and damage calculations in the core.
        if (scaled <= std::numeric_limits<Damage>::max() / 4)
            damage = static_cast<Damage>(scaled);
    }
};

class PlayerBotsHealerCooldowns final : public AllSpellScript
{
public:
    PlayerBotsHealerCooldowns() : AllSpellScript("PlayerBotsHealerCooldowns", { ALLSPELLHOOK_ON_CAST }) { }

    void OnSpellCast(Spell*, Unit* caster, SpellInfo const* spell, bool) override
    {
        if (!caster || !caster->IsPlayer())
            return;
        uint32 const first = sSpellMgr->GetFirstSpellInChain(spell->Id);
        if ((first != PlayerBots::Rebirth || !HealerBattleResurrection.load(std::memory_order_relaxed)) &&
            (first != PlayerBots::LayOnHands || !HealerLayOnHands.load(std::memory_order_relaxed)))
            return;
        Player* player = caster->ToPlayer();
        if (RegisteredBotRole(*player) == BotRole::Healer)
        {
            player->AddSpellCooldown(spell->Id, 0, 120000);
            if (spell->Id != first)
                player->AddSpellCooldown(first, 0, 120000);
        }
    }
};

class PlayerBotsWorldEvents final : public WorldScript
{
public:
    PlayerBotsWorldEvents() : WorldScript("PlayerBotsWorldEvents",
        { WORLDHOOK_ON_AFTER_CONFIG_LOAD, WORLDHOOK_ON_UPDATE, WORLDHOOK_ON_SHUTDOWN }) { }

    void OnAfterConfigLoad(bool) override
    {
        HealerBattleResurrection.store(sConfigMgr->GetOption<bool>("PlayerBots.Cheats.HealerBattleResurrection", true),
            std::memory_order_relaxed);
        HealerLayOnHands.store(sConfigMgr->GetOption<bool>("PlayerBots.Cheats.HealerLayOnHands", true),
            std::memory_order_relaxed);
        TankThreatMultiplier.store(ReadBotMultiplier("PlayerBots.Cheats.TankThreatMultiplier",
            DefaultTankThreatMultiplier, 1.0f), std::memory_order_relaxed);
        JormungarDamageReduction.store(sConfigMgr->GetOption<bool>("PlayerBots.Cheats.JormungarDamageReduction", true),
            std::memory_order_relaxed);
        uint32 const focusReduction = sConfigMgr->GetOption<uint32>("PlayerBots.Cheats.ChampionFocusReductionPercent",
            DefaultChampionFocusReduction);
        ChampionFocusReduction.store(focusReduction <= 100 ? focusReduction : DefaultChampionFocusReduction,
            std::memory_order_relaxed);
        for (uint32 level = 1; level <= MaxBotDamageLevel; ++level)
        {
            std::string const key = "PlayerBots.DamageMultiplier.Level." + std::to_string(level);
            float const multiplier = ReadBotMultiplier(key, DefaultBotDamageMultiplier(level), 1.0f);
            BotDamageScale.Multipliers[level - 1].store(multiplier, std::memory_order_relaxed);
        }

        HealerManaCostMultiplier.store(ReadBotMultiplier("PlayerBots.Healer.ManaCostMultiplier",
            DefaultHealerManaCostMultiplier, 0.0f), std::memory_order_relaxed);
    }

    // Group hooks can run while the group is unlinking members or being deleted.
    void OnUpdate(uint32) override
    {
        LogOutPendingBots();
        TimePoint const now = GameTime::Now();
        if ((BotsByOwner.empty() && LfgPremades.empty()) || (now < _nextBotUpdate && now < _nextBotMaintenance))
            return;

        if (now >= _nextBotUpdate)
            _nextBotUpdate = now + Milliseconds{100};

        bool const maintenance = now >= _nextBotMaintenance;
        if (maintenance)
        {
            _nextBotMaintenance = now + Milliseconds{250};
            if (!LfgPremades.empty())
                RestoreLfgPremades();
        }

        // Level changes from map updates are applied here, where all of the owner's bots can be updated safely.
        // Keep GUIDs across actions because level or combat hooks can remove a bot from the group.
        struct BotUpdate
        {
            ObjectGuid OwnerGuid;
            ObjectGuid BotGuid;
            std::optional<uint8> InitLevel;
        };
        std::vector<BotUpdate> updates;
        for (auto const& [ownerGuid, party] : BotsByOwner)
        {
            if (party.ReturningFromLfg)
                continue;

            Player const* owner = ObjectAccessor::FindPlayer(ownerGuid);
            for (PlayerBot const& bot : party.Members)
            {
                if (!maintenance && bot.State == BotState::Follow)
                    continue;

                Player const* player = bot.Session->GetPlayer();
                if (!player || !player->IsInWorld())
                    continue;

                std::optional<uint8> initLevel;
                if (maintenance && !player->duel && owner && player->IsAlive() &&
                    player->GetLevel() != owner->GetLevel())
                    initLevel = owner->GetLevel();

                updates.push_back({ ownerGuid, player->GetGUID(), initLevel });
            }
        }

        for (BotUpdate const& update : updates)
        {
            PlayerBot* bot = FindOwnedBot(update.OwnerGuid, update.BotGuid);
            if (!bot)
                continue;

            if (update.InitLevel)
            {
                if (Player* player = ObjectAccessor::FindPlayer(update.BotGuid))
                    InitBot(*player, *update.InitLevel, *bot->Build);

                bot = FindOwnedBot(update.OwnerGuid, update.BotGuid);
                if (!bot)
                    continue;
            }

            if (Player* player = ObjectAccessor::FindPlayer(update.BotGuid))
            {
                if (maintenance)
                    RestockBotRanged(*player, *bot->Build);

                bot = FindOwnedBot(update.OwnerGuid, update.BotGuid);
                if (bot)
                    if (Player* activePlayer = ObjectAccessor::FindPlayer(update.BotGuid))
                        UpdateBotState(*bot, *activePlayer, ObjectAccessor::FindPlayer(update.OwnerGuid), now);
            }
        }
    }

    void OnShutdown() override
    {
        while (!BotsByOwner.empty())
            QueueOwnerLogout(BotsByOwner.begin()->first);

        LogOutPendingBots();
    }

private:
    TimePoint _nextBotUpdate{};
    TimePoint _nextBotMaintenance{};
};

class PlayerBotsCommands final : public CommandScript
{
public:
    PlayerBotsCommands() : CommandScript("PlayerBotsCommands") { }

    ChatCommandTable GetCommands() const override
    {
        static ChatCommandTable const addCommands =
        {
            { "class", HandleAddClass, SEC_PLAYER, Console::No },
            { "role", HandleAddRole, SEC_PLAYER, Console::No }
        };

        static ChatCommandTable const roleCommands =
        {
            { "set", HandleRoleSet, SEC_PLAYER, Console::No }
        };

        static ChatCommandTable const playerBotsCommands =
        {
            { "add", addCommands },
            { "init", HandleInit, SEC_PLAYER, Console::No },
            { "role", roleCommands }
        };

        return { { "pb", playerBotsCommands } };
    }

private:
    static std::string_view TrimArgument(std::string_view argument)
    {
        constexpr std::string_view whitespace = " \t\r\n";
        std::size_t const first = argument.find_first_not_of(whitespace);
        if (first == std::string_view::npos)
            return {};

        return argument.substr(first, argument.find_last_not_of(whitespace) - first + 1);
    }

    static std::optional<BotRole> ParseRole(std::string_view argument)
    {
        if (argument == "dps")
            return BotRole::Dps;

        if (argument == "tank")
            return BotRole::Tank;

        if (argument == "healer")
            return BotRole::Healer;

        return std::nullopt;
    }

    static bool HandleAddRole(ChatHandler* handler, Tail args)
    {
        std::optional<BotRole> const role = ParseRole(TrimArgument(args));
        if (!role)
        {
            handler->SendErrorMessage("PlayerBots: usage: .pb add role <tank/healer/dps>");
            return false;
        }

        return AddBot(*handler, nullptr, *role);
    }

    static bool HandleRoleSet(ChatHandler* handler, Tail args)
    {
        std::string_view const requestedRole = TrimArgument(args);
        std::optional<BotRole> const role = ParseRole(requestedRole);
        if (!role)
        {
            handler->SendErrorMessage("PlayerBots: usage: .pb role set <dps/tank/healer>");
            return false;
        }

        Player* owner = handler->GetPlayer();
        if (!owner)
            return false;

        ObjectGuid const ownerGuid = owner->GetGUID();
        ObjectGuid const botGuid = owner->GetTarget();
        PlayerBot* bot = FindOwnedBot(ownerGuid, botGuid);
        Player* player = bot ? ObjectAccessor::FindPlayer(botGuid) : nullptr;
        if (!player)
        {
            handler->SendErrorMessage("PlayerBots: invalid target. Select one of your bots.");
            return false;
        }

        if (Group* group = player->GetGroup(); group && sLFGMgr->GetState(group->GetGUID()) != lfg::LFG_STATE_NONE)
        {
            handler->SendErrorMessage("PlayerBots: leave Dungeon Finder before changing a bot's role.");
            return false;
        }

        BotTalentBuild const* build = SelectRandomBuild(bot->Build->Class, *role);
        if (!build)
        {
            handler->SendErrorMessage("PlayerBots: {} cannot take the {} role.", player->GetName(), requestedRole);
            return false;
        }

        std::string const name = GenerateBotName(*build);
        if (name.empty() || !InitBot(*player, owner->GetLevel(), *build))
        {
            handler->SendErrorMessage("PlayerBots: could not initialize the bot for the requested role.");
            return false;
        }

        bot = FindOwnedBot(ownerGuid, botGuid);
        player = bot ? ObjectAccessor::FindPlayer(botGuid) : nullptr;
        if (!player)
        {
            handler->SendErrorMessage("PlayerBots: the bot is no longer available.");
            return false;
        }

        bot->Build = build;
        {
            std::unique_lock lock(RegisteredBotSessionsMutex);
            if (auto it = RegisteredBotSessions.find(bot->Session.get()); it != RegisteredBotSessions.end())
                it->second = build->Role;
        }
        RenameBot(*player, name);
        if (Group* group = player->GetGroup())
            group->SetLfgRoles(botGuid, GetLfgRole(*role));

        handler->PSendSysMessage("PlayerBots: {} is now {} ({}).", name, requestedRole, build->Name);
        return true;
    }

    static bool HandleInit(ChatHandler* handler)
    {
        Player* owner = handler->GetPlayer();
        if (!owner)
            return false;

        ObjectGuid const selected = owner->GetTarget();
        ObjectGuid const ownerGuid = owner->GetGUID();
        auto party = BotsByOwner.find(ownerGuid);
        std::vector<ObjectGuid> targets;
        if (party != BotsByOwner.end())
        {
            for (PlayerBot const& bot : party->second.Members)
            {
                Player const* player = bot.Session->GetPlayer();
                if (player && (!selected || player->GetGUID() == selected))
                    targets.push_back(player->GetGUID());
            }
        }

        if (targets.empty())
        {
            handler->SendErrorMessage(selected ? "PlayerBots: invalid target. Select one of your bots."
                                               : "PlayerBots: you have no summoned bots.");
            return false;
        }

        uint8 const level = owner->GetLevel();
        std::size_t initialized = 0;
        for (ObjectGuid guid : targets)
        {
            PlayerBot const* bot = FindOwnedBot(ownerGuid, guid);
            Player* player = ObjectAccessor::FindPlayer(guid);
            if (bot && player && InitBot(*player, level, *bot->Build))
                ++initialized;
        }

        if (initialized != targets.size())
        {
            handler->SendErrorMessage("PlayerBots: initialized {} of {} bots at level {}.",
                initialized, targets.size(), uint32(level));
            return false;
        }

        handler->PSendSysMessage("PlayerBots: initialized {} bot(s) at level {}.", initialized, uint32(level));
        return true;
    }

    static bool HandleAddClass(ChatHandler* handler, Tail args)
    {
        std::string_view const requestedClass = TrimArgument(args);
        if (requestedClass.empty())
        {
            handler->SendErrorMessage("Usage: .pb add class <class>");
            return false;
        }

        for (ClassName const& className : ClassNames)
        {
            if (requestedClass == className.SimplifiedChinese || requestedClass == className.TraditionalChinese ||
                std::ranges::equal(requestedClass, className.English, [](unsigned char left, unsigned char right)
                {
                    return std::tolower(left) == std::tolower(right);
                }))
            {
                return AddBot(*handler, &className, BotRole::Dps);
            }
        }

        handler->SendErrorMessage("PlayerBots: unknown class. Usage: .pb add class <class>");
        return false;
    }
};
}

bool PlayerBots::IsManagedBot(Player const& player)
{
    return IsRegisteredBot(player);
}

void Addmod_playerbotsScripts()
{
    new PlayerBotsCommands();
    new PlayerBotsOwnerEvents();
    new PlayerBotsGroupEvents();
    new PlayerBotsCombatModifiers();
    new PlayerBotsHealerCooldowns();
    new PlayerBotsWorldEvents();
}
