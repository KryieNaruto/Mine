# t40 —— t3-t5 合并收尾报告

- 任务：t41 合并收尾（分支 `refactor/t3-t5-renderer-runtime` → `refactor/baseline-20261114-201737`）
- 合并基 HEAD：`b805e76`，被合并：`b8a15be3edf757f4c152805becf43f93a37a17be`
- 执行人：renderer-runtime（attempt 2）
- 唯一冲突文件：`MagicBlocks/src/android/scene_renderer.cpp`

本报告的三块内容按任务契约顺序：一、队长 6 项判定的独立复核；二、`[vk-ERROR]` 可信基线与归属表；三、全量构建 / 全量测试 / 12 道门。

---

## 一、队长 6 项判定的独立复核

六项逐条给出**可复现证据**，不引用队长的结论作为依据。每条标注「成立 / 部分成立 / 不成立」。

### 判定 1：`reflected_pipeline_slots` 必须按 `(set, binding, kind)` 收，再折成 layout 视图

**结论：成立。**

证据（`MagicBlocks/src/android/scene_renderer.cpp`）：

- `Acc` 结构保留 `has_ubo` / `has_non_ubo` 两个标志（L406-412 后紧跟的 `struct Acc` 定义）。
- 去重键 `(set, binding, kind)` 在 L436-470：先按 `a.slot.set != d.set || a.slot.binding != d.binding` 过滤，再以 `if (a.slot.kind != kind) continue;` 和 `(is_ubo ? a.has_ubo : a.has_non_ubo)` 区分。
- 折成 layout 视图在 L487-514：`have->stage_mask |= a.slot.stage_mask;` 取并集；`if (a.slot.kind == res::DescriptorKind::UniformBuffer)` 时用 UBO 覆盖 `kind / uniform_block_bytes / count`。

复核要点：这一条不是"整条管线只能有一种描述符类型"。pbr 在 `set=0 binding=0` 上同时住着 `pbrSceneVSpc`（UNIFORM_BUFFER，VS）与 `uIrradiance`（COMBINED_IMAGE_SAMPLER，FS），Vulkan 允许不同阶段对同号 binding 声明不同类型，因此判据必须是"**同一阶段**不能对同一 (set,binding) 有两种说法"。当前实现按 `(set,binding,kind)` 收、按 `(set,binding)` 折、`stage_mask` 取并集，与该判据一致。

复现：

```
git grep -n 'a.slot.kind != kind' -- MagicBlocks/src/android/scene_renderer.cpp
```

### 判定 2：`pipeline_uniform_block_bytes` 的数字必须取自反射，不手写 std140

**结论：成立。**

证据（`scene_renderer.cpp`）：

- `pipeline_uniform_block_bytes`（L540-557）只从传入的 `slots` 里读 `s.uniform_block_bytes`，没有任何手算 std140 的代码。
- 找不到槽位 / 不是 `UniformBuffer` / 块大小为 0 三条路径全部 `std::abort()`（L544-556），不放行"绑上去但读不到"的半成品。
- 模型管线的调用点 L860-869 拿它与 `sizeof(PushConstants)` 逐项对账，不一致就 `std::abort()` 并打印两侧数值——这是"两份真值必须相等"的落点。

复现：

```
git grep -n 'pipeline_uniform_block_bytes' -- MagicBlocks/src/android/scene_renderer.cpp
```

### 判定 3：`cube_pipeline_desc` 的布局键必须是 `kCubeVSKey`（debug 模块），不能写成 scene

**结论：成立。**（理由需更正为"字节码与布局键必须指向同一个 shader"，不是"模块名写错"）

证据：

- `cube_pipeline_desc` 在 L720 用 `reflected_vertex_layout(kCubeVSKey, 0, cube_struct_decl())` 产布局。
- 同一函数的 VS 字节码在 L724 取 `magicblocks::shaders::kCubeVS`、`entry_point_name_for_symbol("kCubeVS")`——**布局键与字节码是同一个具名常量**。
- `kCubeVSKey` 在 L333 声明为 `{"debug", "cubeVS", "vertex"}`，模块名确实是 `debug`。

