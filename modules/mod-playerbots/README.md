# PlayerBots

The server discovers this module through AzerothCore's module loader. Build `worldserver` with the module enabled.

Enter `.pb add class Warrior`, `.pb add class Death Knight`, or `.pb add class 战士` in the chat box.
The server creates a character on your faction and assigns a random DPS specialization for the requested class.
Its name starts with the role and specialization abbreviations, such as `Dpsarc` for an Arcane Mage,
followed by random letters.
It spawns at a random valid position within 10 yards, faces a random direction, and runs the same initialization
as `.pb init` before joining your party or raid. If no nearby position is suitable, it spawns at your position.
If you are solo, a party is created automatically.
When the party is full, the leader's next add command converts it to a raid and adds the bot.
The command fails when the raid reaches 40 members.

`.pb add role <tank/healer/dps>` randomly chooses an available class on your faction and a specialization
for that role. The bot is initialized with the selected specialization before it joins your group.

Enter `.pb init` with one of your bots selected to initialize that bot. Clear your target to initialize all bots
you summoned. Initialization synchronizes their levels to yours, resets talents, and spends the active spec's points
using the bot's assigned WotLK PvE build, starting with its primary tree. It learns class quest and trainer spells
available at that level, including trainer ranks unlocked by newly learned talents. It forgets spells above
the new level and replaces equipped gear with the bot's specialization template. Previously equipped items
are destroyed.
When a summoner's level changes, the server runs the same initialization on all of their bots in the group.

Equipment templates cover all 31 specialization and role combinations at level 1 and every five levels from
5 through 80. A bot uses the highest template level it has reached.
Templates rank legal items from the world SQL and client DBCs by PvE stats, weapon damage, and armor.
Slots without suitable equipment are left empty. Bows and crossbows receive arrows, guns receive bullets,
and thrown weapons replenish their stack or durability according to their item data.

Regenerate the equipment header with
`python modules/mod-playerbots/tools/generate_equipment.py --dbc <path-to-3.3.5a-dbc-directory>`.

Select one of your bots and enter `.pb role set <dps/tank/healer>` to assign a role. The server chooses a random
specialization for that class and role, reruns initialization, and renames the bot to match. The command fails
when the target is unavailable or the bot's class has no build for the requested role.

Bots start in Follow state. Each bot rolls its own trigger distance between 8 and 12 yards and starts following
when you move beyond it. Each bot chooses a separate random destination within 5 yards of you. It keeps that
offset while following and rolls a new trigger distance when it settles.
They teleport to their owner after a map change or after more than 200 yards of separation for 30 seconds.
Cross-map transfers respect instance entry checks and do not enter battlegrounds or arenas.

While idle near their summoner, bots use their learned buffs on nearby party members. They prefer group spells
and use single-target versions when needed. Paladin bots coordinate one aura and one blessing each and avoid
duplicating active paladin buffs from players.

When health or mana falls below 90%, idle bots sit and recover with level-appropriate food and drink effects.
They stand up when recovery is complete, combat starts, or they need to catch up with their summoner.

Bots choose learned class modes for their builds. Druids maintain cat, bear, moonkin, or tree while following and
in combat once they learn the corresponding form. Bear and cat druids can also drink to restore mana in form.
Shadow Priests use Shadowform in combat and return to caster form to buff and recover. Warriors maintain their
specialization's stance, tank Death Knights use Frost Presence, and DPS Death Knights use Blood Presence.
Hunters prefer Dragonhawk, then Hawk, then Monkey.

Bots enter Combat state when they find an eligible opponent already fighting them or a teammate within 100 yards.
The combat engine selects behavior by class, role, and specialization. The default behavior prioritizes the bot's
own opponents, assists the summoner and then other nearby teammates, and chases into melee range to auto-attack.

Registered bots and their pets use the bot's level to look up a damage multiplier against PvE creatures.
Set `PlayerBots.DamageMultiplier.Level.<level>` in `mod_playerbots.conf` for each level you want to override.
The defaults are 1.0 at levels 1–79 and 1.5 at level 80 and above. For example,
`PlayerBots.DamageMultiplier.Level.40 = 1.2` changes level 40 alone. Reload the configuration to apply edits.
The previous endpoint keys `PlayerBots.DamageMultiplier.Level1` and `PlayerBots.DamageMultiplier.Level80` have been
replaced by `PlayerBots.DamageMultiplier.Level.1` and `PlayerBots.DamageMultiplier.Level.80`.

