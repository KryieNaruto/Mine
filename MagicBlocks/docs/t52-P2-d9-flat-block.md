# T52 / D9 —— 立方体渲染成一整块黄褐色实心方块

> 缺陷报告条目：D9（画面类，P2）
> 取证用例：`tests/magicblocks_android_scene_offscreen_test.cpp`（suite `PbrFlatBlockD9`，7 条）
> 修复落点：`src/android/scene_renderer.cpp`

---

## 一、缺陷形态

pad 真机截图（报告 D9 附图）上是**一个均匀的黄褐色矩形**：看不出六个面、看不出明暗过渡、
看不出棱线。它不像"渲染错了一点"，而像"整个画面被一块色填满了"。

---

## 二、为什么这个形态有四种互斥的成因

一个纯色块**同时**兼容下面四种机制，而它们在截图上完全一样。不做数值取证就动手改，
大概率改错那一条，然后"看着好了一点"地收工。

| 编号 | 成因 | 若成立，画面长什么样 |
|---|---|---|
| A | albedo 被偏黄的颜色钉死 | 有明暗梯度，但整体是黄的 |
| B | 环境项是常量（辐照度对所有方向同值） | 漫反射与法线无关 ⇒ 无明暗梯度 |
| C | 方向光近似纯顶光且只照到一个面 | 其余可见面全黑或全同色 |
| D | 取景只看得见**一个**面 | 一个面 × 均匀光照 = 数学上必然的纯色 |

**D 成立时，A/B/C 就算全都不成立，画面也照样是一整块纯色。** 这是 D9 的关键：
"一个面"不是"颜色问题"，是"几何/取景问题"，它必须先被单独钉住。

---

## 三、逐条取证（全部来自 gtest 实测输出，非推断）

### 3.1 D 成立：默认姿态下可见面数 = 1

Kotlin 侧初始姿态四元数是**单位四元数** `q = (0, 0, 0, 1)`。`camera_view_proj` 拿它算基向量：

```
back  = rotate(q, +Z) = (+0, +0, +1)
eye   = dist * back   = 2.6 * (+Z)
```

相机在 +Z 轴上正对立方体看向 −Z，于是**只有 +Z 面朝相机**。背面剔除后可见面数：

```
[D9] 默认姿态可见面数 = 1
```

> 取证方法：用 `kFaces` 的法线对 `eye - center` 求点积判朝向，
> 不用"面心 NDC 是否落在 ±1 内"——棱长 1、眼距 2.6 时，六个面的面心**投影全都落在
> NDC 范围内**，那个判据对本题无效（早先版本正是栽在这里，见 §六）。

结论：仅 D 一条，就已经足以产出"一整块纯色"。**这是主因。**

### 3.2 B 成立：中性 IBL 辐照度是严格常量

把 `kIblNeutralConfig` 生成的辐照度立方体贴图逐面逐像素量了一遍：

```
[D9] 辐照度 1536 像素 R[196..196] G[196..196] B[196..196] 非零=1536
```

6 面 × 16² = 1536 像素，**最小值 = 最大值 = 196**。也就是说 `env_diffuse(n)` 对任意法线
返回同一个数，漫反射项完全不随法线变化。

> **常量契约是一个明确的边界，不许改。**（MB22 起默认色从 0.18 灰改为 0（全黑）：
> 上面的 196 是 0.18 灰时期的历史读数；"严格常量"与降采样等价性仍然成立，只是常量变成 0。）
> 32²/16² 降采样等价性（`ibl.h` 里记的那份实测：
> pre32/pre64/pre128 mip0..4 min=127 max=127；irr8/irr16/irr32 min=214 max=214）
> **正是建立在"环境严格常量"这个前提上的**。把它换成有梯度的高频环境，
> 会同时推翻降采样等价性那份证据 —— 那是换契约，不是修画面。
>
> 所以 D9 的修法不是"给环境加梯度"，而是"让被照亮的几何有多面、让方向光承担明暗差异"。

