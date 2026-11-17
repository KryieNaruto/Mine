# t52 P3-b：叙事性缺陷收口（D8 / D4 / R3 / golden）

日期：2026-11-18
基线：HEAD `6c3cfe9`（父提交）+ 本轮改动
范围：报告与注释层面对齐用户裁定；**代码改动只有 D8 涉及的用例**；**未动任何 `.png`**。

---

## 0. 一句话结论

| 项 | 裁定 | 本轮做了什么 | 结果 |
|---|---|---|---|
| **D8** | 先定位是代码还是用例，再修 | 定位出用例确实有缺陷（缺顶点流），修了用例 | ✅ 定位+修复落地；**用例仍红**，剩下的原因跨到设备侧，已如实登记 |
| **D4** | 三方库不推导屏障，我们也不推导 | 报告措辞全面更正 + `render_graph.h:41-46` 声明↔实现逐条对账 | ✅ 五项声明全部一致；**零代码改动** |
| **R3** | 只要达成意图即可 | 按 `t49-audit-msaa-depth.md:263` 的 ①②③ 逐条复核并写明依据 | ✅ ①②③ 意图均达成；**零实现改动** |
| **golden** | 不重录 | 磁盘 / README / 用例三方对账；订正一处与代码矛盾的注释 | ✅ 11 张 golden 三方一致；**零 `.png` 改动** |

---

## 1. D8：`SyncModel.UiAndSdkChannelsStayIndependent`

### 1.1 它是用例缺陷，不是"双通道互相污染"

旧报告把两个失败点合起来读成「两条通道的布局约定互相打架」，但：

- `:1973` 的 `sdk_lu[0]` 只读 `sdk_px`；`:1988` 的 `ui_is_green` 只读 `ui_px`。
- 两者**各自**为假 ⇒ 是两条通道**各自**没画出东西，而不是一条污染了另一条。

### 1.2 定位探针（临时文件，已删除）

对同一份 `fullscreenVS` 建三次离屏目标 + 一次 6 顶点 × 16 实例绘制：

| 写法 | `px(0,0)` | `px(2,2)` | `px(14,14)` | 校验层 |
|---|---|---|---|---|
| A 不传 `vertexLayout`、不绑缓冲（= 用例原状） | (0,0,0) | (0,0,0) | (0,0,0) | `Input-07990/07904`：缺 Location 0 / 1 |
| B 传 `vertexLayout`、不绑缓冲 | (0,0,0) | (0,0,0) | (0,0,0) | 无 |
| C 传 `vertexLayout` + 绑 binding 0/1 两个真缓冲 | 有内容 | 有内容 | 有内容 | 无 |

**结论**：设备只对 binding 0 有兜底（`vulkan_device_frame.cpp` 的 `Draw` 分支，内容 `0..N-1`），
**binding 1 没有兜底**；用例声明了布局却从没绑过数据 ⇒ 实例号读成全 0/未定义 ⇒ 16 个实例
叠在一处、图上只剩清屏色。

### 1.3 改动用例（`MagicBlocks/tests/magicblocks_l1_test.cpp`，+45 行，0 行删改）

- SDK 通道绘制前绑两块真顶点缓冲：binding 0 = `{0,1,2,0,2,3}`、binding 1 = 实例号 `0`；
- 绑前 `reserve_pages(Vertex,1)` + `reserve_pages(Staging,1)`（64 KiB 整页分配，缺页直接报内存不足）；
- 12 行注释写清"为什么必须自己绑，不能指望兜底"。

### 1.4 仍未解决的部分（如实登记，未改断言）

补完顶点流之后，用例仍红，失败点**变了**：

- SDK 目标逐点仍 `(0,0,0)`；
- UI 目标 `(16,18,22)`（灰）而非纯绿，且 `render_to_memory` **返回 true**（返回值与像素不一致）。

两者共同形态是「**实例化绘制在离屏目标上塌成一张底色**」，与"布局互相污染"无关：

- 同一构建里 `SyncModel.BufferLifecycleAcrossFrameRing`（3 顶点、非实例化）**全绿** ⇒ 离屏提交路径本身没坏；
- 差别只在 `instance_count > 1`。

**处置**：不在这轮继续追（越界到设备侧），也不改断言把它改绿。

