# t37 —— 重录 4 张 stack golden + 补文档（`81ff884` 藏起来的语义变更）

> **提交区间**：`5188779`（基线，也是本报告分支的 merge-base）
> → `e258e42` → `87a9685` → `99c132a` → `124e63c` → `6ee4676`（共 5 个提交）。
>
> 分支：`t37-golden-regen`。**注意：这条分支截至本目录落盘时尚未合进
> `refactor/baseline-20261114-201737`**，所以本文描述的 golden 重录不在主线工作树里。
> 本报告 §17.6 里那一行「（待填）」就是最终落成的 `6ee4676`。
>
> 落盘说明：本文是 `.probe-tmp/t36/golden-regen.md` 的原样拷贝，**正文一字未改**，
> 只有这一栏是新加的。

**结论**：4 张 golden 已重录，`StackGolden.*` 6/6 全绿，负向对照恰好 4 条全红（判别力保留）。
文档已补。核对 `tests/data/README.md` 的录制表，查出 **5 处不一致（F1–F5）**。
另外报告 3 件我必须先说的事：**我的第一次成果被别人抹掉了**、**旧 `inner_off` 有独立缺陷**、
**主检出出现了一个假的裸构建目录**。

---

## 0. 先报三件异常（都不是我造成的，但影响可信度）

### 0.1 我的第一次成果被并发会话的 `git checkout` 整体抹掉

时间线（全部来自 `git reflog`，原始输出）：

```
5188779 HEAD@{2026-11-17 10:00:53 +0800}: commit: fix(l1-l2): 描述符集按「本帧这条管线」分份写，修掉盲目写当前槽
d7e9225 HEAD@{2026-11-17 10:03:35 +0800}: checkout: moving from refactor/baseline-20261114-201737 to 5188779~1
```

- 我在 **10:00:25** 把重录的 4 张 golden 写进 `MagicBlocks/tests/data/`，把 README 也改好。
- **10:00:53** 另一会话提交 `5188779`（8 个后端/测试文件，**不含** `tests/data`）。
- **10:03:35** 同一分支上有人 `git checkout 5188779~1`，**把工作区整体退回 `d7e9225`**。
  我 10:00:25 写的 golden 与 README 全部被还原，`git status` 变空，**没有任何 stash 或提交留下**。
- 10:03:43 我在不知情的情况下全量重建，于是"干净源码 + 旧 golden" → 4 条红。
  **这一步差点让我得出"重录无效"的错误结论。**

核实过：`5188779` 里 `golden_l4_stack_basic.png` 的 blob 仍是 `8721aea1...`（`2d9bbf1` 的版本），
`README.md` 里没有我写的那节 —— 我的改动**没有**被那个提交收进去。

**我的应对**：改用独立 worktree `.probe-t37/wt`（`git worktree add --detach`），
不再碰主检出。所有后续构建/验证都在里面，已于 `e258e42` 落盘到分支 `t37-golden-regen`。

**建议**：这条分支上至少有 2 个会话并行写。t36 我报过的「7 个后端文件 + 2 个测试文件变 M」
和这次的 `checkout` 是同一源的继续。**任何人跑基线前必须先确认主检出 HEAD 与工作区归属。**

### 0.2 主检出内有一个**假的裸构建目录**（`MagicBlocks/` 根目录本身）

`MagicBlocks/build.ninja`、`MagicBlocks/CMakeCache.txt`、`MagicBlocks/CMakeFiles/`、
`MagicBlocks/magicblocks_*.exe`（含 `magicblocks_test.exe`）**直接躺在源码目录里**，
mtime `2026-11-16 13:27–13:28`，`git status` 显示为 `??`（未跟踪）。

**危害**：在 `MagicBlocks/` 下执行 `cmake --build .` 或 `ninja`（不带 `-C`）会命中这个目录，
用一份**过期且与源码不同步**的构建产物跑测试。我这次就误跑过一次
（`ninja -C build-t34` 之外的一次 `ninja -v magicblocks`，报 `cstdint` 找不到，
因为那个目录里的编译命令没带 MSVC 的 INCLUDE）。

**不是我的操作**（我的构建目录只有 `build-t34` 和 `.probe-t37/wt/MagicBlocks/build-t37`）。
建议清掉，或至少在 `.gitignore` 里显式挡住 `MagicBlocks/{build.ninja,CMakeCache.txt,CMakeFiles/}`。

### 0.3 `build.ps1` 的相对路径坑（t36 报过，这次又踩到）

`-BuildDir` 是相对路径时按 `Join-Path $mb $BuildDir` 解析，`$mb` 已经是 `.../MagicBlocks`。
在 `MagicBlocks/` 下执行 `-BuildDir "build-t34"` 是对的，但如果 cwd 再深一层就会双嵌套。
**一律传绝对路径**，我这次全程用绝对路径。

---

## 1. 重录 4 张 golden

### 1.1 数据

| 案例 | 尺寸 | 背景占比 | 颜色种数 | 重录后 SHA256(前16) | 旧 SHA256(前16) | 两次运行 |
| --- | --- | --- | --- | --- | --- | --- |
| `basic` | 320x200 | 90.35% | 52 | `0B4EAC25DA394AC2` | `AAC7E34DB20BD39A` | 相同 |
| `no_overlay` | 320x200 | 93.45% | 6 | `8428A3B1F4475228` | `AF4D23888D3C4BF9` | 相同 |
| `inner_off` | 320x200 | 90.35% | 39 | `F1270176E9030428` | `E65DA0BBB656470B` | 相同 |
| `by_layer` | 320x200 | 90.35% | 89 | `ECE0FB5E4598F647` | `8424C5EC33A5987C` | 相同 |

**背景占比与颜色种数四项与 2026-11-11 首版完全一致** —— 这独立证明
`81ff884` 的改动只换了行序、没有改内容（整数集合不变，只是行排列变了）。

生成环境：Windows + SwiftShader（历史环境，`$env:TEMP\t1-swiftshader` 下的 ICD；本机已不再提供软件光栅），
清屏色 `#0f121a`，CLI 为 `.probe-t37/wt/MagicBlocks/build-t37/magicblocks-l3-cli.exe`。

### 1.2 全绿原始输出（`--gtest_filter=StackGolden.*`）

```
[==========] Running 6 tests from 1 test suite.
[----------] 6 tests from StackGolden
[ RUN      ] StackGolden.GoldenFilesExistAndDecode
[       OK ] StackGolden.GoldenFilesExistAndDecode (9 ms)
[ RUN      ] StackGolden.BasicMatchesGoldenWithStructure
[       OK ] StackGolden.BasicMatchesGoldenWithStructure (436 ms)
[ RUN      ] StackGolden.InnerPassOffMatchesGoldenWithStructure
[       OK ] StackGolden.InnerPassOffMatchesGoldenWithStructure (290 ms)
[ RUN      ] StackGolden.ByLayerMatchesGoldenWithStructure
[       OK ] StackGolden.ByLayerMatchesGoldenWithStructure (350 ms)
[ RUN      ] StackGolden.GridOverlayChangesPixels
[       OK ] StackGolden.GridOverlayChangesPixels (708 ms)
[ RUN      ] StackGolden.NoOverlayMatchesGoldenWithStructure
[       OK ] StackGolden.NoOverlayMatchesGoldenWithStructure (314 ms)
[----------] 6 tests from StackGolden (2110 ms total)
[==========] 6 tests from 1 test suite ran. (2110 ms total)
[  PASSED  ] 6 tests.
```

（有 `[==] 6 tests from 1 test suite ran.` 汇总行 + `PASSED` 行，确认跑完整。）

### 1.3 负向对照：把读回翻转加回去，四条**恰好**全红

方法（每一步都验了前置/后置条件，防"负向脚手架自己坏了"）：

1. `mutate_readback.py apply` —— 按字节插入原循环，前后断言锚点**恰好出现 1 次**、
   替换后字节确实变了。`git diff --stat` = `5 ++++-`（4 插入 1 删除），无编码损伤。
2. 后置检查：`Select-String "rows - 1 - y"` → `YES line 382`（**确认文件真的变了**）。
3. `ninja -t clean` → `Cleaning... 153 files.`（`#deps` 全断，不存在增量漏编）。
4. `tools/build.ps1` 全量重建 → `[152/152] Linking CXX executable magicblocks_test.exe`。

结果：

```
[==========] Running 6 tests from 1 test suite.
[ RUN      ] StackGolden.GoldenFilesExistAndDecode
[       OK ] StackGolden.GoldenFilesExistAndDecode (10 ms)
[ RUN      ] StackGolden.BasicMatchesGoldenWithStructure
...magicblocks_l4_stack_golden_test.cpp(245): error: Expected: (ratio) < (0.01), actual: 0.11221875000000001 vs 0.01
[  FAILED  ] StackGolden.BasicMatchesGoldenWithStructure (408 ms)
[ RUN      ] StackGolden.InnerPassOffMatchesGoldenWithStructure
...error: Expected: (ratio) < (0.01), actual: 0.10796875 vs 0.01
[  FAILED  ] StackGolden.InnerPassOffMatchesGoldenWithStructure (287 ms)
[ RUN      ] StackGolden.ByLayerMatchesGoldenWithStructure
...error: Expected: (ratio) < (0.01), actual: 0.11403125 vs 0.01
[  FAILED  ] StackGolden.ByLayerMatchesGoldenWithStructure (353 ms)
[ RUN      ] StackGolden.GridOverlayChangesPixels
[       OK ] StackGolden.GridOverlayChangesPixels (651 ms)
[ RUN      ] StackGolden.NoOverlayMatchesGoldenWithStructure
...error: Expected: (ratio) < (0.01), actual: 0.070093749999999996 vs 0.01
[  FAILED  ] StackGolden.NoOverlayMatchesGoldenWithStructure (298 ms)
[----------] 6 tests from StackGolden (2009 ms total)
[==========] 6 tests from 1 test suite ran. (2010 ms total)
[  PASSED  ] 2 tests.
[  FAILED  ] 4 tests, listed below:
[  FAILED  ] StackGolden.BasicMatchesGoldenWithStructure
[  FAILED  ] StackGolden.InnerPassOffMatchesGoldenWithStructure
[  FAILED  ] StackGolden.ByLayerMatchesGoldenWithStructure
[  FAILED  ] StackGolden.NoOverlayMatchesGoldenWithStructure
 4 FAILED TESTS
```

