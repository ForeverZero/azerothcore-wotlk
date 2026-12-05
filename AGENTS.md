# AGENTS.md

AzerothCore is a C++ MMORPG server emulator for World of Warcraft 3.3.5a (WotLK), built with CMake, backed by MySQL.

## Agent rules

- **Do not configure or build unless explicitly asked.** Builds are slow and rarely needed for code changes.
- **Never edit SQL files outside `data/sql/updates/pending_db_*/` unless explicitly requested.** `data/sql/base/`,
  `data/sql/archive/` and `data/sql/updates/db_*/` are immutable.
- Formatting follows `.editorconfig`: UTF-8, LF, max 120 cols, trailing newline, no trailing whitespace; 4-space indent
  for C++ (tabs forbidden), 2-space for JSON/YAML/sh/ts/js.
- **Do not write live-stack e2e tests unless the user explicitly asks**, nor `e2e/local/` scratch tests to validate a
  fix; don't mention missing coverage unless asked. Existing `e2e/` tests that break after a change may be updated.
  Before writing or changing any `e2e/` test, read `e2e/README.md` and `.agents/docs/e2e-policy.md`.
- Planning docs go in `.agents/plans/<task-slug>/` (gitignored), named `<task-slug>.<TYPE>.md` (`PLAN`, `REQUIREMENTS`,
  `ANALYSIS`, …).
- **Credit upstream authors.** Code, a mechanism, or data mirrored from another core (TrinityCore, cMaNGOS, …) is
  committed with `--author` naming the original commit's author (extra sources as `Co-authored-by`), even when rewritten
  against AC or confirmed by own sniffs; find them in the upstream file's commit history.

## Repository layout

- `src/common/` — networking (Asio), crypto, config, logging, shared utilities.
- `src/server/game/` — core gameplay; compiled into worldserver.
- `src/server/scripts/` — content scripts grouped by region (`EasternKingdoms/`, `Northrend/`, …), class
  (`Spells/spell_mage.cpp`, …), and domain (`Commands/`, `Pet/`, `OutdoorPvP/`, `World/`).
- `src/server/database/` — DB abstraction and schema updater.
- `src/server/shared/` — code shared by auth and world servers.
- `src/server/apps/{authserver,worldserver}/` — entry points (ports 3724 and 8085).
- `src/test/` — unit tests + mocks.
- `e2e/` — live-stack Go e2e (AzerothGhost harness); see `e2e/README.md`.
- `data/sql/` — `base/` (historical schema), `updates/db_*/` (merged), `updates/pending_db_*/` (in-flight), `custom/`
  (gitignored).
- `modules/` — external modules (see below).
- `apps/` — helper scripts; `apps/codestyle/` holds the lint scripts.
- `conf/dist/` — distributed config templates; `conf/*.conf` is gitignored.
- `deps/` — vendored third-party dependencies.

## Modules

External modules live in `modules/`, each a subdir with its own `CMakeLists.txt`. Disable with
`-DDISABLED_AC_MODULES="mod1;mod2"`. See `modules/how_to_make_a_module.md`.

## PlayerBots 开发交接

### 仓库与提交约定

- 当前工作是 WotLK 3.3.5a 服务端陪玩 BOT。服务端仓库为 `ForeverZero/azerothcore-wotlk`，开发分支为
  `PlayerBots`，推送目标为 `origin/PlayerBots`。外层 `CODEX_AzerothCore/` 是工作目录，Git 命令在对应仓库内执行。
- 每次开发完成都要提交并推送。开始前看 `git status --short --branch` 和 `git log -10 --oneline`，
  只暂存本次任务涉及的改动。服务端用 `git push origin PlayerBots`，推送后核对远端分支的提交。
- `../zero-playerbots/` 是客户端插件的独立仓库 `ForeverZero/zero-playerbots`，分支为 `main`。
  入口为 `ZeroPlayerBots/ZeroPlayerBots.lua`，面板通过 `/zpb` 打开并发送服务端 `.pb` 命令。
  涉及命令的改动应检查插件兼容性。若需修改插件，在该仓库单独提交并推送到 `origin/main`。

