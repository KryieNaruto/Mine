---
name: drive-task
description: 当用户给出一条需求、要求拆成可验收任务并逐条交付时使用。需求 → 任务看板 → 申领 → workspaces/<ID> 隔离工作区 → 实现 → 审阅/测试门 → 合入 main → 推送 → 人工检验点表。触发于「按任务拆解推进」「开任务看板」「一个任务一个工作区」这类请求。
---

# /drive-task · 需求驱动交付

用户输入：`/drive-task <需求描述>`

**位置说明**：本技能在仓库根 `.claude/skills/drive-task/`；下文 `<Mine 根>` = 本仓库根目录。

## 硬规则（违反即停下上报）

0. **基线分支只能由用户确认**：默认 `main`；用户指定别的分支就用它。当前不在基线分支 →
   先停下问用户，**不要**自作主张切换或新建分支。禁止在 `<Mine 根>` 主线直接改任务代码。
1. **任务文件只能走 CLI**：`docs/tasks.md`、`docs/tasks/*.md` 只能通过
   `python3 tools/tasks.py` 读写，禁止手工 Edit/Write。命令行**一律在 `<Mine 根>` 执行**
   （看板属于主线，不属于任务分支），不要在工作区里跑。
2. `add / claim / set / remove` 内建 git 同步（`pull --rebase --autostash` → 写 →
   `commit` → `push`）。任一步失败 → **停止**，把 stderr 原文贴给用户，不得手工改任务文件绕过。
3. **一个任务一个工作区**：`<Mine 根>/workspaces/<任务ID>`，分支 `task/<任务ID>`，
   从基线分出。`workspaces/` 已写进 `.gitignore`，工作区内容不进版本库。
   申领后立刻开工，不再等用户确认。
4. **拆解前定点读**：`AGENTS.md`、`docs/`、相关子项目入口。不要通读整个仓库；
   查符号用 LSP（workspaceSymbol → Read 目标段落），查配置/字符串才用 rg。
5. **编译 / 测试 / 装机只走项目既有入口**：`tools/`、`MagicBlocks` 的 CMake/Android 构建入口、
   `tools/check-device-free.ps1`（当前依赖未安装的 PowerShell，迁移待补齐）、`device-connect` 技能。
   禁止手拼 gradle / adb 长命令。
6. **质量门复用现有流水线**：需求/新功能走 `build-pipeline` 的审阅门（≥90）+ 测试门
   （0 失败 0 跳过）；缺陷走 `bugfix-pipeline`（≥80 + 先红后绿回归用例）。
   门控在工作区内跑；本技能开的 `workspaces/<ID>` **就是**它们的隔离工作树，
   不另开 `.claude/worktrees/`。
7. **要人工给结论的功能，先合入 main 再交人验**：完成「变基 → 合入 → 推送」，
   把远端 main 提交号写进交付说明；禁止让人验只存在于任务分支或工作区里的包。
8. 涉及 UI 遵守 `AGENTS.md` 规则 5（不用说明性灰色小字）；涉及真机遵守规则 4
   （先跑 `tools/check-device-free.ps1`，exit 1/2/3 停手，真机忙走 AVD；该脚本当前因
   PowerShell 未安装而不可运行，按 `device-connect` 的迁移阻塞处理）。
9. **单点证据不得下结论**（`AGENTS.md` 规则 7）：结论区分【已证实】/【推断】。

## 步骤

1. **确定基线**：用户确认的 `main`（或用户指定分支）。不在基线 → 停下问用户，不要开工。
2. **读上下文（定点，不通读）**：
   - `AGENTS.md` 与本任务相关的规则
   - `docs/` 里对应说明（没有就跳过，不硬读）
   - 相关子项目的现有实现：LSP `workspaceSymbol` 定位 → `Read` 目标段落
3. **拆解**：3–7 个可独立验收的任务。每个写清：
   - ID：复用子项目前缀（MagicBlocks=`MB1`、EasyPainter=`EP1`、StickyNotes=`SN1`、
     HelloAndroid=`HA1`、跨项目/缺陷=`BUG1`）；子任务用 `父-序号`（如 `MB1-2`）
   - **基线分支**（整批任务同一个基线）
   - 标题
   - 验收标准（一条，可执行、可判定）
   - 来源（文件路径 / issue / 需求原文锚点）
4. **建任务**（逐个执行，必须带 `--version`）：
   ```bash
   cd <Mine 根>
   python3 tools/tasks.py add --id <ID> --title "<标题>" --accept "<验收>" --link "<来源>" --version <基线分支>
   ```
5. **确认看板**：`python3 tools/tasks.py list`，把结果原样贴给用户（ID / 基线 / 标题 / 验收）。
6. **选第一个**：阻塞别人的先做 → 用户标 P0 的 → ID 字典序。
7. **申领 + 建工作区**（顺序固定）：
   ```bash
   cd <Mine 根>
   python3 tools/tasks.py claim <ID> --owner <名字>        # 先申领；失败即停
   git worktree add workspaces/<ID> -b task/<ID> <基线分支>
   cd workspaces/<ID>
   git rev-parse --git-dir && git rev-parse --git-common-dir   # 两者必须不同
   git -C <Mine 根> check-ignore -q workspaces/<ID>            # exit 0 = 已被忽略
   ```
   - **工作区目录名 = 任务 ID，一字不差**（`MB1` 就叫 `MB1`，不叫 `wt-MB1`）。
   - `workspaces/<ID>` **已存在** → 直接 `cd` 进去继续，**不要重建、不要删**。
   - `git worktree add` 报分支已存在 → `git worktree add workspaces/<ID> task/<ID>` 复用，
     不要 `-B` 强建。
   - 之后所有代码改动都只在这个工作区里。
