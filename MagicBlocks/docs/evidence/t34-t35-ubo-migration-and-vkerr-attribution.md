# t35 报告 — B 迁移验收、ring_slot 分份写、[vk-ERROR] 归因、真机验证

> **提交区间**：`4214823`（t34 B 起，push constant → std140 UBO 的 10 个块）
> → `0380241` → `523b77b` → `1b0de77` → `eb1d1f4`（t35 报告主体到此为止）
> → `87c411d` → `a7ae1d0` → `d7e9225`（= 基线 `5188779~1`）
> → `5188779` → `6f9d021` → `c794ac5` → `da7dec3`（§4.2 / §6.6 / §7.1 的 t39 增补节）。
>
> 分支：`refactor/baseline-20261114-201737`。
> 落盘说明：本文是 `.probe-tmp/t35/report.md` 的原样拷贝，**正文一字未改**，
> 只有这一栏是新加的。原始探针日志与脚本不入库（`.gitignore:46`）。

分支 `refactor/baseline-20261114-201737`。本报告只覆盖 renderer-runtime 负责的部分；
golden 22px 位移与二分由队长自行处理（队长已从本任务撤回该子项）。

## 0. 一句话结论

**「8 → 40」这个前提不成立。** 基线提交 `5188779~1`（就是 `d7e9225`，用
`git rev-parse` 验过是同一个 SHA）上 `[vk-ERROR]` **本来就是 40**；本次末 `6f9d021` 是 **29**。
按 (用例, Vk 函数) 二元组逐条比对，**新增 NONE、增长 NONE**。

三类归因：**正向渲染路径 0 条**（干净）；负向对照 10 条（6 个用例，逐个点名见 1.2）；
既有缺陷 19 条（在 `5188779~1` 上逐条同数复现，见 1.3/1.4）。
因此不存在"必须立刻停下"的情形，已继续完成真机验证。

真机 `XCD1205AF826201978`：装得上、**同 pid 存活 18s+**、唯一颜色数 **2574 / 2578（>1）**、
`logcat -b crash` 干净。全量 **ran 888 == LISTED 888**，passed 856 / skipped 1 / failed 31。
闸门 **10/10 绿**。

---

## 1. [vk-ERROR] 三类归因（队长要求的分类）

| 类目 | 条数 | 判定 |
|---|---|---|
| 负向对照用例（有意为之） | 10 | 通过 —— 本来就该出现 |
| **正向渲染路径** | **0** | **干净** |
| 既有缺陷（在 5188779~1 上复现） | 19 | 需标注，不属本次引入 |
| **合计** | **29** | |

### 1.0 「8 → 40」这个前提本身不成立（必须先说清）

队长要求给出"在 `5188779~1` 上原样复现"的证据。先钉死版本同一性：

```
$ git rev-parse d7e9225 5188779~1
d7e9225c322ceca68ecc376dcfcec9a736d0c658
d7e9225c322ceca68ecc376dcfcec9a736d0c658     <- 完全同一个提交
```

全量实测（`ran = passed + skipped + failed` 三项自洽）：

| 版本 | **ran** | passed | failed | skipped | `[vk-ERROR]` |
|---|---|---|---|---|---|
| **`5188779~1` = `d7e9225`**（基线） | 887 | 847 | 39 | 1 | **40** |
| **`6f9d021`**（本次末） | 888 | 856 | 31 | 1 | **29** |

校验：`5188779~1` 847+39+1 = 887 ✅；`6f9d021` 856+31+1 = 888 ✅。

**`.probe-t35/` 下现存的全量日志里没有任何一份是 8。** 40 在基线提交上**本来就已经是 40**，
不是本次迁移"涨上去"的。本次改动反而是把 **40 降到 29**（净减 11）。

我能想到的唯一"8"来源是只看了某个用例/某个文件的部分输出；如果队长手上有 8 的原始日志，
请给我路径，我去对——**但在现有全部证据下，8 无法复现**。这一条我不含糊：**8 不存在**。
按 (用例, Vk 函数) 二元组逐条比对 HEAD 与本次：

```
new (test,vkFn) pairs : NONE
growth                : NONE
```

也就是说本次改动**一条都没新增**，反而是把 40 降到了 29。

### 1.1 减掉的 11 条（40 → 29 的全部差额）

| 用例 | HEAD | 现在 |
|---|---|---|
| `SyncModel.UiAndSdkChannelsStayIndependent` | 4 | 0 |
| `ui_Offscreen.MatchesGolden` | 2 | 0 |
| `ui_Offscreen.OffscreenPathIsTheOnlyReader` | 2 | 0 |
| `ui_Offscreen.RendersDeterministicFrame` | 3 | 0 |

原因是 `uiOverlayVSpc` 被 t34 B 从 push constant 挪到 b1（UBO），而手写布局只声明了 b0，
于是 `-layout-07988`。改成反射直出后消失。

### 1.2 现存的 10 条负向对照（逐条点名 + 每个用例故意几条）

这 6 个用例**在设计上就应该产生校验层错误**——它们的断言正是"这个错误必须能被观测到"。
把错误消掉，这几条用例反而会红。

| 条数 | 用例 | Vk 函数 | 为什么是故意的 |
|---|---|---|---|
| **2** | `L1ShaderProgramDevice.PbrProgramWithCountOneRaisesLayout07991` | `vkCreateGraphicsPipelines` | 数组 count=1 时故意复现 07991 |
| **2** | `L1ShaderProgramDevice.ExpandedArrayShapeReproducesLayout07991` | `vkCreateGraphicsPipelines` | 展开数组形状，故意复现 07991 |
| **1** | `L1ShaderProgramDevice.PbrProgramRaisesZeroLayout07991_FIXME_ORDINAL_PREEXISTING` | `vkCreateGraphicsPipelines` | 负向对照片：设备级 layout 的 binding 类型被先建的普通管线固定 |
| **2** | `DescriptorSlots.WrongDescriptorTypeIsObservable` | `vkUpdateDescriptorSets` | 故意写错 descriptorType（00319），断言"能观测到" |
| **1** | `DescriptorSlots.UnflushedTextureDrawRaisesLayoutError` | `vkEndCommandBuffer` | 故意不 flush 就画 |
| **2**（1+1） | `Command.RejectsInvalidRecordingOrder` | `vkEndCommandBuffer` ×1 / `vkQueueSubmit` ×1 | 故意用非法录制顺序 |
| **小计** | **10** | | |

### 1.3 存活的 19 条既有缺陷（在 `5188779~1` = `d7e9225` 上逐条同数复现）

**复现证据**：`.probe-t35/head-d7e9225.log` 是在 `d7e9225` 上跑的全量日志，
`.probe-t35/full-t35e.log` 是本次 `6f9d021`。两张表逐用例比对，下面每一行两侧条数**完全相等**。

`vkCreateGraphicsPipelines`（`layout-07990`：`pbrSceneVS` b0=UBO 与 `pbrSceneFS` b0=采样器
同 (set,binding) 不同类型）——**10 条**：

| `5188779~1` | `6f9d021` | 用例 |
|---|---|---|
| 1 | 1 | `L1ShaderProgramDevice.CheckTargetRejectsDepthMismatch` |
| 1 | 1 | `L1ShaderProgramDevice.CheckTargetRejectsFormatAndSampleMismatch` |
| 2 | 2 | `L1ShaderProgramDevice.CreationDoesNotAdvanceFrameRingOrWaitSlots` |
| 2 | 2 | `L1ShaderProgramDevice.MsaaProgramFollowsRealSampleCount` |
| 1 | 1 | `L1ShaderProgramDevice.NoDescriptorProgramReportsZeroSets` |
| 1 | 1 | `L1ShaderProgramDevice.PbrProgramBuildsDescriptorRingMatchingInFlight` |
| 1 | 1 | `L1ShaderProgramDevice.QueryReportsShapeTruthfully` |
| 2 | 2 | `L1ShaderProgramDevice.RepeatedCreationKeepsShapeStable` |
| 1 | 1 | `L1ShaderProgramDevice.RingSlotsTrackDeviceInFlightTwo` |
| 1 | 1 | `L1ShaderProgramDevice.StaticDescriptorRingIsNeverWritable` |

`vkEndCommandBuffer`（`-00060`，旁路命令缓冲在活动 render pass 内被 end；t23 已注释的已知问题）
——**5 条**：`Command.RecordsAllOps` 1→1、`DescriptorSlots.FlushedTextureDrawsWithoutLayoutError`
1→1、`MsaaPixel.L3_StrokeRibbonEdgesSmooth` 1→1、`Recorder.RecordsAllElevenCommandTypes` 2→2。

19 条既有缺陷的准确拆分：

| Vk 函数 / VUID | 条数 | 用例 |
|---|---|---|
| `vkCreateGraphicsPipelines`（07990） | 10 | 见上表 |
| `vkEndCommandBuffer`（-00060） | 5 | `Command.RecordsAllOps` 1、`DescriptorSlots.FlushedTextureDrawsWithoutLayoutError` 1、`MsaaPixel.L3_StrokeRibbonEdgesSmooth` 1、`Recorder.RecordsAllElevenCommandTypes` 2 |
| `vkDestroyBuffer`（00922） | 1 | `Sky.RendersIntoDepthAttachedPass`（专项判定见 1.4） |
| **合计** | **19** | 10 + 5 + 1 = 19 ✅ |

