# L0 测试数据

## golden_l0.png

离屏自检画面的 golden 基线，由 `magicblocks-l0-cli render --width 320 --height 240
--frame-index 0` 在 **SwiftShader** 上产出。

- 格式：PNG，320×240，RGB8 **RGBA**（color type 6），无压缩（zlib store 模式，便于逐像素确定性）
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
> **2026-11 更新（L1 落地时重生成）**：旧 golden 是在「着色器 `cy` 翻行 + 读回也翻行」
> 这对相互抵消的错误组合下生成的。画面朝向看着对，但 `vUv.y` 被反向，
> 导致实例 1..15 的 UV 渐变系数取反（色块顶部实测 `u≈0.11`，正确应为 `≈0.89`）。
> L1 把读回改成分页分配器页、并修正行序后，色块位置与旧 golden 完全一致，
> 但渐变方向对不上（12172 像素差、均匀 ~0.88 倍）。判定旧 golden 是错向基线，
> 按本文流程重生成，重生成后左上角纯红、右上角非红、结构断言全过。
> 同期补齐了此前缺失的 `golden_ui.png`（`magicblocks-ui-cli render` 生成）。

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

UI 覆盖层（HUD）的 golden 基线，同样 **SwiftShader** 产出，320×240 RGBA8。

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

> **2026-11-11 重新签发过一次。**
> `l2_scene.vert` 自 `20dd05e` 起就按 **TRIANGLE_LIST 的 6 顶点**四边形展开
> `kCorners`（注释明写「0,1,2 → 三角形 A；3,4,5 → 三角形 B」），而
> `draw_selftest_grid` 当时硬编码的是 **TRIANGLE_STRIP + 4 顶点**——两者不匹配，
> 只会画出三角形 (0,1,2)，四边形缺一半。旧版 `golden_l2.png` 就是用这个
> 不匹配的拓扑固化下来的。拓扑按着色器的约定改正后（`vulkan_draw.cpp`），
> 这份基线必须同步重新签发，否则逐像素比对会差 21216 字节。
> 上面的结构断言（左上角纯绿 / 右上角非纯绿 / 背景偏蓝）在拓扑改正前后
> 都成立，所以它们**不能**代替这一项比对。

## golden_fsk_*.png —— L4 魔法涂鸦（F-SK）基线

审计 `docs/superpowers/specs/2026-11-11-magicblocks-fsk-fvx-completion-audit.md` 的 GAP-07
指出：F-SK 的 golden **从来没有生成过**。这里补三份，均由 `magicblocks-fsk-cli render` 在
**SwiftShader** 上产出，320x240 RGBA8：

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
四张都是 320×200 RGBA8，**SwiftShader** 产出，清屏色 `#0f121a`。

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

### 这张表核对出来的不一致（F1–F5，均已实测，**未擅自修复**）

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

**F4 —— `golden_fsk_{persp,ortho,region}.png`：同样录在 `2d9bbf1` 的翻转版语义下。**
它们与 stack 四张是同一个提交引入、同一台 SwiftShader、同一条读回路径，
所以**在 `81ff884` 之后同样不自洽**。但它们是否也红，取决于 `SketchGolden.*` 的结构断言
是否碰巧接受镜像 —— README 前面写过「那三条能挡住整张上下颠倒」，
但**我没有实测过这四条用例在 `81ff884` 下的过/不过**，所以不在此下结论。
本任务只重录 stack 四张（captain 裁定范围），**F-SK 三张是否也需要重录，作为待办留给下一个人**。

**F5 —— `golden_blocks.png`（1.0 MB）没有任何登记。**
它由 `81ff884` 引入（`tests/data/golden_blocks.png`、`golden_blocks_script.txt`、
`bad_blocks_script.txt` 三个文件），README 里**一个字都没提**。它录在 `81ff884`
（即不翻转）语义下，所以**是自洽的**——但它的生成命令、判据、由哪条用例使用，
全部无记录。修复方式：补一节登记。

> **以上 F1–F5 只是核对结论，本次没有改动这些文字或文件**（除 stack 四张及其上表）。
> 改 README 的叙述属于文档修正，改 `golden_fsk_*` 属于重录，都需要单独裁定。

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
| 环境 | Windows + SwiftShader，320×200，清屏色 `#0f121a` |
| 验证 | 每案例两次运行 SHA256 相同；背景占比/颜色种数四项与首版完全一致；重录后 `StackGolden.*` 6/6 全绿 |
| 负向对照 | 把逐行翻转加回 `readback_rgba8` → `ninja -t clean` 全量重建 → 四条**恰好全部变红**（0.1122/0.1080/0.1140/0.0701，阈值 0.01）；改回再全量重建 → 全部变绿。判别力未被削弱 |
| 未改动 | `81ff884` 本身（历史不改写）；F-SK 三张 `golden_fsk_*.png`（见上文 F4，待单独裁定） |

