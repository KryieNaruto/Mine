# L0 测试数据

## golden_l0.png

离屏自检画面的 golden 基线，由 `magicblocks-l0-cli render --width 320 --height 240
--frame-index 0` 在 **SwiftShader（历史环境，本机已不再提供软件光栅）** 上产出。

- 格式：PNG，320×240，8 位 RGBA（IHDR `bitDepth=8`、**color type 6**），无压缩（zlib store 模式，便于逐像素确定性）
  > **2026-11-18 P3-b 实测复核**：原文写的是「RGB8 **RGBA**」，两个说法自相矛盾（RGB8 是 3 通道）。
  > 直接读 `golden_l0.png` 的 IHDR：`width=320 height=240 bitDepth=8 colorType=6` —— 即 **8 位 / 4 通道**。
  > 同一份检查顺带确认了 color type，链接与内容核对不受影响。
- 内容：4×4 实例化色块网格，实例 0 = 纯红 `(255,0,0,255)`

### 谁在用它

`Offscreen.MatchesGoldenSingleBaseline` 做两层校验：

1. **像素比对**：与实时渲染结果逐像素比较，容差 ≤1%（每通道 ≤2）。
2. **结构化断言**（不依赖 golden 内容）：
   - 左上角（`w/8, h/8`）必须是纯红：`R > 200` 且 `B < 60`
   - golden **自身**左上角也必须带这个标记
   - 右上角（`7w/8, h/8`）必须**不是**红色

第 2 组是为了防止「错基线自我固化」：如果画面上下颠倒、或 RGBA/BGRA 写反，
只要 golden 是跟着错误输出生成的，第 1 步就会「通过」。结构化断言把朝向和通道序
钉死，与 golden 文件内容无关。

> 实测过的坑：读回端做翻行、着色器 `cy` 也做翻行，两者相互抵消，画面朝向看着对、
> 而两处逻辑都是反的。当时先翻 golden 也「全绿」了。现在这组断言会直接失败
> （用翻转后的 golden 做过负向测试，确实 `FAILED`）。
>
> **2026-11 更新（L1 落地后重新签发）**：旧 golden 是在「着色器 `cy` 翻行 + 读回也翻行」
> 这对相互抵消的错误组合下生成的。画面朝向看着对，但 `vUv.y` 被反向，
> 导致实例 1..15 的 UV 渐变系数取反（色块顶部实测 `u≈0.11`，正确应为 `≈0.89`）。
> L1 把读回改成分页分配器页、并修正行序后，色块位置与旧 golden 完全一致，
> 但渐变方向对不上（12172 像素差、均匀 ~0.88 倍）。判定旧 golden 是错向基线，
> 按本文流程重新签发，重新签发后左上角纯红、右上角非红、结构断言全过。
>
> **⚠️ F3 更正（2026-11-17 核对）**：上面这段说的是「重新签发」，但
> `golden_l0.png` 在 git 里的**全部历史只有 `20dd05e`（2026-11-03）一次 `A`，
> 之后没有任何 `M`**（`git log --diff-filter=AM -- MagicBlocks/tests/data/golden_l0.png`
> 只输出一行）。也就是说，这次「重新签发」在版本库里**没有留下记录**。
> 两种可能，本仓库无法判定是哪种：
> (a) 重新生成后内容恰好逐字节相同，git 就不记 `M`；
> (b) 那段描述的是一次没有落库的操作。
> **未决 —— 要定性只需跑一次 `magicblocks-l0-cli render` 与本文的 golden 逐字节比对。**
> 在此之前，把这段读作「有过一次重新签发」，不要读作「git 里能查到那次提交」。
>
> **⚠️ F2 更正（2026-11-17 核对）**：`golden_ui.png` **不是**新补的。
> 它早在 `20dd05e`（2026-11-03）就已存在；`2d9bbf1`（2026-11-11）以
> `golden_ui.png | Bin 307528 -> 307528 bytes` **改写了它**。
> 而 `2d9bbf1` 的提交说明通篇没有提过 `golden_ui.png` 被改。
> 所以查它的来历要查 `2d9bbf1` 那一笔 `M`，**不能停在 `20dd05e` 的 `A`**。

### 重新生成

**只有在渲染逻辑有意变更后才重新生成**，且生成后必须确认左上角是纯红：

```powershell
MagicBlocks\build\magicblocks-l0-cli.exe render --width 320 --height 240 `
    --frame-index 0 --output MagicBlocks\tests\data\golden_l0.png
```

验证（不合格就别提交）：

```powershell
$py = "C:\Users\Administrator\AppData\Local\Programs\Python\Python313\python.exe"
& $py -c "import struct,zlib; ..."   # 或直接跑 ctest，结构化断言会拦住错基线
ctest --test-dir MagicBlocks\build -R Offscreen
```

### 跨驱动

同一份 golden 同时作为 lavapipe（Linux）的基线：两个软件光栅的插值结果在
≤1% 容差内一致。若在 lavapipe 上超出容差，**不要**放宽容差或另存基线，
先确认是否真的只差舍入，并在报告里说明差异再决定。

## golden_ui.png

UI 覆盖层（HUD）的 golden 基线，同样 **SwiftShader（历史环境）** 产出，320×240 RGBA8。

生成命令：

```powershell
MagicBlocks\build\magicblocks-ui-cli.exe render --width 320 --height 240 `
    --output MagicBlocks\tests\data\golden_ui.png
```

被 `ui_Offscreen.MatchesGolden`（`tests/ui_test.cpp`）使用。与 `golden_l0.png` 不同，
它**不**带 4x4 色块结构断言——UI 的判据是通道序/朝向由 `ui_Offscreen.RendersDeterministicFrame`
的确定性 + 同像素复现兜底。

## golden_l2.png —— L2 场景层基线

与 `golden_l0.png` / `golden_ui.png` 同尺寸（320x240 RGBA8），但是**另一套配色**：

| 项 | L0（golden_l0.png） | L2（golden_l2.png） |
| --- | --- | --- |
| 左上角实例 0 | 纯红 | **纯绿** |
| 清屏色 | 纯黑 (0,0,0) | **深蓝 (13,20,51)** |

两套基线**不能互相冒充**：`L2Golden.MatchesL2Baseline` 除了逐像素比对，还额外断言
"左上角必须是纯绿 / 右上角必须不是纯绿 / 背景必须偏蓝而不是纯黑"。
把 `golden_l2.png` 换成 L0 那份，第一条断言立刻失败。

**`frame_index` 必须是偶数**，绿色标定点才落在左上角。

重生成：

```powershell
MagicBlocks\build\magicblocks-l2-cli.exe record --scene demo --width 320 --height 240 \
    --frame-index 0 --record s.mbl2 --output MagicBlocks\tests\data\golden_l2.png
```

重生成后必须跑一遍 `magicblocks_test.exe --gtest_filter=L2Golden.*` 确认通过，
并核对左上角确实是纯绿、背景确实偏蓝。

> **2026-11-12 重新签发过一次。**
> `l2_scene.vert` 自 `20dd05e` 起就按 **TRIANGLE_LIST 的 6 顶点**四边形展开
> `kCorners`（注释明写「0,1,2 → 三角形 A；3,4,5 → 三角形 B」），而
> `draw_selftest_grid` 当时硬编码的是 **TRIANGLE_STRIP + 4 顶点**——两者不匹配，
> 只会画出三角形 (0,1,2)，四边形缺一半。旧版 `golden_l2.png` 就是用这个
> 不匹配的拓扑固化下来的。拓扑按着色器的约定改正后（`vulkan_draw.cpp`），
> 这份基线必须同步重新签发，否则逐像素比对会差 21216 字节。
> 上面的结构断言（左上角纯绿 / 右上角非纯绿 / 背景偏蓝）在拓扑改正前后
> 都成立，所以它们**不能**代替这一项比对。
>
> **F1 更正（2026-11-17 核对）**：上面原先写的日期是「2026-11-11」，与 git 不符。
> `golden_l2.png` 在版本库里**只被改过一次**，就是 `fe06dd7`
> （**2026-11-12 14:00:09**）；`2d9bbf1`（2026-11-11 14:21）**没有**碰它。
> 那段说明是随 `fe06dd7` 一起提交的，所以**日期差一天，基线本身没有错**。
> 已在本行上方改正。