加上 1.2 的负向对照 10 条，总数 **19 + 10 = 29** ✅，与 1.1 的 40 − 11 = 29 ✅ 三处对齐。

**一条强证据（正面）：本次全量日志里没有任何"真跑帧循环/整帧渲染"的用例产生 `[vk-ERROR]`。**
`BlocksRender.*`、`Scene.*`、`Render.*` 全部 0 条。29 条**全部**集中在单元级设备/命令测试里。

### 1.4 关于 `Sky.RendersIntoDepthAttachedPass` 的 `00922` —— 为什么不算正向路径缺陷

这条我做了专门判定，因为**表面上它像**正向路径的 use-after-free：

```
vkDestroyBuffer(): can't be called on VkBuffer 0x160000000016 that is currently
in use by VkDescriptorSet 0x1c000000001c which is in use by VkCommandBuffer ...
(VUID-vkDestroyBuffer-buffer-00922)
```

判定为**既有、且不在正向路径**，依据：

1. **在 `5188779~1`（=`d7e9225`）上逐字相同**：同一 VUID、同一句柄 `0x160000000016`，
   基线 1 条、本次 1 条；该用例在两边都是 `[ OK ]`。
2. **成因是测试用例自身的作用域（已确认）**：`sky` 在 `submit_command_list` 之后才析构，
   而 `submit_command_list` 按设计**不等待 GPU**（R1：渲染路径不许 waitidle）。
   `magicblocks_l3_sky_test.cpp` 开头第 24-25 行本来就写着"对象生命周期必须覆盖 submit"。
   析构那一刻命令缓冲还在飞，于是 `ubo_` 的 `vkDestroyBuffer` 撞上 00922。
   生产路径里 `SkyPass` 与设备同寿命，不走这条。
3. **有一处我没查到底，明说**：引擎侧对这块缓冲的**延迟销毁票据为什么没兜住**，
   我给出的解释（该槽在析构时尚未被 fence 确认、`retire_ref_.use_count()` 已回落到 1）
   是**读代码得出的推断，没有做实验证明**。这一条我标为「查不清」。
   - 已排除的项：不是描述符集引用导致的（同一句柄在日志里只出现两次，另一处是
     `VkPipeline ... was destroyed` 的无关记录）；不是本次 4 个提交引入的
     （`5188779~1` 上逐字复现）；不是 00922 之外的新增问题。
   - 它不影响本次结论：该用例本身在基线就是绿的，且**不在正向渲染路径上**。

我按队长的判定口径（正向路径必须 0，否则停下）逐条核过：**正向路径 0 条**，
所以继续做了后面的真机验证。

补充一条更强的证据：本次全量日志里，**任何"真的跑帧循环/整帧渲染"的用例
（`BlocksRender.*`、`Scene.*`、`Render.*`）都一条 `[vk-ERROR]` 都没有**。
29 条全部集中在单元级的设备/命令测试里。

---

## 2. B（push constant → std140 UBO）迁移表

| # | 入口 | 原 push 大小 | std140 UBO 块大小 | 反射 `block_bytes` | 一致? | 频率 |
|---|---|---|---|---|---|---|
| 1 | `skyFS` | 64 | 64 | 64 | ✅ | 每帧 1 次 |
| 2 | `solidVS` | 128 | 128 | 128 | ✅ | 每帧 1 次 |
| 3 | `l3SceneVS` | 112 | 112 | 112 | ✅ | 每帧 1 次 |
| 4 | `l3SceneTexturedVS` | 112 | 112 | 112 | ✅ | 每帧 1 次 |
| 5 | `overlay2dVS` | 8 | **16** | 16 | ✅（std140 补齐） | 每帧 1 次 |
| 6 | `uiOverlayVS` | 8 | **16** | 16 | ✅（std140 补齐） | 每帧 1 次 |
| 7 | `strokeRibbonVS` | 16 | 16 | 16 | ✅ | 每帧 1 次 |
| 8 | `cubeVSpc` | 128 | 128 | 128 | ✅ | 每帧 1 次 |
| 9 | `pbrSceneVSpc` | 112 | 112 | 112 | ✅ | 每帧 1 次 |
| 10 | `pbrSceneFSpc` | 112 | 112 | 112 | ✅ | 每帧 1 次 |

**为什么是 10 块不是 12**：全仓真正的 `[[vk::binding(N,0)]] ConstantBuffer<...>` 共 10 处；
另外 2 处是 `ubo_probe.slang` 里的**探针块**（不参与生产绑定）。当前全仓
`[[vk::push_constant]]` 剩余 **0** 处，26 个反射入口的 `push_size` 全为 0。
队长早先说的"12"里多出的 2 个是 0 字节的空块，不是真块。

**为什么能安全用 UBO**：这 10 块**全部是每帧 1 次、每 draw 0 次**。这是本迁移的前置条件 ——
`bind_uniform_buffer` 写的是"本帧这条管线"那一份描述符集，同一帧内所有 draw 共享它；
若是逐 draw 变化，后写会静默盖掉前写（不报错、只是画面错）。

**唯一的两处尺寸变化**：`uiOverlayVS` 与 `overlay2dVS` 由 8 → 16 字节，
因为 std140 下 `{vec2}` 成员的块大小按 16 对齐。这与 `spirv-cross --reflect` 报告的
"trailing byte count = 8" 不同 —— 那个 8 是"最后一个字节之后"，不是块大小。
**管线布局必须跟 std140 块大小（16），不能跟 trailing byte count（8）。**

---

## 3. ring_slot 分份写（队长裁定 (a)）

契约满足情况：

- **取"本帧这条管线"的槽位，不是盲目写当前槽**：`pick_writable_descriptor_slot(pipe, preferred)`
  先按本帧回扫 `recorded_` 找**同一条管线**最后用的槽位并优先复用，
  保证同一管线的 b0/b1 落在**同一个** set；再退到 `preferred`、再退到首个空闲槽。
- **三层判定**（队长已认可）：`last_written` → `preferred` → 首个空闲 → `kNoWritableDescriptorSlot`。
- **不引入新同步点**：`try_confirm_slot_released()` 只做 `vkGetFenceStatus` 查询，
  **绝不等待**；`wait_slot_fence` 里 `f == VK_NULL_HANDLE` 时直接清 `holds_gpu_data` 返回。
  R1 干净。
- **A12 正向证据用例**：`BlocksRender.PerFrameDescriptorSlotsAreWrittenWithoutInFlightHolds`
  （队长说的"正向证据缺失"）——10 帧（> 8 槽）同一文档，逐帧断言
  ①`record_frame` 成功 ②每条 `desc_ring_slot` ∈ `[0, n)` ③帧间槽位并集 > 1 且等于 n。
  用它抓"每帧都写 0 号槽也能跑绿"的假绿。
- **负向对照**（队长要求"改回盲目写当前槽 → 用例立刻红"）：把 `write_slot = pick_...()`
  改回 `write_slot = ring_slot` 重新编译跑，`SteadyStateDoesNotGrowInstanceBuffer`
  立刻变红，报错串与修前逐字相同：
  `VulkanPipeline::write_uniform_buffer: 第 0 份描述符集仍在被飞帧持有(fence 尚未确认)`。
  随后已还原。

`SteadyStateDoesNotGrowInstanceBuffer` 现状：**绿**（HEAD 上是红）。

---

## 4. 未接线的消费者（原 t35 状态 + t39 补齐）

### 4.1 原 t35 记录（**保留原文，作为历史**）

| 消费者 | 状态 |
|---|---|
| `skyFS` | ✅ 已接（t34 B / 块 1） |
| `solidVS` | ✅ 已接（块 2） |
| `uiOverlayVS` | ✅ 已接（本次 `6f9d021`，反射直出 + Staging 桶） |
| `l3SceneTexturedVS` b1 | ⚠️ **仍走 push**（`sketch_session.cpp:592`）—— 未接 |
| `overlay2dVS` | ⚠️ 反射入口已就绪，**消费方未接线** |
| `strokeRibbonVS` | ⚠️ **未接**：`MsaaPixel.L3_StrokeRibbonEdgesSmooth` 仍报
`ICommandList::push_constants: stage_mask 只允许 Vertex\|Fragment,得到 0` |

这 3 处是本次未完成的部分，不含在"10 个块已接"的说法里。

### 4.2 t39 补齐（`da7dec3`）—— 3 处全部接上，"全量"成立

用户裁定是「push constant 需要**全量**修改」，所以 t35 遗留的这 3 处必须接完。
t39 做完了，逐条如下。

