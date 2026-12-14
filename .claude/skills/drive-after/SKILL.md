---
name: drive-after
description: 当 /drive-task、/drive-UI 等 drive 技能输出「人工核验点表」后，用户给出核验反馈（失败项、补充、范围变更、临时想法）时使用。先重建原始需求与 drive 契约，把反馈当作当前任务的输入而非新目标，再按原 drive 流程修复、重跑质量门、重新出表；防止主会话或子 agent 只盯最新一句话而丢失最初目标与硬规则。
---

# /drive-after · 核验反馈修复（契约锚定）

用户输入：`/drive-after <反馈>`；用户直接逐条回复上一轮核验点表时也走本技能。它**不是**新需求入口，也不是绕过 drive 流程的快捷修复入口。

## 仓库参数（安装时只替换本节，并同步替换正文中的同名占位符）

```yaml
REPO_ROOT: "/home/qiansenwei/workspace/Mine"
DRIVE_SKILL: "/home/qiansenwei/workspace/Mine/.claude/skills/drive-task/SKILL.md"
WORKSPACE_PATTERN: "仓库内 workspaces/<ID>，即 /home/qiansenwei/workspace/Mine/workspaces/<ID>"
TASK_BRANCH: "task/<ID>"
BASELINE: "用户确认的 main；未确认就停下问，不自作主张切换"
BOARD_CMD: "cd /home/qiansenwei/workspace/Mine && python3 tools/tasks.py"
BOARD_CWD_NOTE: "必须在主检出根执行（看板属主线），不要在工作区里跑"
QUALITY_GATES: "需求/新功能走 build-pipeline 审阅门 >=90 + 测试门 0 失败 0 跳过；缺陷走 bugfix-pipeline >=80 + 先红后绿；改动文件过 mcp__syntax__check；门控在工作区内跑"
DEVICE_ENTRY: "tools/check-device-free.ps1（PowerShell 未安装时按 device-connect 迁移阻塞处理）+ device-connect 技能；真机优先，忙/不可用走 AVD"
MERGE_PUSH: "工作区内变基后：git -C /home/qiansenwei/workspace/Mine merge --no-ff task/<ID> → git -C 仓库根 push origin <基线> → status 无 ahead → worktree remove workspaces/<ID> → branch -d task/<ID>"
ROLE_MAP: "代码/定位/评审/验证按 build-pipeline、bugfix-pipeline 既有子 agent 分工；review/verify 独立派单；git 操作可派 git-ops"
SYNC_NOTE: "本仓库 tasks.py 无 sync 子命令；天工台关联按现有 MCP/人工机制同步，失败如实列 pending"
```

`CONTRACT_PATH` 固定为当前任务工作区内的 `.drive/contract.md`；`TASK_DOC` = `docs/tasks/<ID>.md`。安装完成后，本文件中的 `{{...}}` 应全部替换为实际值；`<ID>`、`<工作区>` 等尖括号为运行时替换。

## 硬规则

0. **最初目标唯一**：用户本轮反馈是当前任务的输入，不是新目标。催促、不满、临时想法都不得改变原始需求与验收标准。
1. **先契约后代码**：未完成第 1 步契约、未完成第 2 步分类，禁止改任何代码、禁止派单。
2. **主会话只协调**（G2 强化）：主会话只维护契约、派单、调度看板、汇总汇报；技术判断、写码、测试、diff 复核全部交子 agent。
3. **找不到就不猜**：任务 ID、上一轮核验点表、原始需求三者任一无法恢复，先按证据重建并标注 `[重建]`；仍无法确认就停下上报。
4. **一切改动可回溯**：每个改动必须映射到契约中的 `F#`（本轮反馈）或 `AC#`（原始验收）。映射不了就不做。
5. **每轮重读 drive 技能**：`/home/qiansenwei/workspace/Mine/.claude/skills/drive-task/SKILL.md` 以当前版本为准，不凭记忆；其硬规则与 G1–G4 继续生效。