> **⚠️ 自我更正（写这份文档时差点把推论当成结论）**
> 我在 §1.2 的探针里确实看到"补上 binding 0/1 后画出了 4×4 色块"，但**同一段逻辑落进用例后，
> Release 构建仍读出 `(0,0,0)`**。两者唯一的已知差别是探针自己建 `DeviceDesc{}`、
> 用例走 `require_sw_device()`。在没有查清这条差别之前：
>
> - 「补顶点流后 SDK 通道就有内容」**只是探针里成立过的观察**，不是用例里的结论；
> - 「UI 塌成灰是实例化的问题」**只是形态相似**，归因没做。
>
> 需要另开一条缺陷定性三件事：① 探针 C 与用例路径为何不同；② 离屏目标下
> `instance_count > 1` 的绘制为什么只剩底色；③ `render_to_memory` 返回 true 而像素是全灰 ——
> 这三个都必须用"能失败"的判据证明，不能靠读代码推断。

---

## 2. D4：RenderGraph 的同步职责边界

### 2.1 措辞更正（报告 `docs/t52-defect-report.md` §四 + §一 状态列 + §8.2）

| 位置 | 旧措辞 | 新措辞 |
|---|---|---|
| §四 标题 | `D4：RenderGraph 与同步未联动` | `D4：RenderGraph 的同步职责边界（裁定四：不是缺陷）` |
| §四 小节 | `与渲染图联动：本层不推导屏障` | `4.3 本层的同步契约：不推导屏障，但「推理依赖 → 定录制序 → 按槽位拆分」全是它干的` |
| §一 状态列影响 | `图与同步未联动` | `同步靠 L0/L1 给出，本层负责依赖分析→录制序→按槽位拆分` |
| §一 状态列凭据 | `裁定四（本轮未改代码）` | 补 `docs/t52-P3b-narrative-alignment.md` |

「未联动」不成立：本层与同步之间有**显式契约**，只是契约里**不含**屏障推导。
旧稿把"不做其中一件事"写成"什么都没做"，再据此定级为"差得最远" —— 两处都在本节撤回。

### 2.2 `render_graph.h:41-46` 声明 ↔ 实现 逐条对账

| 声明 | 实现 | 一致 |
|---|---|---|
| 只提供 `plan_record()` + `record()`，**禁止**加 `execute()` | `plan_record()` `:657`、`record()` `:785`、`record_pass()` `:803` 只碰 `ICommandList`；`execute` 在实现文件仅 1 处字符串（"不得新增"注释） | ✅ |
| 提交与呈现交给外部异步帧环 | `:785-845` 录完 `begin_pass/end_pass` 直接返回，零提交调用 | ✅ |
| 不碰 `IFrameSync::wait_slot` / `IRenderDevice::wait_idle` | 该文件 11 个 `#include`，零 `IFrameSync` / `Vk*` / `wait_*` | ✅ |
| R2：按槽位解析目标 | `frame_slot_of(...)` `:725`，取不到 Invalid `:746-750` | ✅ |
| R3：录出的 pass 恒不挂深度 | `:737-739` 刻意不搬 `clear_depth`；目标带深度直接拒 `:757-761` | ✅ |

**屏障**：`render_graph_impl.cpp` 全 927 行，`vkCmdPipelineBarrier` **0**、`VkSubpassDependency` **0** —— 符合裁定四。

### 2.3 顺带订正的一个数字

§四 的机制表里「屏障 10 处」与实测不符：全仓 `src/` 真实调用点 **12** 处
（`vulkan_texture.cpp` 4 / `vulkan_ui_overlay.cpp` 3 / `vulkan_cubemap.cpp` 2 / `vulkan_target.cpp` 2 / `vulkan_buffer.cpp` 1），已改并列出分布。

---

## 3. R3：按 `t49-audit-msaa-depth.md:263` 复核意图（① ② ③）

裁定五要求"只要达成意图即可"。逐条复核（行号已按当前 HEAD 实测）：

| 语义 | 复核依据 | 结论 |
|---|---|---|
| ① depth 不需要 **resolve** | `vulkan_pipeline.cpp` 先追加 depth 为附件 `[1]`（`:1723-1733`），resolve 附件**另占下标**（`resolve_index = att_count`，`:1741`），`pResolveAttachments` 只有一个元素（`:1758-1764`）且指向颜色 resolve；depth 自身停在 `GENERAL`（`:1731`） | ✅ **达成** |
| ② depth 精度 1x | 同一 subpass 内所有被引用的附件必须同采样数（t49 §3.1/§3.2） | ❌ **规范不允许**，不属于必须达成的意图 |
| ③ 深度测试状态不受 MSAA 影响 | 全仓 `VkPipelineDepthStencilStateCreateInfo` 7 处，**零处**填任何 `*SAMPLE_COUNT*` | ✅ **达成** |