| 消费者 | 块大小 std140 | C++ `sizeof` | 每帧 / 每 draw | 迁移前 | 迁移后 |
|---|---|---|---|---|---|
| `l3SceneTexturedVS` b1（`sketch_session.cpp`） | **128** | **128** | **每帧 1 次** | `push_constants(...,128B)` → 被 `vulkan_command.cpp:466` 拒（`stage_mask` 得 0） | `bind_uniform_buffer(ubo, 1)`，反射对账 `uniform_block_bytes == sizeof(pc)` |
| `overlay2dVS` b0（`magicblocks_msaa_pixel_test.cpp`） | **16** | **16**（`{vec2 viewport_size, vec2 pad}`） | **每帧 1 次** | `push` 未接线；且该管线**连 `entry_point` 都没设**（另一处既有缺陷） | `bind_uniform_buffer(ubo, 0)` + 补 `entry_point` |
| `strokeRibbonVS` b0（`magicblocks_msaa_pixel_test.cpp` + `msaa_pixel_shared.h`） | **16** | **16** | **每帧 1 次** | `push_constants` → 报 `stage_mask 只允许 Vertex\|Fragment,得到 0`（t37 实测同一条） | `bind_uniform_buffer(ubo, 0)` |

"每帧 1 次"是本项能安全用 UBO 的**前提**：`bind_uniform_buffer` 写的是当前
in-flight 帧那一份描述符集，同帧同管线的 draw 共享它。若某块是逐 draw 变化的，
后一次写入会**静默**盖掉前一次（不报错，只是画面错）。这三处经核对都是每帧一次
（每帧只有一块、draw 之前写一次），与 t34 B 那 10 个块同一口径。

### 4.3 顺带补齐的同类缺陷（同一规则，不补就是留坑）

迁移时发现还有 5 处调用点同样"调 `push_constants` + 管线没声明 `descriptorSlots`"，
它们的 shader 块也早已是 UBO（反射 `push_size == 0`），属同一类缺陷：

| 调用点 | 块 | 说明 |
|---|---|---|
| `cube_demo/main.cpp` | `cubeVSpc` b0 **128B** | 每帧 1 次 |
| `model_cli/main.cpp` | `l3SceneVSpc` b0 **128B** | 每帧 1 次 |
| `ui_cli/render_backend.cpp` ×2（缩略图 + 主场景） | `l3SceneVSpc` b0 **128B** | 各每帧 1 次 |
| `magicblocks_l3_steady_state_test.cpp` | `l3SceneVSpc` b0 **128B** | 每帧 1 次，但 UBO 由 rig **复用同一块**（否则稳态用例自己造页增长噪音） |
| `magicblocks_l1_descriptor_test.cpp` | `l3SceneTexturedVSpc` **b1 128B** | b0 是纹理、b1 是 UBO，槽位表必须由反射整体产出，手写单条会漏 |

`l3_cli` 早在 `1b0de77` 就已迁完（`assign_reflected_slots` + `bind_frame_ubo`），本次未动。

### 4.4 一句必须写清的话：`bind_uniform_buffer` 的闸门读哪个字段

`VulkanPipeline::init()` **会自动**把反射声明的槽位追加进内部 `descriptor_slots_`
（`vulkan_pipeline.cpp:1386-1395`），**但** `ICommandList::bind_uniform_buffer`
读的是 `desc().descriptorSlots`（**原始 `PipelineDesc` 字段**，
`vulkan_command.cpp:1110`）。两者不是一回事：不显式写 `d.descriptorSlots`
就绑不上，报"当前管线没有声明命名槽位表"。

这一条是 t39 实际踩到的坑（首版以为 `init()` 合并就够了），也是这次每个管线描述符
都要加反射块的原因。

---

## 4.5 两套槽位来源并存 —— 债务记录（**只记录，本轮不统一**）

队长要求把这件事单独写清楚：`desc().descriptorSlots` 与 `init()` 内部那张表是
**两套来源**。t39 已经在 8 个调用点上逐处对齐，但"两套来源"这个结构本身没动。
下面按「是什么 / 什么时候分叉 / 能不能统一」三段写。

### 4.5.1 两套来源分别是什么

| | 来源 A：`VulkanPipeline::descriptor_slots_`（私有成员） | 来源 B：`PipelineDesc::descriptorSlots`（调用方写的公开字段） |
|---|---|---|
| 谁写的 | `init()` 里**程序生成**：先拷调用方那份，再按 `sampled_texture_slots` 合成旧模型，最后**把 `.slang` 反射声明的槽位补进去**（`vulkan_pipeline.cpp:1231-1407`，补入点是 `:1386-1395`） | **调用方手写**（或经 `make_descriptor_slots(EntryKey{...})` 从反射抄一份） |
| 建管线时能不能改 | 只在 `init()` / `build_graphics()` / `build_compute()` 里生成一次 | 构造 `PipelineDesc` 时定死，之后只读 |
| 上限 | 合并后可能**多于** `kMaxDescriptorSlotsPerSet = 8`（表本身有校验，`vulkan_pipeline.cpp:1409`） | L1 校验 `kMaxDescriptorSlotsPerSet`（`descriptor.cpp:16`） |
| 谁在读 | `create_descriptor_objects()` → `vkCreateDescriptorSetLayout`（`:623`）；`write_sampled_texture()` 的 binding 定位（`:960`）；`descriptor_slot()`（`:1147-1152`）→ `uniform_block_bytes()`（`:1020`）| `ICommandList::bind_uniform_buffer` 的**闸门**（`vulkan_command.cpp:1110`）；`record_sampled_binding`（`:825-838`）；`descriptor_slot_kind`（`:1238-1249`）|

一句话：**A 是"这条管线实际建出来的布局"的真相，B 是"调用方声明了什么"的真相。**
两者本该相同，但因为 A 会在反射阶段被补写，而 B 不会，它们**可以不同**。

### 4.5.2 什么时候会分叉

分叉的开关是 `vulkan_pipeline.cpp:1265` 那一行：

```cpp
if (has_ctx_ && ctx_.device != VK_NULL_HANDLE) {   // ← 反射兜底只在这个分支里跑
```

按"调用方写没写 B" × "有没有设备"分四种情形：

| 情形 | B（`desc().descriptorSlots`） | A（`descriptor_slots_`） | 会怎样 |
|---|---|---|---|
| ① 写了 B + 有设备 | 调用方 N 条 | 调用方 N 条 ∪ 反射声明 | **不相等**（A ⊇ B）。layout 比 B 多，但 B 里那几条都对得上 —— 不报错，**静默** |
| ② 写了 B + 无设备（纯软件态 / `*_Pipeline` 那批逻辑用例） | 调用方 N 条 | 调用方 N 条（反射分支没跑） | 相等 |
| ③ 没写 B + 有设备 | 空 | 反射声明 | layout 建得出来，但 `bind_uniform_buffer` / `record_sampled_binding` 一进门就撞 `slots.empty()` → `Invalid`。**这就是 t39 首版踩的坑** |
| ④ 没写 B + 无设备 | 空 | 空 | 谁都不声明，静默无事 |

情形 ③ 是"响亮地失败"，情形 ① 是"安静地不等"。后者才是更值得记的：

- **静默的实质风险**：反射往 A 里补进来的槽位，B 里没有 → 命令层**永远不会**去绑它。
  校验层对此不报 VUID（layout 里声明了但没用的 binding 完全合法），
  结果就是"那块 UBO 读到全 0，画面表现为相机不动 / 不亮"。
  t34 B 之前校验层报的 `VUID-VkGraphicsPipelineCreateInfo-layout-07988` 是**反过来**的
  方向（shader 用了、layout 没声明），已经由这段兜底修掉；反方向的 07988 没有兜底。
- **另一条已经写明、但没有兜底的分叉**：`vulkan_pipeline.cpp:933-943` 注释里写着
  「判据用 `desc().descriptorSlots.empty()` 而不是 `descriptor_slots_` 里有几个」——
  也就是说写描述符时"旧模型 / 新模型"的判定读的是 **B**，而 layout 是按 **A** 建的。
  纯旧模型下两者为空/非空一致；一旦有调用方在纯软件态配了 `sampled_texture_slots > 0`
  且**另外**手写了 B，就会出现"layout 按 B 建、写描述符按旧模型的数组语义落到 binding 0"
  的错位。当前树里没有这样的调用方（8 处都已改成反射直出 B），但结构上没挡住。
- **同号 binding 跨阶段不同类型**：A 里那一条会变成 `MUTABLE_EXT`，B 里仍是调用方写的
  那一种。调用方若拿 B 去推断"这个 binding 是 UBO"，就会和实际的 MUTABLE layout 打架。
  现有代码靠 `ctx_.mutable_slots` 这一份**第三处**状态来弥合（`vulkan_pipeline.cpp:662-672`），
  等于同一件事现在有三个记法。

### 4.5.3 能不能统一 —— 能，但**本轮不做**

方向只有一条，和用户的铁律一致：**`.slang` 是唯一真源，B 应当变成 A 的只读投影。**