### 代码入口与已实现行为

| 位置 | 用途 |
| --- | --- |
| `modules/mod-playerbots/src/PlayerBotsCommands.cpp` | `Addmod_playerbotsScripts()` 注册命令和钩子。负责召唤、初始化、跟随、队伍与 LFG 生命周期、战斗更新调度和倍率配置。 |
| `modules/mod-playerbots/src/PlayerBotSupport.cpp` / `.h` | 职业与专精战斗、宠物、增益、复活及副本机制。`UpdateEncounterVehicle()` 和 `UpdateEncounter()` 优先处理机制，再进入常规 `UpdateCombat()`。 |
| `modules/mod-playerbots/src/PlayerBotTalents.h`、`PlayerBotEquipment.h` | 专精天赋配装。装备模板覆盖 31 种专精与职责组合，等级为 1 及 5–80 每 5 级。生成器为 `modules/mod-playerbots/tools/generate_equipment.py`，读取世界 SQL 和 3.3.5a DBC。 |
| `modules/mod-playerbots/conf/mod_playerbots.conf.dist`、模块 `README.md` | 配置默认值及玩家侧操作说明。 |
| `src/server/game/` | BOT 依赖的核心支持分布在 `Entities/Player/`、`Server/WorldSession.*`、`Groups/`、`DungeonFinding/` 等。法力消耗从 `Spells/SpellInfo.cpp` 经 `UnitScript` 钩子进入模块。 |

- 服务端命令是 `.pb add class <职业>`、`.pb add role <tank/healer/dps>`、`.pb init` 和
  `.pb role set <tank/healer/dps>`。召唤时同步等级、技能、天赋和装备并恢复资源。选中自己的 BOT 时
  `.pb init` 只处理该 BOT，无目标时处理自己召唤的 BOT。满小队继续召唤可转为团队。
- BOT 使用临时 `Player`、会话和队伍成员记录。生命周期与召唤者和队伍绑定，角色资料和临时队伍记录应
  保持在内存。LFG 自动选择 BOT 职责并确认匹配，支持随召唤者进出副本和恢复原队伍。
- 常规行为涵盖跟随、战斗、增益、进食饮水、职责与专精技能、宠物、复活、决斗和放弃拾取掷骰。
  PVE 伤害倍率仅面向注册 BOT 及其宠物对合格生物的伤害。`PlayerBots.DamageMultiplier.Level.<level>`
  默认 1–79 级为 `1.0`，80 级及以上使用默认 `1.5` 的 80 级设置。`PlayerBots.Healer.ManaCostMultiplier`
  默认 `0.5`，按注册 BOT 的当前治疗职责生效。两者支持重载配置。
- `UpdateEncounter()` 按地图和遭遇状态分派策略，可覆盖目标、移动、施法和暂停常规战斗。
  当前有十字军试炼、奥妮克希亚、阿尔卡冯的宝库、纳克萨玛斯、黑曜石圣殿、永恒之眼、奥杜尔和
  冰冠堡垒策略。载具逻辑参考 `UpdateEncounterVehicle()`。处理首领问题时同时追踪对应 `src/server/scripts/`
  中的首领脚本、难度分支，以及机制移动与职业战斗的优先级。

### 截至 2026-12-02 的进度

| 提交 | 内容 |
| --- | --- |
| `e2daf93` | 修复诺森德猛兽阶段重叠时戈莫克的穿刺换坦。更新本文档前的服务端分支基线。 |
| `f7e5626`、`eb08e93` | 处理恐磷和酸喉的喷射、扫吐与胆汁，补充十字军试炼英雄机制和治疗法力倍率。 |
| `be95ff2` | 将 BOT 输出倍率改为逐等级独立配置。 |
| `b329ac0`、`1d54fb1`、`c30a4eb` | 阿努巴拉克冻土引刺、掘地者拉上冻土，以及阵营冠军生存策略。 |
| `5cf1c7a`、`7bc56dd`、`53a82c9` | 巫妖王各难度、冰冠堡垒前序首领及尤格萨隆各阶段和守护者组合。 |
| `83efa37`（客户端） | 面板加入按职责召唤按钮。 |