## golden_fsk_*.png —— L4 魔法涂鸦（F-SK）基线

审计 `docs/superpowers/specs/2026-11-11-magicblocks-fsk-fvx-completion-audit.md` 的 GAP-07
指出：F-SK 的 golden **从来没有生成过**。这里补三份，均由 `magicblocks-fsk-cli render` 在
**SwiftShader（历史环境）** 上产出，320x240 RGBA8：

| 文件 | 生成参数 | 它钉住什么 |
| --- | --- | --- |
| `golden_fsk_persp.png` | `render --width 320 --height 240 --strokes 3 --camera perspective` | A1/A2 基线 |
| `golden_fsk_ortho.png` | 同上，`--camera ortho` | A3 相机双模态 |
| `golden_fsk_region.png` | `--width 320 --height 240 --strokes 2 --camera ortho --region` | R-SK-12 双表示 |

被 `SketchGolden.RenderedFrameMatchesBaselineAndPassesStructuralChecks` 等三条用例使用
（`tests/magicblocks_l4_sketch_test.cpp`），判据分三层：

1. **结构断言（不依赖 golden 内容）**：四角为背景色 `(15,18,26)`、
   前景像素占比 ∈ [3%, 60%]、颜色种数 > 2（证明有光照/深度）。
   这三条能挡住「整张上下颠倒 / 通道写反 / 空图」的错基线 ——
   而逐像素比对照样会通过那样的图（见上面 L0 的事故记录）。
2. **与 golden 逐像素比对**，容差 0。
3. **三份 golden 必须两两不同**：persp vs ortho 验 A3（实测差异 7561 像素），
   ortho vs region 验 R-SK-12（实测差异 14430 像素）。

### 重新生成

**只有渲染逻辑有意变更后才重新生成**，且必须走脚本（脚本里同时写着生成参数与结构断言）：

```powershell
$py = "C:\Users\Administrator\AppData\Local\Programs\Python\Python313\python.exe"
& $py MagicBlocks\scripts\fsk_golden.py all --cli MagicBlocks\build\magicblocks-fsk-cli.exe
```

`gen` 重新出图；`check` 对 golden **自身**做结构断言 + 两两差异断言（退出码 0 才算合格）。
`check` 可以脱离用例单独跑，这是防「错基线自我固化」的那一步。

## golden_l4_stack_{basic,no_overlay,inner_off,by_layer}.png —— F-VX 魔法叠叠乐基线

审计 `2026-11-11-magicblocks-fsk-fvx-completion-audit.md` 的 **GAP-07**（F-VX golden 从未落地）。
四张都是 320×200 RGBA8，**SwiftShader（历史环境）** 产出，清屏色 `#0f121a`。

| 文件 | 生成参数 | 背景占比 | 颜色种数 | SHA256（前 16） |
| --- | --- | --- | --- | --- |
| `golden_l4_stack_basic.png` | `--layers 8 --strokes 3`（网格指示缺省 on） | 90.35% | 52 | `0B4EAC25DA394AC2` |
| `golden_l4_stack_no_overlay.png` | 同上 + `--grid-overlay off` | 93.45% | 6 | `8428A3B1F4475228` |
| `golden_l4_stack_inner_off.png` | 同上 + `--inner-pass off` | 90.35% | 39 | `F1270176E9030428` |
| `golden_l4_stack_by_layer.png` | 同上 + `--color-mode by-layer` | 90.35% | 89 | `ECE0FB5E4598F647` |

初版产出于 2026-11-11（fvx，独立构建目录 `build-fvx`）；
**四张已于 2026-11-17 按 `81ff884` 之后的读回语义重录**（原因见下节「读回行序语义变更」，
SHA256 一栏即重录后的值）。背景占比与颜色种数四项与首版**完全一致** ——
这正好证明 `81ff884` 的改动只翻了行序、没有改内容。关键差异：
`basic` vs `no_overlay` 相差 **3470 像素** ——「带网格指示」在像素上的可观测证据；
`basic` vs `inner_off` 相差 **2055 像素**（容差 0 时 2062；ON 颜色种数 5 > OFF 的 3）—— 内面 pass 确实参与绘制。

### 记录前先做结构验证（captain 2026-11-11 规则）

**只有结构性断言全对才允许把图写成 golden**；结构不对说明渲染是错的，带数字上报、不录基线。
脚本：`MagicBlocks/build-fvx/verify_structure.py`（本地验证工具，不入库）。它完全不读 golden，
只对"本次跑出来的图"断言：四角为 `#0f121a`、包围盒非满幅/非退化且大致居中、
前景占比 ∈[3%,60%]、按层改色出现 ≥8 档明暗、内面 ON 比 OFF 颜色更多且两图相差 >500 像素、
同参数两次逐字节相同。实测全部 PASS 后才记录本组 golden。

> **2026-11-17 重录时补做的结构验证**（`verify_structure.py` 在本机已不存在，
> 下面这组数字是用 `.probe-t36/golden_metrics.py` + `.probe-t36/pngdiff.py`
> 直接对生成出来的图算的，**四个案例各跑两次、逐字节相同**才落盘）：
>
> | 案例 | 尺寸 | 背景占比 | 颜色种数 | SHA256（前 16） | 两次运行 |
> | --- | --- | --- | --- | --- | --- |
> | `basic` | 320x200 | 90.35% | 52 | `0B4EAC25DA394AC2` | 相同 |
> | `no_overlay` | 320x200 | 93.45% | 6 | `8428A3B1F4475228` | 相同 |
> | `inner_off` | 320x200 | 90.35% | 39 | `F1270176E9030428` | 相同 |
> | `by_layer` | 320x200 | 90.35% | 89 | `ECE0FB5E4598F647` | 相同 |
>
> 重录后 `StackGolden.*` 6/6 全绿；相邻的 `StackRender/StackSnap/StackSweep/InnerPass/GridOverlay`
> 共 29 条也全绿（证明换 baseline 没有连累别的用例）。

**`inner_off` 曾经被刻意排除**：captain 在共享构建目录观测到 `InnerPass*` 出现 diff=0
（内面 pass 根本没画），而 `build-fvx` 里 `StackRender*` 9/9 全绿 —— 观测不一致时不录基线。
该不一致已于同日解除（ON 5 色 > OFF 3 色、两图差 2129 像素），故现在纳入，并由
`StackGolden.InnerPassOffMatchesGoldenWithStructure` 额外断言"`inner_off` 必须不等于 `basic`"，
专门抓"内面 pass 静默失效"这类回归。

### 读回行序语义变更（`81ff884`）—— 本组 baseline 于 2026-11-17 重录，**先看这一节**

**症状**：`StackGolden.{Basic,InnerPassOff,ByLayer,NoOverlay}MatchesGoldenWithStructure`
四条自 `81ff884` 起全红，差异稳定在 ~7182 像素（11.2%）。有人把它描述成「画面纵向
下移 22px」——**那个描述是错的**，它导致了一次误导性的排查（见本节末尾「排查踩过的坑」）。

**真相是整幅图上下镜像，不是平移**（`320x200` 图像）：

```
实际输出 bbox y = [66, 157]      旧 golden bbox y = [42, 133]     x 区间两者完全相同
direct diff(实际, 旧golden)   = 7182 px / 0.1122 / max_delta 235
diff(flipV(实际), 旧golden)   =    0 px / 0.0000 / max_delta 0     <- 翻转后逐像素完全一致
```

「下移 22px」只是镜像后语义中心点漂移的视觉近似（`199-133=66`、`199-42=157`，
即「镜像」的等价表述），**不是几何真的平移了**。判据要用上面的 `flipV` 对照，不要用中心点位移。

**根因提交**：`81ff884 refactor(baseline): 固化重构前工作区快照（t1~t8 修正路线起点）`。
它自称「固化快照」，**实际改了一条渲染语义**——`src/backend/vulkan/vulkan_target.cpp`
的 `readback_rgba8` 删掉了逐行翻转：

