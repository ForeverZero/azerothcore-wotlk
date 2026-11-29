"""Generate PlayerBotEquipment.h from the checked-in world data and WotLK 3.3.5a DBCs."""

import argparse
from collections import Counter
from pathlib import Path
import re
import struct


LEVELS = (1, *range(5, 81, 5))
CLASSES = {
    "WARRIOR": 1, "PALADIN": 2, "HUNTER": 3, "ROGUE": 4, "PRIEST": 5,
    "DEATH_KNIGHT": 6, "SHAMAN": 7, "MAGE": 8, "WARLOCK": 9, "DRUID": 11,
}
PLAYABLE_RACES = 0x6FF
WEAPON_SKILLS = {0: 44, 1: 172, 2: 45, 3: 46, 4: 54, 5: 160, 6: 229, 7: 43, 8: 55,
                 10: 136, 13: 473, 15: 173, 16: 176, 18: 226, 19: 228}
# Values are InventoryType IDs, in EquipmentSlots order.
SLOT_TYPES = [(1,), (2,), (3,), (4,), (5, 20), (6,), (7,), (8,), (9,), (10,), (11,), (11,),
              (12,), (12,), (16,), (13, 17, 21), (13, 14, 22, 23), (15, 25, 26, 28), (19,)]
RELIC_CLASS = {7: "PALADIN", 8: "DRUID", 9: "SHAMAN", 10: "DEATH_KNIGHT"}
TITAN_GRIP_WEAPONS = {1, 5, 8}  # Two-handed axes, maces and swords.

# Relative PvE values for 3.3.5a item stats, tuned for leveling. Weapon damage and armor are scored separately.
PHYSICAL = {3: 1, 4: 1.8, 7: .35, 16: 1.4, 19: 1.2, 28: 1.1, 31: 1.4, 32: 1.2,
            36: 1.1, 37: 1.4, 38: .8, 44: 1}
AGILITY = {**PHYSICAL, 3: 1.9, 4: .75}
HUNTER = {**AGILITY, 4: .05, 5: .55, 16: 0, 19: 0, 28: 0, 37: 0,
          17: 1.4, 20: 1.2, 29: 1.1, 39: .8}
CASTER = {5: 1, 6: .55, 7: .35, 18: 1.55, 21: 1, 30: .95, 31: 1.55, 32: 1,
          36: .95, 42: 1.6, 43: .6, 45: 1.6}
HEALER = {**CASTER, 5: 1.35, 6: 1.2, 18: 0, 31: 0, 41: 1.4, 42: 0, 43: 1.45, 45: 1.4}
TANK = {**PHYSICAL, 3: .9, 4: .85, 7: 2.2, 12: 2, 13: 1.6, 14: 1.5, 15: 1.15,
        38: .4, 44: .25, 48: 1}
BEAR = {**TANK, 3: 1.9, 12: .65, 14: 0, 15: 0, 48: 0}
CASTER_TREES = {"bal", "ele", "shad", "arc", "fire", "frst", "aff", "demo", "dest"}
# Level 80 spell hit rating for 17% against a level 83 target, before talents and raid debuffs.
BOSS_SPELL_HIT_RATING = 446
SQL_FIELD = re.compile(r"'(?:[^'\\]|\\.)*'|[^,]+")


def columns(path):
    with path.open(encoding="utf-8") as stream:
        return [match[1].lower() for line in stream if (match := re.match(r"\s+\x60([^\x60]+)\x60 ", line))]


def rows(path):
    with path.open(encoding="utf-8") as stream:
        for line in stream:
            if line.startswith("("):
                yield SQL_FIELD.findall(line.rstrip().removesuffix(",").removesuffix(";")[1:-1])


def dbc_rows(path):
    with path.open("rb") as stream:
        magic, count, fields, record_size, _ = struct.unpack("<4s4I", stream.read(20))
        if magic != b"WDBC" or record_size != fields * 4:
            raise ValueError(f"Invalid DBC layout: {path}")
        return list(struct.iter_unpack(f"<{fields}i", stream.read(count * record_size)))