**恰好 4 条红的都是读 golden 的那 4 条**；`GoldenFilesExistAndDecode`（只解码）与
`GridOverlayChangesPixels`（只比本次运行的两张图）不受影响 —— 这正说明红的来源是
**像素比对**，不是别的偶发原因。

**还原后**：`git checkout -- vulkan_target.cpp` → `ninja -t clean`（153 files）→ 全量重建
→ 再跑 **6/6 全绿**（见 §1.2）。

### 1.4 相邻用例没有被连累

```
--gtest_filter=StackRender.*:StackSnap.*:StackSweep.*:InnerPass*:GridOverlay*
[  PASSED  ] 29 tests.
```

---

## 2. 现象更正：不是"下移 22px"，是整幅镜像

```
A(实际) bbox: x=[61,258] y=[66,157]
B(golden) bbox: x=[61,258] y=[42,133]
direct diff(A,B): {'diff_px': 7182, 'ratio': 0.11221875, 'max_delta': 235}
diff(flipV(A),B): {'diff_px': 0,    'ratio': 0.0,         'max_delta': 0}
```

x 区间完全相同、翻转后 **0 像素差**。"下移 22px" 是镜像后中心点位移的视觉近似
（`199-133=66`、`199-42=157`）。

`81ff884` 的 `vulkan_target.cpp` 函数体内**已经有**一段
`【2026-11-14 修正：这里**不能**翻行】` 的注释，把理由（Vulkan origin 左上角 +
`make_perspective` 已翻一次）写了进去。**但那段注释不在提交说明里** —— 这正是
"藏起来"的机制：理由在代码里，历史里看不见。

---

## 3. 文档：`MagicBlocks/tests/data/README.md`

### 3.1 补进去的内容

- **「读回行序语义变更（`81ff884`）」**：症状、根因 diff 原文、为什么方向是对的
  （两条独立理由）、为什么不自洽的是旧 golden、"怀疑 golden 对不上时先查这张表"。
  附负向对照的原始判据行。
- **「全部 golden 的录制提交 × 读回行序语义」对照表**：11 个 golden 文件逐个
  `git log --diff-filter=AM` 核对。
- **「排查踩过的坑」**：镜像 vs 平移的判据、`front_face` 变异无效、相机参数无关、
  t35 的 `(6,4,6)->(0,0,0)` 是 `cmd_blocks` 的相机、提交说明不可信、以及 §4 的 inner_off 缺陷。
- **重录记录表**：为什么重录 / 生成命令 / 环境 / 验证 / 负向对照 / 未改动项。
- **重生成命令修正**：原命令里的 `build-fvx\` **已不存在**，照抄必失败。
  补了当前可用流程（先出到临时目录、两次 SHA256、核对结构、再覆盖），
  原命令保留但标注"只为记录当初怎么生成的"。

### 3.2 核对出的不一致（F1–F5，**只记录，未擅自修改**）

| # | 文件 | README 写的 | git 里的真相 | 性质 |
| --- | --- | --- | --- | --- |
| **F1** | `golden_l2.png` | 「**2026-11-11** 重新签发过一次」 | 只在 `fe06dd7`（**2026-11-12 14:00:09**）改过一次；`2d9bbf1`（11-11 14:21）没碰它 | 日期差一天，基线本身没错 |
| **F2** | `golden_ui.png` | 「同期**补齐**了此前缺失的」 | `20dd05e`（11-03）**就有了**；`2d9bbf1` 是 `Bin 307528 -> 307528` **覆盖** | 措辞误导；且 `2d9bbf1` 提交说明没提改过它 |
| **F3** | `golden_l0.png` | 「2026-11 更新（L1 落地时重生成）」 | 全部历史只有 `20dd05e` 一次 `A`，**从无 `M`** | **未决**：要么重生成后逐字节相同、要么那次重生成没落库 |
| **F4** | `golden_fsk_{persp,ortho,region}.png` | 「2026-11-11 补三份」 | `2d9bbf1` 唯一一次 | **与 stack 同提交、同语义，同样可能不自洽**；但我**没实测**过 `SketchGolden.*` 在这版代码下的过/不过，不下结论 |
| **F5** | `golden_blocks.png` (1.0 MB) | **README 里完全没有** | `81ff884` 引入（连同 `golden_blocks_script.txt`、`bad_blocks_script.txt`） | 未登记；录在"不翻转"语义下所以自洽，但生成命令/判据/用它的用例全无记录 |

F1 的证据（原始输出）：

```
=== golden_l2.png history ===
fe06dd7 2026-11-12 14:00:09 +0800 fix(camera): 相机改为自由四元数绕点旋转，360 度无死角且永远跟手
20dd05e 2026-11-03 19:22:39 +0800 feat(magicblocks): SDK 落地 L0/L1/L2 + 计算类依赖入池 + R1 定位裁定

=== git show --stat fe06dd7 -- MagicBlocks/tests/data ===
 MagicBlocks/tests/data/README.md     |  10 ++++++++++
 MagicBlocks/tests/data/golden_l2.png | Bin 307528 -> 307528 bytes
```

F2 的证据：

```
=== golden_ui.png history ===
2d9bbf1 2026-11-11 14:21:53 +0800 feat(magicblocks): 完成 F-SK/F-VX 玩法、修复 MSAA 全链路、UI 布局与天空盒接入
20dd05e 2026-11-03 19:22:39 +0800 feat(magicblocks): SDK 落地 L0/L1/L2 + 计算类依赖入池 + R1 定位裁定

=== git show --stat 2d9bbf1 -- MagicBlocks/tests/data ===
 MagicBlocks/tests/data/golden_ui.png | Bin 307528 -> 307528 bytes
```

F3 的证据：`golden_l0.png` 的 `--diff-filter=AM` 输出只有一行 `20dd05e ... A`。

**这 5 处我都只写进 README 的"不一致"小节，没有改原有叙述、没改 fsk 基线** ——
改叙述属文档修正、改 fsk 属重录，二者都超出本任务裁定范围，需要单独裁。

---

## 4. 额外发现：旧 `inner_off.png` 有**独立**缺陷，不能用"翻转"解释

负向对照时发现：把翻转加回去后，

| 案例 | mutated 输出 vs 旧 golden（直接） | vs 旧 golden（翻转后） |
| --- | --- | --- |
| `basic` | **0 px** | 7182 px |
| `no_overlay` | **0 px** | 4486 px |
| `by_layer` | **0 px** | 7298 px |
| **`inner_off`** | **4173 px** | **7748 px（更远）** |

`basic`/`no_overlay`/`by_layer` 三张在"加回翻转"后**与旧 golden 逐像素完全一致** ——
这独立复现了 `2d9bbf1` 的行为，是 `81ff884` 是唯一语义变更源的又一条硬证据。

但 **`inner_off` 复现不了**：直接比 4173 px、翻转后反而更远（7748 px）。
说明旧 `inner_off.png` **不是**用"多翻一次"那版代码录的，还叠加了别的差异
（疑似录制时 `--inner-pass` 的参数形态与现在不同）。

补充交叉验证 —— `mut_inner_off` 与 `mut_no_overlay` 的关系：

```
mut_inner_off vs mut_no_overlay:  direct diff = 2055 px
new  inner_off vs new  no_overlay: direct diff = 2055 px   <- 完全相同的数字
```

即当前代码下 `inner_off` 与 `no_overlay` 差 2055 px，与改前一致；而**同为 2d9bbf1 产物**
的 `old_inner_off` 与 `old_no_overlay` 并不成立同样的关系。**旧 `inner_off` 是脏数据。**

重录后无影响（新 `inner_off` 与当前代码自洽，6/6 全绿），但**若有人回头考古
`2d9bbf1` 的 `inner_off`，别指望用"翻转"解释它** —— 已写进 README 的"踩过的坑"第 5 条。

---

## 5. 改动清单

提交 `e258e42`（分支 `t37-golden-regen`，基于当前 HEAD `5188779`）：

```
M  MagicBlocks/tests/data/README.md                   | 214 ++++++++++++++++++++-
M  MagicBlocks/tests/data/golden_l4_stack_basic.png   | Bin 256283 -> 256283 bytes
M  MagicBlocks/tests/data/golden_l4_stack_by_layer.png| Bin 256283 -> 256283 bytes
M  MagicBlocks/tests/data/golden_l4_stack_inner_off.png| Bin 256283 -> 256283 bytes
M  MagicBlocks/tests/data/golden_l4_stack_no_overlay.png| Bin 256283 -> 256283 bytes
 5 files changed, 206 insertions(+), 8 deletions(-)