```diff
-    const auto* src = static_cast<const std::uint8_t*>(mapped);
-    for (std::size_t y = 0; y < rows; ++y) {
-      std::memcpy(out + y * row, src + (rows - 1 - y) * row, row);
-    }
+    std::memcpy(out, mapped, row * rows);
```

**这个改动方向是对的**，理由两条，都可以独立核对：

1. Vulkan 图像原点在**左上角**（只有 OpenGL 才是左下角），`vkCmdCopyImageToBuffer`
   写出的第 0 行本来就是**顶行**，读回端**不该**再翻一次。
2. `src/primitives/types.cpp` 的 `make_perspective` 里 `r.at(1, 1) = -1.0f / tan_half`
   已经把「世界 +y 向上」翻成了「NDC +y 向下」，同文件 `:157-159` 的注释明写
   「翻转只允许发生在这一个地方」；`src/primitives/camera.cpp:161` 的注释也写着
   「若这里再 `(0.5f - ndc_y*0.5f)`，就等于翻转两次，画面会上下颠倒」。
   读回端再翻，就是**翻两次**。

顺带说明：`vulkan_target.cpp` 里 `readback_rgba8` 函数体本身已经有一段
`【2026-11-14 修正：这里**不能**翻行】` 的注释，把同样的理由写了进去。
**那段注释当时就写在提交里，但不在提交说明里** —— 这正是它「藏起来」的原因。

**所以不自洽的是旧 golden，不是新代码**：四张 stack baseline 是在 `2d9bbf1` 用
「多翻一次」的渲染版本录制的。`81ff884` 修掉多翻的那一次之后，旧 baseline 记录的是
一个已知错误的状态 —— 它们**不是**「正确基线被破坏」，而是「错误基线终于暴露」。
已于 2026-11-17 重录为本节上表所列的四张。

**为什么单独立这一节**：因为那次语义变更被藏在「固化快照」这类提交里，git 历史里
看不出「这里改了渲染行为」。下次再有人问「某个 golden 为什么对不上」，
**第一件事是查下面这张表**，而不是去怀疑相机参数或投影矩阵。

**变异验证（重录后仍是有判别力的守卫，不是把红改绿）**：
把 `readback_rgba8` 的逐行翻转加回去 → `ninja -t clean` 全量重建 → 这四条
**恰好全部变红**，差异回到 0.1122 / 0.1080 / 0.1140 / 0.0701（容差阈值 0.01）；
改回来再全量重建 → 四条**全部变绿**。原始判据行：

```
[  FAILED  ] StackGolden.BasicMatchesGoldenWithStructure
             error: Expected: (ratio) < (0.01), actual: 0.11221875000000001 vs 0.01
[  FAILED  ] StackGolden.InnerPassOffMatchesGoldenWithStructure
             error: Expected: (ratio) < (0.01), actual: 0.10796875 vs 0.01
[  FAILED  ] StackGolden.ByLayerMatchesGoldenWithStructure
             error: Expected: (ratio) < (0.01), actual: 0.11403125 vs 0.01
[  FAILED  ] StackGolden.NoOverlayMatchesGoldenWithStructure
             error: Expected: (ratio) < (0.01), actual: 0.070093749999999996 vs 0.01
[  PASSED  ] 2 tests.      <- GoldenFilesExistAndDecode / GridOverlayChangesPixels（不读 golden，理应不受影响）
[  FAILED  ] 4 tests
```

也就是说它们**真的在钉读回行序**，重录没有削弱判别力。

### golden 引用对账（2026-11-18，t52 P3-b，裁定七「不重录」）

裁定七决定本轮**不重录** golden，所以这里做的只是「文档 ↔ 用例 ↔ 磁盘」三方对账，
**没有动任何一个 `.png`**（`git status tests/data/` 无 `M`）。判据是三条命令的输出：

```powershell
# 1) 磁盘上有哪些
Get-ChildItem MagicBlocks\tests\data\golden_*.png
# 2) README 提到哪些 / 3) 用例引用哪些
Select-String -Path MagicBlocks\tests\data\README.md -Pattern 'golden_[a-z0-9_]+\.png' -AllMatches …
Get-ChildItem MagicBlocks\tests -Filter *.cpp | Select-String -Pattern 'golden_[a-z0-9_]+\.png' -AllMatches …
```

| golden | 磁盘 | README | 用例引用 | 结论 |
| --- | --- | --- | --- | --- |
| `golden_l0.png` | ✅ | ✅ | ✅ `magicblocks_test.cpp`（`Offscreen.MatchesGoldenSingleBaseline`） | 一致 |
| `golden_ui.png` | ✅ | ✅ | ✅ `ui_test.cpp`（`ui_Offscreen.MatchesGolden`） | 一致 |
| `golden_l2.png` | ✅ | ✅ | ✅ `magicblocks_l2_test.cpp`（`L2Golden.MatchesL2Baseline`） | 一致 |
| `golden_fsk_persp.png` / `_ortho` / `_region` | ✅ | ✅ | ✅ `magicblocks_l4_sketch_test.cpp` | ⚠️ **该文件当前没登记在 `CMakeLists.txt`**，这三条用例不参与构建（见 F4） |
| `golden_l4_stack_{basic,no_overlay,inner_off,by_layer}.png` | ✅ | ✅ | ✅ `magicblocks_l4_stack_golden_test.cpp`（`kGoldenCases` 四张） | 一致（见下方那一处已订正的措辞） |
| `golden_blocks.png` | ✅ | ✅ | ✅ CTest `magicblocks_blocks_sim_deterministic`（`cmake/verify_blocks_sim.cmake`，不在 gtest 里） | 一致 |

**本次对账修正的一处不一致**：`tests/magicblocks_l4_stack_golden_test.cpp` 的文件头原本写着
「另有 `--inner-pass off` 一条**暂不纳入**」，而同一个文件的 `kGoldenCases` 是
`{"basic", "no_overlay", "inner_off", "by_layer"}` —— 四张全纳入。**以代码为准**，
已订正文件头那一句（本次只改注释，不改任何判据，也不改任何 golden 文件）。

**仍然未决、且按裁定七本轮不动的一项**：F3（`golden_l0.png` 声称重生成过，git 里查不到那次提交）
仍标为未决 —— 判定它需要跑一次 `magicblocks-l0-cli render` 与本文 golden 逐字节比对，
那属于「验证时按需录制」的范畴，不在本轮。

## 删掉测试登记 = 让护栏静默消失（比测试变红危险一个量级）

这一节独立于下面那张对照表，因为它是**一类故障形态**，不是某一个 golden 的问题。

> **往这节前面插内容会把它「吃掉」（2026-11-18 P3-b 踩到并修回）**：上一小节末尾是
> 「…重录没有削弱判别力。」再加一行「## …」时，Markdown 把它当成了**段落延续**
> （懒续行），于是本节的整段正文被并进上一个「##」标题之下 —— 标题还在、内容看着还在，
> 但它已经**不是这一节的内容**了。任何一个 `##` 前面都必须是空行，插入也是一样。

`81ff884` 以「refactor(baseline): 固化重构前工作区快照」的说明提交，在同一次改动里做了两件事：

```
81ff884  refactor(baseline): 固化重构前工作区快照
  ├─ 改了 readback_rgba8 的翻行     → golden 对不上    → 会被发现
  └─ 删了 SketchGolden 的用例登记   → 护栏静默消失     → 永远没人发现
```

第一件在测试里制造了**可见的**红色（`StackGolden.*` 四条恒红）；
第二件什么都没制造 —— 它把 `tests/magicblocks_l4_sketch_test.cpp` 从 `CMakeLists.txt` 的
`magicblocks_test` 源文件列表里拿掉了，于是那三条用例**在构建里根本不存在**。跑过滤器得到的是：

```
[==========] Running 0 tests from 0 test suites.
[  PASSED  ] 0 tests.
```

**这是一个完整的绿色。** 没有警告、没有跳过标记、退出码 0。
`SketchGolden.*` 自 `81ff884` 起从未被编译过一次，而本文有一整节在描述它们。