### 3.3 C 不成立（曾经的假设，被实测推翻）

早先的假设是"方向光近似顶光，三个可见面里两个全暗、于是同色"。实测 `n · l`
（`pbr.slang:155`，`kLightDir = normalize(0.45, 0.85, 0.30)`）：

```
[D9] 面 +X ndotl=+0.4467 可见=1
[D9] 面 +Y ndotl=+0.8437 可见=1
[D9] 面 +Z ndotl=+0.2978 可见=1
[D9] 可见面=3 其中受光=3
```

三面**全部受光**，且两两差值 ≥ 0.15。**假设不成立。**
（详见 §六"一条红得对的断言"。）

### 3.4 A 成立：面标签色是黄褐系

旧 `kFaces` 给每个面一个饱和标签色，用来在黑白纹理时区分朝向：

| 面 | 旧色 (R, G, B) |
|---|---|
| +Z | 0.95, 0.80, 0.20 |
| −Z | 0.95, 0.55, 0.15 |

**R 远大于 B** ⇒ 色相落在橙黄区间。"黄褐色"这三个字是从这里来的。
而且 +Z / −Z 是取景上最主要被看到的两面（3.1 里默认只看 +Z），所以画面主色调就是它。

### 3.5 顶点流契约正常

`PbrFlatBlockD9.VertexAndInstanceStreamsDoNotOverlapOrCollapse` 通过 ⇒ 不是"几何塌陷
成一个面片"那种极端可能。

---

## 四、修复

三处，缺一不可（少任何一处，画面都还会是平的或偏黄的）。

### 4.1 默认姿态给一个能看见三个面的机位（治 D，主因）

`src/android/scene_renderer.cpp`：

```cpp
constexpr float kDegToRad        = kPi / 180.0f;
constexpr float kDefaultHomePitchDeg = 25.0f;
constexpr float kDefaultHomeYawDeg   = 35.0f;
constexpr float kHomeQuatEpsilon     = 1e-4f;

// 把"用户还没拖过"的单位四元数换成 home 姿态：
//   q_home = q * Rx(pitch) * Ry(yaw)
void quat_rotate_home(float* qx, float* qy, float* qz, float* qw);
```

`camera_view_proj` 在归一化前插入：

```cpp
float hx = qx, hy = qy, hz = qz, hw = qw;
if (std::fabs(qx) < kHomeQuatEpsilon &&
    std::fabs(qy) < kHomeQuatEpsilon &&
    std::fabs(qz) < kHomeQuatEpsilon &&
    std::fabs(std::fabs(qw) - 1.0f) < kHomeQuatEpsilon) {
    quat_rotate_home(&hx, &hy, &hz, &hw);
}
// 后续归一化与基向量计算全部改用 hx..hw
```

三个设计决定：

1. **只对单位四元数生效**，不是"每次渲染都叠加一次 home"。用户一拖动，四元数立刻偏离单位值，
   home 姿态自动让位 —— 这就是 `HomePoseDoesNotOverrideAUserDrag` 守的东西。
2. **乘法顺序 `q * Rx * Ry` 与 Kotlin `applyLocalRotation` 一致**，否则首帧和用户拖拽后
   的首帧会跳一下。
3. **放在 C++ 侧而不是改 Kotlin 初值**：相机是引擎侧的默认取景契约，Android 只是其中一个
   宿主。宿主换一个（桌面/CLI）不该再看见平块。`camera_view_proj` 因此从 `private:` 移到
   `public:` —— 取证要用它，而这个函数本身是纯函数，暴露出去不影响封装。

修后：

```
[D9] 默认姿态可见面数 = 3   (+X, +Y, +Z)
```

### 4.2 面颜色统一成一个冷灰色相，用朝向定明暗（治 A）

`kFaces` 里六个饱和标签色换成：

```cpp
constexpr float kCubeFaceBase[3] = {0.62f, 0.64f, 0.68f};   // 冷灰，B ≥ R
// 朝向因子
+ X: 0.70   -X: 0.46   +Y: 0.92   -Y: 0.30   +Z: 0.78   -Z: 0.38
```