```

**未改动**：`81ff884`（历史不可改写）、`golden_fsk_*`、`golden_l0/l2/ui/blocks`、
任何源码或测试代码（`git status -- MagicBlocks/src MagicBlocks/tests/*.cpp` 为空）。

README 编码核对：25344 字节，**无 BOM**（首字节 35,32,76），无 NUL，UTF-8 strict 解码通过。

---

## 6. 辅助脚本（在 `.probe-t36/`，未入库）

| 文件 | 用途 |
| --- | --- |
| `golden_metrics.py` | 复算 README 表的三列（背景占比 / 颜色种数 / SHA256 前 16），定义与测试的 `is_bg` 一致（tol=6，清屏色 15,18,26），颜色种数按整图 RGB24 去重 |
| `mutate_readback.py` | 按字节插入/移除翻转循环，前后断言锚点唯一，**不碰编码**（我最初用 PowerShell 文本替换把中文注释弄坏了，已回滚重做） |
| `pngdiff.py` | t36 写的 stdlib PNG 解码，给 bbox + direct diff + flipV diff |

---

## 7. 待裁定 / 留给下一个人

1. **F1/F2/F3**：3 处叙述需要修（F3 还要先跑一次 `l0-cli` 比对才能定性）。
2. **F4**：`golden_fsk_*` 三张是否也需要重录 —— 需要先跑 `SketchGolden.*` 看红不红。
3. **F5**：`golden_blocks.png` 需要补登记。
4. **§0.2 的假构建目录**：`MagicBlocks/` 根下那批 `build.ninja`/`CMakeCache.txt`/`*.exe`
   建议清掉并在 `.gitignore` 挡住。
5. **§0.1 的并发 checkout**：这是第三次观测到主检出被并发写入。
   我这次靠 worktree 绕过，但**分支上任何人 `git checkout` 都会抹掉别人未提交的工作**。

---# 第二批（captain 2026-11-17 裁定后）：F1/F2/F3/F4/F5 + 假构建目录

提交 **`87a9685`**（在 `e258e42` 之上，同一分支 `t37-golden-regen`）。
只改两个文件：`MagicBlocks/.gitignore`、`MagicBlocks/tests/data/README.md`。

## 8. F4 实测 —— 结论是**不重录**，而且挖出了比 F4 本身更严重的东西

### 8.1 第一次跑 F4 就撞上假绿

```
$ magicblocks_test.exe --gtest_filter=SketchGolden.*
[==========] Running 0 tests from 0 test suites.
[==========] 0 tests from 0 test suites ran. (0 ms total)
[  PASSED  ] 0 tests.
```

**0 条用例也会「PASSED」。** 这正是 `build.ps1` 顶部注释警告过的那种形态。

### 8.2 为什么是 0 条：`81ff884` 删掉了用例登记

```
$ Select-String -Path MagicBlocks/CMakeLists.txt -Pattern "l4_sketch"
  L842: tests/magicblocks_l4_sketch_canvas_test.cpp          <- 只有 canvas 那条

$ git log --oneline -S "tests/magicblocks_l4_sketch_test.cpp" -- MagicBlocks/CMakeLists.txt
81ff884 refactor(baseline): 固化重构前工作区快照（t1~t8 修正路线起点）
b98a02f feat(l0-l3): 落地渲染引擎 L0-L3 全层 + L4 首个玩法 F-SK 魔法涂鸦

$ for c in b98a02f 2d9bbf1 fe06dd7 HEAD; do
    git show $c:MagicBlocks/CMakeLists.txt | grep -c magicblocks_l4_sketch_test.cpp; done
  b98a02f : REGISTERED
  2d9bbf1 : REGISTERED
  fe06dd7 : REGISTERED
  HEAD    : NOT registered          <- 就是 81ff884 删的
```

`81ff884` 的 hunk 原文（`-` 那一行**没有任何注释说明**）：

```diff
   tests/magicblocks_l3_model_catalog_test.cpp
-  tests/magicblocks_l4_sketch_test.cpp
+  # 2026-11-12：L3 基于图像的照明（IBL）CPU 预计算 —— 辐照度/预滤波/BRDF LUT
+  tests/magicblocks_l3_ibl_test.cpp
+  # 2026-11-12：L3 材质预设集合 —— 命名 PBR 预设/校验/序列化/与材质表联动
+  tests/magicblocks_l3_material_presets_test.cpp
   tests/magicblocks_l4_sketch_canvas_test.cpp
```

同一次改动里还**顺手加了两条新用例**（IBL / 材质预设）—— 这在 diff 里形成了掩护，
很容易让人以为那一块只是「加了两条用例」。

**这是 `81ff884` 里同一处「固化快照」名下隐藏的第二处语义变更。**
比读回翻行更隐蔽：读回翻行会让 golden 对不上（**会被发现**），
删掉用例登记是**让护栏静默消失**（**不会被发现**）。README 里整节描述的
`SketchGolden.*` 三条用例，在 `81ff884` 之后从未被编译过一次。

### 8.3 把登记临时加回去后的实测（1 红 2 绿）

方法（同样每一步都验前后置条件）：

1. `reg_sketch_test.py apply` —— 按字节插入一行，前后断言锚点唯一。
   第一次我用 PowerShell 改，产生 **290 insertions / 289 deletions**（换行符整体改写），已回滚；
   改用 Python 按字节后是 **1 insertion / 0 deletions**，干净。
2. `git diff --stat` 确认 `MagicBlocks/CMakeLists.txt | 1 +`。
3. `ninja -t clean`（`Cleaning... 153 files.`）+ `build.ps1` 全量重建（`[153/154] Linking`）。

```
[==========] Running 3 tests from 1 test suite.
[ RUN      ] SketchGolden.RenderedFrameMatchesBaselineAndPassesStructuralChecks
[fsk] push_constants 失败: ICommandList::push_constants: stage_mask 只允许 Vertex|Fragment,得到 0
magicblocks_l4_sketch_test.cpp(712): error: Expected equality of these values:
  rc  Which is: 1
  0
persp: fsk-cli 失败, 输出: [fsk] 相机=perspective 笔画 3 | 实体 3 | 顶点 1198 索引 2418 | ...
[  FAILED  ] SketchGolden.RenderedFrameMatchesBaselineAndPassesStructuralChecks (210 ms)
[ RUN      ] SketchGolden.PerspAndOrthoBaselinesDiffer
[       OK ] SketchGolden.PerspAndOrthoBaselinesDiffer (16 ms)
[ RUN      ] SketchGolden.RegionAndRibbonBaselinesDiffer
[       OK ] SketchGolden.RegionAndRibbonBaselinesDiffer (9 ms)
[  PASSED  ] 2 tests.
[  FAILED  ] 1 test
```

### 8.4 那条红**不是镜像**，也不是 golden 比对

它是 `src/fsk_cli/main.cpp:928`：

```cpp
if (auto s = cmd->push_constants(cmd->push_constant_stage_mask(), 0, sizeof(pc), &pc); !s.ok()) {
```

`push_constant_stage_mask()` 在「本帧管线没有任何 push constant」时返回 **0**
（`vulkan_command.cpp:238` 初始化为 0，只在有 push 块时才被填），
而 `VulkanCommandList::push_constants`（`vulkan_command.cpp:466`）要求
`(stage_mask & kAllowedPushStages) != 0`，于是返回 `stage_mask 只允许 Vertex|Fragment,得到 0`。

**这是 t34「push constant 迁到 UBO」之后的遗留接口不兼容**（管线已经没有 push 块，
调用点没跟着改成「无 push 块就跳过」），**与读回行序、与 golden 内容毫无关系**。

另外两条绿的（`PerspAndOrthoBaselinesDiffer` / `RegionAndRibbonBaselinesDiffer`）
只断言「三份 golden 两两必须不同」，**从不与实时渲染结果比对** —— 绿了也不证明内容对。

### 8.5 F4 的处置与理由链

**不重录，也不改基线。** 理由：
1. 现在**没有任何用例在比对这三份 golden**（唯一会比对的那条在跑到比对前就因
   `push_constants` 挂了）；
2. 在 `push_constants` 修好之前，重录 golden 是**无意义的** —— 没有东西会去读它；
3. 修好后会不会翻车取决于那次比对，**现在拿不到这个信息**。

已写进 README 的待办顺序：先修 `push_constants` 调用点（`fsk_cli/main.cpp:928`、
`sketch_session.cpp:592`，以及 `l3_cli`/`ui_cli`/`sky_cli` 里同样的
`push_constant_stage_mask()` 用法）→ 再把 `magicblocks_l4_sketch_test.cpp` 登记加回
`CMakeLists.txt` → 然后再决定要不要重录。

> 还记了一条：`--gtest_list_tests` 里有 `SketchDocument.` / `SketchCapability.` /
> `SketchDualRepresentation.` / `SketchFailures.` / `SketchDeterminism.` / `SketchMerge.` /
> `SketchEmpty.` / `SketchEndToEnd.` / `SketchCommandMode.` 这些套件 ——
> 它们来自 `magicblocks_l4_sketch_canvas_test.cpp`，**不是**被删的那个文件。
> 别把它们的全绿当成 F-SK 渲染路径有护栏。

## 9. F1 / F2 / F3 叙述修正（已直接改正，原文各留一条更正说明）

| # | 改了什么 | 依据 |
| --- | --- | --- |
| **F1** | 「2026-11-11 重新签发」→ **「2026-11-12 重新签发」** | `git log --diff-filter=AM -- golden_l2.png` 只有一个 `M`：`fe06dd7 2026-11-12 14:00:09`。`2d9bbf1`（11-11 14:21）没碰它。基线本身没错，是日期错了 |
| **F2** | 「同期**补齐**了此前缺失的 `golden_ui.png`」→ 改为「`golden_ui.png` 早在 `20dd05e` 就存在，`2d9bbf1` 以 `Bin 307528 -> 307528` **改写了它**」，并指明查来历要查 `2d9bbf1` 那笔 `M` | `git log` 显示 `2d9bbf1` + `20dd05e` 两笔；`git show --stat 2d9bbf1 -- tests/data` 有 `golden_ui.png | Bin 307528 -> 307528`，而 `2d9bbf1` 提交说明没提 |
| **F3** | 原样保留「L1 落地时重生成」的记述，但**在其后加醒目更正**：git 里只有一次 `A`、**从无 `M`**，两种可能无法判定，标注**未决**并写明定性方法 | `git log --diff-filter=AM -- golden_l0.png` 只输出一行 `20dd05e ... A` |

F3 我**没有**把原文改成「没有重生成」—— 因为那是断言了一件我证明不了的事。
把它降级为「未决 + 怎么定性」才是诚实的写法。

## 10. F5 `golden_blocks.png` 补登记 —— 顺带发现它也是红的

### 10.1 先查清它到底有没有人用（结论：有，是 CTest）

```
MagicBlocks/CMakeLists.txt:1011: set(MB_SIM_GOLDEN ".../tests/data/golden_blocks_script.txt")
MagicBlocks/CMakeLists.txt:1023: -DGOLDEN=${CMAKE_CURRENT_SOURCE_DIR}/tests/data/golden_blocks.png
MagicBlocks/cmake/verify_blocks_sim.cmake:38: "...请同时更新 tests/data/golden_blocks.png"
MagicBlocks/docs/L4_FBL_DELIVERY.md:17: | golden 像素回归 | ✅ tests/data/golden_blocks.png（逐字节比对）|
```

它**不是孤儿文件**，是 CTest `magicblocks_blocks_sim_deterministic` 的基线。
新登记节写清了：文件清单、引入提交、结构数字、三条相关 CTest 各自作用、
脚本固定参数（`640×400`；相机 `cmd_blocks_sim` 固定 `position=(4.2,5.6,6.4) → target=(0,0.5,0)`）、
逐字节判据、重新生成命令。

### 10.2 顺手跑了它的 CTest —— 是红的，而且不是 stack 那种病

```
1/3 Test #946: magicblocks_blocks_sim_golden_script ...   Passed    0.24 sec
2/3 Test #947: magicblocks_blocks_sim_deterministic ...***Failed    0.53 sec
3/3 Test #948: magicblocks_blocks_sim_bad_script ......   Passed    0.01 sec
67% tests passed, 1 tests failed out of 3

CMake Error at cmake/verify_blocks_sim.cmake:36 (message):
  产出与 golden 不一致：
    got    b650fbbc9a1a607e1dd70519b0639531bb8d5a825d996b779c3a895e61d59f4b
    golden bdaca8176fccc884a5028c0e6ceb4952115b069894952ce2df950ebade18ac54
```

我试了各种单一行序假设，**都不成立**：

| 假设 | 结果 |
| --- | --- |
| 直接比 | 5456 px / 0.0213 |
| `flipV` 后比 | **2728 px / 0.0107 —— 减半但不为 0** |
| `flipV` + 下移 1 行 | 3450 px |
| `rot180` 后比 | 4746 px |
| `flipV` + 水平移 67 | 5232 px |

对比：stack 那三张能精确复现旧 golden 的，`flipV` 后是 **0 px / 0.0**。

**颜色种数也不一样**：当前产出 **31** 色，`golden_blocks.png` **38** 色
（背景占比都是 98.93%）。行序变了整数集合不该变 —— stack 四张重录前后
颜色种数**完全一致**正是这个道理。这里**集合本身都变了**。

结论：`golden_blocks.png` 与当前代码之间**至少叠加了另一处渲染差异**，行序只是其中之一。

### 10.3 没有重录，理由

这是 CTest 级基线、影响面与 stack 四张不同，而且「另一处差异」**尚未定性**。
在不知道差异来源的情况下重录 = 把未知状态固化成标准答案 ——
正是这份 README 反复警告的那类错误。所以**如实登记现状，留作待办**：
先查清 `blocks_sim` 路径上除读回行序外的另一处差异，再决定是重录还是修代码。

### 10.4 附带发现：这条 CTest 有静默跳过

`cmake/verify_blocks_sim.cmake:33`：

```cmake
if(EXISTS "${GOLDEN}")
  ... 比对 ...
else()
  message(STATUS "...（未找到 golden，跳过比对）")
endif()
```

**golden 文件一旦丢失或被改名，这条 CTest 只会打一行 STATUS 然后照样 PASS。**
与 `StackGolden.*` 里「缺 golden 直接 `ASSERT_FALSE(golden.pixels.empty())`」的做法正好相反。
**本次未改它**（属 CTest 代码，不在文档任务范围），但已记进 README。

## 11. 假构建目录：已清 + 已挡

### 11.1 清掉

删前逐个确认 `git ls-files --error-unmatch` 均为 untracked（18/18）：
`.ninja_deps`、`.ninja_log`、`build.ninja`、`CMakeCache.txt`、`cmake_install.cmake`、
`CMakeFiles/`、`magicblocks-{cube-demo,fsk-cli,l0-cli,l2-cli,l3-cli,model-cli,sink-verify,sky-cli,ui-cli}.exe`、
`magicblocks.lib`、`magicblocks_android_scene.lib`、`magicblocks_test.exe`。

删后 `git status` **没有出现任何 `D` 行**（没误删受跟踪文件）。

### 11.2 挡住

`.gitignore` 新增：

```
/build.ninja
/CMakeCache.txt
/CMakeFiles/
/cmake_install.cmake
/Makefile
/.ninja_deps
/.ninja_log
/CTestTestfile.cmake
```

**验证过真的生效**（造 stub 文件再用 `git check-ignore` 查）：

```
MagicBlocks/.gitignore:11:/build.ninja        MagicBlocks/build.ninja
MagicBlocks/.gitignore:12:/CMakeCache.txt     MagicBlocks/CMakeCache.txt
MagicBlocks/.gitignore:13:/CMakeFiles/        MagicBlocks/CMakeFiles
MagicBlocks/.gitignore:16:/.ninja_deps        MagicBlocks/.ninja_deps
```

`git status` 不再列出它们。stub 已清理。

## 11.3 本报告引用的 `file:line` 逐条复核（落盘前）

本报告里每一处 `file:line` 都在成文后用脚本按**行号**重新取原文校对过一遍。
这不是形式主义：今天我已经因为「任务描述里的数字不可信」被坑过一次
（t35 的 `cmd_stack` 相机结论就是照抄了 `cmd_blocks` 的坐标）。
复核结果与修正：

| 引用 | 复核结论 |
| --- | --- |
| `src/backend/vulkan/vulkan_target.cpp:380` | `std::memcpy(out, mapped, row * rows);` ✅ |
| `src/backend/vulkan/vulkan_command.cpp:238` | `bound_.push_constant_stage_mask = 0;` ✅ |
| `src/backend/vulkan/vulkan_command.cpp:466` | `if ((stage_mask & kAllowedPushStages) == 0 \|\| ...)` ✅ |
| `src/android/sketch_session.cpp:592` | `push_constants(cmd->push_constant_stage_mask(), ...)` ✅ |
| `MagicBlocks/CMakeLists.txt:842` | `tests/magicblocks_l4_sketch_canvas_test.cpp` ✅ |
| `MagicBlocks/CMakeLists.txt:1011` / `:1023` | `MB_SIM_GOLDEN` / `-DGOLDEN=...golden_blocks.png` ✅ |
| `cmake/verify_blocks_sim.cmake:33` / `:38` | `if(EXISTS "${GOLDEN}")` / 提示更新 golden 的那行 ✅ |
| `docs/L4_FBL_DELIVERY.md:17` | golden 像素回归那一行 ✅ |
| **`src/fsk_cli/main.cpp:929`** | ❌ **错了**。原报告写调用在 `:929`，实际 `:929` 是 `std::fprintf(stderr, "[fsk] push_constants 失败: ...")`（报错输出行）；**调用行是 `:928`**。**已改正为 `:928`** |

### 补充：`push_constant_stage_mask()` 的调用点**不止 README 里写的那两个**

按 `push_constant_stage_mask()` 全量搜索（`src/` + `tests/`，`.cpp`/`.h`），真正的
`push_constants(cmd->push_constant_stage_mask(), ...)` **调用点有 8 处**：

```
src/android/sketch_session.cpp:592                  <- 会挂（实测）
src/fsk_cli/main.cpp:928                            <- 会挂（实测，就是 8.3 那条红）
src/cube_demo/main.cpp:445                          <- 未实测
src/model_cli/main.cpp:311                          <- 未实测
src/ui_cli/render_backend.cpp:318                   <- 未实测
src/ui_cli/render_backend.cpp:576                   <- 未实测
tests/magicblocks_l1_descriptor_test.cpp:936        <- 未实测
tests/magicblocks_msaa_pixel_test.cpp:474/485/494   <- 未实测
```

> 只列**调用**形态。`vulkan_command.cpp:240/242`、`vulkan_program.cpp:261/840`、
> `vulkan_command.h:161`、`vulkan_pipeline.h:138` 是**定义/实现**，
> `scene/recorder.cpp:483`、`tests/ui_test.cpp:117` 是测试桩，都不算。

**这几处是否都会挂，取决于它们各自当时的管线有没有 push 块** ——
`push_constant_stage_mask()` 在有 push 块时返回非 0，调用就正常。
所以「会挂」不是这几行的普遍性质，而是**「管线无 push 块 + 仍然调用」这一个组合**会挂。
我**只实测了 `fsk_cli` 那一条**，其余 7 处**没有实测，不做推断**。

README（`87a9685`）里只写了 `fsk_cli/main.cpp` 与 `sketch_session.cpp` 两处，另外举了 `l3_cli`/`sky_cli` 两个**并不存在该调用**的例子。
**这 8 行完整清单本次尚未写进 README** —— 它需要改 `87a9685` 的提交，是否 amend / 追加提交待 captain 裁定，见 §14。

> 补充（批后自查，**已被 §15.2 取代**）：上面这份「8 处」是按方法名搜出来的，若只按**同一行同时出现 `push_constants(` 与 `push_constant_stage_mask()`** 这个判据搜，是 **11 处**（多出 `l1_test.cpp:809` 与 `msaa_pixel_test.cpp` 的另外两行）。最终写进 README 的是 §15.2 那 11 处。`fsk_cli/main.cpp` 的实际调用行是 **`:928`**（`:929` 是报错输出行）。

## 12. 验证

```
$ magicblocks_test.exe --gtest_filter=StackGolden.*
[  PASSED  ] 6 tests.        <- 改完全部文档后复跑，仍全绿
```

`golden_l4_stack_*.png` 本批**未再改动**（仍是 `e258e42` 里那四张）。
`git status` 提交后为干净。

辅助脚本（`.probe-t36/`，未入库）：

| 文件 | 用途 |
| --- | --- |
| `reg_sketch_test.py` | 按字节临时登记/撤销 `magicblocks_l4_sketch_test.cpp`，断言锚点唯一 |
| `golden_metrics.py` | 复算背景占比 / 颜色种数 / SHA256 |
| `mutate_readback.py` | 按字节插入/移除读回翻转 |
| `pngdiff.py` | bbox + direct diff + flipV diff |

## 13. 剩下的待办（按优先级）

1. **`fsk_cli/main.cpp:928` 等 `push_constant_stage_mask()` 调用点** —— 管线无 push 块时应跳过，
   不该用 mask=0 去调。这挡住了 `SketchGolden.*` 的唯一一条比对用例。
2. **把 `tests/magicblocks_l4_sketch_test.cpp` 登记加回 `CMakeLists.txt`**
   （`81ff884` 删它没有任何说明）。
3. 上面两条做完，再跑 `--gtest_filter=SketchGolden.*`，**用那时的结果决定 F-SK 三张要不要重录**。
4. **查清 `blocks_sim` 除行序外的另一处差异**，再决定 `golden_blocks.png` 重录还是修代码。
5. `verify_blocks_sim.cmake` 的 `if(EXISTS)` 静默跳过改成「缺 golden 直接 FAIL」。
6. F3 定性：跑一次 `l0-cli` 与 `golden_l0.png` 逐字节比对。


## 14. 对 `87a9685` 里 `fsk_cli/main.cpp:929` 的一处**回改**（批后自查）

`87a9685` 的提交说明与 README 正文里都写着「`fsk_cli/main.cpp:929` 用
`push_constant_stage_mask()` 去调 `push_constants`」。**行号错了一行。**
复核时按行号取原文：

```
MagicBlocks/src/fsk_cli/main.cpp
  :928  if (auto s = cmd->push_constants(cmd->push_constant_stage_mask(), 0, sizeof(pc), &pc); !s.ok()) {
  :929  std::fprintf(stderr, "[fsk] push_constants 失败: %s\n", s.message.c_str());
```

`:929` 是**报错输出那行**，调用在 `:928`。
（这个错来自先前那轮工作，`87a9685` 把它一起抄进了 README 和提交说明；
本条是本次落盘时自查发现的，记在这里以便追溯。）

### 14.1 待改清单（**captain 已裁定：追加不 amend，见 §15**）

写这一节时我**没有 amend、没有新提交**，把「要不要动历史」交给 captain 定。
captain 裁定「**追加不 amend**」，理由见 §15.1。下面这张表就是 `99c132a` 改掉的东西
（表里第 1 行——`87a9685` 的提交说明——**没改**，因为那需要 amend；它永远留在历史里，
本报告与 `99c132a` 的正文都写明了它写错了哪一行，两条都在）。
待改清单（3 处，全部是 `929 → 928`）：

| 位置 | 现状 | 应改为 |
| --- | --- | --- |
| `87a9685` 提交说明「F4」段 | `是 fsk_cli/main.cpp:929 用 push_constant_stage_mask()` | 应为 `:928`。**未改**（要改只能 amend，captain 裁定不 amend）|
| `tests/data/README.md` F4 节正文 | `` `src/fsk_cli/main.cpp:929` 处的： `` + 下方代码块 | `:928` |
| `tests/data/README.md` F4 待办第 1 条 | `修 fsk_cli/main.cpp:929` | `:928` |

### 14.2 README 里那句「同类调用点」举的例子是**错的**

`87a9685` 的 README 待办第 1 条写：

> 修 `fsk_cli/main.cpp:929`（以及同类的 `sketch_session.cpp:592`、
> **`l3_cli`/`ui_cli`/`sky_cli`** 里同样的 `push_constant_stage_mask()` 调用点）

`l3_cli` 与 `sky_cli` **里根本没有这个调用**。

> 口径更正（§15.2）：下面是按**方法名** `push_constant_stage_mask()` 搜出、再人工挑出含 `push_constants(` 的 8 处；
> 最终写进 README 的判据是「**同一行同时出现 `push_constants(` 与 `push_constant_stage_mask()`**」，
> 那样是 **11 处** —— 多出 `l1_test.cpp:809` 与 `msaa_pixel_test.cpp` 的另外两行。
> 以 §15.2 那份 11 处为准。

```
src/android/sketch_session.cpp:592                  调用，已实测会挂
src/fsk_cli/main.cpp:928                            调用，已实测会挂
src/cube_demo/main.cpp:445                          调用，未实测   <- 原清单漏了
src/model_cli/main.cpp:311                          调用，未实测   <- 原清单漏了
src/ui_cli/render_backend.cpp:318                   调用，未实测
src/ui_cli/render_backend.cpp:576                   调用，未实测   <- 原清单漏了
tests/magicblocks_l1_descriptor_test.cpp:936        调用，未实测   <- 原清单漏了
tests/magicblocks_msaa_pixel_test.cpp:474/485/494   调用，未实测   <- 原清单漏了
------------------------ 以下不是调用点，别去改 --------------
src/backend/vulkan/vulkan_command.cpp:240/242       定义处赋值
src/backend/vulkan/vulkan_program.cpp:261/840       实现/查询
src/backend/vulkan/vulkan_command.h:161             内联实现
src/backend/vulkan/vulkan_pipeline.h:138            内联实现
src/scene/recorder.cpp:483                          测试桩 return 0
tests/ui_test.cpp:117                               测试桩 return 0
```

`l3_cli`、`sky_cli`：**0 处**。这条例子是我凭空写的，会误导下一个人去改两个不存在的文件。

**这 8 处会不会挂，取决于各自当时的管线有没有 push 块**（有 push 块时
`push_constant_stage_mask()` 返回非 0，调用正常）。我**只实测了 `fsk_cli` 那一条**，
其余 7 处**没有实测，不做推断**。

→ **已在 `99c132a` 里按 §15.2 重写**：删掉 `l3_cli`/`ui_cli`/`sky_cli` 这个凭印象的例子，
换成 11 处分「已实测会挂（2）/ 未实测（9）」两栏的清单，并列出「不是调用点、别去改」的 6 处。

### 14.3 顺带记录：README 里还有一处未核实的自称

`87a9685` 的 README 标题写「这张表核对出来的不一致（F1–F5，**均已实测**，未擅自修复）」，
但 F3 自己写的是「**本次未做验证**，如实标为未决」。
两处自相矛盾。**F3 那句「未做验证」是对的**，标题里的「均已实测」应改成
「F1/F2 已核对、F3 未决、F4 已实测、F5 已登记」。

→ **已在 `99c132a` 里改掉**，现在的标题是「这张表核对出来的不一致
（F1/F2 已核对、F3 未决、F4 已实测、F5 已登记，**未擅自修复**）」。

## 15. 第三批（captain 裁定后）：追加提交 `99c132a`，不 amend

### 15.1 captain 的裁定与我的执行

裁定是**追加不 amend**，理由：「`87a9685` 已经把错误内容公开了，amend 会让『曾经写错过』从历史里消失。
而这个项目今天反复出事的正是『事情发生了但没留下痕迹』。追加一个提交，正文写明『修正上一提交的三处错误』，让两条都在。」

已按此执行，提交 **`99c132a`**（父 `87a9685`，同一分支 `t37-golden-regen`），只改 `MagicBlocks/tests/data/README.md`
一个文件：**127 insertions / 5 deletions**。删掉的正好是 5 行需要改的东西，没有连带改写：

```
-### 这张表核对出来的不一致（F1–F5，均已实测，**未擅自修复**）
-`src/fsk_cli/main.cpp:929` 处的：
-1. 修 `fsk_cli/main.cpp:929`（以及同类的 `sketch_session.cpp:592`、
-   `l3_cli`/`ui_cli`/`sky_cli` 里同样的 `push_constant_stage_mask()` 调用点）——
-   管线无 push 块时应当**跳过** `push_constants` 而不是用 mask=0 去调；
```

### 15.2 三处错误：已全改

| # | 改法 |
| --- | --- |
| 1 | 3 处 `:929` → **`:928`**（正文一处、待办第 1 条一处、本报告 §11.3 与 §14 里的引用一处） |
| 2 | **重写调用点清单** —— 删掉 `l3_cli`/`ui_cli`/`sky_cli` 那个凭印象的例子，换成查得出来的 **11 处全量清单**，分「已实测会挂（2 处）」与「未实测（其余 9 处）」两栏，未实测的明写「是否出错取决于该管线当时有没有 push 块」，**不做推断**；另列「不是调用点、别去改」的 6 处（定义/内联实现/测试桩） |
| 3 | 标题改为「**F1/F2 已核对、F3 未决、F4 已实测、F5 已登记**」 |

> 关于第 2 条 captain 的原话：「**你凭空举了两个不存在的例子，这比抄错行号严重。**
> 抄错行号会让人定位失败，编造的清单会让人去改本来对的文件。以后写『同类调用点』，
> 只写 `git grep` 出得来的东西。」——已写进 README 踩坑节第 8 条。

11 处清单的取得方式（`.probe-t36/` 下未入库的 `callsites.py`）：在 `src/**/*.cpp` + `tests/**/*.cpp` 里
取**同一行同时出现** `push_constants(` 与 `push_constant_stage_mask()` 的行。结果：

```
11 call sites
   src/android/sketch_session.cpp:592          <- 已实测会挂
   src/cube_demo/main.cpp:445                  <- 未实测
   src/fsk_cli/main.cpp:928                    <- 已实测会挂
   src/model_cli/main.cpp:311                  <- 未实测
   src/ui_cli/render_backend.cpp:318           <- 未实测
   src/ui_cli/render_backend.cpp:576           <- 未实测
   tests/magicblocks_l1_descriptor_test.cpp:936 <- 未实测
   tests/magicblocks_l1_test.cpp:809           <- 未实测
   tests/magicblocks_msaa_pixel_test.cpp:474   <- 未实测
   tests/magicblocks_msaa_pixel_test.cpp:485   <- 未实测
   tests/magicblocks_msaa_pixel_test.cpp:494   <- 未实测
```

### 15.3 新增独立一节：「删掉测试登记 = 让护栏静默消失」

captain 判「F4 的发现是本轮最重要的技术收获」，要求**单独写进 README，不只记在 F4 里**。
已新增 `## 删掉测试登记 = 让护栏静默消失（比测试变红危险一个量级）`，紧接在对照表之前，内容：

- `81ff884` 同一次提交里的两件事并列，并标出可发现性差异：

  ```
  81ff884  refactor(baseline): 固化重构前工作区快照
    ├─ 改了 readback_rgba8 的翻行     → golden 对不上    → 会被发现
    └─ 删了 SketchGolden 的用例登记   → 护栏静默消失     → 永远没人发现
  ```

- 判据：`Running 0 tests` + `PASSED 0 tests` **不是「通过」，是「什么都没跑」**；
  任何 `--gtest_filter` 先看 `N tests from M test suites ran` 里的 **N 是否 > 0**，再看红绿。
- 硬规矩（captain 原话落地）：**任何人动 `CMakeLists.txt` 的测试登记，都要能回答
  「原来有几条、现在有几条、少的去哪了」**。答不出第三条就不要删。
- 两条可直接跑的命令：数 `magicblocks_test` 用例源文件条目；用
  `git log -S "tests/magicblocks_l4_sketch_test.cpp" -- MagicBlocks/CMakeLists.txt` 查登记是被哪笔动的。
- 教训：`+2 -1` 看起来是净增，实际是**加了功能、同时撤了护栏** —— 增删要分别数。

### 15.4 两条原则写进踩坑节

- **第 6 条：差异来源不明时，绝不重录 golden。** 附本次两侧实测对照：

  | | 直接比 | `flipV` 后比 | 结论 |
  | --- | --- | --- | --- |
  | `golden_l4_stack_*` 能复现旧基线的那三张 | 7000+ px | **0 px** | 差异**就是**翻转 → 可重录 |
  | `golden_blocks.png` | 5456 px | **2728 px（不为 0）** | 差异**不是**翻转，来源未知 → **不重录** |

  并点明这与「不许为了让测试变绿而改 golden」是同一条原则。

- **第 7 条：恒真守卫 —— golden 缺失时应当 FAIL，不是 PASS。**
  `cmake/verify_blocks_sim.cmake:33` 的 `if(EXISTS "${GOLDEN}") ... else() message(STATUS ...)`
  让「基线没了」变成 PASS。正确写法 `message(FATAL_ERROR)`。
  对照 `StackGolden.*` 缺 golden 直接 `ASSERT_FALSE(golden.pixels.empty())` 失败 —— 那才是对的。
  **未改动该文件**（属 CTest 代码，不在本轮文档任务范围），已登记待办，并给出查同类问题的搜索形态。

- **第 8 条**：写「同类调用点」只能写查得出来的东西（本次编造清单的教训）。

### 15.5 F3：保持未决，并做了成本极低的实测

captain：「F3 保持『未决』……如果跑一次 `l0-cli` 比对成本不高，顺手做了；否则留着。」
**实测结果：本轮的绝对路径命令跑不通，原因未查清，故仍未定性。** 如实记录：

```powershell
$ & magicblocks-l0-cli.exe render --width 320 --height 240 --frame-index 0 --output $env:TEMP	37-l0.png
& : 无法将“&”项识别为 cmdlet、函数、脚本文件或可运行程序的名称。
    所在位置 行:1 字符: 1
    + & MagicBlocks\build\magicblocks-l0-cli.exe ...
```

这是 PowerShell 把 `\` 解析成了别的东西（`build.ps1` 里出现过同一形态，见 §0.3）。
**我没有继续排查**，因为 L0 的重新生成依赖一个当前不存在的 `build\` 目录（§0.2 里那份假裸构建就是它），
用哪个构建目录出图本身要先判定——那已经超出「顺手做」的范围。**F3 仍是未决**，
待办里保留了定性方法（跑一次 `l0-cli` 与 `golden_l0.png` 逐字节比对）。
**没有把它写成「已重生成」，也没有写成「没重生成」——两种都没有证据。**

### 15.6 验证

```
$ E:\env\ninja\ninja.exe -t clean -C MagicBlocks\build-t37   (先清)
$ tools\build.ps1 -BuildDir build-t37                         -> BUILD_EXIT=0

$ magicblocks_test.exe --gtest_filter=StackGolden.*
[==========] Running 6 tests from 1 test suite.
[       OK ] StackGolden.GoldenFilesExistAndDecode (8 ms)
[       OK ] StackGolden.BasicMatchesGoldenWithStructure (310 ms)
[       OK ] StackGolden.InnerPassOffMatchesGoldenWithStructure (238 ms)
[       OK ] StackGolden.ByLayerMatchesGoldenWithStructure (322 ms)
[       OK ] StackGolden.GridOverlayChangesPixels (570 ms)
[       OK ] StackGolden.NoOverlayMatchesGoldenWithStructure (277 ms)
[==========] 6 tests from 1 test suite ran. (1728 ms total)
[  PASSED  ] 6 tests.
```

**N = 6 > 0** —— 按本次新写的判据，这是真跑过，不是空跑出来的绿。

### 15.7 提交链

```
99c132a docs(golden): 修正上一提交的三处错误，并把两条原则写进 README
87a9685 docs(golden): 修正 3 处录制错误叙述、补登记 golden_blocks、挡住源码目录里的裸构建
e258e42 test(golden): 按 81ff884 的读回语义重录 4 张 stack baseline，并把那次语义变更补进文档
5188779 fix(l1-l2): 描述符集按「本帧这条管线」分份写，修掉盲目写当前槽
```

`87a9685` **原样保留在历史里**，它的错误内容与 `99c132a` 的更正都在。
worktree `.probe-t37/wt` `git status` 干净。

## 16. 第四批：把「删测试登记」变成闸门；顺带把 §15.4 第 7 条那个恒真守卫修掉

captain 的裁定（原话）：

> **我要你多做一件事：把那条命令变成闸门**
> **如果某个 CTest 的 golden 路径不存在却仍然 PASS，那也是一种「守卫恒真」。** 你判断能不能一并纳入，不能就单独立项。

两件都做了，**放在同一个追加提交里**（不改 `99c132a`、不 amend）。

### 16.1 闸门本体：`tools/check_test_registry.py` + 落盘基线

**判据以落盘基线 `tools/test_registry_baseline.json` 为准，不拿磁盘现状当基准。**
拿现状当基准 = 「删了就等于没约定」，闸门必然假绿 —— 这条教训照抄自 `check_evidence_area.py`。

| # | 违规形态 | 判据 |
| --- | --- | --- |
| 0 | 目标消失 | 基线里记的 `add_executable` 目标，现在不在了 |
| 1 | **登记消失** | 基线里有、现在没有。= `81ff884` 那种形态 |
| 1b | **块缩水** | 条目集合没变，但某目标登记的份数比基线少 |
| 2 | 幽灵登记 | CMakeLists 登记了、磁盘上没有那个文件 |
| 3 | 基线注水 | 基线记了，但在它自己声称的登记提交里其实不存在 |
| 4 | 基线过期 | CMakeLists 有新登记、基线没记（逼新增用例也走一次显式确认） |

退出码 `0` 通过 / `1` 违规 / `2` 用法或环境错误（解析不出任何登记也报 2，不报绿）。
输出**直接回答 captain 要求的三个问题**，变红时长这样（真实输出）：

```
[G-TESTREG] 违规 —— 测试登记表与基线不一致:
  1 条用例登记从 CMakeLists.txt 里消失了(护栏静默消失):
      消失: tests/magicblocks_l4_stack_golden_test.cpp
            基线记录: 在 CMakeLists.txt:845 登记,最后一次登记它的提交 2d9bbf1fb708 (2026-11-11T14:22:01+08:00)
  1 个 add_executable 块登记的用例份数比基线少(源文件列表被整行删掉、条目集合却看着没变):
      缩水: magicblocks_test  基线 44 份,现在 43 份
```

`last_commit` / `last_date` 由 `--update-baseline` 用 `git log --diff-filter=AM -S<basename> -- CMakeLists.txt` 现算，
读日志的人不需要再去考古。

### 16.2 自测先抓出闸门自己漏检（这一步才是值钱的部分）

`tools/tests/test_test_registry_gate.py` 共 **11 条**，在临时副本上跑、不碰仓库 CMakeLists。
写第一条「删掉一条登记」的负向对照时，闸门**判绿**了。原因是：

> 删掉的正好是 `<target>` 源文件列表的**最后一条**，右括号跟着上移，
> 于是 `tests/b_test.cpp` 这一整行没了，但**「路径集合」一文不值** —— 它本来就已经在
> `add_executable(magicblocks_test` 块里少了一条。真正的原因是更早一版：
> **我先把测试 fixture 改成让 `c_test.cpp` 补位，集合当然不变**。

拆开讲清楚：早一版自测用例写的是
`self.cmake_body.replace("  tests/b_test.cpp\n", "")` —— 而 `cmake_body` 的结尾是
`  tests/b_test.cpp)\n`（带右括号），**这个 replace 一次都没命中**，文件根本没被改，
于是「删掉登记」这条用例实际上什么都没删，闸门当然判绿。这是我第三次踩
「替换目标与真实字节不一致 → 静默 no-op」这个坑（§0.3 的相对路径坑、README 的 CRLF 坑同源）。

修法两条：

1. 用例改成 `replace("  tests/b_test.cpp)", ")")` —— 让这一行**真的**消失，断言 `消失`。
2. 另加一条 `test_red_when_last_registration_line_deleted`：删掉最后一行、把右括号补到上一行，
   条目集合**看着没变**，只少一份 → 断言 `缩水`。闸门因此新增了 1b 类检查。

### 16.3 闸门自身的四次解析 bug（全部由自测抓出，逐条留在源码注释里）

| # | bug | 现象 | 修法 |
| --- | --- | --- | --- |
| 1 | `_SRC_LINE_RE` 以 `\.cpp\s*$` 结尾 | 最后一条登记行带右括号 → **静默漏掉**，`--list` 只数到 43，而 `tests/` 下有 44 个 `*_test.cpp` | 改成 `\.cpp\s*\)?\s*$` |
| 2 | 目标名正则 `([A-Za-z0-9_]+)` | `magicblocks-l0-cli` 在 `-` 处截断成 `magicblocks`，9 个 CLI 全被当成测试目标，`src/ui_cli/main.cpp` 混进基线 | 名字字符类允许 `-` |
| 3 | 用 `magicblocks` **前缀** 筛目标 | 同上，CLI 全部命中 | 改用 `_test` **后缀** |
| 4 | `counts_now` 归属：遍历「所有目标」取最后一个匹配 | 44 条全算到 `CMakeLists.txt` 末尾那个 `mb_shader_tool` 头上，基线里 `counts` 写成 `{'mb_shader_tool': 44}` | 按块顺序**只进不退**地跟踪当前目标 |

> 这四条里有三条的共同结构是「**解析器静默漏掉一部分**，而所有计数器看起来正常」——
> 正是这道闸门要抓的那个病。一个漏检的闸门，本身就是它要抓的东西。

### 16.4 负向对照（真实树，逐个跑，逐字节还原）

```
原始 SHA256[:16] = 023368b747c25439
基线态 exit=0  [G-TESTREG] OK 测试登记表与基线一致: 44 条(基线 44 条),无消失、无幽灵、无注水、无过期、无缩水