## 1. 第一步：重建驱动契约（不改代码）

### 1.1 定位当前任务

按顺序取证，禁止猜：
1. `pwd`、`git rev-parse --git-dir`、`git rev-parse --git-common-dir`，两者必须不同，确认在隔离工作区。
2. `git branch --show-current` 匹配 `task/<ID>`；从分支名/目录名提取 `<ID>`。
3. 工作区不存在：按 `/home/qiansenwei/workspace/Mine/.claude/skills/drive-task/SKILL.md` 的重建规则恢复（`仓库内 workspaces/<ID>，即 /home/qiansenwei/workspace/Mine/workspaces/<ID>`、`task/<ID>`）；恢复不了就停下。
4. 读 `cd /home/qiansenwei/workspace/Mine && python3 tools/tasks.py show <ID>` 与 `docs/tasks/<ID>.md`，取得标题、验收标准、来源链接、基线。

### 1.2 恢复原始需求与上一轮核验点表

- **原始需求**：在对话历史中找用户最初触发 `/drive-*` 的那条消息，**逐字复制**，不改写、不摘要。
- **上一轮核验点表**：找最近一次 drive 交付输出的 `# / 检验点 / 预期结果 / 人工结果` 表。
- 对话历史缺失：用 `docs/tasks/<ID>.md` 的验收 + `link` 指向的文档重建，逐条标注 `[重建]` 与证据来源；仍不完整就停下向用户要，禁止编造。
- 原始需求与任务验收冲突：并列记录，交给第 2 步分类，不自行取舍。

### 1.3 落盘契约

写入 `<工作区>/.drive/contract.md`。**不得提交**：提交前跑 `git status --short`，`.drive/` 不得进入暂存区；禁止 `git add -A` / `git add .`；必要时把 `.drive/` 写入 `git rev-parse --git-path info/exclude`。

```md
# drive-after contract
- 所属 drive: /home/qiansenwei/workspace/Mine/.claude/skills/drive-task/SKILL.md | 生成时间/生成者
- 任务: <ID> / <标题> | 基线: <baseline> | 分支: task/<ID>
- 工作区: <绝对路径> | 看板执行目录: <cwd>
## 1. 原始需求（逐字）
> <用户最初那条消息>
## 2. 验收标准
- AC1: <逐字>
- AC2: ...
## 3. drive 硬规则（本轮必须遵守，从 /home/qiansenwei/workspace/Mine/.claude/skills/drive-task/SKILL.md 逐条摘录）
- [ ] ...
## 4. 上一轮核验点表
| # | 检验点 | 预期结果 | 人工结果 |
## 5. 本轮用户反馈（逐字）
- F1: <原文>
## 6. 分类与处置
| # | 反馈 | A/B/C/D | 对应 AC/F | 处置 | 状态 |
## 7. 漂移检查记录
| 时间 | 动作/派单 | 对应 F#/AC# | 结论 |
```

## 2. 反馈逐条分类（先写进契约第 6 节）

| 分类 | 含义 | 处置 |
|---|---|---|
| A 核验点失败 | 上一轮检验点未通过 | 直接修 |
| B 原验收范围内补充 | 仍属于当前 AC，只是没做全/做细 | 直接修 |
| C 范围变更 | 改变或扩大原验收标准 | 先在契约改写/新增 AC；**tasks.py 不支持改验收**，禁止手改 `docs/tasks/<ID>.md`、禁止 `remove + add` 绕过；需用户确认「并入当前任务（契约暂为唯一验收来源）」或「另开任务」 |
| D 新需求 | 与当前任务目标无关 | 用 `cd /home/qiansenwei/workspace/Mine && python3 tools/tasks.py add` 建新任务，不在当前任务实现 |

- 催促/情绪/临时想法：不改变目标。能映射到 `F#`/`AC#` 的照常处理；映射不了的列为「待决」，单独问一次。
- 分类拿不准：停下问一次，不猜。无人值守时段也只推进 A/B；C/D 记录 pending，等用户确认。