def obtainable_items(world, spells):
    items = {int(row[2]): 0 for row in rows(world / "npc_vendor.sql") if int(row[5]) == 0}
    for table in ("creature", "gameobject", "item", "reference", "fishing", "pickpocketing", "mail"):
        items.update({int(row[1]): 0 for row in rows(world / f"{table}_loot_template.sql") if row[2] == "0"})
    for spell in spells:
        items.update({spell[107 + offset]: 0 for offset in range(3) if spell[71 + offset] == 24})
    quests = world / "quest_template.sql"
    quest_ids = {row[1] for source in ("creature", "gameobject") for relation in ("starter", "ender")
                 for row in rows(world / f"{source}_quest{relation}.sql")}
    level_column = columns(quests).index("minlevel")
    reward_columns = [index for index, name in enumerate(columns(quests))
                      if re.fullmatch(r"reward(item[1-4]|choiceitemid[1-6])", name)]
    for row in rows(quests):
        level = int(row[level_column])
        # The new tiers must not pull rewards from retired quests, such as the original Naxxramas quests.
        if level >= 60 and row[0] not in quest_ids:
            continue
        for index in reward_columns:
            entry = int(row[index])
            if entry:
                items[entry] = min(items.get(entry, level), level)
    return items


def item_pool(world, dbc, spells):
    path = world / "item_template.sql"
    names = columns(path)
    obtainable = obtainable_items(world, spells)
    valid = obtainable.keys() & {row[0] for row in dbc_rows(dbc / "Item.dbc")}
    for row in rows(path):
        if int(row[0]) not in valid or row[1] not in ("2", "4", "6"):
            continue
        if len(row) != len(names):
            raise ValueError(f"Malformed item template: {row[0]}")
        item = dict(zip(names, row))
        item["name"] = item["name"][1:-1].replace("\\'", "'")
        if (not item["inventorytype"].isdigit() or int(item["quality"]) > 4 or
                int(item["flagsextra"]) & 3 or int(item["flags"]) & 2):
            continue
        if int(item["allowablerace"]) & PLAYABLE_RACES != PLAYABLE_RACES:
            continue
        if any(item[key] != "0" for key in (
                "requiredskill", "requiredspell", "requiredhonorrank", "requiredcityrank",
                "requiredreputationfaction", "requiredreputationrank", "holidayid", "area", "map",
                "duration", "scalingstatdistribution", "randomproperty", "randomsuffix")):
            continue
        item.update((key, float(value) if key.startswith("dmg_") else int(value))
                    for key, value in item.copy().items()
                    if key in ("entry", "class", "subclass", "inventorytype", "allowableclass", "itemlevel",
                               "requiredlevel", "quality", "delay", "armor", "block", "itemlimitcategory")
                    or key.startswith(("dmg_", "stat_", "spellid_", "spelltrigger_")))
        item["minimum_level"] = max(item["requiredlevel"], obtainable[item["entry"]])
        yield item


def armor_limit(cls, level):
    if cls == "DEATH_KNIGHT":
        return 4
    if cls in ("PALADIN", "WARRIOR"):
        return 4 if level >= 40 else 3
    if cls in ("HUNTER", "SHAMAN"):
        return 3 if level >= 40 else 2
    return 2 if cls in ("DRUID", "ROGUE") else 1


def eligible(item, cls, level, skill_races):
    if not item["allowableclass"] & (1 << (CLASSES[cls] - 1)) or item["minimum_level"] > level:
        return False
    # Some equipment from higher-level quests or special sources has no explicit required level.
    if not item["requiredlevel"] and item["inventorytype"] not in (4, 19) and item["itemlevel"] > level + 5:
        return False
    sub = item["subclass"]
    if item["class"] == 2:
        return sub in skill_races[cls] and (sub != 6 or level >= 20)
    if item["class"] != 4:
        return False
    if item["inventorytype"] == 28:
        return RELIC_CLASS.get(sub) == cls
    if item["inventorytype"] == 14:
        return cls in ("PALADIN", "SHAMAN", "WARRIOR") and sub == 6
    return sub <= armor_limit(cls, level)