**新增的一条更强反证**：即使想做 ① 的反面（depth 也走 resolve）也**做不到** ——
`VkSubpassDescription` 只有一个 `pResolveAttachments` 数组、每色附件对应一项，颜色已占掉唯一那一项。
也就是说"深度不参与 resolve"是当前 pass 构造方式的**结构性结果**，不是"没做"。

落点：`docs/t49-audit-msaa-depth.md` 的语义表（补实测行号 + 这条反证 + P3-b 复核注），
以及 `docs/t52-defect-report.md` §一 R3 行（标"按意图已达成"）。
**零实现改动。**

---

## 4. golden：三方对账（裁定七：不重录）

判据：磁盘 `tests/data/golden_*.png`（11 张）× README 提及 × 用例引用。

| golden | 磁盘 | README | 用例 | 结论 |
|---|---|---|---|---|
| `golden_l0.png` | ✅ | ✅ | `Offscreen.MatchesGoldenSingleBaseline` | 一致 |
| `golden_ui.png` | ✅ | ✅ | `ui_Offscreen.MatchesGolden` | 一致 |
| `golden_l2.png` | ✅ | ✅ | `L2Golden.MatchesL2Baseline` | 一致 |
| `golden_fsk_{persp,ortho,region}.png` | ✅ ×3 | ✅ | `magicblocks_l4_sketch_test.cpp` | ⚠️ 该文件**未登记进 `CMakeLists.txt`**（F4 已记录），用例不参与构建 |
| `golden_l4_stack_{basic,no_overlay,inner_off,by_layer}.png` | ✅ ×4 | ✅ | `kGoldenCases` 四张 | 一致（见下） |
| `golden_blocks.png` | ✅ | ✅ | CTest `magicblocks_blocks_sim_deterministic` | 一致 |

**修正的唯一一处不一致**：`tests/magicblocks_l4_stack_golden_test.cpp` 文件头写
「`--inner-pass off` 一条**暂不纳入**」，但 `kGoldenCases = {"basic","no_overlay","inner_off","by_layer"}`
四张全纳入。**以代码为准**，已订正注释（只改注释，不改判据、不改任何 golden 文件）。
这正是本条最容易误判的地方：README 第 207 行「`inner_off` 曾经被刻意排除」讲的是**历史**，
文件头那句却写成了**现状**。

**未动**：11 张 `.png` 一字节未改（`git status MagicBlocks/tests/data/` 只有 `README.md`）。
F3（`golden_l0.png` 声称重生成过、git 无记录）仍标未决 —— 判定它要跑一次 CLI 比对，属"验证时按需录制"。

---

## 5. 验证

| 项 | 命令 | 结果 |
|---|---|---|
| 构建 | `cmake --build build-p3a --target magicblocks_test` | ✅ 链接成功 |
| 登记闸门 | `python tools/check_test_registry.py --root MagicBlocks` | ✅ exit 0，**46/46**，无消失/幽灵/注水/过期/缩水 |
| vk-ERROR 闸门 | `python tools/check_no_vk_error.py --run "magicblocks_test.exe --gtest_filter=-SceneRenderer*Pipeline.*:SyncModel.*"` | ✅ 通过：阳性 0、负面对照 6 条全在豁免表内 |
| 全量 gtest | `magicblocks_test.exe --gtest_filter=-SceneRenderer*Pipeline.*` | 923 ran / 910 passed / **12 failed**（与 P3-a 基线**逐条同一份名单**，零新增零消失） |

**登记数三问答**：原来 46 条 / 现在 46 条 / **少的：一条没少**（本轮没增删任何用例文件，
只改了 `magicblocks_l1_test.cpp` 的一个 `TEST` 函数体与另一个文件的注释）。

---

## 6. 需要上报 captain 的两处判断

1. **D8 用例修了但仍红**，且剩余现象跨到设备侧（实例化绘制在离屏目标上塌成底色、
   `render_to_memory` 返回值与像素不一致）。没有改断言去把它改绿 —— 需要单独建缺陷定性。
2. **D4/R3 未发现任何违反裁定的代码行为**：没有开始推导屏障（`render_graph_impl.cpp` 仍 0 处），
   depth 确实没有 resolve（且结构上不可能有）。因此没有按"停下来"上报，而是照裁定做了文档收口。