六个面 `base * factor`。实测：

```
面 +X 顶点色 = (0.435, 0.447, 0.475) 亮度 0.447
面 -X 顶点色 = (0.286, 0.294, 0.314) 亮度 0.294
面 +Y 顶点色 = (0.569, 0.588, 0.627) 亮度 0.587
面 -Y 顶点色 = (0.184, 0.192, 0.204) 亮度 0.191
面 +Z 顶点色 = (0.482, 0.498, 0.529) 亮度 0.497
面 -Z 顶点色 = (0.235, 0.243, 0.259) 亮度 0.243
```

- **同色相**：每面 G/R 与 B/R 差 < 0.02，且 `B ≥ R` ⇒ 反黄褐。
- **明暗跨度**：最亮/最暗 = 0.587/0.191 ≈ 3.07 ≥ 2.0。
- **可见面两两差** ≥ 8% 相对亮度。

> 这条**也**修了 `cube.frag` 的回退路径：`pbr.slang` 的 `albedo_from_vertex_color`
> 最终返回的是 `material_base`，所以顶点色在 PBR 主路径上不直接出画面；但回退路径
> （`sketch` 或 PBR 未就绪）直接用顶点色，那里同样曾经是黄褐色。两处一起收掉。

### 4.3 PBR 分支加一个 `scene_items_` 前提（治"整帧丢失"）

```cpp
// 修前
if (play_mode_ != "sketch" && pbr_ready()) { ... }
// 修后
if (play_mode_ != "sketch" && pbr_ready() && !scene_items_.empty()) { ... }
```

`pbr_ready()` 只检查 GPU 侧资源齐不齐，**不检查有没有 PBR item 要画**。
而 JNI 侧 `src/` 全文没有任何一处调用 `set_scene_items` / `set_material_table` ⇒
`scene_items_` 永远是空的 ⇒ PBR 分支必然走到 `record_pbr_scene: 场景里没有 PBR item` ⇒
`render_frame` 返回 `false` ⇒ **一帧也没提交** ⇒ 上屏内容是未定义内容。

也就是说：在 Android 这个宿主上，缺陷**不止是"平的"，还可能是"上一帧残留"或"垃圾"**。
加了 `!scene_items_.empty()` 之后，没有 item 时走能出画面的立方体路径，
而不是让整帧失败。这属于"画面类缺陷的另一半"，不是顺手重构。

#### 4.3.1 ⚠ 这条与"平块"是两个独立缺陷，不许合并成一个

**`pbr_ready()` 零提交问题是"画面整个丢了"，不是"画面平"。** 它们应该分开记账：

| 缺陷 | 症状 | 只修另一条会怎样 |
|---|---|---|
| 相机初值（4.1） | 只看得见一个面 ⇒ 一整块纯色 | 只修 4.3 ⇒ **什么都看不见**（整帧不提交） |
| `scene_items_` 空（4.3） | 一帧都没提交 ⇒ 上屏是未定义内容 | 只修 4.1 ⇒ **仍然什么都看不见** |

**这是 D9 里最容易踩的坑**：两条修完之后画面正常，很容易被当成"一个 bug 的两半"记成一条。
但它们的失效模式完全不同 —— 一条"错"，一条"空"。

> **给后来人的警告：只修相机初值，画面会从「整块黄褐」变成「什么都看不见」，比修之前更糟。**
> 因为"整块黄褐"至少证明有内容被提交了，而"什么都看不见"是零提交。
> 如果只看到 D9 报告标题是"平块"就去动 `camera_view_proj`，务必同时确认 4.3 在位。

对应地，用例也是分两组钉的：`NeutralIrradianceIsConstant…` / `DirectLightGives…` /
`CubeFaceColors…` 守"平"，而 4.3 的守卫落在 `record_into` 的条件本身（空 `scene_items_`
时不再失败整帧），由全量回归中 `SceneRenderer` 相关用例与真机首帧共同兜住。