`PlayerBots.Healer.ManaCostMultiplier` scales the calculated mana cost of spells cast by healer bots.
The default is 0.5. A value of 1.0 restores normal costs, and 0.0 makes these casts free. Reload the configuration
to apply changes. The bot's assigned role controls this setting, including after `.pb role set`.

Protection paladins prioritize enemies attacking nearby healers or low-health allies. They use single-target or
group taunts to recover enemies, and reposition held targets away from the summoner when there is room. They
maintain Righteous Fury and the best learned tanking seal, use defensive cooldowns at low health, and use learned
judgements, shield attacks and other threat abilities as they become available. They avoid damage that would break
crowd control or pull another group. Low-level paladins use the abilities they know and fill gaps with auto-attacks.

Retribution paladins focus the party tank's target when available and move to a safe flank when they can.
They use learned judgements, Crusader Strike, Hammer of Wrath, and The Art of War procs. They use Divine Storm
when nearby enemies are engaged and free of breakable crowd control.

Holy paladins prioritize injured or threatened party members. They move into healing range and line of sight,
then stop to cast. They use Holy Light before faster heals are learned, dispel harmful effects, and maintain
Beacon of Light and Sacred Shield on the tank when healing pressure allows. They use Divine Plea only while
the party is stable and cancel it when urgent healing is needed.

Mages and warlocks favor the tank's target and cast from range. They move for line of sight and try to step
back when an enemy reaches them. Arcane mages manage Arcane Blast stacks and Missile Barrage. Fire mages use
Living Bomb and Hot Streak, while frost mages use frozen-target procs and a water elemental.
Affliction warlocks maintain their damage-over-time effects and use Drain Soul in the execute phase.
Demonology warlocks prefer a felguard and use Metamorphosis on durable targets, along with Molten Core and
Decimation procs. Destruction warlocks use Immolate, Conflagrate, Chaos Bolt and Incinerate. The spell routines
use ranks the bot knows, with Fireball or Shadow Bolt available to low-level casters. Area spells check nearby
enemies before casting. Summoned pets assist with the bot's selected target and live in memory.

Discipline priests shield threatened allies, use Penance for direct healing, and save Pain Suppression for
emergencies. Holy priests use Circle of Healing or Prayer of Healing when several allies can benefit, and
use Binding Heal when both the priest and another ally need a heal. Both healers use learned direct heals,
dispel magic or disease, and use Prayer of Mending on allies taking hits. Shadow priests keep their damage
over time active and use Mind Blast and Mind Flay from range. They use Mind Sear on safe packs and recover
mana with Shadowfiend or Dispersion.

Rogues build and spend combo points on the current target, maintain Slice and Dice, and interrupt
interruptible casts with Kick. They coat weapons with level-appropriate Instant and Deadly Poison before combat.
Assassination uses Mutilate with two daggers and Envenom on poisoned targets. Combat uses Sinister Strike
and its offensive cooldowns, reserving Blade Flurry and Killing Spree for safe targets. Subtlety uses
Hemorrhage or Backstab, closes with Shadowstep, and uses Shadow Dance for stealth attacks. Its equipment
templates prefer a main-hand dagger when available.

Druid tanks use Bear or Dire Bear Form to taunt enemies attacking teammates, build threat with Mangle and
Lacerate, and use defensive cooldowns at low health. Feral DPS moves to the target's flank in Cat Form, builds
combo points, and spends them on Savage Roar, Rip, or Ferocious Bite. Restoration druids heal in Tree of Life
with heal-over-time effects, Swiftmend for urgent damage, and Wild Growth when several allies are injured.
Balance druids attack from range in Moonkin Form and use Starfire during Lunar Eclipse and Wrath during Solar
Eclipse. Druids use spells available at their level while leveling into these forms and rotations.

Arms warriors keep Rend on durable targets and use Overpower, Mortal Strike, Sudden Death and Execute.
Fury warriors use Bloodthirst, Whirlwind, Bloodsurge and their offensive cooldowns. Protection warriors
taunt enemies attacking allies, use Shield Slam and Revenge for threat, and use defensive cooldowns
when under pressure. All three use learned gap closers, interrupts and rage spenders as their stance allows.