=== A: 注释掉一条登记(81ff884 那种形态) -> exit=1
   消失: tests/magicblocks_l4_stack_golden_test.cpp
   基线记录: 在 CMakeLists.txt:845 登记,最后一次登记它的提交 2d9bbf1fb708 (2026-11-11T14:22:01+08:00)
   缩水: magicblocks_test  基线 44 份,现在 43 份
还原 SHA256[:16] = 023368b747c25439 一致

=== B: 删掉最后一条登记行并把右括号补上一行(删的是 tests/magicblocks_android_scene_renderer_test.cpp) -> exit=1
   消失: tests/magicblocks_android_scene_renderer_test.cpp
   缩水: magicblocks_test  基线 44 份,现在 43 份
还原 SHA256[:16] = 023368b747c25439 一致

最终 exit=0  [G-TESTREG] OK ... 无缩水
```

另加一条**回放**对照：把 `81ff884^` 的 `CMakeLists.txt` 当基线喂进去 →

```
exit=1，指名 tests/magicblocks_l4_sketch_test.cpp 消失，另报 13 条新增
```

—— 也就是说，这道闸门如果当时就在，`81ff884` 那次提交**过不去**。

### 16.5 挂进 CTest（并踩到一个只在 ctest 下才现形的坑）

```cmake
add_test(NAME magicblocks_gate_test_registry
  COMMAND ${MB_PY} ${MINE_ROOT}/tools/check_test_registry.py --root ${CMAKE_CURRENT_SOURCE_DIR})