> **判据：`Running 0 tests` 加 `PASSED 0 tests` 不是「通过」，是「什么都没跑」。**
> 任何 `--gtest_filter` 的结果都必须先看 `[==========] N tests from M test suites ran`
> 里的 **N 是否大于 0**，再看红绿。只数 `[  PASSED  ]` 的个数，会把「一条都没跑」读成「全过」。

### 任何动 `CMakeLists.txt` 测试登记的人，必须能回答三个问题

1. **原来有几条？** —— 动手前数一遍 `magicblocks_test` 目标的用例源文件条目数。
2. **现在有几条？** —— 改完再数一遍。
3. **少的去哪了？** —— 若数字变小，逐条说明：哪一条、为什么删、删掉之后它守护的那件事由谁接管。
   **答不出第三条就不要删。**

**这三个问题现在是闸门，不再靠人自觉。** 2026-11-17 起：

```powershell
# 判定(CTest 里也叫 magicblocks_gate_test_registry)
python tools/check_test_registry.py --root MagicBlocks
# 看当前登记清单(行号 + 路径)
python tools/check_test_registry.py --root MagicBlocks --list
# 唯一合法的改基线方式(改完必须重跑上面那条判定)
python tools/check_test_registry.py --root MagicBlocks --update-baseline
```

判据以**落盘基线** `tools/test_registry_baseline.json` 为准，不拿磁盘现状当基准 ——
拿现状当基准等于「删了就等于没约定」，闸门必然假绿。

| 违规形态 | 闸门怎么说 |
| --- | --- |
| 目标消失 | `add_executable 'xxx_test' 不见了` |
| **登记消失** | `消失: tests/xxx.cpp` + `基线记录: 在 CMakeLists.txt:845 登记,最后一次登记它的提交 <sha> (<时间>)` |
| **块缩水** | `缩水: magicblocks_test  基线 44 份,现在 43 份`（条目集合没变、但确实少了一份） |
| 幽灵登记 | `幽灵: tests/xxx.cpp (CMakeLists.txt:847,磁盘上没有 ...)` |
| 基线注水 | `注水: <path> (声称登记于 <sha>)` |
| 基线过期 | `新增: tests/xxx.cpp (CMakeLists.txt:870)` |

退出码 `0` 通过 / `1` 违规 / `2` 用法或环境错误（**解析不出任何登记也报 2，不报绿**）。

手工查历史仍然有用，但只作为定位手段：

```powershell
# 查某一条用例登记是哪个提交动的(-S 只看增删行里含该字符串的提交)
git log --oneline -S "tests/magicblocks_l4_sketch_test.cpp" -- MagicBlocks/CMakeLists.txt
```

第二条命令就是本次查出 `81ff884` 删掉登记的方法，它之所以有效是因为**文件路径名唯一**。
同一次改动里还顺手加了 `l3_ibl_test.cpp` / `l3_material_presets_test.cpp` 两条新用例，
把删除那一行掩在「加了两条用例」的 diff 里，只扫 diff 很容易看漏。

> **教训**：一次提交里「加了几条、删了几条」要**分别数**，不能只看文件数变化。
> `+2 -1` 看起来是净增，实际是**加了功能、同时撤了护栏**。

## 全部 golden 的「录制提交 × 读回行序语义」对照表

**怀疑某个 golden 对不上时，先查这张表。** 逐条核对过 `git log --diff-filter=AM -- <file>`：

| 文件 | 记录在 README 的录制信息 | git 里真正的引入/改动提交 | 录在哪个读回语义下 | 状态 |
| --- | --- | --- | --- | --- |
| `golden_l0.png` | 「2026-11 更新（L1 落地时重生成）」 | `20dd05e`（2026-11-03，**唯一**一次 `A`，之后再无 `M`） | 翻转版 | ⚠️ **F3** |
| `golden_l2.png` | 「2026-11-11 重新签发过一次」 | `20dd05e`（A）→ `fe06dd7`（2026-11-12 M） | 翻转版 | ⚠️ **F1** |
| `golden_ui.png` | 「同期补齐（`magicblocks-ui-cli render` 生成）」 | `20dd05e`（A）→ `2d9bbf1`（2026-11-11 M） | 翻转版 | ⚠️ **F2** |
| `golden_fsk_persp.png` | 「2026-11-11 补三份」 | `2d9bbf1`（2026-11-11，**唯一**一次） | 翻转版 | ⚠️ **F4** |
| `golden_fsk_ortho.png` | 同上 | `2d9bbf1`（2026-11-11，唯一一次） | 翻转版 | ⚠️ **F4** |
| `golden_fsk_region.png` | 同上 | `2d9bbf1`（2026-11-11，唯一一次） | 翻转版 | ⚠️ **F4** |
| `golden_l4_stack_basic.png` | 「产出于 2026-11-11」 | `2d9bbf1` → **2026-11-17 重录（t37）** | 原翻转版 → **现不翻转** | ✅ 已对齐 |
| `golden_l4_stack_no_overlay.png` | 同上 | 同上 | 同上 | ✅ 已对齐 |
| `golden_l4_stack_inner_off.png` | 同上 | 同上 | 同上 | ✅ 已对齐 |
| `golden_l4_stack_by_layer.png` | 同上 | 同上 | 同上 | ✅ 已对齐 |
| `golden_blocks.png` | **README 里没有登记** | `81ff884`（2026-11-14，`A`） | 不翻转 | ⚠️ **F5** |

### 这张表核对出来的不一致（F1/F2 已核对、F3 未决、F4 已实测、F5 已登记，**未擅自修复**）

**F1 —— `golden_l2.png`：日期与提交不符。**
README 写「**2026-11-11** 重新签发过一次 … 否则逐像素比对会差 21216 字节」，
但 `golden_l2.png` 在 git 里**只在 `fe06dd7`（2026-11-12 14:00:09）改过一次**，
`2d9bbf1`（2026-11-11 14:21）**没有**碰它。那段说明是随 `fe06dd7` 一起提交的，
日期差一天。内容描述（拓扑 TRIANGLE_STRIP→TRIANGLE_LIST）与 `fe06dd7` 的改动一致，
**是日期写错了，不是基线错了**。修复方式：把「2026-11-11」改成「2026-11-12」。

**F2 —— `golden_ui.png`：README 说“补齐”，实际是覆盖。**
`golden_ui.png` **早在 `20dd05e`（2026-11-03）就存在**；`2d9bbf1`（2026-11-11）
以 `Bin 307528 -> 307528 bytes` **改写了它**。而 README 原文说
「同期**补齐**了此前缺失的 `golden_ui.png`」——语序会被读成「以前没有，这次补上」。
实际是「以前有，这次换了内容」。**下一次要查 `golden_ui` 的来历，必须查到 `2d9bbf1`
这一笔 `M`，而不是停在 `20dd05e` 的 `A`。** 而 `2d9bbf1` 的提交说明通篇没有提
`golden_ui.png` 被改了。修复方式：把这句改成「`golden_ui.png` 于 `2d9bbf1` 重新生成（覆盖 `20dd05e` 的版本）」。

**F3 —— `golden_l0.png`：README 说「2026-11 更新（L1 落地时重生成）」，但 git 里没有这次重生成。**
`golden_l0.png` 的全部历史只有 `20dd05e`（2026-11-03）一次 `A`，之后**没有任何 `M`**。
README 那段声称的「L1 把读回改成分页分配器页、并修正行序后 … 按本文流程重生成」，
在 git 里**找不到对应提交**。两种可能，我无法从此仓库判定是哪种：
(a) 重生成后内容恰好逐字节相同，git 就没记 `M`；(b) 那段描述的是一次没有落库的操作。
**本次未做验证，如实标为未决。** 要判定很简单：
跑一次当前 `magicblocks-l0-cli` 并与 `golden_l0.png` 逐字节比对——若不同，
说明它同样录在旧语义下，需要像 stack 四张一样重录。**这不在本任务范围。**

**F4 —— `golden_fsk_{persp,ortho,region}.png`：实测结论是**不必重录**（2026-11-17 已实测）。**