def add_spell_stats(stats, spell, spells, weight):
    for effect in range(3):
        if spell[71 + effect] != 6:
            continue
        aura, amount, misc = spell[95 + effect], (spell[80 + effect] + 1) * weight, spell[110 + effect]
        if aura == 29:
            base_stats = (4, 3, 7, 5, 6)
            affected = base_stats if misc == -1 else base_stats[misc:misc + 1] if misc >= 0 else ()
            for stat in affected:
                stats[stat] += amount
        elif aura in (13, 99, 124, 135):
            stats[{13: 42 if misc & 126 else 38, 99: 38, 124: 39, 135: 41}[aura]] += amount
        elif aura == 189:
            for rating, stat in ((1, 12), (2, 13), (3, 14), (4, 15), (5, 16), (6, 17), (7, 18),
                                 (8, 19), (9, 20), (10, 21), (17, 28), (18, 29), (19, 30), (23, 37), (24, 44)):
                if misc & (1 << rating):
                    stats[stat] += amount
        elif aura == 42 and weight == 1 and (triggered := spells.get(spell[116 + effect])):
            add_spell_stats(stats, triggered, spells, .15)


def item_stats(item, spells):
    stats = Counter()
    for index in range(1, 11):
        stats[item[f"stat_type{index}"]] += item[f"stat_value{index}"]
    for index in range(1, 6):
        spell = spells.get(item[f"spellid_{index}"])
        trigger = item[f"spelltrigger_{index}"]
        if spell and trigger in (0, 1, 2):
            add_spell_stats(stats, spell, spells, 1 if trigger == 1 else .15)
    return stats


def weights_for(cls, role, spec):
    if role == "Tank":
        return BEAR if cls == "DRUID" else TANK
    if role == "Healer":
        return {**HEALER, 6: .35, 32: 1.35} if cls in ("SHAMAN", "PALADIN") else HEALER
    if cls == "HUNTER":
        return HUNTER
    if cls != "DEATH_KNIGHT" and spec in CASTER_TREES:
        return {**CASTER, 6: .95} if spec in ("fire", "aff", "shad") else CASTER
    return AGILITY if cls in ("ROGUE", "DRUID", "SHAMAN") else PHYSICAL


def damage_per_second(item):
    total = sum(item[f"dmg_{bound}{index}"] for index in (1, 2) for bound in ("min", "max"))
    return total * 500 / max(1, item["delay"])


def spell_hit_rating(item):
    return item["stats"][18] + item["stats"][31]


def score(item, cls, role, spec, weights, spell_hit_budget=None):
    value = sum(weights.get(stat, 0) * amount for stat, amount in item["stats"].items())
    if spell_hit_budget is not None:
        value -= weights[31] * max(0, spell_hit_rating(item) - spell_hit_budget)
    value += item["armor"] * (.085 if role == "Tank" else .014)
    value += item["block"] * (.65 if role == "Tank" else .07)
    if item["class"] == 2:
        ranged = item["inventorytype"] in (15, 25, 26)
        if ranged:
            weapon_weight = 8 if cls == "HUNTER" else 1.25
        elif weights.get(45, 0):
            weapon_weight = .6
        elif cls in ("DRUID", "HUNTER"):
            weapon_weight = 2.2
        else:
            weapon_weight = 6
        value += damage_per_second(item) * weapon_weight
        if (cls, spec, item["subclass"]) in (("WARRIOR", "arms", 1), ("ROGUE", "cmbt", 7), ("ROGUE", "cmbt", 0)):
            value *= 1.07
        if not ranged and (cls, spec) in (("SHAMAN", "enh"), ("DEATH_KNIGHT", "frst")):
            value += item["delay"] / 1000
    return value, item["itemlevel"], item["quality"], -item["entry"]