## 3. 每次动手/派单前的防漂移检查（四问，答不上就停）

1. 这一步对应哪条 `F#` 或 `AC#`？
2. 它属于原始需求还是本轮新增？新增是否已被确认为 B/C？
3. 改动文件是否在允许范围？是否触碰 main、基线、看板、无关任务？
4. 若不对应任何条目：立即停止，不改代码，记入契约「待决」。

四问有一问答不上，不派单、不改代码。

## 4. 子 agent 派单（防跑偏硬约束）

每个派单必须写明：工作区绝对路径、契约路径、契约摘要（目标/AC/禁止事项/允许改动范围）、本轮只处理的 `F#`。

```text
你在 <工作区绝对路径> 工作，只处理任务 <ID>。
先读 <契约路径>，动手前先复述四项：
1. 本次目标（对应 F#） 2. 验收标准（AC# 原文）
3. 禁止事项 4. 允许改动的文件范围
只处理：F<n> ...；允许改动：<文件/目录清单>。
禁止：改契约外文件；改目标或验收；新建任务；切换/新建分支；在 main 或主检出改动；
      手改看板/任务文件；提交 .drive/；顺手修范围外问题。
回报必须含：
A. 改动 ↔ 契约条目（F#/AC#）逐条对应
B. scope check：实际改动文件 vs 允许范围，逐个标注 in/out
C. 证据：命令 + 原始输出 / 文件:行号
D. 结论、遗留、需主会话决策的问题
缺 A 或 B → 回报无效，会被原样重派。
```

- 缺复述或缺 scope check 的回报无效，原样重派；主会话不得替子 agent 补写。
- 子 agent 发现范围外问题：只记录上报，不许顺手修、不许新建任务、不许改契约。
- 分工按 `代码/定位/评审/验证按 build-pipeline、bugfix-pipeline 既有子 agent 分工；review/verify 独立派单；git 操作可派 git-ops`；review/verify 必须独立于写码 agent。

## 5. 修复执行（沿用原 drive 流程）

- 只在原任务工作区/分支修：`仓库内 workspaces/<ID>，即 /home/qiansenwei/workspace/Mine/workspaces/<ID>` / `task/<ID>`；禁止在 main 或主检出改任务代码。
- 工作区已删除/已合并：按 `/home/qiansenwei/workspace/Mine/.claude/skills/drive-task/SKILL.md` 重建；原分支已删则从最新基线重建同名分支，并在契约记录「重建」。禁止强推基线。
- 看板只走 CLI：`cd /home/qiansenwei/workspace/Mine && python3 tools/tasks.py`。执行目录：必须在主检出根执行（看板属主线），不要在工作区里跑。修复开始 `set <ID> --status doing`；出表前 `set --status review`；`done` 口径按原 drive 技能。
- 每块完成按原提交前缀 `git commit` 并 `git push` 到任务分支；禁止 force-push 基线。
- 只做 A/B；C/D 未确认前不落地，不借修复之名扩大范围。
- 质量门必须重跑原入口，不得以「只改了一点」跳过：需求/新功能走 build-pipeline 审阅门 >=90 + 测试门 0 失败 0 跳过；缺陷走 bugfix-pipeline >=80 + 先红后绿；改动文件过 mcp__syntax__check；门控在工作区内跑。
- 收尾顺序沿用 drive 技能：变基 → 静态自检 → 质量门 → 合并 → 推送 → 清理工作区/分支 → 看板 review。工作区内变基后：git -C /home/qiansenwei/workspace/Mine merge --no-ff task/<ID> → git -C 仓库根 push origin <基线> → status 无 ahead → worktree remove workspaces/<ID> → branch -d task/<ID>。
- 设备/装机验证入口：tools/check-device-free.ps1（PowerShell 未安装时按 device-connect 迁移阻塞处理）+ device-connect 技能；真机优先，忙/不可用走 AVD。