对队长原表述的更正（第一轮已与队长对齐）：队长原话"把模块名写成 scene，而 cubeVS 住在 debug"作为**缺陷描述**不准确——我这条分支线上的布局键本来就是 `kCubeVS`（debug），写成 scene 的形态出现在**另一轮**的 `reflected_vertex_only_layout({"scene","l3SceneVS","vertex"})` 调用里，而 `l3SceneVS` **确实**住在 `scene`。那次调用错的地方是"布局键指向 l3SceneVS、字节码却是 kCubeVS"，即**键与字节码分家**，不是模块名拼错。

当前判据的正确表述：布局键与字节码必须指向同一个 shader 入口。`cube_pipeline_desc` 现在满足这一点。

补充：立方体几何确实走 `cube_pipeline_desc` 产出的 `pipeline_`（绘制点 L1185 / L1324），**不走** `l3SceneVS`。所以判定 3（cube 用 kCubeVS）与判定 4（model 用 l3SceneVS 且保留两条流）不冲突——它们是两条不同的管线。

### 判定 4（风险最高）：model 管线保留未裁剪的两条流，且必须真绑实例缓冲

**结论：成立。源码层面已闭合。**

证据：

- 布局不裁剪：L801 `desc.vertexLayout = reflected_vertex_layout(kL3SceneVSKey, 0, vertex_struct_decl());`——没有 `single_binding_only` / `trim` 之类的过滤。函数注释 L794-800 明确写了"剥掉实例流 = 布局不覆盖 shader 声明的 location = 07904"。
- 实例缓冲确实被上传：`ensure_model_instance` 在 L2848-2882 创建 / 上传 / flush `model_instance_buffer_`。
- 绑定点在 L1731-1738：`cmd->bind_vertex_buffer(model_instance_buffer_->id(), 1, 0)`，且前置守卫 L1732-1734 在缓冲为空时 `return fail(...)` **而不是静默跳过**。
- 调用顺序正确：L1700 `if (drawing_model && !ensure_model_instance(err)) return false;` 在 `bind_pipeline`（L1704）之前，即"上传失败就在绑任何东西之前退出去"。

关于 VUID-08114 / 07904 的运行时确认：见第二节，全量测试中 `l3SceneVSpc` 那 7 条是 `Set 0, Binding 0` 的**描述符集布局**问题（VUID-07988），与"顶点流 binding 1 没绑"（08114）不是同一族；本次全量测试的 `[vk-ERROR]` 里**没有**任何 08114 / 07904，符合"两条流都已声明且都已绑"的预期。

### 判定 5：`reflected_vertex_layout` 三参版本的三条失败路径都返回空布局，不 abort

**结论：成立。**

证据（`scene_renderer.cpp` L635-664）：

| 失败路径 | 行 | 行为 |
|---|---|---|
| `make_vertex_layout` 失败 | L638-643 | 打日志 + `return res::VertexLayout{}` |
| `validate_vertex_layout`（C++ 结构体 vs 反射）失败 | L646-652 | 打日志 + `return res::VertexLayout{}` |
| `validate_vertex_layout_shape` 失败 | L654-662 | 打日志 + `return res::VertexLayout{}` |

三条路径的注释统一写明"返回空布局交给 Vulkan 确定性拒绝，不 abort 拖死整个宿主进程"。这直接对应 `build.ps1:48` 硬编码 `-DCMAKE_BUILD_TYPE=Release` → NDEBUG → `assert()` 被编译掉的事实：此处用的是 `return Status::Invalid` / 空布局，不是 `assert`。

**但有一处未兑现**：任务契约把"`trim_to_binding` 同号绑定检查"列为队长在我合并时应补的项。实际检查结果：

```
git grep -n 'trim_to_binding' -- MagicBlocks/src MagicBlocks/include MagicBlocks/tests
→ 仅 MagicBlocks/src/android/scene_renderer.cpp:719 一处，是**注释**里提到旧函数名 reflected_vertex_only_layout
```

即 `trim_to_binding` **不存在**，也无同号绑定检查。这不是我引入的缺失（合并后的代码本来就不调用裁剪），但契约里这条待办**未完成**，如实列出，不记为已做。

### 判定 6：六具名常量与四辅助函数都在位

**结论：成立。**

六具名常量（`scene_renderer.cpp`）：