add_test(NAME magicblocks_gate_test_registry_selftest
  COMMAND ${MB_PY} -m unittest discover -s ${MINE_ROOT}/tools/tests
          -p "test_test_registry_gate.py")
```

**坑**：我在本地 shell 里 11/11 全绿，挂进 ctest 后 **4 条失败**。原因是 Windows 的
`sys.stdout` 默认按 ACP（中文机 = GBK）编码，而我本地 shell 里设了 `PYTHONIOENCODING=utf-8`
把这个事实盖住了。修法两条，缺一不可：

- 闸门自己 `sys.stdout.reconfigure(encoding="utf-8", errors="replace")`（输出是给人读的，不该依赖调用方环境）；
- 自测给子进程显式 `PYTHONIOENCODING=utf-8` / `PYTHONUTF8=1`。

修完全绿。清掉这两个环境变量**再**跑一遍验证（模拟 ctest 的裸环境）：11/11 OK，
`ctest -R test_registry` → 2/2 通过。

### 16.6 顺带修掉恒真守卫：`cmake/verify_blocks_sim.cmake`

先复现（captain 说的「不许推断」）：

```
$ cmake -DGOLDEN=<不存在的路径> -P MagicBlocks/cmake/verify_blocks_sim.cmake
-- blocks-sim 确定性一致: b650fbbc...（未找到 golden，跳过比对）
EXIT=0
```

**golden 不存在 → `exit 0` → CTest PASS。** 改法：`else()` 分支由 `message(STATUS ...)` 改成
`message(FATAL_ERROR ...)`，并写清三条出路（路径写错 / 补回 golden / 连 CTest 一起删）。

改后对照：

| 场景 | 改前 | 改后 |
| --- | --- | --- |
| `-DGOLDEN=<不存在>` | exit 0（假绿） | **exit 1**，报 `golden 不存在，无法完成比对` |
| `-DGOLDEN=tests/data/golden_blocks.png` | exit 1 | exit 1（**原因不同**，见 §16.7） |

### 16.7 修好守卫之后，`magicblocks_blocks_sim_deterministic` 立刻变红 —— 这不是我造成的

守卫一改成 FAIL，这条 CTest 就从「假绿」变成「真红」，并且暴露了**一个独立的、真实的问题**：

```
916 - magicblocks_blocks_sim_deterministic (Failed)
  产出与 golden 不一致：
    got    b650fbbc9a1a607e1dd70519b0639531bb8d5a825d996b779c3a895e61d59f4b
    golden bdaca8176fccc884a5028c0e6ceb4952115b069894952ce2df950ebade18ac54