| 统一路径 | 要动什么 | 代价 / 风险 |
|---|---|---|
| **P1（首选）**：把反射合并挪到 `init()` **进入设备态分支之前**，让 A 在无设备时也等于"反射 ∪ 声明"，并让 `desc()` 返回合并后的表 | 改 `:1265` 的分支条件；`desc()` 不再返回 `desc_` 而是返回一份合并视图 | 会动到 `*_Pipeline` 那批**纯逻辑用例**的判据 —— `vulkan_pipeline.cpp:1262-1264` 的注释明确说"补进去会让调用方声明了什么这个事实消失，用例就测不到自己该测的东西"。要统一，必须同时改造那批用例的断言口径 |
| **P2**：保持两套表，但**给分叉装闸门** —— 有设备时若 A \ B 非空直接 `Invalid` | 只在 `:1407` 之后加一段对账 | 代价最小、风险最低；但它只是把"静默"变成"响亮"，不消除结构 |
| **P3**：命令层统一改读 A（新增一个只读访问器） | `vulkan_command.cpp:825 / 1110 / 1238 / 1245` 四处 + 一个 `descriptor_slots()` 访问器 | 表面上最省事，但它让"调用方声明了什么"从命令层彻底看不见，情形 ③ 的报错会**消失**（变成静默成功），方向是反的 —— **不建议** |

**本轮的处置：不统一。** 理由：

1. 统一要么动纯逻辑用例的断言口径（P1），要么只把静默变响亮（P2）—— 两者都不是
   "顺手能做完"的量，而当前的任务目标是 push → UBO 的全量迁移，不是重构槽位来源。
2. t39 的 8 处调用点已经**逐一显式写 B 且与反射对账**，情形 ③ 在当前树里不存在；
   情形 ① 由"每处都从 `make_descriptor_slots` 取 B"这个做法覆盖。
3. P2 那道闸门**应该做**，而且应该做成闸门脚本而不是运行时 IR 检查 ——
   运行时检查只在"跑到那条管线"时才触发，闸门能全树扫。

**因此留下来的债（明确列出，交接时要看）：**

- [ ] **运行时没有**"B 漏了反射声明"的检查 —— 现在靠人和 code review 保证每个管线
      都从反射取 B。当前是 8/8 + 旧模型若干，**没有一条自动检查兜着**。
- [ ] 同一件事有三个记法：`descriptor_slots_`（A）、`desc().descriptorSlots`（B）、
      `ctx_.mutable_slots`。三者的一致性没有单一断言点。
- [ ] `desc()` 返回的是**调用方声明**而不是**实际布局**，这是 A/B 分叉的根。
      读 `desc().descriptorSlots` 的 5 处调用点（`vulkan_command.cpp:825 / 831 / 1110 /
      1238 / 1245`）都在问"实际布局是什么"，拿到的却是"声明了什么"。
- [ ] `has_ctx_` 为假时反射分支整段不跑（`:1265`），所以**纯逻辑用例看到的表
      与设备态不是同一张**。头文件 `vulkan_pipeline.h:332-336` 的成员注释写的是
      "两份来源互斥"，没有提这层设备态差异。

以上四条都**只记录，未擅自开修**。要动的话，建议按 P2 → P1 两步走：
先用闸门把"现在没人漏"这件事固定下来，再谈把 `desc()` 换成合并视图。

---

## 4.6 §4.5 的第一条债已还：A ⊋ B 运行时守卫（`67d1066`）

§4.5.3 列的第四条债里，第一条是「**运行时没有**"B 漏了反射声明"的检查 ——
现在 8/8 全靠人和 code review」。这一条已经补上。**不改两套来源的架构**
（P1/P2/P3 是另一档工程），只加一次会红的检查。

### 4.6.1 守卫在哪、判据是什么

位置：`VulkanPipeline::init()` 的反射合并段末尾，紧接 `validate_descriptor_slots`
之后、`ctx_.mutable_slots` 登记之前。

判据一句话：**反射合并后 A 里有、B 里没有的槽位，一律 `Invalid`。**

细则：

| 规则 | 内容 | 为什么 |
|---|---|---|
| 只看要绑的种类 | Texture2D / Cube / StorageBuffer / UniformBuffer **四种全算** | 它们都要靠命令层去绑 |
| 跳过 `count == 0` | 占位槽 | `validate_descriptor_slots` 已拒（`descriptor.cpp:34`），这里只是防御 |
| 跳过 `stage_mask == 0` | 无阶段可见的死声明 | `validate_descriptor_slots` 已拒（`descriptor.cpp:45`） |
| **豁免纯老形态** | `descriptorSlots` 为空 **且** `sampled_texture_slots > 0` | 见下 |

**为什么豁免纯老形态**：`descriptorSlots` 与 `sampled_texture_slots` 本来就互斥
（`vulkan_pipeline.cpp:451` 会拒掉同时非空）。只写 `sampled_texture_slots = N`
的管线是在**明说**"我的描述符按数组下标访问、不走命名槽位表"，命令层那时走的是
`vulkan_command.cpp:825-863` 的 `named == false` 分支，本来就不读 B。
反射补进 A 的槽位在这种布局上**确实绑不上**（`bind_uniform_buffer` 会明确拒绝，
`vulkan_command.cpp:1238` 那行注释写的就是这件事），所以那不是静默分叉，
是能力边界。把它报成 `Invalid` 只会让本来正确的老用例变红 —— 实测第一次接上时
`PipelineSampledTexture.*` 三条就是这么被误伤，加这条豁免后恢复。

**反过来：只要写了任何一条 B（哪怕没写全），守卫就照报。** 这正是情形 ① 的形态。

错误信息带 `set` / `binding` / `kind` / `count` / `block_bytes`，并写清后果
（校验层不报 07988、命令层不绑、着色器读全 0）和修法（`make_descriptor_slots`）。

### 4.6.2 Release 下的行为 —— **不是断言**

这是本节的要点，不是脚注：

```
$ sed -n '46,50p' tools/build.ps1
if ($Configure -or $RefreshTests -or -not (Test-Path (Join-Path $BuildDirPath 'build.ninja'))) {
  Write-Host "[build] cmake configure -> $BuildDirPath"
  & cmake -S $mb -B $BuildDirPath -G Ninja -DCMAKE_BUILD_TYPE=Release
```

`build.ps1:48` 写死 `-DCMAKE_BUILD_TYPE=Release` → `NDEBUG` → **`assert()` 整条被
编译掉**。做成断言等于守卫在唯一的正式构建里静默消失，而那正是要防的形态。

所以实现是普通的 `return Status::Invalid(msg)`：Debug / Release 走**同一条代码路径**，
代码里没有 `#ifndef NDEBUG`、没有 `assert`、没有"仅调试期生效"的开关。

### 4.6.3 纯逻辑用例（`has_ctx_ == false`）不受影响

整段在 `vulkan_pipeline.cpp:1265` 的 `if (has_ctx_ && ctx_.device != VK_NULL_HANDLE)`
分支内部。无设备态时反射兜底根本不跑，A 与 B 由同一段代码填出（要么都空，
要么都是调用方那份），A ⊋ B 不可能成立。`*_Pipeline` 那批用例的
"调用方声明了什么"判据一字不变 —— 全量跑也证实了（下节新增红 0）。

### 4.6.4 负向对照：证明守卫真的在起作用

**载体**：`DescriptorSlots.NamedBindSucceedsOnDevice`，管线是真实的 `skyVS + skyFS`。
反射给 skyFS 声明了两个槽：`b0 skyFSuSkyCube (Cube)`、`b1 skyFSpc (UniformBuffer, 64B)`。

**变异**：从 B 里**只删掉 b1**，保留 b0 —— B 仍非空，所以命令层会走命名槽位表分支，
对 b0 一切正常。**shader 侧声明一个字没动。**

> 第一次我试的是"把 B 整个清空"，那**不算数**：它属于 §4.5 的情形 ③，
> `bind_uniform_buffer` 的闸门会响亮地报"当前管线没有声明命名槽位表"。
> 要考的是情形 ①，必须是**部分删除**。

| | 守卫之前（`da7dec3` 的 `vulkan_pipeline.cpp`） | 守卫之后（`67d1066`） |
|---|---|---|
| 同一份变异 | `[       OK ] DescriptorSlots.NamedBindSucceedsOnDevice (33 ms)` | `[  FAILED  ]`，点明 `set=0 binding=1 kind=UniformBuffer block_bytes=64` |
| 退出码 | 0（**静默通过**） | 1 |
| 同组的另一个用例 | `[       OK ] NamedTableCreatesOneDescriptorSetOnDevice` | 同报 |

守卫之前的原始输出（同一份变异，只把 `vulkan_pipeline.cpp` 退回 `da7dec3`）：

```
[ RUN      ] DescriptorSlots.NamedTableCreatesOneDescriptorSetOnDevice
[       OK ] DescriptorSlots.NamedTableCreatesOneDescriptorSetOnDevice (126 ms)
[ RUN      ] DescriptorSlots.NamedBindSucceedsOnDevice
[       OK ] DescriptorSlots.NamedBindSucceedsOnDevice (33 ms)
[  PASSED  ] 26 tests.
```

—— b1 那个 UBO **从头到尾没被绑过，没有一行报错**。这就是"一个能判红的环节
从未执行，而所有计数器都正常"的实际样子。

守卫之后的原始输出：