def loadout(pool, cls, role, spec, level, skills):
    weights = weights_for(cls, role, spec)
    spell_hit_budget = BOSS_SPELL_HIT_RATING if level == 80 and role == "Dps" and weights.get(18) else None

    def rank(item):
        return score(item, cls, role, spec, weights, spell_hit_budget)

    candidates = sorted((item for item in pool if eligible(item, cls, level, skills)),
                        key=rank, reverse=True)
    dual = (
        cls == "ROGUE" and level >= 10 or
        (cls, spec) in (("WARRIOR", "fury"), ("HUNTER", "bm"), ("HUNTER", "mm"), ("HUNTER", "surv"))
        and level >= 20 or
        (cls, spec) == ("DEATH_KNIGHT", "frst") and level >= 55 or
        (cls, spec) == ("SHAMAN", "enh") and level >= 50
    )
    shield = cls in ("WARRIOR", "PALADIN") and role == "Tank"
    # The Fury build learns Titan's Grip on point 53, first available at level 62.
    titan_grip = (cls, spec) == ("WARRIOR", "fury") and level >= 62
    prefer_two_hand = (cls, spec) in (("WARRIOR", "arms"), ("PALADIN", "ret"), ("DEATH_KNIGHT", "bld"),
                                     ("DEATH_KNIGHT", "uh"))
    chosen = []
    categories = set()
    for slot, inventory_types in enumerate(SLOT_TYPES):
        if slot == 16 and titan_grip:
            inventory_types += (17,)
        choices = [item for item in candidates if item["inventorytype"] in inventory_types
                   and (not titan_grip or slot not in (15, 16) or item["inventorytype"] != 17
                        or item["subclass"] in TITAN_GRIP_WEAPONS)
                   and item not in chosen and (not item["itemlimitcategory"] or
                                               item["itemlimitcategory"] not in categories)]
        if spell_hit_budget is not None:
            choices.sort(key=rank, reverse=True)
        if slot in (0, 1, 2, 10, 11, 12, 13):
            choices = [item for item in choices if rank(item)[0] > 0]
        elif slot in (3, 18):
            choices = sorted(choices, key=lambda item: (item["itemlevel"], item["entry"]))
        if slot == 15:
            if cls == "ROGUE" and spec == "assa":
                choices = [i for i in choices if i["subclass"] == 15]
            elif cls == "ROGUE" and spec == "sub":
                choices = [i for i in choices if i["subclass"] == 15] or choices
            elif shield:
                choices = [i for i in choices if i["inventorytype"] != 17]
            elif prefer_two_hand:
                choices = [i for i in choices if i["inventorytype"] == 17] or choices
            elif dual and not titan_grip:
                choices = [i for i in choices if i["inventorytype"] != 17] or choices
            elif weights.get(45):
                offhand_score = max((rank(i)[0] for i in candidates
                                     if i["inventorytype"] in (14, 23)), default=0)
                choices.sort(key=lambda i: rank(i)[0]
                             + (offhand_score if i["inventorytype"] != 17 else 0), reverse=True)
        elif slot == 16:
            if not chosen[15] or (chosen[15]["inventorytype"] == 17 and not titan_grip):
                choices = []
            elif shield:
                choices = [i for i in choices if i["inventorytype"] == 14]
            elif dual:
                weapons = [i for i in choices if i["class"] == 2 and
                           (spec != "assa" or i["subclass"] == 15)]
                choices = weapons or [i for i in choices if i["class"] != 2]
            else:
                choices = [i for i in choices if i["class"] != 2]
        elif slot == 17:
            if cls == "ROGUE":
                choices = [i for i in choices if i["inventorytype"] == 25] or choices
            elif cls == "HUNTER":
                choices = [i for i in choices if i["subclass"] in (2, 3, 18)]
        item = choices[0] if choices else None
        chosen.append(item)
        if item and item["itemlimitcategory"]:
            categories.add(item["itemlimitcategory"])
        if item and spell_hit_budget is not None:
            spell_hit_budget = max(0, spell_hit_budget - spell_hit_rating(item))
    return chosen


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--dbc", required=True, type=Path, help="directory containing 3.3.5a DBC files")
    args = parser.parse_args()
    module = Path(__file__).resolve().parents[1]
    world = module.parents[1] / "data" / "sql" / "base" / "db_world"
    source = (module / "src" / "PlayerBotTalents.h").read_text(encoding="utf-8")
    builds = re.findall(r'\{ CLASS_(\w+), BotRole::(\w+), "([^"]+)", "([^"]+)",', source)

    spells = dbc_rows(args.dbc / "Spell.dbc")
    pool = list(item_pool(world, args.dbc, spells))
    lookup = {spell[0]: spell for spell in spells}
    for item in pool:
        item["stats"] = item_stats(item, lookup)
    skills = {cls: set() for cls in CLASSES}
    skill_rows = dbc_rows(args.dbc / "SkillRaceClassInfo.dbc")
    class_races = Counter()
    for row in rows(world / "playercreateinfo.sql"):
        class_races[int(row[1])] |= 1 << (int(row[0]) - 1)
    for cls, class_id in CLASSES.items():
        for subclass, skill in WEAPON_SKILLS.items():
            races = 0
            for row in skill_rows:
                if row[1] == skill and (not row[3] or row[3] & (1 << (class_id - 1))):
                    races |= row[2] or PLAYABLE_RACES
            if class_races[class_id] and races & class_races[class_id] == class_races[class_id]:
                skills[cls].add(subclass)

    lines = [source.split("#ifndef", 1)[0].rstrip(), "", "#ifndef PLAYER_BOT_EQUIPMENT_H",
             "#define PLAYER_BOT_EQUIPMENT_H", "", '#include "Player.h"', "#include <array>",
             "#include <string_view>", "", "namespace PlayerBots", "{",
             "// Generated by tools/generate_equipment.py from the world SQL and WotLK DBCs.",
             f"inline constexpr std::array<uint8, {len(LEVELS)}> EquipmentLevels"
             f"{{ {', '.join(map(str, LEVELS))} }};", "",
             "using EquipmentItems = std::array<uint32, EQUIPMENT_SLOT_END>;", "",
             "struct BotEquipment", "{", "    Classes Class;", "    std::string_view Specialization;",
             "    std::array<EquipmentItems, EquipmentLevels.size()> Levels;", "};", "",
             "inline constexpr BotEquipment EquipmentTemplates[] =", "{"]
    used = {}
    for cls, role, name, spec in builds:
        lines += [f'    {{ CLASS_{cls}, "{spec}", {{ {{ // {name}', "        // Slots follow EquipmentSlots."]
        for level in LEVELS:
            gear = loadout(pool, cls, role, spec, level, skills)
            entries = [str(item["entry"] if item else 0) for item in gear]
            for item in (item for item in gear if item):
                used[item["entry"]] = item["name"]
            lines += [f"        {{ {', '.join(entries[:10])}, // {level}",
                      f"          {', '.join(entries[10:])} }},"]
        lines.append("    } } },")
    lines += ["};", "", "struct RangedAmmo", "{", "    uint32 Arrow;", "    uint32 Bullet;",
              "};", "", "inline constexpr std::array<RangedAmmo, EquipmentLevels.size()> AmmoTemplates{ {"]
    for level in LEVELS:
        ammo = []
        for sub in (2, 3):
            candidate = max((item for item in pool if item["class"] == 6 and item["subclass"] == sub
                             and item["inventorytype"] == 24 and item["minimum_level"] <= level
                             and (item["requiredlevel"] or item["itemlevel"] <= level + 5)),
                            key=lambda item: (item["dmg_min1"] + item["dmg_max1"], item["itemlevel"]), default=None)
            if candidate:
                used[candidate["entry"]] = candidate["name"]
            ammo.append(candidate["entry"] if candidate else 0)
        lines.append(f"    {{ {ammo[0]}, {ammo[1]} }}, // {level}")
    lines += ["} };", "", "// Item names for the entries used above."]
    lines.extend(f"// {entry}: {name}" for entry, name in sorted(used.items()))
    lines += ["}", "", "#endif // PLAYER_BOT_EQUIPMENT_H", ""]
    (module / "src" / "PlayerBotEquipment.h").write_text("\n".join(lines), encoding="utf-8", newline="\n")


if __name__ == "__main__":
    main()