```

**这不是翻转问题。** 实测（`pngdiff.py`，640×400 = 256000 px）：

```
A bbox: x [222, 350] y [240, 308]
B bbox: x [222, 350] y [91, 159]      <- 同一块内容,y 差了整整 149 行
direct  diff: 5456 px (2.13%)
flipV   diff: 2728 px (1.07%)   <- **不是 0**,翻转解释不了
颜色数: 31 vs 38
```

**关键判据**：如果是读回翻行，`flipV` 之后应当 **0 px** —— 同一次会话里重出四张 stack 图，
`flipV` 后四张全是 **7182 / 4486 / 6910 / 7298 px**（不是 0），说明翻转确实已被 `81ff884` 修掉；
而 `direct` 全是 **0 px**。`golden_blocks.png` 反过来：`direct` 5456、`flipV` 2728，
**两个都不为 0** → 差异**不是**翻转，**来源未知**。

而且它**没有可用的旧基线**：

```
$ git log --follow --format='%h %cI %s' -- MagicBlocks/tests/data/golden_blocks.png
81ff884 2026-11-14T20:26:52+08:00 refactor(baseline): 固化重构前工作区快照（t1~t8 修正路线起点）
$ git rev-parse 81ff884^:MagicBlocks/tests/data/golden_blocks.png
fatal: path ... exists on disk, but not in '81ff884^'
```

**这张 golden 是 `81ff884` 首次入库的，它没有「之前」** —— 所以连「旧 golden 录错了」这条路都走不通，
既无法证明旧值对，也无法证明新值对。

再看引入史（`git log -S`，机器产出，不是推断）：

```
$ git grep -l 'blocks-sim' 81ff884^ -- MagicBlocks/src        -> (空)
$ git log --oneline -S'cmd_blocks_sim' -- MagicBlocks/src/l3_cli/main.cpp
81ff884 refactor(baseline): 固化重构前工作区快照
$ git log --format='%h %cI %s' -S'readback_rgba8' -- MagicBlocks/src/l3_cli/main.cpp
81ff884 2026-11-14T20:26:52+08:00 refactor(baseline): ...
e13dc5c 2026-11-10T11:40:02+08:00 feat(l4-fvx): 魔法叠叠乐 F-VX 实现
b98a02f 2026-11-09T17:15:38+08:00 feat(l0-l3): 落地渲染引擎 L0-L3 全层 + L4 首个玩法 F-SK 魔法涂鸦
```

`blocks-sim` 这条命令、这条 CTest、这张 golden **三者都是 `81ff884` 同一次提交里一起进来的**，
它们**从来没有在「读回不翻行」的代码下跑过一次**。

**所以按第 6 条原则：不重录。** 差异来源不明时重录 = 把未知状态固化成标准答案。
现在的形态是：CTest **红**，并且红得**说得清原因**（「golden 没有可用于判定的来源」），
比之前那个「golden 在也 PASS、不在也 PASS」的形态诚实。

> 我**没有**为了让这条 CTest 变绿而改 `golden_blocks.png`。

### 16.8 §15.4 第 7 条的行号是错的（自查）

我先前写的是 `verify_blocks_sim.cmake:33 的 if(EXISTS ...)` 与 `:42` 的 `message(STATUS)`。
按 `git show 99c132a:MagicBlocks/cmake/verify_blocks_sim.cmake` 逐行数：

- `:33` 是 `if(EXISTS "${GOLDEN}")` —— **对**
- `:42` 不是 `message(STATUS)`，是 `else()` —— **错**
- `message(STATUS "blocks-sim 确定性一致: ...")` 在 `:43` —— **这才是那句恒真守卫**

也就是说第 7 条**引用的是真实代码、行号差了一行**。按 captain 的规矩（只写 `git grep` 出得来的东西），
这里给出可复核的命令：`git grep -n '未找到 golden' -- MagicBlocks/cmake/`。

### 16.9 改动清单（第四批）

| 文件 | 动作 |
| --- | --- |
| `tools/check_test_registry.py` | **新增**，387→422 行，含 5 类判据 + 4 条解析坑注释 |
| `tools/test_registry_baseline.json` | **新增**，44 条，每条带 `path`/`cmake_line`/`last_commit`/`last_date`；顶层带 `targets`/`counts` |
| `tools/tests/test_test_registry_gate.py` | **新增**，11 条自测 |
| `MagicBlocks/CMakeLists.txt` | +12 行（两条 `add_test`），`:928-934` |
| `MagicBlocks/cmake/verify_blocks_sim.cmake` | `else()` 分支 STATUS → FATAL_ERROR（+10 行注释说明为什么） |
| `MagicBlocks/tests/data/README.md` | 「删测试登记」一节补闸门用法；第 7 条补「已修」 |
| 本报告 | §16 |

### 16.10 验证

```
$ python tools/check_test_registry.py --root MagicBlocks
[G-TESTREG] OK 测试登记表与基线一致: 44 条(基线 44 条),无消失、无幽灵、无注水、无过期、无缩水   exit=0