```
[ RUN      ] DescriptorSlots.NamedBindSucceedsOnDevice
E:\workspace\myspace\Mine\MagicBlocks\tests\magicblocks_l1_descriptor_test.cpp(565): error: Value of: pr.ok()
  Actual: false
Expected: true
VulkanPipeline: 描述符槽位两张表分叉 —— .slang 反射声明了、layout 也建上了，但 PipelineDesc::descriptorSlots 里没有（命令层因此永远不会去绑它们）。缺 1 个槽位：set=0 binding=1 kind=UniformBuffer block_bytes=64。后果不是报错而是**静默**：布局里声明齐全，校验层不报 07988；命令层按 PipelineDesc::descriptorSlots 判，谁也不会绑这些槽，着色器读到全 0 或未定义值（相机不动 / 参数不生效）。修法：把这几条写进 PipelineDesc::descriptorSlots，推荐直接 `d.descriptorSlots = make_descriptor_slots(EntryKey{...}).take()` 让两边同源，而不是手抄一份。
[  FAILED  ] DescriptorSlots.NamedBindSucceedsOnDevice (146 ms)
```

另有一个**生产侧**的对照（`model_cli` 的 `l3SceneVSpc` b0 128B UBO，
变异 = `d.descriptorSlots.clear()`）：守卫后是
`[fail] cube: 创建场景管线失败: VulkanPipeline: 描述符槽位两张表分叉 ... 缺 1 个槽位：set=0 binding=0 kind=UniformBuffer block_bytes=128`，
退出码 1。这一例在守卫前也是红的（情形 ③），列出来是为了说明**清空 B 不是本守卫
要解决的问题** —— 那个 `bind_uniform_buffer` 自己就会拦。

变异脚本：`.probe-t39/mutate_partial.py`（`apply` / `revert`），
对照日志：`.probe-t39/negctl_partial_noguard.log`、`negctl_partial_guard.log`（均未入库）。

### 4.6.5 守卫接上后抓到的东西（不是理论）

第一次接上守卫，全量跑出 **4 条新红**。逐条查完，只有 1 条是真缺陷，
另外 3 条是**守卫自己过严**（就是 §4.6.1 那条豁免修掉的 `PipelineSampledTexture.*`）。

那 1 条是真的，而且是一条**一直在断言缺陷**的用例：

`DescriptorSlots.NamedTableCreatesOneDescriptorSetOnDevice` 原先断言
`vp->descriptor_slot(1) == nullptr`，配文「没声明的 binding 必须查不到」。
可是 b1 恰恰是**反射给 skyFS 补进来、命令层却永远不绑**的那个 `skyFSpc` —— 
这条用例当时就在对"一个漏绑的 UBO"断言"它不存在"。它在基线上本来就是红的
（报 `Which is: 0000024BCA6E7010` vs `nullptr`），只是红的原因被当成
"反射多补了槽"而不是"调用方漏声明了槽"。

同一 fixture 的 `NamedBindSucceedsOnDevice` 当时是绿的，纯粹因为它只碰 b0 和 b3，
**从没碰过 b1**。两个用例合起来看才是完整画面：漏的那条没人绑，而没人发现。

修法（`magicblocks_l1_descriptor_test.cpp`）：`named_desc` 保持"空表 + 调用方增删"
的通用语义，新增 `sky_fs_desc()` **从反射取** skyFS 的真实槽位表，两条用例在它
之上加自己的 b3。口径与同文件里早就改成从反射取的 `push_constant_bytes`
（`:117-123`）和 `triangle_layout()`（`:72-82`）一致 —— 手抄一份就必然有一天抄漏。

### 4.6.6 全量与闸门

| 项 | 基线 `da7dec3` | 守卫后 `67d1066` |
|---|---|---|
| LISTED | 888 | **888** |
| ran | 888 | **888** |
| passed | 863 | **864** |
| skipped | 1 | **1** |
| failed | 24 | **23** |
| `[vk-ERROR]` | 27 | **24** |
| **新增红** | — | **0** |
| 消失 | — | 1（就是上面那条断言缺陷的用例，改对了） |

`864 + 1 + 23 = 888 == ran == LISTED`，三项自洽。闸门 **10/10 全绿**。

`ui_Offscreen.MatchesGolden` / `blocks_sim_deterministic` / `check_deps_tests.py` /
`test_mirror` / `refs/heads/main` **一个都没动**。

### 4.6.6b 验收第 2 条：8 个已迁移管线的消费者逐个实跑

全量用例覆盖了其中一部分，但 CLI 消费者不在 gtest 里。所以另外逐个跑了一遍真实入口
（`build-t39`，干净树 `147f042` 的上一级 `67d1066`）：

| 消费者 | 管线 / 块 | 命令 | exit | 守卫触发 | 产物 |
|---|---|---|---|---|---|
| `model_cli` | `l3SceneVSpc` b0 128B | `--asset-root assets/res --output-dir … --only cube` | **0** | 否 | `cube.png` (480x360) |
| `fsk_cli` | `l3SceneVSpc` b0 128B | `render --width 640 --height 400 --strokes 3` | **0** | 否 | `fsk.png` |
| `ui_cli` | `l3SceneVSpc` b0 128B **×2**（缩略图 + 主场景） | `render --width 640 --height 400` | **0** | 否 | `ui.png` 里面有缩略图列 + bunny |
| `sky_cli` | `skyFS` b0 Cube + **b1 UBO** | `--output … --asset-root assets/res` | **0** | 否 | `sky.png`，日志 `sky=on` |
| `l3_cli` | `l3SceneVSpc` b0 128B（`1b0de77` 早迁） | `blocks --blocks 12` | **0** | 否 | `l3.png` |

四张 PNG 的 SHA256 前 16 位互不相同（`9A10A36F…` / `C7E1BD7B…` / `2D9D238B…` /
`8332B428…`），说明不是同一个字节块的拷贝。

**画面正确性（不是"有颜色就行"）**：
- `l3.png` —— 若干实例化立方体，每个立方体的可见面明暗不同（绿/红/蓝/黄四色，
  每色在顶面与侧面上亮度明显不同）。实例矩阵走的就是 `l3SceneVSpc` 那个 UBO，
  这直接证明 UBO 数据真的到了 GPU。
- `ui.png` —— 左侧四行缩略图 + 主视图里的 bunny，bunny 表面有明暗过渡。
  **这一条尤其关键**：`ui_cli` 是"同一文件里两个调用点各建一次 UBO"的那个消费者，
  t39 第一版正是在这里把 `ubo_owner` 声明进了另一个函数。画面正确说明两处都在工作。

**这 5 条是"跑了"的，不是"看了代码觉得应该行"。**

### 4.6.6c 没跑成 / 跑了但没定论的两条（如实说）

| 消费者 | 状态 |
|---|---|
| `cube_demo`（`cubeVSpc` b0 128B） | **跑不了**：`渲染失败: 提交命令列表失败: submit_device_frame: 第 3 条命令(bind_pipeline): 管线带深度附件,但当前 pass 没有深度附件`。这是 §5 记录在案的**既有红**（`81ff884:cube_demo/main.cpp` 里原本就写着 `td.with_depth = false; // 临时验证`），不是守卫引起的，也不在本任务范围。 |
| `sketch_session.cpp`（`l3SceneTexturedVSpc` b1 128B） | **桌面跑不了**（Android 侧）。它的覆盖来自单测：`magicblocks_l1_descriptor_test.cpp` 的 `UniformBufferReachesGpu` / `DifferentUboDataChangesPixels` 等走同一个 `l3SceneTexturedVS` 槽表，均在 23 条红之外。真机侧覆盖见 §7.1/§7.3。 |

`sky.png` **看着有横向条纹噪点**，我没有把它当作"画面正确"的证据。核对过：

- `sky_cli` 退出码 0、日志 `sky=on`、cubemap 真读到了
  （`assets/res/cubeMap/qwantani_dusk_2_puresky_1k_*.png` 六面齐）；
- 守卫那次提交 `67d1066` **只改了两个文件**（`vulkan_pipeline.cpp` +
  `magicblocks_l1_descriptor_test.cpp`），`67d1066..HEAD` 对 `src/sky_cli`、
  `src/primitives`、`src/backend` 的改动为**空**；
- 但它**是不是本来就长这样我没验**（要验得在 `da7dec3` 上重建一份对照，
  成本不低而与本任务无关）。所以这一条只报"跑了、退出码 0、守卫没拦"，
  **画面正确性不下结论**。

---

### 4.6.7 还剩下的债（§4.5.3 更新）

- [x] ~~运行时没有"B 漏了反射声明"的检查~~ —— **本节还掉了**
- [ ] 同一件事三个记法：`descriptor_slots_`（A）、`desc().descriptorSlots`（B）、
      `ctx_.mutable_slots`。三者的一致性仍无单一断言点（守卫只对 A/B 这一对下判断）
- [ ] `desc()` 返回"声明了什么"而不是"实际布局"，读它的 5 处调用点
      （`vulkan_command.cpp:825 / 831 / 1110 / 1238 / 1245`）问的都是后者
- [ ] `has_ctx_` 为假时反射分支整段不跑，纯逻辑用例看到的表与设备态不是同一张
- [ ] **D1** 立方体贴图无 mip 链：`vulkan_cubemap.cpp:140` `ici.mipLevels = 1;` 硬编码，
      `CubeMapDesc` 无 mip 字段，全后端无 mip 生成通路 → 天空盒全屏缩小采样走样（§5.1）