| 常量 | 行 | 定义 |
|---|---|---|
| `kCubeVSKey` | 333 | `{"debug", "cubeVS", "vertex"}` |
| `kL3SceneVSKey` | 335 | `{"scene", "l3SceneVS", "vertex"}` |
| `kL3SceneFSKey` | 336 | `{"scene", "l3SceneFS", "fragment"}` |
| `kPbrSceneVSKey` | 337 | `{"pbr", "pbrSceneVS", "vertex"}` |
| `kPbrSceneFSKey` | 345 | `{"pbr", "pbrSceneFS", "fragment"}` |
| `kCubeFSKey` | 347 | `{"debug", "cubeFS", "fragment"}` |

四辅助函数：

| 函数 | 行 |
|---|---|
| `kind_of_reflected_type` | 380 |
| `reflected_pipeline_slots` | 406 |
| `pipeline_uniform_block_bytes` | 540 |
| `bind_frame_ubo` | 570 |

复现：

```
git grep -n 'const res::reflect::EntryKey k' -- MagicBlocks/src/android/scene_renderer.cpp
```

### 冲突标记

- 工作树 / 暂存 / 索引三处均 0 个 `<<<<<<< ` 与 `>>>>>>> ` 行，0 个整行 `=======`。
- `git diff --name-only --diff-filter=U` 为空。

注意：`tools/check_matrix_baseline.py` 里有 `====…` 形式的 Python 注释分隔条，用朴素 `=======` 正则会误报。本报告计数一律用 `^=======$`（整行恰好 7 个等号）。

---

## 二、`[vk-ERROR]` 可信基线与归属

### 2.1 为什么必须重建基线

合并前的 `[vk-ERROR]` 基线**不存在可用日志**：`.probe-conv/run-cube48g.log` 里 `[vk-` 与 `[vk-ctx]` 计数都是 0，说明当时 stderr 根本没被捕获——那份日志不能当"合并前 = 0"的依据。队长手头的 29 与更早的 24 也无法核对。

因此本节的做法是：**在合并基 `b805e76` 上重新构建并全量运行**，与合并后同样方式运行，两边用同一套解析脚本对比。

### 2.2 两边的测量方式（完全一致）

- 基线：worktree `.probe-conv/wt-baseline-b805e76`（detached HEAD = `b805e76`），独立构建目录 `build-baseline`，`cmake -DCMAKE_BUILD_TYPE=Release -DMINE_ROOT=E:\workspace\myspace\Mine`（worktree 缺已构建的 `third_party`，`MINE_ROOT` 的缓存值是空的，不显式传会卡在 `find_package(GTest)`）。
- 合并后：仓库内 `MagicBlocks/build-t1merge`（队长建的目录，配置相同）。
- 两边都用 `Start-Process -RedirectStandardOutput / -RedirectStandardError` **分别**落盘，再统计 stderr 里的 `[vk-ERROR]`。这一步是关键：gtest 的 stdout 与校验层的 stderr 是两条流，混在一起统计会把 gtest 自己的输出也算进去。
- 归属用 `check_no_vk_error.py`，与门控同一套代码。

`CMakeLists.txt` 在本次合并里**未被改动**（`git diff HEAD --stat -- MagicBlocks/CMakeLists.txt` 为空），所以两边编译选项、shader 转换流程一致，可比。

### 2.3 基线与合并后的对照（修复完成后）

| | 基线 `b805e76` | 合并后（修复后） |
|---|---|---|
| 测试总数 | 901 | 921 |
| 测试套件数 | 115 | 116 |
| 失败用例 | 27 | 27 |
| `[vk-ERROR]` 总数 | **24** | **24** |

签名分组逐条相同：

| 签名 | 基线 | 合并后 |
|---|---|---|
| `vkCreateGraphicsPipelines()` \| var=`pbrSceneFSuIrradiance` | 11 | 11 |
| `vkCreateGraphicsPipelines()` \| var=`l3SceneVSpc` | 7 | 7 |
| `vkQueueSubmit()` | 2 | 2 |
| `vkUpdateDescriptorSets()` | 2 | 2 |
| `vkEndCommandBuffer()` | 1 | 1 |
| `vkDestroyBuffer()` | 1 | 1 |

门控对两份日志的结论也一致：