$ python -m unittest discover -s tools/tests -p "test_test_registry_gate.py"     (PYTHONIOENCODING/PYTHONUTF8 清空)
Ran 11 tests in 0.654s
OK                                                                              exit=0

$ ctest --test-dir build-t37 -R test_registry --output-on-failure
1/2 Test #898: magicblocks_gate_test_registry ........... Passed    1.05 sec
2/2 Test #899: magicblocks_gate_test_registry_selftest ... Passed    0.72 sec
100% tests passed, 0 tests failed out of 2                                     exit=0

$ build.ps1 -BuildDir build-t37            -> BUILD_EXIT=0 (133/133 链接完成)
$ magicblocks_test.exe --gtest_filter=StackGolden.*
[==========] Running 6 tests from 1 test suite.
[       OK ] StackGolden.GoldenFilesExistAndDecode (9 ms)
[       OK ] StackGolden.BasicMatchesGoldenWithStructure (364 ms)
[       OK ] StackGolden.InnerPassOffMatchesGoldenWithStructure (245 ms)
[       OK ] StackGolden.ByLayerMatchesGoldenWithStructure (294 ms)
[       OK ] StackGolden.GridOverlayChangesPixels (542 ms)
[       OK ] StackGolden.NoOverlayMatchesGoldenWithStructure (266 ms)
[==========] 6 tests from 1 test suite ran. (1724 ms total)
[  PASSED  ] 6 tests.                                                          exit=0
```

`N = 6 > 0`，是真跑过。**新增的 CMake 改动没有削弱任何既有判别力。**
（第一次跑这组是 5 红 1 绿，原因是 `build-t37` 里还没有 `magicblocks-l3-cli.exe`，
测试子进程报 `is not recognized as an internal or external command` —— 补建 CLI 后 6/6 全绿。）

### 16.11 提交链（本批只追加一个）

```
（待填）chore(gate): 把「删测试登记」变成 CTest 闸门，并修掉 verify_blocks_sim 的恒真守卫
99c132a docs(golden): 修正上一提交的三处错误，并把两条原则写进 README
87a9685 docs(golden): 修正 3 处录制错误叙述、补登记 golden_blocks、挡住源码目录里的裸构建
e258e42 test(golden): 按 81ff884 的读回语义重录 4 张 stack baseline，并把那次语义变更补进文档
5188779 fix(l1-l2): 描述符集按「本帧这条管线」分份写，修掉盲目写当前槽
```

### 16.12 留给下一个人的（**没有擅自去修**）

1. **`magicblocks_blocks_sim_deterministic` 现在是红的**（§16.7）。修它的前提是**先判定**
   `golden_blocks.png` 该是什么样 —— 需要有人能说清「block 画在 y=91..159 是对的，还是 y=240..308 是对的」。
   这是渲染行为判定，不是文档任务。
2. `readback_rgba8` 在仓库里共有 **86 处文本命中**（`git grep -n readback_rgba8 -- MagicBlocks/`），
   其中 `src/l3_cli/main.cpp` 有 **6 处调用点**（`:978 :1572 :2160 :2576 :3139 :3590`），
   每一处背后是一条出图命令。**哪几条曾经产出过入库的 golden**，我没有逐个查。
   按新规矩，这里只给 `git grep` 出得来的东西，不推断。
3. 本批**没有**处理 `81ff884^` 与当前树之间其它 golden 的一致性 —— 只处理了 stack 四张 + blocks 一张。

## 17. 第五批：caption 裁定落地 —— blocks_sim 挂到成因上，两个坑搬进 README

captain 裁定（原话）：

> **这不是"golden 录错了"，是"从来没录对过"**
> **在 `tests/data/README.md` 里给它开一个明确的条目**
> **这样下一个人才知道：这是待解问题，不是待修的坏数据。**
> 你那句"只在一种环境下验证过的绿色，不是绿色"……**这条要进 README，不只是报告 §16.5。**
> **写在报告里只有你我看得到，写在 README 里下一个人看得到。**

三件都做了，**只动 `tests/data/README.md` 一个文件**（+265 行/-3 行）。

### 17.1 `golden_blocks.png` 的「🔴 已知红」条目

放在 `## golden_blocks.png …` 一节里、紧接实测数字之后，标题写成
**「这张 golden『从未正确录制过』—— 不是『曾经正确、后来坏了』」**，四块内容：