## 6. 结束输出（三张表，缺一不可）

### 6.1 用户反馈 → 改动 → 证据 → 状态

| # | 反馈原文 | 分类 | 契约条目 | 改动 | 证据（命令/输出/文件:行号） | 状态 |
|---|---|---|---|---|---|---|

### 6.2 原始验收标准覆盖表

| AC# | 原始验收标准（逐字） | 当前证据 | 状态 |
|---|---|---|---|

状态只用「已满足 / 未满足 / 部分 / 待决」。**任一 AC 未满足，不得宣称完成，不得置 done。**

### 6.3 本轮新核验点表（下一轮 `/drive-after` 的输入）

沿用 drive 技能的强制表格：`# / 检验点 / 预期结果 / 人工结果`，至少含自动门、用户可见行为、回归风险；UI/真机按原技能加对比项。

表外必须给：任务 ID、任务分支、基线分支、远端提交号、改动文件清单、`git status --short` 为空、工作区清理证据、未决 C/D 清单。表出完即停下等用户逐条回填；G1 无人值守时段按 G1 执行。

## 7. 失败与停下（一律不猜、不扩大范围）

| 情况 | 做法 |
|---|---|
| 找不到任务 ID / 工作区 | 按 drive 技能重建；仍无法确认就停下要用户指认 |
| 找不到上一轮核验点表 | 从对话/任务记录重建并标 `[重建]`；仍缺就停下 |
| 原始需求缺失或与验收冲突 | 并列记录，停下问一次，不自行取舍 |
| C/D 未确认 | 不动代码；更新契约后问用户；无人值守时只记录 pending |
| 子 agent 回报缺复述/scope check | 原样重派，主会话不代补 |
| 子 agent 改了范围外文件 | 停止合并，要求回退或重派，记录违规 |
| 看板 CLI 失败 | 停下贴 stderr，不手改任务文件 |
| 质量门红 | 回同一任务修，不带红合并 |
| 需要强推或冲突复杂 | 停下上报，禁止 force-push 基线 |
| 用户催促/不满/临时想法 | 映射回契约；映射不了的列待决，不改变原目标 |

## G1–G4（完整原文以 `/home/qiansenwei/workspace/Mine/.claude/skills/drive-task/SKILL.md` 末尾为准，以下为执行要点）

### G1 无人值守：自行裁定
- 每日 12:00–14:00、21:30–次日 09:00，可自动判定的验收直接跑、直接下结论；需人眼的给「agent 裁定结论」并标「待人工复核（无人值守）」，继续推进不阻塞。
- 不放宽红线：禁止 force-push 基线、绕过质量门、手改看板、伪造证据；高风险且无法自动验证的操作停下记录。
- 跨时段时单列「无人值守自行裁定清单」。

### G2 团队模式：主会话只协调
- 任何修复都必须多 agent 交付；主会话不读代码分析、不写码、不跑编译测试、不审 diff，只维护契约、派单、记录看板、汇报。
- 子 agent 结论矛盾或证据不足，派新 agent 复核，主会话不下场裁决。派单模板见第 4 节。

### G3 天工台：先合并，再同步
- 一个需求只对应一个天工台工作项；子步骤写进同一任务，不单独建项；重复项合并/关闭。
- 本仓库 tasks.py 无 sync 子命令；天工台关联按现有 MCP/人工机制同步，失败如实列 pending
- 同步失败必须如实回报，不静默丢弃、不谎报已同步。

### G4 安装测试：按仓库参数中的 DEVICE_ENTRY 选择载体
- 设备/运行载体以仓库参数 `DEVICE_ENTRY` 与 drive 技能为准：真实设备可用时优先真实设备；不可用/被占用/无人值守时才用模拟器或该仓库支持的离屏验证。
- 回报必须注明实际载体（`真机 <型号>` / `AVD <名称>` / `桌面 <入口>` 等）；模拟器或离屏结论不得冒充真实设备结论；入口只走 `DEVICE_ENTRY`。