它们与 stack 四张是同一个提交（`2d9bbf1`）引入、同一台 SwiftShader（历史环境）、同一条读回路径，
所以**语义上同样录在翻转版下**，这一点先摆明。但"语义上不自洽"不等于"用例会红"，
必须实测。实测方法是把 `tests/magicblocks_l4_sketch_test.cpp` 临时登记回
`CMakeLists.txt`（`add_executable(magicblocks_test ...)` 列表）再全量重建 ——
**因为这三条用例在当前构建里根本不存在**，原因见下。

**先讲这个更严重的事实：`SketchGolden.*` 从未在 `81ff884` 之后被编译过。**

```
$ grep tests/magicblocks_l4_sketch_test.cpp MagicBlocks/CMakeLists.txt
（无输出）
$ git log --oneline -S "tests/magicblocks_l4_sketch_test.cpp" -- MagicBlocks/CMakeLists.txt
81ff884 refactor(baseline): 固化重构前工作区快照（t1~t8 修正路线起点）
b98a02f feat(l0-l3): 落地渲染引擎 L0-L3 全层 + L4 首个玩法 F-SK 魔法涂鸦
```

`81ff884` 在「固化快照」这个提交里，**把 `tests/magicblocks_l4_sketch_test.cpp`
从 `CMakeLists.txt` 里删掉了，没有任何说明**（同一次改动里还加了
`l3_ibl_test.cpp` / `l3_material_presets_test.cpp` 等两条新用例作为掩护）。
后果是：`SketchGolden.*` 三条用例（README 这一节整节描述的对象）
**在构建里根本不存在**，跑 `--gtest_filter=SketchGolden.*` 得到的是
`[==========] Running 0 tests from 0 test suites.` + `[  PASSED  ] 0 tests.` ——
**一个经典的假绿**：0 条用例也能让过滤器「通过」。

这是 `81ff884` 里**同一处「固化快照」名下隐藏的第二处语义变更**，
比读回翻行那次影响更大：读回翻行只是让 golden 对不上（会被发现），
删掉用例登记是**让护栏静默消失**（不会被发现）。

**把登记临时加回去之后的实测结果（1 红 2 绿）：**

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

**关键：那条红的原因不是镜像，也根本不是 golden 比对。** 是
`src/fsk_cli/main.cpp:928` 处的：

```cpp
if (auto s = cmd->push_constants(cmd->push_constant_stage_mask(), 0, sizeof(pc), &pc); !s.ok()) {
```

`push_constant_stage_mask()` 在「本帧管线没有任何 push constant」时返回 **0**，
而 `VulkanCommandList::push_constants`（`vulkan_command.cpp:466`）要求
`(stage_mask & kAllowedPushStages) != 0`，于是直接返回
`stage_mask 只允许 Vertex|Fragment,得到 0`。这是 **t34「push constant 迁到 UBO」
之后的遗留接口不兼容**（管线已经没有 push 块了，调用点没跟着改），
**与读回行序、与 golden 完全没有关系**。

另外两条 `PerspAndOrthoBaselinesDiffer` / `RegionAndRibbonBaselinesDiffer` 是
**绿的** —— 但它们只做「三份 golden 两两必须不同」，从不与实时渲染结果比对，
所以绿了也**不证明 golden 内容对**。

**所以 F4 的处置是：不重录，也不改基线。** 理由链：
1. 现在**没有任何用例在比对这三份 golden**（唯一会比对的
   `RenderedFrameMatchesBaselineAndPassesStructuralChecks` 在跑到比对之前就
   因为 `push_constants` 挂了）；
2. 在 `push_constants` 修好之前，重录 golden 是**无意义的**——没有东西会去读它；
3. 修好后是否会翻车，取决于那次比对，而**现在拿不到这个信息**。

**给下一个人的明确待办（按顺序）：**
1. 修 `fsk_cli/main.cpp:928` —— 管线无 push 块时应当**跳过** `push_constants`，
   而不是用 mask=0 去调。同类调用点见下方清单；
   > **更正（2026-11-17 追加）**：本条原先写作「以及 `l3_cli`/`ui_cli`/`sky_cli` 里同样的调用点」，
   > 其中 **`l3_cli`、`sky_cli` 根本没有这个调用**（`push_constant_stage_mask` 在这两个目录下各 0 处命中）——
   > 那是凭印象写下的，不是在代码里查出来的。**写「同类调用点」只能写查得出来的东西**，
   > 编造的清单会让人去改本来正确的文件。实际清单见下。
2. 把 `tests/magicblocks_l4_sketch_test.cpp` **把登记加回 `CMakeLists.txt`**
   （`81ff884` 删掉它没有任何说明，看起来是误删或漏改）；
3. 然后再跑 `--gtest_filter=SketchGolden.*`，**用那时的结果决定要不要重录三份 golden**。

#### `push_constants(... push_constant_stage_mask() ...)` 调用点全量清单

判据：在 `src/` + `tests/` 下用文本搜索取**同一行里同时出现** `push_constants(` 与
`push_constant_stage_mask()` 的行（`git grep` 同理；2026-11-17 实查，共 **11 处**）。
**区分「已实测」与「未实测」两栏，未实测的一律不做推断。**

| 调用点 | 状态 |
| --- | --- |
| `src/fsk_cli/main.cpp:928` | **已实测会挂**（F4 那次运行，报 `stage_mask 只允许 Vertex\|Fragment,得到 0`） |
| `src/android/sketch_session.cpp:592` | **已实测会挂** |
| `src/cube_demo/main.cpp:445` | 未实测 —— 是否出错取决于该管线当时有没有 push 块 |
| `src/model_cli/main.cpp:311` | 未实测 —— 同上 |
| `src/ui_cli/render_backend.cpp:318` | 未实测 —— 同上 |
| `src/ui_cli/render_backend.cpp:576` | 未实测 —— 同上 |
| `tests/magicblocks_l1_descriptor_test.cpp:936` | 未实测 —— 同上 |
| `tests/magicblocks_l1_test.cpp:809` | 未实测 —— 同上 |
| `tests/magicblocks_msaa_pixel_test.cpp:474` | 未实测 —— 同上 |
| `tests/magicblocks_msaa_pixel_test.cpp:485` | 未实测 —— 同上 |
| `tests/magicblocks_msaa_pixel_test.cpp:494` | 未实测 —— 同上 |

**为什么有的会挂、有的不会（唯一依据）**：`push_constant_stage_mask()` 在
**管线有 push 块时返回非 0 掩码**，调用正常；在**管线没有任何 push 块时返回 0**，
会被 `VulkanCommandList::push_constants`（`vulkan_command.cpp:466` 的
`(stage_mask & kAllowedPushStages) == 0` 分支）拒掉。
所以「会不会挂」取决于**那一条管线当时有没有 push 块**，不取决于这几行代码本身。

以下**不是**调用点，别去改：`vulkan_command.cpp:240/242`、`vulkan_program.cpp:261/840`、
`vulkan_command.h:161`、`vulkan_pipeline.h:138` 是定义/内联实现；
`scene/recorder.cpp:483`、`tests/ui_test.cpp:117` 是测试桩（`return 0`）。

> 注意：`--gtest_list_tests` 里还有 `SketchDocument.` / `SketchCapability.` /
> `SketchDualRepresentation.` / `SketchFailures.` / `SketchDeterminism.` /
> `SketchMerge.` / `SketchEmpty.` / `SketchEndToEnd.` / `SketchCommandMode.` 这些套件 ——
> 它们来自 `magicblocks_l4_sketch_canvas_test.cpp`，**不是**被删的那个文件。
> 别把它们的全绿当成 F-SK 渲染路径有护栏。



**F5 —— `golden_blocks.png`：已补登记（2026-11-17），见本文末尾「`golden_blocks.png`」一节。**

> **F1/F2/F3 的叙述已于 2026-11-17 直接改正**（下文对应位置各留一条更正说明）。
> **F4 已实测**，结论是「不重录」，理由是它的那条比对用例根本没被编译 —— 见上文。
> **F5 已补登记。** 本次没有改动任何 `golden_*.png` 文件本身（除 stack 四张）。