```
python tools\check_no_vk_error.py --input .probe-t40\base-stderr.log   → 失败 —— 24 次 [vk-ERROR]
python tools\check_no_vk_error.py --input .probe-t40\post2-stderr.log  → 失败 —— 24 次 [vk-ERROR]
```

失败用例集合按测试名对比：**新增红 0 条，修复红 0 条**（两边各 27 条，逐名相同）。

### 2.4 24 vs 29 的差值：已钉死

**首次全量运行（修复前）得到 29 条，比基线多 5 条。** 增量完全来自一个**新增的签名类别**：

```
SIG 4  vkDestroyDevice(): VkDevice ... has 3 leaked objects
       VkImageView / VkRenderPass / VkFramebuffer
SIG 1  vkEndCommandBuffer(): ... objects bound to the command buffer were invalidated
```

这两个类别在基线日志里**一条都没有**（`vkDestroyDevice` 在基线 stderr 中的出现次数为 0）。所以 29 - 24 = 5 不是测量噪声，是合并引入的真实问题。

定位方法（可复现）：基线 stderr 里 `[pipeline]` 行共 142 条，合并后也是 142 条——这个地标在两份日志里可以对齐。按"每条 ERROR 之前出现过多少条 `[pipeline]`"打索引后发现，5 条增量全部落在 `pipeline_idx ∈ (35, 44]` 这段，而**基线在同一段里一条 ERROR 都没有**。该段正好是合并新增的 `RenderGraphExecution.*` 与 `Ibl.*` 共 20 条用例所在处。

逐条 `--gtest_filter` 单跑定位（每次独立进程，计数精确）：

| 测试 | 修复前 ERROR | 类别 |
|---|---|---|
| `RenderGraphExecution.RecordingOrderFollowsDependencies` | 1 | `vkDestroyDevice` 泄漏 3 个对象 |
| `RenderGraphExecution.RecordingOrderDropsCulledPasses` | 2 | `vkEndCommandBuffer` 失效 + `vkDestroyDevice` 泄漏 |
| `RenderGraphExecution.RecordRejectsBadListState` | 1 | `vkDestroyDevice` 泄漏 |
| `RenderGraphExecution.RecordPassDetectsMismatchedClose` | 1 | `vkDestroyDevice` 泄漏 |

合计 5。

### 2.5 这 5 条的根因（不是测试写错，是 L1 后端缺陷）

第一轮我以为是"测试没收拾干净"，先给测试补了 `submit_and_wait()`。**结果泄漏仍在**——补测试收尾只消掉了 `vkEndCommandBuffer` 那 1 条，`vkDestroyDevice` 的 4 条一条没少。这一点必须写清楚，因为按第一轮的判断收工就会漏掉真缺陷。

用一个最小探针把范围切开：只有一个 pass 的 `begin_pass` / `end_pass` + `submit_and_wait` 时**零泄漏**；同一夹具录**两个** pass 就漏。根因在 `MagicBlocks/src/backend/vulkan/vulkan_command.cpp`：

- `vk_render_pass_` / `vk_framebuffer_` / `vk_color_view_` / `vk_depth_view_` 是**一组单成员**。
- `begin_pass` 每次开真实 pass 都无条件覆盖它们（L685-706 附近建完后直接赋给这四个成员）。
- 而清理只在 `destroy_vk_command_buffer()` 里做，它只销毁"**当前**这一组"。

于是"一条命令列表里录第 2 个 pass"就把第 1 个 pass 的三个对象**就地遗忘**，设备销毁时校验层报 VUID-vkDestroyDevice-device-05137。

**为什么长期没被发现**：单 pass 的用例完全干净（最后一组正好被正常清理），只有"一张图里录多个 pass"才每换一次目标漏 3 个。RenderGraph 接入（`record()` 按计划逐个 `record_pass(begin/end)`）是**第一个在一条列表上录多个 pass 的调用方**，所以这个既有缺陷到本次合并才暴露。

修法（`vulkan_command.h` / `vulkan_command.cpp`，+122 行）：