8. **开工**：
   - 遵守 `AGENTS.md` 与相关子项目约定（MagicBlocks 的 Vulkan/UI 规范、规则 5/6）。
   - 按任务类型走对应流水线的执行/门控阶段（`build-pipeline` ③④ 或 `bugfix-pipeline` ④⑤），
     派发 subagent 时**必须写明工作区绝对路径**。
   - 每完成一块就 `git commit`（`feat(<ID>): …` / `fix(<ID>): …`），
     并 `git push -u origin task/<ID>`。
9. **收尾 + 合入 + 出检验点表**（顺序不可颠倒）：
   1. **变基到最新基线**：`git fetch origin && git rebase origin/<基线>`；冲突在任务分支解决。
      变基后只能 `git push --force-with-lease origin task/<ID>`；**严禁强推 main**；
      冲突复杂就 `git rebase --abort` 停下上报。
   2. **静态自检**：改动文件过 `mcp__syntax__check`；`.ts/.tsx/.vue` 以 LSP diagnostics 为准；
      `git diff` 逐处核对改动落点。
   3. **审阅 + 测试门**（硬规则 6）：全绿才继续，不绿回工作区修。
   4. **合入并推送**：
      ```bash
      git -C <Mine 根> merge --no-ff task/<ID>
      git -C <Mine 根> push origin <基线分支>
      git -C <Mine 根> status -sb        # 必须无 ahead
      ```
      冲突/推送失败 → 停下如实报告阻塞，**不得** `--force`，也不得标记完成。
   5. **删除工作区**（推送成功后再删）：
      ```bash
      git -C <Mine 根> worktree remove workspaces/<ID>
      git -C <Mine 根> branch -d task/<ID>
      ```
      `git worktree list` 必须只剩主工作区；临时目录残留即收尾未完成。
   6. **置 review**：`python3 tools/tasks.py set <ID> --status review`
   7. **输出检验点表**（强制表格，序号 1~n，按人工操作顺序排）：

      | # | 检验点（在哪点、做什么） | 预期结果 | 人工结果 |
      |---|---|---|---|
      | 1 | 编译/构建命令（与第 3 步同一入口） | 编译通过 | ☐ |
      | 2 | 用户可见行为（验证本需求本身） | … | ☐ |
      | 3 | 回归风险（相邻功能一条） | … | ☐ |

      - 每条必须能独立判定；**禁止**「看起来正常」「功能可用」这类措辞。
      - 必含三类：① 编译/测试证据 ② 用户可见行为 ③ 回归风险。
      - 涉及 UI/真机的再加一条对比/截图检验点，按「哪个方向 / 哪一侧 / 哪个元素 / 差多少」判定。
      - 表格外再给：任务 ID、远端基线提交号、改动文件清单、`git status --short` 为空、
        工作区已删除证据。
   8. **停下等人工逐条回填**：不要自行下结论，也不要先开下一个任务。

10. **根据人工回填继续**：
    - **全部通过** → `python3 tools/tasks.py set <ID> --status done` → 回第 6 步取下一个任务。
    - **任一条失败** → 只回该任务修：工作区还在就原地改；已删就重建 `task/<ID>`。
      修完重新走 9.1–9.8 出新表，**不许带着失败开下一个任务**。
    - 回填结果原样贴回回报，失败项写清下一步动作，不许改写成「基本通过」。

    **`done` 的口径**：人工回填「全部检验点通过」即视为人工确认，此时由 agent 置 `done`；
    回填之前**不得**置 `done`，也不得跳过未回填的任务继续下一个。

## 失败处理

| 情况 | 做法 |
|---|---|
| `add` 报 ID 已存在 | 不覆盖，改用 `claim` 或换 ID |
| `claim` / `set` 报 pull / commit / push 失败 | 停下，贴 stderr，不手工改任务文件 |
| 文档里查不到该功能点 | 不要猜；问用户是新增功能还是文档缺漏 |
| 需求无法拆成可验收任务 | 只拆到能拆的，剩余写进任务描述并问用户一次 |
| `workspaces/<ID>` 已存在但不是 git worktree | 停下上报，**不要**删除或覆盖用户的目录 |
| `git worktree add` 报分支已存在 | 说明该任务分支已建过：复用，不要 `-B` 强建 |
| 人工回填有检验点失败 | 只回该任务修复并重走 9.1–9.8，**不许开下一个任务** |
| 人工还没回填检验点表 | 不许自判 `done`、不许继续下一个任务；停下等人 |
| 编译/测试在合并后才暴露 | 回该任务 ID 修，不在别人任务里顺手改 |