Blood death knights tank in Frost Presence, taunt or pull enemies off allies, and use Death Strike,
Rune Strike and defensive cooldowns. Frost DPS uses Obliterate, Frost Strike, Killing Machine and Rime.
Unholy DPS uses Scourge Strike and Death Coil, keeps a ghoul when it learns Master of Ghouls, and summons
a gargoyle against durable enemies. Death knights maintain their own diseases, spread them only on safe
packs, and use learned strikes while leveling into their full rotations.

Hunters use Auto Shot and their specialization's shots, moving out of melee range when room allows. Once
they learn their pet abilities, each hunter gets a wolf, cat, or raptor. The pet assists the hunter's
target and uses its normal single-target abilities and utility. Hunters heal injured pets and cast Revive
Pet when they can do so safely.

Elemental shamans cast Flame Shock, Lava Burst, and Lightning Bolt from range. Enhancement shamans use
weapon imbues, Stormstrike, Lava Lash, Maelstrom Weapon and Feral Spirit. Restoration shamans use Earth
Shield, Riptide, direct or chain healing, and dispels. Shamans maintain useful totems during combat.

Out of combat, priests, paladins, shamans, and druids with a learned resurrection spell can resurrect
nearby party members. Players accept the normal resurrection prompt, while bots accept it automatically.

Bots automatically pass on group loot rolls, including Dungeon Finder and quest item rolls.
Bots accept duel challenges and wait for the normal countdown before attacking their opponent.
They stop fighting the opponent when the duel ends and resume their normal party behavior.

In PvE, bots move out of hostile persistent areas and recognizable circular spell telegraphs when a route
is available. Instance strategies can override combat targets, movement and priority actions. Available
tanks split engaged targets and keep existing assignments where possible.

In Trial of the Crusader, bots prioritize released Snobolds, dodge Fire Bombs, and swap Gormok at two Impale
stacks when another tank is ready. Tanks split Acidmaw and Dreadscale, and damage dealers favor Acidmaw.
Bots avoid growing Slime Pools and bring Paralytic Toxin and Burning Bile carriers together. For Icehowl,
bots pause during Massive Crash and move out of the marked charge path. Hunters can dispel Frothing Rage
on normal difficulty.

- Lord Jaraxxus. Bots spread Legion Flame away from the raid, interrupt Fel Fireball, and remove Nether Power.
  Damage dealers prioritize active portals, volcanoes, and their adds. Healers focus Incinerate Flesh targets.
- Faction Champions. Damage dealers focus the lowest-health available enemy healer before other champions.
  Bots prioritize interrupting healing casts and use crowd control on secondary targets. Tanks taunt enemies
  attacking friendly healers where possible and pull champions targeting them out of stationary hazards.
- Twin Val'kyr. Tanks split the twins when possible. Bots take the matching essence for Vortex and heroic
  Touch, dodge opposite-color orbs, and focus the shielded twin to interrupt Twin's Pact.
- Anub'arak. Bots interrupt Shadow Strike, create Permafrost from Frost Spheres, and kite pursuing spikes
  through the ice. Tanks bring Burrowers onto Permafrost. During Leeching Swarm, healers prioritize tanks
  and Penetrating Cold targets and leave other allies at lower health.

In Onyxia's Lair, the main tank positions Onyxia facing away from the entrance while other bots fighting
near her use the flanks. In the air phase, melee and tanks pick up Lair Guards and Whelps while ranged
damage dealers can keep attacking Onyxia. Bots move out of the active Deep Breath trail, Heated Ground,
Fireball splash and Blast Nova. Warriors and rogues can disarm a guard using Ignite Weapon. At landing,
the main tank tries to take Onyxia back, priests can protect the tank with Fear Ward, and shamans and
warriors can respond with Tremor Totem and Berserker Rage. Bots also move away from lava fissures during Roar.

The Vault of Archavon uses strategies for all four watchers in both raid sizes.

- Archavon. A free tank takes over when the current tank is grabbed. Bots avoid Choking Cloud and
  move away from party members targeted by Rock Shards. Healers prioritize the grabbed tank.
- Emalon. The main tank keeps the boss while off-tanks pick up Tempest Minions and pull them away
  from him. Damage dealers switch to the Overcharged minion. Bots spread for Chain Lightning
  and move away from Lightning Nova.
- Koralon. Off-tanks move next to the active tank during Meteor Fists and choose a position clear of
  Flaming Cinders. The active tank can use a defensive cooldown when solo tanking or low on health.