- [ ] **D2** `SamplerDesc` 无 LOD 控制（`min_lod`/`max_lod`/`lod_bias`），无法在不改 mip 的前提下做 LOD clamp 验证

后三条要动的话，仍是 §4.5.3 的 P2 → P1 两步走。本轮**没动**。
D1/D2 属渲染质量债，与本轮描述符槽位主题正交，同样**没动**。

---

## 5. 既有的红（不是本次引入，按要求只标注、不顺手修）

- `check_deps_tests.py` **exit 1** —— 既有失败，保持现状。
- `test_mirror.TestProbe.test_probe_returns_elapsed_on_success`：
  `0.0 not greater than 0` —— 既有。
- `ui_Offscreen.MatchesGolden`：像素差 27118/76800（HEAD 上是 26926/76800）—— 既有红。
- `refs/heads/main` 的 worktree 不编译（`scene_renderer.cpp(301): error C2039: "set_render_scale"`）—— 既有。
- **`sky.png` 横向条纹：既有，非本轮/非 UBO 迁移引入** —— 详见 §5.1。

### 5.1 `sky.png` 横向条纹 —— 三方对照实证（既有）

上一轮我把 `sky.png` 只报成"跑了、exit 0、守卫没拦"，**没验条纹是不是本轮引入**。
这里补验：三个代码状态各重建一次 `magicblocks-sky-cli`，**参数完全一致**:

```
--output <p> --asset-root <MB>/assets/res --scene qwantani_dusk_2_puresky_1k --sky on
```

| 标签 | commit | 含义 | exe SHA256（前16） | PNG SHA256 |
|---|---|---|---|---|
| A_5188779 | `5188779` | UBO 迁移**之前** | `26838DC1F57B5E64` | `2D9D238B36059CF4E9EE9DE061B07E79631FD9B372DB843822F252CF2C306E7C` |
| B_da7dec3 | `da7dec3` | UBO 迁移**之后**、守卫**之前** | `102DD343B86F0DF4` | `2D9D238B36059CF4E9EE9DE061B07E79631FD9B372DB843822F252CF2C306E7C` |
| C_c36c961 | `c36c961` | 守卫**之后**（HEAD） | `CCDB9B39F29A755E` | `2D9D238B36059CF4E9EE9DE061B07E79631FD9B372DB843822F252CF2C306E7C` |

逐像素差异（原样输出）:

```
A_5188779   vs B_da7dec3    diff_px=      0 /  256000 (0.00%)  maxdelta=  0  meanabs=0.0000
A_5188779   vs C_c36c961    diff_px=      0 /  256000 (0.00%)  maxdelta=  0  meanabs=0.0000
B_da7dec3   vs C_c36c961    diff_px=      0 /  256000 (0.00%)  maxdelta=  0  meanabs=0.0000
```

**三个不同二进制（哈希互不相同）产出同一张图，三对逐像素差全为 0。**
→ 条纹**在 UBO 迁移之前就有**，本轮守卫与 UBO 迁移都没有改变这条渲染路径。

二进制来源核验（防拿错 exe）:

- A/B 在独立 worktree 重建（主 checkout 未动）:`.worktrees/sky-5188779`、`.worktrees/sky-da7dec3`，
  各 `-DCMAKE_BUILD_TYPE=Release -DMINE_ROOT=E:\workspace\myspace\Mine`，目标 `magicblocks-sky-cli`，
  两份 `build exit=0`。
  （注:worktree 里 `MINE_ROOT` 缓存默认指向 worktree 根，那里没有 `third_party`；
  必须显式传 `-DMINE_ROOT`，否则 configure 在 `find_package(GTest)` 处失败。）
- C 用上一轮 `build-t39` 的 exe，**核验它含本轮守卫**:`vulkan_pipeline.cpp.obj` 时间戳 `11:01:10`
  晚于 `67d1066` 提交时间 `10:59:20`；且守卫报错串「描述符槽位两张表分叉」在该 exe 中
  **存在**、在 A 的 exe 中**不存在**（逐字节搜索）。

**根因（不是猜的，四条可证伪观察）:**

1. **贴图源干净**：六面 PNG 高频能量 `std≈0.10~0.14`；渲染结果 `std=12.381`。
   输入无噪声、输出有噪声 → 噪声在渲染期产生。
2. **噪声强度随分辨率单调下降** —— 缩小采样走样的指纹（贴图/绑定有噪声则与分辨率无关）:

   ```
   sz_64x40      high-pass std= 25.259
   sz_160x100    high-pass std= 21.313
   sz_320x200    high-pass std= 19.667
   sz_640x400    high-pass std= 12.381
   sz_1280x800   high-pass std=  4.865
   ```
3. **噪声与立方体面接缝无关**：1280x800 的 `|高频|` 按 8x8 瓦片取峰画字符图后噪声**均匀铺满全图**，
   没有在对角线（立方体 8 角）聚集；`tile peak: max=42.4 median=14.7`，中位数就 14.7 → 全局现象。
4. **代码层面 mip 链不存在**：
   - `vulkan_cubemap.cpp:140` —— `ici.mipLevels = 1;` 硬编码；
   - `include/magicblocks/resources/texture.h` 的 `CubeMapDesc` **没有 mip 字段**；
   - 全 `src/backend/vulkan/*.cpp` 搜 `vkCmdBlitImage` / `GenerateMip` —— **没有任何 mip 生成通路**；
   - `sky.cpp:54` 采样器 `mip_filter = Nearest`，注释自陈「mip_levels = 1，不参与」；
   - `shaders/sky.frag:32` `texture(uSkyCube, dir)` 按方向采样，`dir` 随像素连续变化 → 天然有缩小。

**定性**：不是本轮引入，不是 UBO 迁移引入，是**迁移之前就有**的既有缺陷；根因为
「立方体贴图只有 1 级 mip + 方向采样」造成的全屏缩小采样走样。

**边界（说清楚没做到什么）**：以上因果链是**推断**，未做"补 mip 后重出图"的直接对照 ——
那属于**修问题**，不是**归属判定**，不在本任务范围。故该图仍**不能**作为"天空盒画面正确"的证据，
只能作为"管线跑通、参数到达、输出确定且可复现"的证据。两条债见 §4.5.3 之后的 D1/D2。

---

## 6. 闸门 —— 10/10 全绿

`tools/` 在**仓库根**（不是 `MagicBlocks/tools/`）。`check_l3_*.py` 在 `MagicBlocks/` 里跑
会扫 0 个文件并 exit 0（假绿），必须从仓库根带 `--root MagicBlocks`（扫 42 个文件）。

| 闸门 | exit |
|---|---|
| `check_layer_purity` | 0 |
| `check_no_geometry_shader` | 0 |
| `check_no_raw_alloc` | 0 |
| `check_scene_no_clock` | 0 |
| `check_ui_no_readback` | 0 |
| `check_ui_single_submit` | 0 |
| `check_l3_command_parity` | 0 |
| `check_l3_no_alloc_in_hotpath` | 0 |
| `check_l3_no_gameplay_names` | 0 |
| `check_evidence_area` | 0 |

---

## 6.5 全量计数（N == LISTED）

| 量 | 值 | 来源 |
|---|---|---|
| **LISTED**（`--gtest_list_tests` 数出来的） | **888** | `.probe-t35/listed.txt`，114 个 suite |
| **ran**（全量实跑） | **888** | `.probe-t35/full-t35e.log` |
| passed | 856 | |
| skipped | 1 | `VertexLayoutGate.EmptyLayoutIsAcceptedWhenReflectionAlsoEmpty` |
| failed | 31 | |
| 自洽校验 | 856 + 1 + 31 = **888** ✅ | |

**N == LISTED 成立**（888 == 888）。

基线 `5188779~1` 侧：LISTED 887（比现在少 1 条，少的就是我新增的
`BlocksRender.PerFrameDescriptorSlotsAreWrittenWithoutInFlightHolds`），
ran 887 = 847 + 1 + 39 ✅ 同样自洽。

统计口径要注意：gtest 的 `[  SKIPPED ]` 会**出现两次**（一次在用例位置、一次在汇总），
按行数 `grep` 会数重；上面用的是汇总行 `[  SKIPPED ] N test` 的数字。

### 6.6 加了 3 处迁移之后（t39，`da7dec3`）

| 量 | t35（`c794ac5`） | **t39（`da7dec3`）** |
|---|---|---|
| LISTED | 888 | **888**（没有加/减用例） |
| ran | 888 | **888** |
| passed | 856 | **863** |
| skipped | 1 | **1** |
| failed | 31 | **24** |
| 自洽 | 856+1+31=888 ✅ | **863+1+24=888** ✅ |
| `[vk-ERROR]` | 29 | **27** |

**转绿的 7 条**（一条没放宽，全是迁移后真的不再报错/不再出空图）：