1. 新增 `PassTargets` 结构与 `std::vector<PassTargets> retired_pass_targets_` 队列。
2. 新增 `retire_pending_pass_targets()`：在 `begin_pass` 覆盖那四个成员**之前**，把当前这组（非空时）挪进队列并置 `pass_targets_pending_cleanup_ = true`。**只挪不销毁**——这些对象仍被已录进 `vk_cmd_` 的 `vkCmdBeginRenderPass`/`vkCmdEndRenderPass` 引用，Vulkan 要求它们活到命令缓冲执行完成。
3. `release_pass_targets()` 在销毁当前组之后，按"framebuffer → 附件视图 → render pass"的反序销毁队列里所有组并清空。
4. `~VulkanCommandList()` 增加 `release_pass_targets()` 调用。**这一行是必须的**：析构链上只调 `destroy_vk_command_buffer()` 时，已 retire 的组永远无人释放——我第一版就是这样，结果 RenderGraphExecution 里 6 个用例直接 0xC0000374 堆损坏崩溃。
5. 软件态分支（`has_ctx_ == false`）也清一次队列，防止"在有设备的列表上 retire、之后复用成软件态"留下悬空句柄。

测试侧的改动保留（`magicblocks_l2_test.cpp`，+31 行）：`GraphFixture::finish()` 调 `submit_and_wait()` 把列表关进可提交态，并在 4 个用 probe 的用例末尾显式调用。它解决的是 `vkEndCommandBuffer` 那 1 条（列表还开着就把目标销毁了），与上面的后端缺陷是两件事。

### 2.6 24 条的归属表

全部 24 条在**测试通过**的情况下产生。逐条单跑归属（`--gtest_filter` 独立进程计数）：

| # | 测试 | 条数 | 类别 / VUID | 通过？ |
|---|---|---|---|---|
| 1 | `Command.RejectsInvalidRecordingOrder` | 2 | `vkQueueSubmit` + `vkEndCommandBuffer` | 是 |
| 2 | `DescriptorSlots.UnflushedTextureDrawRaisesLayoutError` | 1 | `vkQueueSubmit` | 是 |
| 3 | `DescriptorSlots.WrongDescriptorTypeIsObservable` | 2 | `vkUpdateDescriptorSets` ×2 | 是 |
| 4 | `L1ShaderProgramDevice.PbrProgramBuildsDescriptorRingMatchingInFlight` | 1 | `pbrSceneFSuIrradiance` | 是 |
| 5 | `L1ShaderProgramDevice.RingSlotsTrackDeviceInFlightTwo` | 1 | `pbrSceneFSuIrradiance` | 是 |
| 6 | `L1ShaderProgramDevice.StaticDescriptorRingIsNeverWritable` | 1 | `pbrSceneFSuIrradiance` | 是 |
| 7 | `L1ShaderProgramDevice.QueryReportsShapeTruthfully` | 1 | `l3SceneVSpc` | 是 |
| 8 | `L1ShaderProgramDevice.MsaaProgramFollowsRealSampleCount` | 2 | `l3SceneVSpc` ×2 | 是 |
| 9 | `L1ShaderProgramDevice.CheckTargetRejectsDepthMismatch` | 1 | `l3SceneVSpc` | 是 |
| 10 | `L1ShaderProgramDevice.CheckTargetRejectsFormatAndSampleMismatch` | 1 | `l3SceneVSpc` | 是 |
| 11 | `L1ShaderProgramDevice.CreationDoesNotAdvanceFrameRingOrWaitSlots` | 2 | `pbrSceneFSuIrradiance` + `l3SceneVSpc` | 是 |
| 12 | `L1ShaderProgramDevice.RepeatedCreationKeepsShapeStable` | 2 | `pbrSceneFSuIrradiance` ×2 | 是 |
| 13 | `L1ShaderProgramDevice.NoDescriptorProgramReportsZeroSets` | 1 | `l3SceneVSpc` | 是 |
| 14 | `L1ShaderProgramDevice.PbrProgramRaisesZeroLayout07991_FIXME_ORDINAL_PREEXISTING` | 1 | `pbrSceneFSuIrradiance` | **否（故意红）** |
| 15 | `L1ShaderProgramDevice.PbrProgramWithCountOneRaisesLayout07991` | 2 | `pbrSceneFSuIrradiance` ×2 | 是 |
| 16 | `L1ShaderProgramDevice.ExpandedArrayShapeReproducesLayout07991` | 2 | `pbrSceneFSuIrradiance` ×2 | 是 |
| 17 | `Sky.RendersIntoDepthAttachedPass` | 1 | `vkDestroyBuffer` | 是 |
| | **合计** | **24** | | |