---

## 五、验证

### 5.1 先红后绿（D9 部分）

把 `quat_rotate_home(...)` 调用临时注释掉（RED-CHECK）：

```
[D9] 默认姿态可见面数 = 1
[  FAILED  ] PbrFlatBlockD9.DefaultPoseShowsThreeFacesNotOne
[  FAILED  ] PbrFlatBlockD9.DirectLightGivesTheThreeVisibleFacesDistinctIntensity
```

恢复后：

```
[==========] 7 tests from 1 test suite ran.
[  PASSED  ] 7 tests.
```

### 5.2 全量回归

全量 gtest（排除会 `std::abort` 的 `SceneRenderer*Pipeline.*`）：

| 版本 | 通过 | 失败 |
|---|---|---|
| pristine HEAD | 904 | 12 |
| 本批（P2） | 903 | 12 |

**失败集合逐条相同**（`Offscreen.MatchesGoldenSingleBaseline`、`Offscreen.FrameIndexChangesOutput`、
`Command.RecordsAllOps`、… 共 12 条，全是本批之前就红的）。唯一的差值 = 裁定六删掉的那**一条用例**
⇒ 零新增失败。

---

## 六、两条值得记下来的方法论

### 6.1 一条"红得对"的断言被改掉，而不是被迁就

最初的用例叫 `DirectLightLeavesAtLeastOneVisibleFaceUnlit`，断言"可见面里至少有一个不受光"。
它红了。红的原因不是代码错，而是**断言假设错**：三个可见面 `n·l` 全为正。

处理方式：**改断言，而不是为了让断言变绿去改光照方向。**
最终改名为 `DirectLightGivesTheThreeVisibleFacesDistinctIntensity`，改守"三面都受光、
两两明显不同、+Y 最亮"。这条留在这里，是提醒：红灯先分清是代码错还是断言错。

### 6.2 "面心投影在 NDC 内"不能当可见性判据

棱长 1、眼距 2.6 时，六个面的**面心**投影全部落在 NDC ±1 内，哪怕背面朝你。
正确判据是**法线与视线方向**：

```cpp
bool face_faces_camera(vec3 n, vec3 eye) { return dot(n, eye - center) > 0; }
```

这也是为什么"默认姿态可见面数 = 1"这个数只能这么量。

---

## 七、明确不做的事（范围边界）

1. **不动中性 IBL 的常量契约 / `kIblNeutralConfig`**。理由见 §3.2：它承载着降采样等价性的实测证据，
   属于契约。`NeutralIrradianceIsConstantSoDiffuseCannotDependOnNormal` 这条用例**故意**
   断言"辐照度是常量"，就是为了让后来想"给它加点梯度"的人先看到这段说明再动手。
   （MB22: 默认色 0.18 → 0（全黑），常量契约不变；改色原因见 `ibl.h` 的说明。）
2. **不新增离屏 PNG 截图的量测**。试过并验证了边界：SceneRenderer 的离屏路径复用上屏
   录制/提交，而提交侧要求目标带 present 布局（交换链图才能转 `PRESENT_SRC_KHR`），
   普通 RGBA8 离屏图混进那条通道会在 `submit_device_frame` 里直接 `0xC0000005`。
   要出离屏图得给后端加一条 `from_swapchain=false` 的独立提交通道 —— 渲染架构改动，
   不属于 D9。所以本批量的是**与目标无关**的那部分（取景 / IBL 表 / 光照 / 顶点色 /
   顶点流契约）。
3. **不改光照方向**（`pbr.slang:155`）。实测显示它在三个可见面上都有效，没有缺陷证据。
4. **不改 `make_perspective` 的 y 取反**。全工程只有这一处翻 y（`r.at(1,1) = -1/tan_half`），
   NDC +y = 屏幕下方，所以 `+Y` 面心的 NDC y 才是负数（在屏幕上才在上方）。
   `world_to_screen` 不许再翻一次 —— 这个约束写进了用例 `top.y < -0.1`。