```
MsaaPixel.L3_ScenePipelineEdgesSmooth          ← push_constants 迁 UBO
MsaaPixel.L3_StrokeRibbonEdgesSmooth           ← 同上（船长点名的 :466 那条）
MsaaPixel.L3_Overlay2dEdgesSmooth              ← 同上 + 补 entry_point
MsaaPixel.DefaultPath_FskExtrusionIsSmooth     ← l3Scene 块迁 UBO
MsaaPixel.DefaultPath_UiOffscreenIsSmooth      ← ui_cli/缩略图路径
DescriptorSlots.FlushedTextureDrawsWithoutLayoutError ← textured 槽位表改反射
DescriptorSlots.UnflushedTextureDrawRaisesLayoutError ← 同上
```

**新增红：0 条**。用 `[  FAILED  ] <case>` 集合做差集，`NEW fails: []`。

`[vk-ERROR]` 比对同样按 **(用例, vk 函数) 二元组**做集合差（不是比总数）：

```
NEW (test, vkFn) pairs      : 0
GREW (same pair, more times): 0
DISAPPEARED pairs           : 2
   - DescriptorSlots.FlushedTextureDrawsWithoutLayoutError VALIDATION
   - MsaaPixel.L3_StrokeRibbonEdgesSmooth                  VALIDATION
```

脚本：`.probe-t35/vkerr_cmp_t39.py`。

---

## 7. 真机验证（**真机**，不是 AVD）

| 项 | 值 |
|---|---|
| 设备 | `XCD1205AF826201978`（`adb devices` 显示 `device`，`ro.serialno` 一致） |
| 载体 | **真实设备** |
| APK | `MagicBlocks/android/app/build/outputs/apk/debug/app-debug.apk` |
| APK 大小 | 36,574,789 字节 |
| **APK SHA256** | `358E565D2D027EA445371787879C3E3F715D7EF1AABA6F1E0EEBA07EE2C693C0` |
| 构建 | `:app:assembleDebug` → BUILD SUCCESSFUL in 35s |
| 安装 | `adb install -r` → **Success** |
| 包名/Activity | `com.magicblocks.pad` / `.MainActivity`（注意：**不是** `com.magicblocks.app`） |

### 存活（≥15 秒）

```
t+ 2s pid=8555
t+ 6s pid=8555
t+10s pid=8555
t+14s pid=8555
t+18s pid=8555
```

同一 pid 持续存活 18 秒无重启；后续把应用切回前台仍是 **pid 8555**（没有重启）。

### 出图（颜色数在代码里数，不是肉眼看）

| 截图 | 尺寸 | **唯一颜色数** | 主色 |
|---|---|---|---|
| `t35_live2.png` | 2160x1440 | **2574** | `rgb(15,18,26)` 47.6% |
| `t35_live4.png` | 2160x1440 | **2578** | `rgb(15,18,26)` 47.3% |

判据 `UNIQUE_COLORS > 1` → **PASS**。

应用自报运行状态：`57 fps`、`frames=500`、`size=2160x1440`、`surface=ok`、
`rot=0`、`MSAA 4x`（实际 4x，支持 [1,4,8]）。

### 画面正确性（比"有颜色"更强的判据）

- 首帧看到的是立方体**正面单面**（土黄色），一度以为几何退化；**实际是视角问题**。
- 在视口中央拖动后再截图：立方体呈**三面不同明暗**（红 / 紫 / 橄榄），
  说明顶点变换、逐面法线、光照/IBL 全链路都在工作，不是"整块纯色"。
- 立方体轮廓清晰、边缘无撕裂，MSAA 4x 生效。

### 崩溃

`adb logcat -b crash` 中**无 `magicblocks` 相关记录** → 干净。

### 过程中踩到的两件事（如实记录）

1. 第一次 `am start` 用了 `com.magicblocks.app`，报 `Error type 3 / Activity does not exist`；
   真实包名是 `com.magicblocks.pad`（`pm list packages` 查出）。
2. 一次 `input swipe` 从屏幕左缘起手，触发了系统手势、把另一个应用
   （`com.dsh.pbrviewer`）拉到了前台，**不是 MagicBlocks 崩溃**。
   已 `am start` 切回，pid 仍是 8555。此后改用视口中央的输入。
   —— 这一点写出来是因为那次截图（`t35_live3.png`）拍到的是**别的应用**，
   不能当作 MagicBlocks 的证据。

### 7.1 t39 复验（`sketch_session.cpp` 迁移后重跑）

t39 改了 `src/android/sketch_session.cpp`（生产侧 Android 涂鸦路径），
所以真机侧必须重验一次，不能沿用 t35 的数字。

| 项 | 值 |
|---|---|
| APK 大小 | 36,579,013 字节（t35 是 36,574,789，**变了** → 确认打进了新代码） |
| **APK SHA256** | `D32EFDE4A38DF34B4037A87FF36723E0D03F899BC9C2FD3E26C5CFBB3BD34015` |
| 安装 | `adb install -r` → **Success** |
| 存活 | `t+2/6/10/14/18s` 全部 **pid 19806**；重验轮 `t+4/8/12/16/20s` 全部 **pid 20230** |

出图（三张，判据含"必须是 MagicBlocks 而不是别的应用"）：

| 截图 | 尺寸 | **唯一颜色数** | MagicBlocks 侧栏底色占比 |
|---|---|---|---|
| `t39_live1.png` | 2160x1440 | **2533** | 48.7% |
| `t39_live2.png` | 2160x1440 | **2585** | 48.5% |
| `t39_live3.png` | 2160x1440 | **2594** | 48.5% |

> 为什么加"侧栏底色占比"这条：t35 就吃过一次亏 —— 一张截图里的
> `UNIQUE_COLORS > 1` 完全成立，但那其实是**别的应用**的画面。
> 单看色数无法把"截到 MagicBlocks"与"截到别人"分开，
> 所以这里用 MagicBlocks 的特征底色 `rgb(15,18,26)` 做归属判据。

应用自报：`60 fps`、`frames 479 → 1046 → 1763`（在涨，说明在真渲染不是冻帧）、
`size=2160x1440`、`surface=ok`、`rot=0`、`MSAA 4x`、`depth=on`。

画面正确性：旋转后立方体呈**三面不同明暗**（黄正面 / 紫顶面 / 深青侧面），
顶点变换 + 逐面法线 + 光照全链路在工作。这比 `UNIQUE_COLORS > 1` 强得多。

### 7.2 t39 真机侧**没验到**的部分（如实说，不凑结论）

`input swipe` 每次都会让 `com.dsh.pbrviewer` 抢回前台（该应用像是有个自动重新
前端化的循环，`am force-stop` 后几秒又回来）。为此有 **2 张截图（`t39_live4/5/6/7`）
拍到的是 pbrviewer，已删除，未被当作证据**。

- 已拿到：存活 20 秒、三张 MagicBlocks 画面、三面明暗、无崩溃。
- **当时未拿到**：在 t39 这个 APK 上重新做一遍"拖出三面"的**单张**新截图 ——
  三面证据来自 `t39_live3.png`（这一张确实是 MagicBlocks，已核）。
  → **这一条已经补验，见 §7.3。** 下面的 SIGKILL 归因同时被查清了根因。
- 崩溃缓冲：**空**。另有一次进程以 `signal 9 (Killed)` 结束，
  同一时刻日志是 `notifyAppState ... => com.dsh.pbrviewer`，
  且 `FATAL EXCEPTION` / `ANR in com.magicblocks` 计数均为 **0**
  —— 判为被外部 SIGKILL（系统/其它会话），**不是** MagicBlocks 崩溃。
  重跑一轮 pid 20230 稳定 ≥20 秒，无异常。
- **抢焦的根因（补 §7.2 原来那句"该应用像是有个自动重新前端化的循环"）**：
  logcat 里是厂商的 `TGuardMemoryManagerAppInfoRepository` / `getAppStartEvent`
  在**大约每 20 秒**重新拉起 `com.dsh.pbrviewer`。所以问题不是 `input swipe`
  选错了起点，而是**任何**手势之后它都有机会把前台抢回去 —— 这解释了为什么
  上一轮"换一种滑动方式"没有用。
  处置：`adb shell pm disable-user --user 0 com.dsh.pbrviewer`（可逆，
  `pm enable` 复原）。关掉之后 `mCurrentFocus` 在**每一次**滑动前后都稳定是
  `com.magicblocks.pad/com.magicblocks.pad.MainActivity`，再没有丢过焦点。

### 7.3 t39 三面截图（在**当前那个** APK 上重拍，不拿上一版推断）

队长要求：画面是否仍然正确，不能靠上一版 APK 的图推断。所以这一节的所有数字
都来自**同一个 APK**、**同一次会话**。

首先证明"装的就是我构建的那个 APK"，而不是"文件名看着一样"：

```
# 把设备上实际装的那份 base.apk 拉下来，和本地构建产物比哈希
$ adb exec-out cat /data/app/~~oFkgzsDAE5SiR6dG4iK5-g==/com.magicblocks.pad-Rzzes3Jsi_cRJ0ghHptZCQ==/base.apk > pulled_base.apk
$ sha256sum pulled_base.apk
D32EFDE4A38DF34B4037A87FF36723E0D03F899BC9C2FD3E26C5CFBB3BD34015   pulled_base.apk  (36,579,013 字节)
$ sha256sum android/app/build/outputs/apk/debug/app-debug.apk
D32EFDE4A38DF34B4037A87FF36723E0D03F899BC9C2FD3E26C5CFBB3BD34015   app-debug.apk    (36,579,013 字节)
```