### 2.7 故意负向对照 vs 真实缺陷

**故意负向对照（ERROR 是设计产物，不该被"修好"）—— 共 4 条：**

- `PbrProgramWithCountOneRaisesLayout07991`（2 条）。代码 L1288-1316：从正确形态出发，把 `s.set==0 && s.binding==1` 的 `count` **故意改回 1**（退回"数组被当成标量"），然后断言 `EXPECT_GT(d->validation_error_count(), before)`。2 条正是它要找的证据——若为 0，说明 07991 判据在本环境探测不到，与之配对的那条断言就没意义。注释原话："本用例的意义就是证明那条断言真的会红。"
- `ExpandedArrayShapeReproducesLayout07991`（2 条）。代码 L1328 起：手工造出"修复前"的展开模型（binding 1..5 各一条 count=1），**期望**校验层报错。用途有二：证明展开模型确实是 07991 的成因；证明本环境验证层能看见这条 VUID。

**既有真实缺陷（不是本次合并引入，但确实是缺陷）—— 20 条：**

- 11 条 `pbrSceneFSuIrradiance`：`Set 0, Binding 0` 上 FS 的 `COMBINED_IMAGE_SAMPLER` 与 VS 的 `pbrSceneVSpc`（UNIFORM_BUFFER）撞号，`reflected_pipeline_slots` 折成 layout 视图时按 kind 优先把该 binding 定成 UNIFORM_BUFFER，于是 `VkDescriptorSetLayoutBinding::descriptorType` 与 SPIR-V 里 FS 的期望类型不符。这是判定 1 所述"单 layout 视图模型"的已知限制。
  其中 1 条来自 `PbrProgramRaisesZeroLayout07991_FIXME_ORDINAL_PREEXISTING`——该用例**故意保持红**，作为缺陷的可执行记录（L1235-1242 注释："修好那天它会自动变绿"）。
- 7 条 `l3SceneVSpc`：`Set 0, Binding 0` 的变量未在 `pSetLayouts[0]` 里声明（VUID-07988）。与 `pbrSceneVSpc` 同源：VS 的 UBO 没进那条管线的 descriptor set layout。
- `Command.RejectsInvalidRecordingOrder`（2）+ `DescriptorSlots.UnflushedTextureDrawRaisesLayoutError`（1）+ `Sky.RendersIntoDepthAttachedPass`（1）：录制/提交生命周期类（未录制命令缓冲提交、End 失效、buffer 仍在描述符集里就被销毁）。
- `DescriptorSlots.WrongDescriptorTypeIsObservable`（2）：故意用错描述符类型的观测用例，与 `WrongDescriptorTypeIsObservable` 的名字一致——ERROR 是它观测的对象。

**结论：合并前后都是 24 条，签名分布逐条相同；本次合并对 `[vk-ERROR]` 集合的净影响为 0。**

说明一处无法给出更细归属的部分：`DescriptorSlots.WrongDescriptorTypeIsObservable` 与 `PbrProgramWithCountOneRaisesLayout07991`、`ExpandedArrayShapeReproducesLayout07991` 三条用例的**意图本身就是"制造 ERROR 并断言它出现"**，属于上面第二类的"观测用例"，与第一类"配对负向对照"的差别只在于它们同时是正向断言（用例通过）。二者都不应在修缺陷时被清理。

---

## 三、全量构建 / 全量测试 / 门控

### 3.1 全量构建

`#deps 0`（Ninja 依赖扫描关闭）下改头文件必须 `ninja -t clean` + 全量重编，否则陈旧 `.obj` 会产生假绿。本次改了 `vulkan_command.h`，所以走了全量：

```
ninja -C build-t1merge -t clean     → Cleaning... 154 files.  CLEAN_EXIT=0
cmake --build build-t1merge --target magicblocks_test → [134/134] Linking CXX executable magicblocks_test.exe
BUILD_EXIT=0
```

### 3.2 全量测试