### 排查踩过的坑（写给下一个人）

1. **「下移 22px」是镜像的视觉近似，不是平移。** 判「是否镜像」只能用
   `diff(flipV(actual), golden) == 0`，不能用中心点位移或 bbox 对比。
2. **`front_face` 绕序不是根因。** 把它从 `Clockwise` 变异回 `CounterClockwise`
   并全量重建，差异数字**一模一样**（7184 / 0.11225 / 235）。变异实验是排除嫌疑的唯一硬办法。
3. **相机参数不是根因。** `cmd_stack` 的函数体在 `5abd0a5` 与 `81ff884` 之间
   **531 行逐字节相同**（`git diff --no-index` 零输出）；`81ff884` 也**没有**碰
   `types.h` / `camera.cpp` / `camera.h`（`git show --stat` 空）。
   另：曾有结论说「`cmd_stack` 漏了俯仰角、应改成 `(6,4,6)->(0,0,0)`」——
   **那是 `cmd_blocks` 的相机**，照它改会把 stack 改坏。
4. **提交说明不可信，以 `git show <c>:<path>` 的实际 diff 为准。**
   本次事故的元凶提交说明写的是「固化重构前工作区快照」，实际改了读回语义。
5. **`inner_off` 的 2d9bbf1 版本另有独立缺陷**（与行序无关）：
   `mutated(inner_off)` 与 `old_inner_off` 直接对比有 **4173 px** 差异、
   翻转对比反而 **7748 px**（更远），而 `mutated(basic/no_overlay/by_layer)`
   与各自的旧 golden **逐像素完全相同（0 px）**。也就是说旧 `inner_off.png`
   **不是**用「多翻一次」那版代码录出来的，它还叠加了别的差异
   （疑似 `--inner-pass` 参数在录制时的形态与现在不同）。
   重录后的 `inner_off` 与当前代码自洽，此问题随之消失；但**若有人回头考古
   `2d9bbf1` 的 `inner_off`，别指望能用「翻转」解释它**。

6. **差异来源不明时，绝不重录 golden。** 重录 = 把未知状态固化成标准答案。
   判「差异是不是翻转」只有一个判据：`diff(flipV(actual), golden)`。
   本次两侧的实测结果正好把这条原则演示了一遍：

   | | 直接比 | `flipV` 后比 | 结论 |
   | --- | --- | --- | --- |
   | `golden_l4_stack_*` 能复现旧基线的那三张 | 7000+ px | **0 px** | 差异**就是**翻转 → 只差行序，可以重录 |
   | `golden_blocks.png` | 5456 px | **2728 px（不为 0）** | 差异**不是**翻转，来源未知 → **不重录** |

   旁证：`golden_blocks` 当前产出 **31** 色、旧 golden **38** 色 —— 行序变了整数集合不该变，
   集合本身都变了说明还叠着别的渲染差异。
   **这和「不许为了让测试变绿而改 golden」是同一条原则**：基线只能记录「我们已经认可的正确状态」，
   不能记录「当前恰好跑出来的东西」。

7. **恒真守卫：golden 缺失时应当 FAIL，不是 PASS。**
   `cmake/verify_blocks_sim.cmake:33` 写的是

   ```cmake
   if(EXISTS "${GOLDEN}")
     ... 比对 ...
   else()
     message(STATUS "...（未找到 golden，跳过比对）")
   endif()
   ```

   于是 `golden_blocks.png` 一旦丢失或被改名，`magicblocks_blocks_sim_deterministic`
   只打一行 `STATUS` 然后**照样 PASS**。这类结构叫「恒真守卫」：
   它守的东西不存在时反而不再报警，**而那恰恰是它最该报警的时刻**。
   正确写法是 `message(FATAL_ERROR)`，让「基线没了」直接变红。
   对照：`StackGolden.*` 缺 golden 时走 `ASSERT_FALSE(golden.pixels.empty())`，直接失败 —— 那才是对的。
   查同类问题：搜 `if(EXISTS` 后接 `else()`、且 `else()` 里只有 `message(STATUS ...)` 的写法。

   > **已修（2026-11-17）。** 先实测复现：`-DGOLDEN=<不存在的路径>` → `exit 0`。
   > 改后 → `exit 1`，打印 `golden 不存在，无法完成比对`。
   > 搜索形态：`git grep -n 'message(STATUS' -- MagicBlocks/cmake/`，
   > 凡是 `else()` 分支里说「跳过 / 未找到 / 无基线」的都是同一个病。
   >
   > 顺带一个真实收获：守卫一改成 FAIL，`magicblocks_blocks_sim_deterministic`
   > **立刻从假绿变真红** —— 它本来就对不上（`golden_blocks.png` 与当前产出差 5456 px，
   > 且 `flipV` 后仍差 2728 px，**不是**翻转问题）。它此前能「通过」，
   > 纯粹是因为守卫在替它放水。
   > **它是已知红、且是有意保留的**，见下方
   > `## golden_blocks.png …` 一节里的「🔴 已知红」小节。

   > **本条的一般形态**：守卫真正守护的对象一旦消失，守卫自己也闭嘴 ——
   > 于是「护栏没了」这件事**恰好不会报警**。
   > 检查方法不是读代码，而是**把被判对象弄走再跑一次**：
   > `cmake -DGOLDEN=<不存在的路径> -P <脚本>` 必须非 0。
   > 任何一个「针对某文件/某目录的检查」，都值得问一句：
   > **那个文件不存在时，它是红还是绿？**

8. **写「同类调用点」只能写查得出来的东西。**
   本次有一处凭印象写下的清单（「同类的 `l3_cli`/`sky_cli` 调用点」），实查这两个目录各 **0 处**。
   抄错行号会让人定位失败，**编造的清单会让人去改本来正确的文件**。
   规则：要么给出搜索输出与行号，要么明写「未实测」。

9. **只在一种环境下验证过的绿色，不是绿色。**
   本次的闸门自测 `tools/tests/test_test_registry_gate.py` 在我本地 shell 里 **11/11 全绿**，
   挂进 CTest 之后 **4 条失败** —— 而失败的不是闸门，是**断言本身**：

   ```
   AssertionError: '消失' not found in '[G-TESTREG] ��\ufffd\ufffd …'
   ```

   Windows 的 Python `sys.stdout` 默认按 **ACP** 编码（中文机 = GBK）。
   我在本地 shell 里设了 `PYTHONIOENCODING=utf-8` / `PYTHONUTF8=1`，
   这把这个事实**完美地盖住了**；ctest 起子进程时没有这两个变量，于是：

   - 子进程吐 GBK 中文 → 父进程 `decode("utf-8")` 得到满屏替换字符 → `assertIn` 全挂；
   - 更隐蔽的是：连 `assertIn("消失", out)` 里的**字面量本身**都被按 ACP 编码坏了。

   修法两条，**缺一不可**：

   - 被检查的程序自己 `sys.stdout.reconfigure(encoding="utf-8", errors="replace")`
     —— 输出是给人读、也是给断言读的，不该依赖调用方环境；
   - 测试给子进程**显式**传 `PYTHONIOENCODING` / `PYTHONUTF8`。

   复验方法：**把这两个环境变量清掉再跑一遍**，模拟 ctest 的裸环境。

   > **一般化**：任何「我在自己 shell 里跑是绿的」结论，都要问一句
   > **「这个绿灯依赖了我环境里的哪个变量/哪个路径/哪个默认值？」**
   > 凡是靠环境变量才成立的通过，换个执行器（ctest / CI / 别人的机器）就会变红，
   > **而那正是它第一次真正被检验的时刻**。今天这条闸门差点带着一个永远绿的自测进仓库。