- Toravon. Tanks switch at four Frostbite stacks when a replacement with fewer stacks is available.
  Ranged damage dealers prioritize Frozen Orbs, bots avoid their pulses, and priests and paladins
  can dispel Freezing Ground.

Naxxramas has encounter plans for all 15 fights in both raid sizes.

- Arachnid Quarter. Bots pick up Crypt Guards and move away from Locust Swarm. On Faerlina,
  damage dealers use a nearby Worshipper to counter Frenzy in 10-player raids, and priests can use
  Mind Control and Widow's Embrace in 25-player raids. DPS prioritize Web Wraps on Maexxna.
- Plague Quarter. Bots dispel Noth's curse and clear balcony adds, follow Heigan's next safe
  section, and time Loatheb's healing around Necrotic Aura while DPS use spores.
- Military Quarter. Tanks can use Obedience Crystals on Razuvious in 10-player raids. In 25-player
  raids, priests can control the Understudies. Bots use the Understudies' Bone Barrier and Taunt,
  keep Gothik targets on their own side of the closed gate, and rotate Four Horsemen positions at
  three marks where an alternative is available.
- Construct Quarter. Patchwerk's melee DPS wait for the assigned tanks to be in melee range.
  Grobbulus's injection targets move away from teammates, and bots avoid poison clouds. Tanks rotate
  Gluth's healing-reduction debuff while DPS kill Zombie Chow. Bots synchronize Stalagg and Feugen,
  look for a platform jump to Thaddius, and group by polarity.
- Frostwyrm Lair. Bots take cover behind Sapphiron's ice blocks and avoid Blizzard. At Kel'Thuzad,
  they spread, move out of Shadow Fissures and Detonate Mana, interrupt Frostbolt, heal Frost Blast
  targets, and assign tanks to Icecrown Guardians.

The Obsidian Sanctum supports solo drakes and Sartharion with any number of drakes alive.
Bots read Flame Tsunami lanes from the actual wave spawns and move through the gaps, avoid
Twilight Fissures, and flank dragons. Tanks split Sartharion and the landed drakes, damage dealers
switch to landed drakes, and hunters can remove Molten Fury from Lava Blazes. When a portal has
active objectives, assigned damage dealers use it to kill acolytes, disciples, and eggs, then
use the return portal. A healer can accompany them when another healer can stay outside.

In the Eye of Eternity, bots kill Power Sparks before they reach Malygos and use safe Spark buffs.
Healers use instant spells during Vortex. On the platform, bots seek Arcane Overload bubbles
and melee damage dealers can board a landed Hover Disk using its normal click action. They fly
the disk to Scions of Eternity and use their own class abilities. When the platform breaks, the
encounter's drakes use flight paths that avoid Static Fields and stay out of Arcane Pulse range.
Damage drakes build combo points with Flame Spike and spend them on Engulf in Flames. Healing
drakes use Revivify and Life Burst. The drake targeted by Surge of Power pools power and casts
Flame Shield near the impact.

While nearby party members are still fighting, shaman bots can use Reincarnation and druid bots can use
Rebirth, giving fallen healers and tanks priority. Warlock bots prepare a Soulstone out of combat and bind it
to an eligible healer or tank. The abilities use their normal spell and item cooldowns.

`PlayerBots.Cheats.HealerBattleResurrection` defaults to 1. Every healer bot can cast Rebirth during combat,
with a two-minute cooldown per healer after a successful cast. Range, line of sight, casting time, and mana still
apply. Set the option to 0 and reload the configuration to use the normal class rules for subsequent casts.

A bot goes offline when it is removed from the group. All bots you created go offline when you log out, leave your
group, or the group disbands. The characters and their group memberships are held in memory.

Spawn bots on the ground in the open world or a regular dungeon or raid. Summoning uses local groups and is
unavailable in clustered worlds, PvP instances, or Dungeon Finder groups. Groups with bots cannot queue for
the Raid Browser, battlegrounds, or arenas.

Queue for Dungeon Finder with bots already in your party. Each bot selects its assigned role and accepts the
match automatically. Players select their own roles, confirm the match, and remain subject to Dungeon Finder
eligibility rules. Bots follow their summoner when teleporting into or out of the dungeon.

Leaving the Dungeon Finder party restores the original party as its players leave the run. Each summoner's
bots leave with them.