1. **性质判定** —— 三条机器产出的事实（`git log --follow` 只有 `81ff884` 一条；
   `git rev-parse 81ff884^:<path>` → `fatal: not in '81ff884^'`；
   `git grep -l 'blocks-sim' 81ff884^ -- MagicBlocks/src` → 空）。
   结论句：**`blocks-sim` 命令、这条 CTest、这张 golden，三者是同一笔提交一起进来的**，
   所以它记录的是一个在当前读回语义下**从未被真正跑出过**的画面；
   没有可用旧基线 ⇒ 既无法证明旧值对，也无法证明新值对。
2. **全部实测数字** —— SHA256、背景占比、颜色种数、bbox，加上五种行序/位移假设的差异像素数。
   本轮补测出一条新证据：**bbox 宽高完全一样（129×69），只有 y 不同**，
   这否掉了「几何/尺寸变了」这一类解释。
   另外逐像素比了**颜色集合**（不只是种数）：两边各有一批对方没有的中间色，
   而且是**成组、同色调**的（产出侧偏暗 `(42,106,134)…`，golden 侧偏亮 `(52,131,165)…`）——
   成组出现说明这是被不同强度光照到的一片表面，不是数值噪声。
   ⇒ 差异至少叠加了一处**光照/着色强度**级别的变化，行序只是其中之一。
3. **判定它应该什么样需要什么** —— 明写「光靠重录不行」，需要一条**不受 `81ff884` 读回语义影响**的独立判据，
   给了三条候选：① CPU 侧复算屏幕投影 bbox（相机固定为 `(4.2,5.6,6.4)→(0,0.5,0)`，只需投影不需 GPU）；
   ② 另找一条不经 `readback_rgba8` 的路径；③ 跨实现对照。
   **并把问题收敛成一句可回答的话：块该在 y≈91..159 还是 y≈240..308。**
4. **当前状态** —— 红，**且这是预期行为**，`ctest -R blocks_sim` 的原始三条结果贴出；
   写明「在 2026-11-17 之前它其实是假绿的 —— 恒真守卫在 golden 缺失时放行」，
   也就是**它从来只有两种状态：假绿或红**。
   并列出**明确不做的事**（不删 / 不重录）及各自的理由，标注为 captain 裁定、不是遗漏。

### 17.2 「只在一种环境下验证过的绿色，不是绿色」进了踩坑节（第 9 条）

不是只把结论抄一句，是把**可复现的现象**写进去：本地 11/11 全绿 → ctest 4 条失败 →
`AssertionError: '消失' not found in '[G-TESTREG] �� …'`。
写明两层原因（子进程吐 GBK、父进程按 UTF-8 decode；连 `assertIn` 的字面量本身也被按 ACP 编码坏了）、
两条缺一不可的修法、**复验方法（把 `PYTHONIOENCODING`/`PYTHONUTF8` 清掉再跑）**，
以及一般化那句：

> 凡是靠环境变量才成立的通过，换个执行器（ctest / CI / 别人的机器）就会变红，
> **而那正是它第一次真正被检验的时刻**。

### 17.3 另加第 10 条：「一个漏检的闸门，本身就是它要抓的病」

把闸门自己四个解析 bug 做成表格（正则漏最后一行 / 目标名不容连字符 / 前缀误收 CLI / counts 归属取最后一个匹配），
并记下更早那次「自测用例自己什么都没删、闸门判绿」。
落成一条可执行的规矩：

> **写闸门的第一件事是写一条「把违规造出来、闸门必须红」的用例。**
> 一条没有负向对照的闸门，和没有闸门在观测上是等价的 —— 唯一区别是它让人**以为**有闸门。

### 17.4 顺带给第 7 条（恒真守卫）补了「一般形态」与检查方法

captain 认可「用搜索形态替代固定行号」。顺着这条，把守卫那节补成**可执行的自检**：

> 检查方法不是读代码，而是**把被判对象弄走再跑一次**：
> `cmake -DGOLDEN=<不存在的路径> -P <脚本>` 必须非 0。
> 任何一个「针对某文件/某目录的检查」，都值得问一句：
> **那个文件不存在时，它是红还是绿？**

并指回 blocks 那节的「🔴 已知红」—— 这样两处不会有一处说「未改动、留给裁定」、
另一处说「已修」的自相矛盾。

### 17.5 验证

```
tests/data/README.md: 46093 B -> 55340 B，749 -> 904 行，CRLF 904 / LF 904 平衡，无 BOM
（全部改动经 Python 字节级读写；PowerShell 文本 cmdlet 会破坏中文与行尾，本批一次没用）
```

本轮**没有改任何代码、没有改任何 golden、没有改任何阈值**。

### 17.6 提交链

```
（待填）docs(golden): 把 golden_blocks 的「已知红」挂到成因上，并把「单环境绿是假绿」写进 README
124e63c chore(gate): 把「删测试登记」变成 CTest 闸门，并修掉 verify_blocks_sim 的恒真守卫
99c132a docs(golden): 修正上一提交的三处错误，并把两条原则写进 README
87a9685 docs(golden): 修正 3 处录制错误叙述、补登记 golden_blocks、挡住源码目录里的裸构建
e258e42 test(golden): 按 81ff884 的读回语义重录 4 张 stack baseline，并把那次语义变更补进文档
5188779 fix(l1-l2): 描述符集按「本帧这条管线」分份写，修掉盲目写当前槽
```

### 17.7 仍然没做、也没推断的

- `readback_rgba8` 有 86 处文本命中、`src/l3_cli/main.cpp` 6 处调用点
  （`:978 :1572 :2160 :2576 :3139 :3590`）—— **哪几条产出过入库 golden 仍未逐个查**。
- stack 四张 + blocks 一张之外，`81ff884^` 与当前树的其它 golden 一致性未碰。
- 全程 **0 次在主检出上 checkout**；所有工作都在 `.probe-t37/wt`。