10. **一个漏检的闸门，本身就是它要抓的病。**
    `tools/check_test_registry.py` 在自测里被抓出四个解析 bug，共同结构全部是
    **「解析器静默漏掉一部分，而所有计数器看起来正常」**：

    | bug | 现象 |
    | --- | --- |
    | 源文件行正则 `\.cpp\s*$` | 漏掉列表最后一条带右括号的登记行（`--list` 数到 43，`tests/` 下有 44 个 `*_test.cpp`） |
    | 目标名正则不容 `-` | `magicblocks-l0-cli` 截断成 `magicblocks`，9 个 CLI 被当测试目标，`src/ui_cli/main.cpp` 混进基线 |
    | 用 `magicblocks` 前缀筛目标 | 同上，CLI 全部命中（改 `_test` 后缀） |
    | `counts` 归属取最后一个匹配 | 44 条全算到 `CMakeLists.txt` 末尾那个 `mb_shader_tool` 头上 |

    更早还有一次：第一版「删掉一条登记」的自测，闸门**判绿** ——
    因为那条用例**自己什么都没删**（fixture 结尾是 `  tests/b_test.cpp)`，
    替换目标却写成 `  tests/b_test.cpp\n`，一次都没命中，静默 no-op）。

    > **所以：写闸门的第一件事是写一条「把违规造出来、闸门必须红」的用例。**
    > 一条没有负向对照的闸门，和没有闸门在观测上是等价的 ——
    > 唯一区别是它让人**以为**有闸门。

被 `StackGolden.*`（`tests/magicblocks_l4_stack_golden_test.cpp`）使用，判据四层：
① 四角必须是背景；② 画面中心 17×17 有非背景像素；③ 前景占比在区间内、颜色种数下限；
④ 与 golden 逐像素比（容差 4/255、差异像素 < 1%）。
另外 `GridOverlayChangesPixels` 独立于 golden：同参数只差 `--grid-overlay on/off`，两图必须差 >200 像素。

重生成（**只在渲染逻辑有意变更时**；生成后必须重跑结构验证并核对上表数字）：

> ⚠️ `build-fvx\` 这个目录**现在已经不存在**（它当年是录制时自己的临时构建目录）。
> 用**当前**的构建目录，且**先出图到临时目录**，别直接覆盖 golden ——
> 结构不对时 golden 还没被污染：
>
> ```powershell
> $sb  = "$env:TEMP\t37-golden"
> $cli = "MagicBlocks\build\<你的构建目录>\magicblocks-l3-cli.exe"
> & $cli stack --width 320 --height 200 --layers 8 --strokes 3 --output "$sb\basic.png"
> # 每个案例跑两次，SHA256 必须相同；再核对背景占比 / 颜色种数 / 四角背景 / 中心有墨
> # 全部通过后再 Copy-Item 覆盖到 tests/data/，最后跑 --gtest_filter=StackGolden.*
> ```
>
> 下面的 `build-fvx` 命令保留原样只为记录「当初是怎么生成的」，
> **照抄会失败**（目录不存在）。

```powershell
$g = "MagicBlocks\tests\data"
MagicBlocks\build-fvx\magicblocks-l3-cli.exe stack --width 320 --height 200 --layers 8 --strokes 3 `
    --output "$g\golden_l4_stack_basic.png"
MagicBlocks\build-fvx\magicblocks-l3-cli.exe stack --width 320 --height 200 --layers 8 --strokes 3 `
    --grid-overlay off --output "$g\golden_l4_stack_no_overlay.png"
MagicBlocks\build-fvx\magicblocks-l3-cli.exe stack --width 320 --height 200 --layers 8 --strokes 3 `
    --inner-pass off --output "$g\golden_l4_stack_inner_off.png"
MagicBlocks\build-fvx\magicblocks-l3-cli.exe stack --width 320 --height 200 --layers 8 --strokes 3 `
    --color-mode by-layer --output "$g\golden_l4_stack_by_layer.png"
```

核对后跑 `magicblocks_test.exe --gtest_filter=StackGolden.*`。

**重录记录（2026-11-17，t37）**

| 项 | 内容 |
| --- | --- |
| 为什么重录 | `81ff884` 修掉了 `readback_rgba8` 的重复翻转，旧 golden 录在「翻两次」的错误状态下，四条用例恒红 |
| 生成命令 | 上表四组参数，CLI 为 `magicblocks-l3-cli`（当前主检出的构建） |
| 环境 | Windows + SwiftShader（历史环境，本机已不再提供软件光栅），320×200，清屏色 `#0f121a` |
| 验证 | 每案例两次运行 SHA256 相同；背景占比/颜色种数四项与首版完全一致；重录后 `StackGolden.*` 6/6 全绿 |
| 负向对照 | 把逐行翻转加回 `readback_rgba8` → `ninja -t clean` 全量重建 → 四条**恰好全部变红**（0.1122/0.1080/0.1140/0.0701，阈值 0.01）；改回再全量重建 → 全部变绿。判别力未被削弱 |
| 未改动 | `81ff884` 本身（历史不改写）；F-SK 三张 `golden_fsk_*.png`（见上文 F4：**已实测结论是不重录**，因为比对的用例没被编译） |

## golden_blocks.png + golden_blocks_script.txt —— F-BL 魔法积木 blocks-sim 基线

（**本节为 2026-11-17 补登记**：这份 1.0 MB 基线由 `81ff884` 引入后一直没有登记，
属核对项 F5。）

| 项 | 值 |
| --- | --- |
| 文件 | `golden_blocks.png`（640×400 RGBA8，1024543 B）、`golden_blocks_script.txt`（意图脚本，2246 B）、`bad_blocks_script.txt`（负向脚本，510 B） |
| 引入提交 | `81ff884`（2026-11-14）——**引进时 `tests/data/README.md` 里没有对应说明** |
| 谁在用 | CTest `magicblocks_blocks_sim_deterministic`（`CMakeLists.txt:1017-1024`），跑 `cmake/verify_blocks_sim.cmake` |
| 判据 | **逐字节**比对：① 同一脚本跑两次 SHA256 必须相同（design §9.2 录制/回放）；② 产出必须与 `golden_blocks.png` SHA256 完全相同（防"稳定地画错了"） |

**⚠️ 补登记时实测：这份基线目前与代码不一致，`blocks_sim_deterministic` 是红的。**

补登记时顺手跑了它所属的 CTest，原始输出：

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

**结构数字**（`640x400`，清屏色 `#0f121a` 容差 6）：

| | 背景占比 | 颜色种数 | SHA256 前 16 |
| --- | --- | --- | --- |
| 当前产出 | 98.93% | **31** | `B650FBBC9A1A607E` |
| `golden_blocks.png` | 98.93% | **38** | `BDACA8176FCCC884` |

**它和 stack 四张不是同一种病。** 我试过几种单一行序假设，都不能解释：

```
直接比          : 5456 px / 0.0213
flipV 后比      : 2728 px / 0.0107   <- 减半，但**不为 0**
flipV + 下移 1 行: 3450 px
rot180 后比     : 4746 px
flipV + 水平移 67: 5232 px
```

而 stack 四张里能精确复现旧 golden 的那三张，`flipV` 后是 **0 px / 0.0**。

**颜色种数 38 vs 31 也说明不只是行序**（行序变了，整数集合不该变 —— stack 四张重录前后
颜色种数完全一致，正是这个道理）。这里集合本身都变了。所以 `golden_blocks.png` 与
当前代码之间**至少还叠加了另一处渲染差异**，行序只是其中之一。

### 🔴 已知红：这张 golden「从未正确录制过」—— 不是「曾经正确、后来坏了」

> **captain 2026-11-17 裁定：保留为已知红，不删、不重录。**
> 本节的存在意义是让下一个人一眼分辨：**这是待解问题，不是待修的坏数据。**

**性质判定（这是最关键的一句）**：

它不是「以前是对的、某次改动把代码改坏了」，而是**这张 golden 从被提交的那一刻起，
就没有对应的、被真正执行过的正确状态**。依据是三条机器产出的事实：

```
$ git log --follow --format='%h %cI %s' -- MagicBlocks/tests/data/golden_blocks.png
81ff884 2026-11-14T20:26:52+08:00 refactor(baseline): 固化重构前工作区快照（t1~t8 修正路线起点）

$ git rev-parse 81ff884^:MagicBlocks/tests/data/golden_blocks.png
fatal: path ... exists on disk, but not in '81ff884^'      <- 它在 81ff884 之前不存在

$ git grep -l 'blocks-sim' 81ff884^ -- MagicBlocks/src      -> (空)      <- 命令之前也不存在
$ git log --oneline -S'cmd_blocks_sim' -- MagicBlocks/src/l3_cli/main.cpp
81ff884 refactor(baseline): 固化重构前工作区快照
```