英雄难度恐磷和酸喉现按实际承伤目标安排分坦、职业减伤及治疗。双虫同时攻击一个坦克时，空闲坦克
优先接走移动虫。机制走位时承伤坦克保持面向攻击者。实战复测关注钻地重新出现和单虫狂怒后的近战伤害，
以及与戈莫克重叠时的穿刺换坦。

双虫躲避读取毒池触发法术半径，预留生长余量，并在走向输出位或解毒搭档前检查沿途危险。
阿努巴拉克的 BOT 恢复原先的冻土补给节奏。英雄冰球默认使用普通难度的补生机制，可在 worldserver
配置中关闭 `TrialOfTheCrusader.Cheats.HeroicFrostSphereRespawn`，下次开战生效。
十字军试炼各场首领战为萨满安排英勇／嗜血窗口，按原有冷却及疲倦、心满意足规则施放。
英雄阵营冠军共享集火目标，按就绪状态分配主打断和补位，并优先为被控治疗与承压队友驱散。
`PlayerBots.Cheats.ChampionFocusReductionPercent` 默认 30，英雄冠军集火输出 BOT 时生效，设为 0 可关闭。
上层竞技场四场战斗共用坦克活动半径（43 码），地下阿努巴拉克使用自己的场地策略。
`PlayerBots.Cheats.HealerBattleResurrection` 默认开启，治疗 BOT 跨职业使用复生，成功施放后每人冷却两分钟。

### 本地定位

- `../azerothcore-wotlk-build/` 是现有 Windows CMake 目录，已配置 Visual Studio 18 2026，模块和脚本
  使用静态链接。当前服务端配置为 `RelWithDebInfo`，目标是 `worldserver`。按本文件开头的构建规则操作。
- `../azerothcore-wotlk-build/bin/RelWithDebInfo/` 下可找 `worldserver.exe`、`configs/`、`logs/` 与
  `Crashes/`。`../CODEX_WORK/` 有既有排查资料。`mod-ale`、`mod-learn-spells` 与
  `mod-npc-talent-template` 是本地额外模块，当前服务端仓库忽略这些目录。

## Persisting lessons

When a user correction reveals a lesson that generalizes, offer to persist it into these docs (placement per
`.agents/docs/README.md`): use the `/self-improve` skill if installed, otherwise suggest the user to install it and read
this page: https://www.azerothcore.org/wiki/agentic-engineering

## Read also

BEFORE starting the task, and again once you know what you will change, read every doc whose trigger matches, then
follow each doc's own "Read also" list:

- Writing or modifying any C++ (`src/**`, `modules/**`) → `.agents/docs/cpp-guidelines.md`
- Any change under `src/server/scripts/**` → `.agents/docs/cpp-scripts.md`
- Creating or modifying any SQL (`*.sql`) → `.agents/docs/sql-guidelines.md`
- Any change under `src/server/scripts/**` or `data/sql/updates/pending_db_world/**`, or any `smart_scripts` SQL →
  `.agents/docs/retail-evidence.md`
- Compiling, configuring or running tests, plan-given commands included; editing CMake files, `deps/**`,
  `.github/workflows/**`, `.github/actions/**` or `.github/SECURITY.md` → `.agents/docs/build.md`
- Editing any `*.conf.dist` → `.agents/docs/systems/config.md`
- Reviewing a changeset or PR, or opening or updating a PR → `.agents/docs/code-review.md`
- Self-reviewing, or opening or updating a PR → also `.agents/docs/self-review-rules.md`
- Capturing a lesson or adding/updating agent docs → `.agents/docs/README.md`