```
magicblocks_test.exe --gtest_color=no
[==========] 921 tests from 116 test suites ran. (… ms total)
[  FAILED  ] 27 tests
```

- `--gtest_list_tests` 计数 = **921**，与运行汇总的 921 一致。
- 失败用例 27 条，与基线**逐名相同**（新增红 0，修复红 0）。
- 其中包含题目要求保持红的：`ui_Offscreen.MatchesGolden`、`L2Golden.MatchesL2Baseline`、`MsaaPixel.*`、`SteadyState.*`、`StackGolden.*`、`StackEndToEnd.*` 等。`magicblocks_blocks_sim_deterministic` 不在本测试二进制的过滤器内（它由独立的 sim 用例跑，仍保持红）。

### 3.3 门控

在仓库根 `E:\workspace\myspace\Mine\tools\` 下执行（**不在** `MagicBlocks/` 里跑——从 `MagicBlocks/` 内跑 `check_l3_*.py` 会扫到 0 个文件却照样 exit 0，是假绿）。

| 门 | exit | 结论 |
|---|---|---|
| `check_evidence_area.py` | 0 | 通过（末行提示那条是"跳过"，见下） |
| `check_l3_command_parity.py` | 0 | G8 通过，扫描 42 文件 |
| `check_l3_no_alloc_in_hotpath.py` | 0 | G6 通过，扫描 42 文件 |
| `check_l3_no_gameplay_names.py` | 0 | G7 通过，扫描 42 文件 |
| `check_layer_purity.py` | 0 | G3 通过，backend 外 210 / 内 49 |
| `check_no_geometry_shader.py` | 0 | G1 通过，扫描 287 文件 |
| `check_no_raw_alloc.py` | 0 | G4 通过，扫描 257 文件 |
| `check_offscreen_first.py` | 0 | R1 通过 |
| `check_scene_no_clock.py` | 0 | L2 时钟门控通过，14 文件 / 4924 行 |
| `check_test_registry.py` | 0 | **45 条（基线 45 条）**，无消失/幽灵/注水/过期/缩水 |
| `check_ui_no_readback.py` | 0 | UIG1 通过，12 UI 文件 / 豁免 3 |
| `check_ui_single_submit.py` | 0 | UIG2 通过，61 UI 文件 |

12 道门全部 exit=0。`check_test_registry.py` 报 **45 条，基线 45 条**，与 `tools/test_registry_baseline.json` 的 44→45 一致。

**不在 12 道门内、但需要如实说明的两项：**

- `check_deps_tests.py` → exit=1：`用例文件数 14 != 预期 13`。核实结果：`tools/tests` 下 `test_*.py` 在 HEAD、磁盘、基线 worktree 三处**都是 14 个**，是脚本里硬编码的期望值（13）落后于实际，**与本次合并无关**，属于既有红。
- `check_png_deterministic.py` → 不接受 `--root`，需要 `--cli/--sub/--outdir` 三个参数，不属于本任务的 12 道门；本次未改变任何出图路径的像素逻辑，未跑。

`check_no_vk_error.py` 对修复后的日志报 `失败 —— 24 次`，与基线**同数同分布**，已在第二节说明。

---

## 四、遗留与如实声明

1. **`trim_to_binding` 同号绑定检查未做**。契约列为"合并时补上"，实际检查 `git grep trim_to_binding` 只命中一处注释，函数不存在。未实现，不记为已做。
2. **判定 3 的表述需要更正**（已与队长对齐）：缺陷不是"模块名写错"，而是"布局键与字节码指向了不同 shader"。
3. **24 条 `[vk-ERROR]` 属既有缺陷**，本次未修（超出合并收尾范围）。其中 4 条是故意负向对照，20 条是 `pbrSceneVSpc` / `l3SceneVSpc` 的 descriptor set layout 模型限制与若干生命周期问题。这些是后续单独一轮的输入。
4. **`vkDestroyDevice` 泄漏缺陷是本轮新发现的既有 L1 缺陷**，由 RenderGraph 接入首次触发。已修，修复后新增 5 条全部归零，且 RenderGraphExecution 15/15 通过。
5. 本轮未触碰 golden / 参考数据，未弱化任何断言，未删除任何检查，未使用 `-X ours/theirs`，未使用 `--no-verify`。