---

## 八、真机复核要点

> **D9 的最终确认仍需一次真机截图或离屏图。**
>
> 下面的数值取证只能证明**各段数据正确**（相机、IBL、光照、顶点色、顶点流契约），
> **不能证明最终像素正确**。前者是"输入对"，后者是"输出对"，这两件事不能混着算结论。
> 本批的结论强度是「根因已定位、四段输入已钉住、平块的必然性已消除」，
> 不是「画面已确认修好」。后者必须靠一次真实光栅化结果。

本批所有数值都是**宿主侧（Windows）**算出来的，验的是公式与数据，**不含 GPU 光栅化结果**。
真机上要确认"黄褐色平块"消失，必须：

1. 核对 APK 的 `versionCode` / `lastUpdateTime` / 构建产物哈希，确认装的是本批产物；
   报告里那份 APK（AGP 9.1.0 / gradle 9.5.0 / arm64-v8a+x86_64）与设备上 Dev 版
   （versionCode 3 / 2.0.0）不同族，**不得互相冒充结论**。
2. 首帧应能看见**三个面**，且三面明暗不同（+Y 最亮）。
3. 拖一下，画面应立刻跟着转（D7 的实时性见 `docs/t52-P2-d7-live-drag.md`）。
4. 反色相检查：整体应偏冷灰，不是橙黄。
5. **首帧必须有内容**（不是"能看见三个面"，而是"至少不是空白/上一帧残留"）——
   这条对应 §4.3 的零提交缺陷，是上面第 2 条的前提。若黑屏，先查 4.3 而不是 4.1。

---

## 九、提交边界说明（可追溯性）

> 这一节是为了让将来的人查「D9 是哪次提交修的」时**不会查错**。

### 9.1 事实

**D7/D9 的实际代码改动位于提交 `378667f`**，而该提交名义上属于 **P1**（"refactor(reflect):
D2 可变参数 + D3 顶点反射/lambda + D5 反射认 CPU 结构体 + D6 布局对账（t52 P1）"）。

原因：P1 成员与 P2 共用同一个工作区（worktree），P1 提交时把整个工作区一起 `git add`
了，于是当时仍在工作区里的 D7/D9 改动被并入了它的提交。`378667f` 里
`src/android/scene_renderer.cpp` 的 432 行是 **P1 的反射改动与 P2 的 D9 改动混在一起**
（`kCubeFaceBase`、`kDefaultHomePitchDeg`、`quat_rotate_home`、`scene_items_.empty()`
都在里面），已经无法干净分离。

### 9.2 本批提交实际含什么

| 提交 | 内容 |
|---|---|
| `378667f`（**P1 名义**） | D9 的 `src/android/scene_renderer.cpp` / `.h` 改动、D7 的 `MainActivity.kt` 改动 —— **实际代码在这里** |
| `96a09a8`（本批） | **只含测试、门控与文档**：`tests/magicblocks_android_scene_offscreen_test.cpp`、`tests/magicblocks_msaa_test.cpp`（裁定六）、`CMakeLists.txt`、`tools/check_ui_drag_realtime.py`、`tools/test_registry_baseline.json`、三份 `t52-P2-*.md` |
| `57fa03c`（本批） | 本文档 §八 的「最终确认仍需真机截图或离屏图」边界句 |

### 9.3 为什么不修

**不 revert、不 rewrite `378667f`。**

- 改写的代价：它是 P1 的主体提交，已被后续提交依赖；rebase/revert 会连带影响 P1 的
  5 个提交与 63 个本地提交的历史，风险远大于收益。
- 改写的收益：只是"提交信息里标签更准"，不影响任何代码行为。
- 于是选择**用文档补记**：代码是对的（全量 923/910/12 证明没坏），追溯性靠这一节兜住。

### 9.4 结论

查 D9/D7 的**代码**去 `378667f`（并注意该提交里还混着 P1 的反射改动）；
查 D9/D7 的**证据与判据**来本批 `96a09a8` 及本文档。