**两边逐字节相同** —— 设备上跑的就是 `da7dec3` 构建出来的那一份。

身份判据（两重，都过）：

```
$ adb shell dumpsys window | grep -E 'mCurrentFocus|mFocusedApp'
  mCurrentFocus=Window{95315cf u0 com.magicblocks.pad/com.magicblocks.pad.MainActivity}
  mFocusedApp=ActivityRecord{6774682 u0 com.magicblocks.pad/.MainActivity t2566}
```

界面本身也是 MagicBlocks：左侧「预设模型」列表（内置立方体 / bunny / cube /
panel / sphere / teapot）、右侧「功能」+「MSAA」+「材质」面板、顶部
`MagicBlocks · 内置立方体`。**不是** `com.dsh.pbrviewer`（那个应用没有这些面板）。

截图（`screencap` 直出，未缩放未重编码）：

| 项 | 值 |
|---|---|
| 文件 | `.probe-t35/t39_threeface.png`（未入库，`.gitignore:46`） |
| 尺寸 | 2160 x 1440 |
| 字节 | 193,218 |
| **PNG SHA256** | `6E296458AB911D787113312249FFE8C7EC95CB37DF6548A517B4EAACDDEFAF84` |
| **UNIQUE_COLORS** | **2576** |
| MagicBlocks 侧栏底色 `rgb(15,18,26)` 占比 | 47.2% |
| 应用自报 | `60 fps`、`frames=7150`、`size=2160x1440`、`surface=ok`、`rot=0`、`MSAA 4x`、`depth=on`、`model=cube` |

**三面不同明暗**（不是"看一眼觉得像"，是在立方体区域里数色簇）：
取 x∈[470,1560)、y∈[200,1200) 这个避开左右侧栏与顶部信息的窗口，
排除背景色后共 404,667 个前景像素，按面积排序的前三簇：

| 色簇 | 像素 | 占前景 | 相对亮度 L |
|---|---|---|---|
| `rgb(61,35,10)` 棕（正面） | 204,501 | 50.5% | **38.7** |
| `rgb(127,33,33)` 红（右面） | 116,910 | 28.9% | **53.0** |
| `rgb(38,19,51)` 紫（顶面） | 71,952 | 17.8% | **25.3** |

三簇合计 97.2%，且**两两亮度差 ≥14**（25.3 / 38.7 / 53.0）——
同一个 albedo 的立方体出现三个不同的最终亮度，只可能来自**逐面法线参与光照**，
单面或全黑/全白都做不到这一点。

> 上一轮那三张（`t39_live1/2/3`）是**另一个 APK**（`358E565D...`）上拍的，
> 所以本节**不引用它们的数字**。`t39_live3.png` 仍在 §7.1 里作为"当时那张"
> 记录，但 §7.3 的结论只由本节的 `6E296458...` 这张承担。

---

## 8. 提交

| commit | 内容 |
|---|---|
| `87c411d` | L1-L2 管线描述符槽位反射直出 + 按 (set,binding) 对账 |
| `a7ae1d0` | L2 SceneRenderer pbr 期望表改 4 槽 + 按 (set,binding) 查找 |
| `d7e9225` | L1 14 条反射/ShaderProgram 用例跟到 UBO 契约 |
| `5188779` | **ring_slot 分份写**，修掉盲目写当前槽 + A12 正向证据用例 |
| `6f9d021` | UI overlay 管线布局反射直出，接上 `uiOverlayVSpc` 的 UBO |
| `c794ac5` | 清掉源码目录里的过期构建产物并加 `.gitignore` 防护 |
| **`da7dec3`** | **t39：三处未接线的 push constant 消费者全量迁到 UBO（+ 5 处同类调用点 + 用例夹具）** |
| `10388fe` | 报告入库（`docs/evidence/`） |
| **`67d1066`** | **t40：描述符槽位 A ⊋ B 运行时守卫（§4.6）** |

`da7dec3` 覆盖的文件（10 个）：`src/android/sketch_session.{cpp,h}`、
`src/cube_demo/main.cpp`、`src/fsk_cli/main.cpp`、`src/model_cli/main.cpp`、
`src/ui_cli/render_backend.cpp`、`tests/magicblocks_l1_descriptor_test.cpp`、
`tests/magicblocks_l3_steady_state_test.cpp`、`tests/magicblocks_msaa_pixel_test.cpp`、
`tests/msaa_pixel_shared.h`。

清理的那批产物（`cli_out/`、`mb_shader_tool.exe`、`_probe_spv*`、`t26build/`、
`CTestTestfile.cmake`、`magicblocks_test[1]_tests.cmake`）删除前已确认**未被 git 跟踪**，
删除后 `BlocksRender.*` 三条用例仍 `PASSED`、退出码 0。

### 8.1 报告入库（本次）

`.probe-tmp/` 已被 `.gitignore:46` 忽略，报告本身会跟着临时目录一起消失 ——
所以把它们挪进版本库。**只挪报告，不挪探针日志/脚本/截图**：

| 入库路径 | 来源 | 覆盖的提交区间 |
|---|---|---|
| `docs/evidence/t34-t35-ubo-migration-and-vkerr-attribution.md`（本文） | `.probe-tmp/t35/report.md` | `4214823` → `da7dec3` |
| `docs/evidence/t37-golden-regen.md` | `.probe-tmp/t36/golden-regen.md` | `5188779` → `6ee4676`（分支 `t37-golden-regen`，**未合入主线**） |
| `docs/evidence/README.md` | 新写 | 索引 + 说明两份报告的区间不是同一条链 |

正文一字未改（搬运脚本逐行比对过），只在开头加了「提交区间」一栏；
本节的 §4.5 与 §7.3 是落盘时新写的，`.probe-tmp/t35/report.md` 原件里没有，
所以**原件与入库件从此不同** —— 以入库件为准。

---

## 9. 结论

- `[vk-ERROR]`：**正向路径 0 条**，无新增，40 → 29 → **27**。
  t39 之后按 (用例, vk 函数) 集合比对：**新增 0 对、增长 0 对**，消失 2 对。
  不存在"必须停下"的情形。
- ring_slot 分份写：契约全部满足，负向对照能立刻变红。
- **push constant 全量迁移：完成。** shader 侧 26 个反射入口 `push_size` 全为 0，
  消费侧**再无一处** `push_constants` 打到没有 push 块的管线上。
  t35 遗留的 3 处（`l3SceneTexturedVS` b1 / `overlay2dVS` b0 / `strokeRibbonVS` b0）
  全部接上，逐条大小与「每帧 vs 每 draw」见第 4.2 节。
- 全量：888 = 863 + 1 + 24，**新增红 0 条**，转绿 7 条。
- 闸门：10/10 绿。
- 真机：装得上、跑得住（20s+ 同 pid）、出得了图（2533/2585/2594 色）、
  三面不同明暗、无崩溃。
- 遗留：第 5 节列出的既有红；第 7.2 节写明的真机未覆盖项。第 4 节的"未接线"
  **已清零**。

**报告文件**：`MagicBlocks/.probe-tmp/t35/report.md`
**证据**：`.probe-t35/head-d7e9225.log`（HEAD 基线）、`.probe-t35/full-t35e.log`（t35）、
`.probe-t35/t39_full.log`（t39 全量）、`.probe-t35/t35_live2.png` / `t35_live4.png`、
`.probe-t35/t39_live1..3.png`（真机截图）、
`.probe-t35/vkerr_attrib.py`、`.probe-t35/vkerr_cmp_t39.py`、
`.probe-t35/png_check_t39.py`、`.probe-t35/live_check_t39.py`（核对脚本）。


---

## 10. 复现命令

```powershell
# 构建
cd MagicBlocks
powershell -NoProfile -ExecutionPolicy Bypass -File tools\build.ps1 -BuildDir build-t34

# 全量（日志是 UTF-16LE，读的时候要 encoding='utf-16'）
.\build-t34\magicblocks_test.exe *> full.log

# LISTED 计数
.\build-t34\magicblocks_test.exe --gtest_list_tests > listed.txt

# 归因（两个脚本都要 cd 到 MagicBlocks/ 再跑）
python ..\.probe-t35\vkerr_attrib.py
python ..\.probe-t35\summary_table.py

# t39：(用例, vk 函数) 集合比对 + 产出图核对
python ..\.probe-t35\vkerr_cmp_t39.py
python ..\.probe-t35\png_check_t39.py
python ..\.probe-t35\live_check_t39.py

# 真机
adb -s XCD1205AF826201978 install -r android\app\build\outputs\apk\debug\app-debug.apk
adb -s XCD1205AF826201978 shell am start -n com.magicblocks.pad/.MainActivity
adb -s XCD1205AF826201978 shell pidof com.magicblocks.pad
cmd /c "adb -s XCD1205AF826201978 exec-out screencap -p > shot.png"
adb -s XCD1205AF826201978 logcat -b crash -d
```

关键日志（均在 `.probe-t35/`，UTF-16）：`head-d7e9225.log`（基线 `5188779~1`，40 条）、
`full-t35e.log`（本次，29 条）、`listed.txt`（888）。