也就是说：**`blocks-sim` 命令、这条 CTest、这张 golden，三者是同一笔提交一起进来的。**
而 `81ff884` 同时改了 `readback_rgba8` 的读回行序 —— 所以这张 golden 记录的，
是一个**在今天的读回语义下从未被真正跑出过**的画面。

它没有可用的旧基线（`81ff884^` 里没有这个文件），因此**既无法证明旧值对，也无法证明新值对**。

**实测数字（全部我与 captain 都测过；两张图都是 640×400 = 256000 px）**：

| 项 | 当前产出 | `golden_blocks.png` |
| --- | --- | --- |
| 文件 SHA256 | `B650FBBC9A1A607E…`（`b650fbbc9a1a607e1dd70519b0639531bb8d5a825d996b779c3a895e61d59f4b`） | `BDACA8176FCCC884…`（`bdaca8176fccc884a5028c0e6ceb4952115b069894952ce2df950ebade18ac54`） |
| 背景占比 | 98.93% | 98.93% |
| 颜色种数 | **31** | **38** |
| 内容 bbox | `x=[222,350] y=[240,308]`（129×69） | `x=[222,350] y=[91,159]`（129×69） |

**bbox 宽度与高度完全一样（129×69），只有 y 不同** —— 这否掉了「几何/尺寸变了」这一类解释。

各种单一行序假设都不成立：

```
直接比          : 5456 px / 0.02131 / max_delta 200
flipV 后比      : 2728 px / 0.01066 / max_delta 155    <- 减半，但**不为 0**
flipV + 下移 1 行: 3450 px
rot180 后比     : 4746 px
flipV + 水平移 67: 5232 px
```

**判据：如果是读回翻行，`flipV` 后必须是 0 px。** 同一次会话里重出四张 stack 图，
`direct` 全是 **0 px**、`flipV` 全是 7000+ px —— 那才叫「差异就是翻转」。
这里 `direct` 和 `flipV` **两个都不为 0** → **差异不是翻转，来源未知**。

**颜色集合本身也变了**（行序变了，整数集合不该变 —— stack 四张重录前后颜色种数完全一致，正是这个道理）。
逐像素比集合，两边各有一批对方没有的中间色，而且是**成组、同色调**的：

```
只在产出里 : (22,56,71) (42,106,134) (43,107,135) (43,108,137) …   偏暗的蓝绿
只在 golden 里: (52,131,165) (53,132,167) (53,133,168) (54,134,170) …  偏亮的蓝绿
```

成组出现说明这是一片**被不同强度光照到的表面**（抗锯齿/渐变边缘），
不是零散的数值噪声 —— 两边的差异至少叠加了一处**光照或着色强度**级别的变化，
行序只是其中之一。

### 判定「它应该长什么样」需要什么（下一个人的入口）

**光靠重录不行。** 重录只会把「当前代码恰好画出来的东西」写进去，
而这正是第 6 条原则禁止的：基线只能记录「我们已经认可的正确状态」。

需要的是一条**不受 `81ff884` 读回语义影响的独立判据**，至少满足其一：

1. **CPU 侧复算 bbox**：用 `BlockSession` 的文档状态 + 相机矩阵，在 CPU 上算出每个块的屏幕投影 bbox，
   与 PNG 里的非背景 bbox 对照。`blocks-sim` 的相机是固定的
   （`position=(4.2,5.6,6.4) → target=(0,0.5,0)`，见本文下方「脚本固定参数」），
   所以这个复算是可复现的。
   **先要回答的问题是：块该出现在 y≈91..159 还是 y≈240..308。** 这一步只需要一个投影，不需要 GPU。
2. **另找一条不经 `readback_rgba8` 的路径**：例如把同一帧的深度/颜色在 GPU 侧直接写入一张
   CPU 可读的 buffer（不经 `vkCmdCopyImageToBuffer` 的行序约定），再对照。
3. **跨实现对照**：在另一个后端（或一个不依赖 Vulkan 行序的参考实现）上渲染同一脚本。

在这条独立判据出现之前，任何重录都只是**猜**。

### 当前状态：红，且这是预期行为

```
$ ctest --test-dir <build> -R blocks_sim
1/3 Test #915: magicblocks_blocks_sim_golden_script ...   Passed
2/3 Test #916: magicblocks_blocks_sim_deterministic ...***Failed
3/3 Test #917: magicblocks_blocks_sim_bad_script ......   Passed
```

**红比假绿诚实。** 在 2026-11-17 之前，这条 CTest 其实是**假绿**的 ——
`cmake/verify_blocks_sim.cmake` 里那个恒真守卫（见本文第 7 条踩坑）在 golden 缺失时放行；
而 golden 存在时它又因为差异对不上而红。也就是说它**从来只有两种状态：假绿或红**，
只是以前没人知道。

**明确不做的事（captain 裁定，不是遗漏）**：

- **不删它**：删掉 = 把「有东西没对过」变成「看不见有东西没对过」。今天刚证过这条路的危害。
- **不重录它**：`flipV` 后 2728 px 不为 0、颜色集合也变了 → 来源未知，重录 = 固化未知状态。

→ **待解问题（不是待修的坏数据）**：先做出上面任一条独立判据，判定块该在 y≈91..159 还是 y≈240..308，
再决定是重录还是修代码。



**它跑的不是 golden 比对用例，是一条 CTest。** 所以 `--gtest_filter` 里看不到它，
`ctest -R blocks_sim` 才是它的入口。

相关 CTest 共三条：

| 名字 | 作用 |
| --- | --- |
| `magicblocks_blocks_sim_golden_script` | 用 `golden_blocks_script.txt` 跑一遍，**脚本里每条 `expect` 都是一次断言**（块数/选中 id/doc_hash/状态）；任一条不符即 exit 1 且**不写 PNG** |
| `magicblocks_blocks_sim_deterministic` | 同上跑两次 + 与 `golden_blocks.png` 逐字节比对 |
| `magicblocks_blocks_sim_bad_script` | 用 `bad_blocks_script.txt` 验"脚本语法错误必须报错"，`WILL_FAIL TRUE` |

**脚本固定参数**（写在 `golden_blocks_script.txt` 头部注释里）：
视口 `640×400`；相机由 `cmd_blocks_sim` 固定为
`position=(4.2, 5.6, 6.4) → target=(0, 0.5, 0)`，所以像素与世界格一一对应。
坐标都是 640×400 视口下的屏幕像素。

重新生成：

```powershell
# 先跑脚本并确认所有 expect 都过（不过就不会写 PNG），再覆盖 golden
MagicBlocks\build\magicblocks-l3-cli.exe blocks-sim --width 640 --height 400 `
    --script MagicBlocks\tests\data\golden_blocks_script.txt `
    --output MagicBlocks\tests\data\golden_blocks.png
# 然后跑三条 CTest 验证
ctest --test-dir MagicBlocks\build -R blocks_sim
```

> **⚠️ 一个需要留意的静默跳过**：`cmake/verify_blocks_sim.cmake:33` 的写法是
> ```cmake
> if(EXISTS "${GOLDEN}")
>   ... 比对 ...
> else()
>   message(STATUS "...（未找到 golden，跳过比对）")
> endif()
> ```
> 也就是说 **golden 文件一旦丢失或被改名，这条 CTest 只会打一行 STATUS 然后照样 PASS**，
> 不会变红。这正是「缺基线等于没有护栏」的形态，与 `StackGolden.*` 里
> 「缺 golden 直接 `ASSERT_FALSE(golden.pixels.empty())`」的做法正好相反。
> **本次未改动它**（属 CTest 代码，不在文档任务范围），但记在这里：
> 若哪天有人删/挪了 `golden_blocks.png`，`ctest -R blocks_sim` 不会告诉你。



