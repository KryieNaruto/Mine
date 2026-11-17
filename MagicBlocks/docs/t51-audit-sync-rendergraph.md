# t51 审计：waitIdle 是否真的清除干净 + fence/semaphore/屏障/subpass 与渲染图联动

> 审计任务：t50（kind=work）。执行者 e2e-verifier。**只读 + 运行**，未改任何实现。
> 仓库：`E:\workspace\myspace\Mine\MagicBlocks`，分支 `refactor/baseline-20261114-201737`，
> HEAD `ae78a0fac97dbcad17517e510891f03f3f7ff110`。
> 工作树非干净：`src/backend/vulkan/vulkan_texture.cpp`、`vulkan_texture.h`、
> `tests/magicblocks_l1_test.cpp` 有未提交改动（属其他会话在途）。**本报告所有结论
> 均以「HEAD + 当前工作树」为准**，并额外做了一次 clean-HEAD 对照（见 §4.3）。

---

## 0. 先回答用户的两个问题

### 问 1：现在还有没有 waitIdle？在哪？为什么留着？

**代码里只剩 2 处 `vkDeviceWaitIdle`，都不是渲染路径，都在销毁路径上，R1 明确豁免。**

| # | 位置 | 内容 | 归类 |
|---|------|------|------|
| 1 | `src/backend/vulkan/vulkan_render_device.cpp:145` | `if (ctx_.device) vkDeviceWaitIdle(ctx_.device);`（`~VulkanRenderDevice`） | ✅ 允许（销毁） |
| 2 | `src/backend/vulkan/vulkan_swapchain.cpp:107` | `vkDeviceWaitIdle(ctx_.device);`（swapchain 销毁） | ✅ 允许（销毁） |

`vkQueueWaitIdle`：**代码调用点 0 处**。全仓 20 余处 `vkQueueWaitIdle` / `vkDeviceWaitIdle`
字样**全部是注释**，且都是在描述「改造前是什么样」，不是可执行代码。

留着的理由（原文在 `vulkan_render_device.cpp:136` / `vulkan_swapchain.cpp:91` 的
「白名单第 1/2 处」注释里）：对象本身要 `vkDestroy*`，销毁前必须确认没有任何 GPU 工作
还在引用这些句柄；这是 Vulkan 生存期规则的硬要求，R1 的豁免项就是这个。

**同时注意一个容易误判的点**：公开 API `IRenderDevice::wait_idle()` **名字还在**，但
实现已经**不是** `vkDeviceWaitIdle`：

```cpp
// src/backend/vulkan/vulkan_render_device.cpp:601
Status VulkanRenderDevice::wait_idle() {
  if (!ctx_.device) return Status::Ok_();
  // 【改动】原先直接 vkDeviceWaitIdle —— 渲染路径上每调一次就把 CPU/GPU 重叠清零。
  Status s = wait_device_frames_idle(ctx_);
  return s;
}
```

`wait_device_frames_idle` → `VulkanSyncCore::drain()`，等的是**我们自己的 N 个槽位
fence**，而不是 device/queue 级全停。而且它在找不到同步核心时**明确报错、绝不回落**
`vkDeviceWaitIdle`（`vulkan_sync_core.cpp:475-477`）。生产路径上（`src/`、`android/`）
**没有任何地方调用 `wait_idle()`**，只有 tests 在用（`magicblocks_test.cpp`、
`magicblocks_l1_shader_program_test.cpp`）。所以它是一个**残留的接口名**，不是残留的
同步方式。

**结论：waitIdle 已经清干净了。** 若要把「名字」也清掉，那是一条独立的 API 收敛工作
（把 `wait_idle()` 改名成 `drain_frames()` 之类），不影响 R1 的合规判定。

### 问 2：同步模型是否达到用户要求（fence / semaphore / 屏障 / subpass + 与渲染图联动）？

**四条里三条已经落地且能在真机上跑出证据，第四条（与渲染图联动）实质未实现。**

| 要求 | 状态 | 一句话 |
|------|------|--------|
| fence | **已实现** | 每帧每槽一颗 fence，`begin_frame` 只等本槽；延迟销毁栈靠它回收 |
| semaphore | **已实现** | 每槽 `image_available` / `render_finished` 分开，acquire→submit→present 全链配对 |
| 屏障（barrier） | **已实现** | 布局转换 + 写→读可见性，10 处 `vkCmdPipelineBarrier` 全部走它 |
| subpass | **部分** | `VkSubpassDependency` 填了（每条 pass 2 条），但**全仓 subpassCount 恒为 1**，没有真正的多 subpass 合并 |
| **与渲染图联动** | **未实现** | `RenderGraph` 只算**顺序**（依赖拓扑序）和裁剪，**不产生任何 barrier / subpass dependency / 槽位等待**。同步完全是 L0/L1 按「一次 begin_pass/end_pass」隐式给的。**这是差得最远的一条。** |

差哪几条、怎么补，见 §5「差距清单」。

---

## 1. Phase 1 —— 阻塞式同步点穷尽枚举

### 1.1 枚举口径

不只 grep `waitidle`，按「等价阻塞形态」逐个查：

`vkDeviceWaitIdle`、`vkQueueWaitIdle`、`vkWaitForFences`、`vkGetFenceStatus` + 忙等、
`vkQueueSubmit` 传 `VK_NULL_HANDLE` fence、接口层包装（`wait_idle` / `flush` / `finish` /
`synchronize` / `WaitIdle` / `wait_for_gpu` / `drain`）、渲染路径上的
`std::this_thread::sleep_*`。

### 1.2 命中表

| # | 位置 | 内容 | 归类 |
|---|------|------|------|
| 1 | `vulkan_render_device.cpp:145` | `vkDeviceWaitIdle` (设备析构) | ✅ 销毁豁免 |
| 2 | `vulkan_swapchain.cpp:107` | `vkDeviceWaitIdle` (交换链销毁) | ✅ 销毁豁免 |
| 3 | `vulkan_sync_core.cpp:241` | `vkWaitForFences(1, &slot.in_flight, ...)` `begin_frame` **只等本槽**，有界 1s | ✅ 设计核心 |
| 4 | `vulkan_sync_core.cpp:292` | `vkWaitForFences(N, all_slot_fences)` `drain()`：只由「析构 / 交换链重建 / 公开 wait_idle / 读回」调用 | ✅ 销毁+边界 |
| 5 | `vulkan_sync_core.cpp:330` | `vkWaitForFences(1, &slot[i])` `wait_slot_fence`，有界，供写描述符前的探活 | ✅ 定向 |
| 6 | `vulkan_sync_core.cpp:419` | `vkWaitForFences(1, &临时fence)` `submit_and_wait_directed` 无核心分支 | ✅ 定向（一次性提交） |
| 7 | `vulkan_sync_core.cpp:180` | `vkWaitForFences(1, &aux_fence_)` `submit_aux_and_wait`，有界 | ✅ 定向（UI/读回通道） |
| 8 | `vulkan_sync_core.cpp:450` | `vkWaitForFences(1, &last_submitted)` `wait_latest_frame`，有界 | ✅ 定向（读回前） |
| 9 | `vulkan_pipeline.cpp:856` | `vkGetFenceStatus(ctx_.device, s.in_flight)` **非阻塞**探活 | ✅ 非阻塞 |
| 10 | `vulkan_device_frame.cpp:874` | `vkResetFences(1, &slot.in_flight)` 提交前复位 | ✅ 非阻塞 |
| 11 | `vulkan_sync_core.cpp:276` | `vkResetFences(1, &submitted)` `end_frame` | ✅ 非阻塞 |
| 12 | `vulkan_command.cpp:1491` | `vkWaitForFences(..., UINT64_MAX)` `ICommandList::submit_and_wait` | ⚠️ 见 1.3 |
| 13 | `vulkan_resource_common.h:105` | `vkWaitForFences(..., UINT64_MAX)` `submit_once_sync` | ⚠️ 见 1.3 |
| 14 | `render_graph_impl.cpp` / `render_graph.h` | **无任何阻塞调用**（全文 grep 结果见 §3） | ✅ |

`std::this_thread::sleep*` / `usleep` / `nanosleep` / `sleep_for`：**`src/` 下 0 处命中**。

### 1.3 两处 `UINT64_MAX` 的定性

不是 waitIdle，但**是无界等待**，跟 R1「把 GPU 卡死变成进程永久挂死」的顾虑直接相关。

**#13 `submit_once_sync`（`vulkan_resource_common.h:72-112`）**——上传/读回一次的辅助提交：
调用点 6 处（`vulkan_buffer.cpp:415` 页上传、`vulkan_cubemap.cpp:354`、
`vulkan_texture.cpp:559` `submit_pending`、`:775` `readback` 等）。都在**资源建立/读回**
这种「CPU 必须要结果」的同步点上，不在每帧主循环里。语义上是对的（只等自己这一次提交，
不碰队列全局），但**超时值写成 `UINT64_MAX`**，与同文件里 `submit_and_wait_directed`
的 1s 有界做法不一致。

**#12 `ICommandList::submit_and_wait`（`vulkan_command.cpp:1444-1516`）**——
`src/` 生产代码里**没有调用者**；唯一调用点是 `src/l2_cli/main.cpp:539`（CLI 出图工具）
和 `tests/`。接口注释（`include/magicblocks/resources/command.h:247`）自己也写明这是
「离屏 CI 路径要确定性的完成语义」。所以它不在**设备/上屏**渲染路径上，但 CLI 也是
真实使用路径。

**定性：两处都算 ⚠️「可疑但不违规」——不是 waitIdle，不在上屏每帧路径上，但无界等待
应当统一改成有界（1s），与 `submit_and_wait_directed` 对齐。**

### 1.4 违规总数

**❌ 违规 = 0**（渲染路径上没有任何 device/queue 级全停，也没有任何「等价 waitIdle」）。
✅ 允许（销毁）= 2。⚠️ 可疑（无界超时）= 2。渲染路径上的忙等 / sleep = 0。

---

## 2. Phase 2 —— fence / semaphore / barrier / subpass 逐项

### 2.1 fence —— **已实现**

帧环 `vulkan_sync_core.h:1-40` 的设计说明 + `vulkan_sync_core.cpp:98-142` 的实现：

```cpp
// vulkan_sync_core.cpp:122
VkResult r = vkCreateFence(device_, &fci, nullptr, &s.in_flight);
```
每槽一颗 fence，槽数 = `in_flight_frames`（`vulkan_render_device.cpp:191-194` 拒绝
`∉{2,3}`，`:436` 传给 `sync_core_->init`）。

**「每帧等都 fence」是不是把 waitIdle 改了个名？——不是。** 关键在
`vulkan_sync_core.cpp:239-244`：

```cpp
// 【多帧并行的关键点】只等**本槽**的 fence。其余 N-1 个槽可能还在 GPU 上跑,
// 这正是与"每帧 vkDeviceWaitIdle"的本质区别:CPU 与 GPU 的重叠发生了。
const VkResult r = vkWaitForFences(device_, 1, &s.in_flight, VK_TRUE, timeout_ns);
```

第 f 帧等的是**第 f-N 帧**的 fence（槽位 `i = frame % N` 回卷）。也就是说等待的是
N 帧之前的旧提交，而不是刚提交的这一次。

fence 何时复位：提交**前**复位（`vulkan_device_frame.cpp:874` 与
`vulkan_sync_core.cpp:276`），复位后立刻交给 `vkQueueSubmit`。
`end_frame(VK_NULL_HANDLE)` 只是推进帧号，不再复位。

**运行时证据**：真机 `depth=on / msaa=4x / 2160x1440` 下稳态 `fps=49.6 ms_avg=19.4`
（§4.2 的 MB_PERF 日志），且 `ms_max` 只有 17~25ms、没有 1s 量级的长尾 ——
如果是「每帧等刚提交的这次」，CPU 必然被 GPU 完全卡住、`fps` 会等于 GPU 帧时间且
CPU 占用率会掉到接近 0。实测 CPU 占用率 37~55%，说明 CPU 与 GPU 确实在重叠。

### 2.2 semaphore —— **已实现**

每槽两颗，且**分开放**（`vulkan_sync_core.cpp:113-116`）：

```cpp
VkResult r = vkCreateSemaphore(device_, &sci, nullptr, &s.image_available);
r = vkCreateSemaphore(device_, &sci, nullptr, &s.render_finished);
```

数量与槽位数一一对应（`FrameSlot` 结构里挂着，见 `vulkan_sync_core.h:114-115`）。

配对链：

| 阶段 | 调用点 | 语义量 |
|------|--------|--------|
| acquire | `vulkan_swapchain.cpp:594` `vkAcquireNextImageKHR(..., acquire_sem, ...)`，`acquire_sem = core->slot(frame_slot_).image_available`（`:562`） | signal `image_available` |
| submit wait | `vulkan_device_frame.cpp:854-858` `si.pWaitSemaphores = &slot.image_available` | wait `image_available` |
| submit signal | `vulkan_device_frame.cpp:867-870` `si.pSignalSemaphores = &slot.render_finished` | signal `render_finished` |
| present | `vulkan_swapchain.cpp:677-683` `pi.pWaitSemaphores = &s.render_finished` | wait `render_finished` |

**`VUID-vkQueueSubmit-pSignalSemaphores-00067` 复用风险：已经处理了，且有注释为证。**
`vulkan_device_frame.cpp:859-866` 明确写了：`render_finished` 的唯一消费者是 present，
离屏路径没有 present ⇒ 离屏提交 **signal 和 wait 都不挂信号量**（只靠 `in_flight` fence）。
同理 `image_available` 只在交换链路径上挂（`:849` `wait_for_acquire`，对应
`VUID-vkQueueSubmit-pWaitSemaphores-03238`，实测修过）。全量测试跑下来
`VUID-vkQueueSubmit-pSignalSemaphores-00067` **命中 0 次**（§4.4）。

`vkCreateSwapchainKHR` 用 `minImageCount`/`imageCount` 与信号量数量无直接耦合；每槽独立
信号量 + N 帧环，避免了「同槽复用未消费信号量」这条经典坑。

### 2.3 屏障（`vkCmdPipelineBarrier`）—— **已实现**

10 处调用，按用途分：

| 位置 | 用途 | srcAccess → dstAccess |
|------|------|----------------------|
| `vulkan_buffer.cpp:433` | 结果页 flush | `TRANSFER_WRITE` → `HOST_READ` |
| `vulkan_cubemap.cpp:374` | 上传前布局 | `UNDEFINED` → `TRANSFER_DST` |
| `vulkan_cubemap.cpp:430` | 上传后转可读 | `TRANSFER_WRITE` → `SHADER_READ` |
| `vulkan_target.cpp:311` | 目标进 color attachment | → `COLOR_ATTACHMENT_OUTPUT` |
| `vulkan_target.cpp:338` | 目标回转（读回前） | `COLOR_ATTACHMENT_WRITE` → `TRANSFER_READ` |
| `vulkan_texture.cpp:582` | 纹理上传 | `TOP_OF_PIPE` → `TRANSFER` |
| `vulkan_texture.cpp:643` | 上传后转 `SHADER_READ_ONLY` | `TRANSFER_WRITE` → `SHADER_READ` |
| `vulkan_texture.cpp:802` | 读回前转 `TRANSFER_SRC` | `FRAGMENT_SHADER` → `TRANSFER` |
| `vulkan_texture.cpp:847` | 读回后还原 | `TRANSFER` → `SHADER_READ` |
| `vulkan_ui_overlay.cpp:1021/1045/1055` | UI overlay 生成/附件/resolve 三条 | 见文件 |

典型的布局转换点：`UNDEFINED` → `COLOR_ATTACHMENT_OPTIMAL` 在
`vulkan_pipeline.cpp:1658` 一节有专门说明（交换链图与离屏图终态不同：交换链必须回到
`PRESENT_SRC_KHR`，否则 `vkQueuePresentKHR` 报 E-01430）；`vulkan_pass.h:42` 同口径。

缓冲写→读的 availability/visibility 在 `vulkan_buffer.cpp:423-435`：
`VkBufferMemoryBarrier` + `VK_PIPELINE_STAGE_TRANSFER_BIT` 起、`HOST_BIT` 止。

### 2.4 subpass —— **部分实现**

`VkSubpassDependency` **确实填了**，每条 pass 两条（入口 EXTERNAL→0，出口 0→EXTERNAL）：

- `vulkan_pass.cpp:125-162`（`create_pass` 的 PassCache 路径）
- `vulkan_pipeline.cpp:1732-1770`（管线自带 render pass）

两条必须**逐条对齐**，否则 render pass 兼容性会把 `vkCmdDraw` 判成不兼容
（`vulkan_pipeline.cpp:1726-1731` 记录了实测报错原文
`dependencyCount is incompatible ... (2 != 1)`，对应 `VUID-vkCmdDraw-renderPass-02684`）。

**但是 `subpassCount` 全仓恒为 1**：

```
src/backend/vulkan/vulkan_command.cpp:711   rpci.subpassCount = 1;
src/backend/vulkan/vulkan_draw.cpp:217      rpci.subpassCount = 1;
src/backend/vulkan/vulkan_pass.cpp:159      ci.subpassCount = 1;
src/backend/vulkan/vulkan_pipeline.cpp:1767 rpci.subpassCount = 1;
src/backend/vulkan/vulkan_ui_overlay.cpp:487 rpci.subpassCount = 1;
```

也就是说：**subpass dependency 被当成「render pass 内外的执行/可见性声明」在用，
但并没有把「多个 pass 合并成一个多 subpass 的 render pass」**。用户要的
「用 subpass 做同步」只做到了后半（依赖声明），没做到前半（合并，从而省掉 pass
之间的 tile 回写/重读）。这是 §5 差距清单里的一条。

### 2.5 R3 交叉验证：MSAA 带上屏 / 离屏不带深度

- 上屏管线 samples：`EngineSurfaceView.kt` `const val DEFAULT_MSAA_SAMPLES = 4`，
  经 JNI `jni_bridge.cpp:143` → `SceneRenderer::set_msaa_samples` →
  `scene_renderer.cpp:1314` `shape.samples = effective_msaa_samples_`。
  **真机日志实证**：`MSAA 请求 4x → 实际 4x（支持: [1, 4, 8]）`，且
  `[swapchain] 深度图 5 张 @2160x1440 samples=4`（§4.2）。
- 离屏目标 `with_depth=false`：`RecordPassPlan::render_pass_desc()`
  （`src/scene/render_graph_impl.cpp`，函数体见 §3）**无条件** `desc.clear_depth = false;`
  并在注释里点明 `TargetDesc::with_depth` 默认是 true 的陷阱。
- `VUID-vkCmdDraw-renderPass-02684` 全量测试命中 **0 次**（§4.4 grep 计数）。

---

## 3. Phase 3 —— 与渲染图联动：**未实现**

### 3.1 直接证据：`render_graph_impl.cpp` 里没有任何同步代码

对整个 `src/scene/render_graph_impl.cpp`（927 行）grep
`Barrier|barrier|SubpassDep|subpass|VkSubpass|StageFlags|imageLayout|MemoryBarrier|IFrameSync|wait`，
**命中的全是注释与函数名**，没有一处产生同步原语：

```
14: //      把 B 的 `order_dependency` 真的当成录制序,于是:
19: //        * 提交与呈现**完全不在本层**(R1:没有 execute(),没有 waitidle)。
224: // "不真正驱动执行"的那些(见 DependencyMode)。
296: // --- 3. refCount 反向传播裁剪(照 Filament cull())
384: // 帧序号 → in-flight 槽位。与 IFrameSync::slot_for_frame 同口径
439: enum class DependencyMode ...
444: GraphAnalysis filter_edges(...)
```

`render_graph.h` 连 `Vk*` 类型都不 include（G3 约束），它在
`render_graph.h:41-46` 自己写明了这一层的定位：

> **R1 同步与异步:执行入口是"录制",不是"执行"。**
> 渲染路径上除销毁外禁止任何形式的 waitidle。所以本层**只提供**
> `plan_record()`(纯算顺序)与 `record()`(把 pass 边界录进 ICommandList)。
> 提交与呈现交给既有的异步帧环;本头里**没有**、也**不得加** `execute()`。
> 同一理由:本层不碰 IFrameSync::wait_slot / IRenderDevice::wait_idle。

**这是一个刻意的设计取舍，但代价就是用户要的「同步与渲染图联动」没有做。**

### 3.2 渲染图实际用 DAG 做了什么

1. **录制顺序**：`analyze()` 用二部图 + Kahn 拓扑排序得 `order_dependency`，
   `plan_record()` 直接把它当录制序（`render_graph_impl.cpp:508-514`、`:902-910`）。
   平局按声明下标最小打破 ⇒ 合法图上与声明序逐项相同（`declaration_order_is_topological`）。
2. **裁剪**：refCount 反向传播（照 Filament `DependencyGraph.cpp:104-142`，
   `render_graph_impl.cpp:296`、`:531`），没人读其输出的末端 pass 整条剪掉。
3. **槽位**：`RecordPlan::in_flight_slots` = N，`slot_for_frame()` = `frame_index % N`
   （`render_graph_impl.cpp:384-386`），`validate_execution()` 逐槽位检查目标齐全。
4. **诊断**：`dump_graphviz()`。

**没有做**：自动推导 barrier、自动决定 subpass 合并、自动插入 layout transition、
按 DAG 边决定谁等谁。DAG 的边只影响**顺序**，不影响**同步**。

### 3.3 那实际的同步是谁给的？

同步是 L0/L1 在「每次 `begin_pass` / `end_pass`」这一层**隐式**给的：
`begin_pass` 时按目标形状（samples / has_depth / format）取或建 render pass
（`vulkan_pass.cpp:create_pass`，带 2 条 `VkSubpassDependency`），`vulkan_device_frame.cpp`
在提交时挂信号量 + fence。也就是说 **pass 之间靠「上一条 pass 的 EXTERNAL→0 + 0→EXTERNAL
依赖 + 目标布局转换」串起来，而不是靠渲染图算出的依赖串起来。**

这在**线性 pass 链**上等价、能跑对；一旦出现「两个 pass 无依赖可以并行」「一个 pass 的
输出喂给三个下游」「需要把 A/B 合成多 subpass 省带宽」这类图结构，同步信息就丢了 ——
因为图知道依赖，却没把这个信息传给同步层。

### 3.4 结论

**联动 = 未实现。** 渲染图是「执行顺序 + 裁剪 + 槽位检查」的容器，不是一个
「同步推导器」。要真正做到用户说的「和渲染图联动」，缺的是把 `GraphAnalysis::edges`
和 `ResourceLifetime` 翻译成 `VkImageMemoryBarrier` / `VkSubpassDependency` / 多 subpass
合并决策的那一层 —— 目前**这一层不存在**。

---

## 4. Phase 4 —— 运行时证据

### 4.1 载体声明

| 项 | 值 |
|----|----|
| **载体** | **真机**（不是 AVD） |
| 序列号 | `XCD1205AF826201978` |
| 型号 / SoC | `MDP1221` / `mt6789`，`ro.hardware.vulkan=mali`（Mali GPU） |
| Android | 14（SDK 34） |
| 屏幕 | 2160x1440 @320dpi |
| APK | `MagicBlocks/android/app/build/outputs/apk/debug/app-debug.apk` |
| APK sha256（本地） | `0D670CC280A69EB952CC5FAC7DFED1CCD9C4406A7083F0AAB3E84E01AEC01A71` |
| APK sha256（设备上 base.apk） | `0d670cc280a69eb952cc5fac7dfed1ccd9c4406a7083f0aab3e84e01aec01a71`（一致，确认装的是这一份） |

> ⚠️ **该 APK 是 2026/11/17 19:42 构建的**，早于本轮 HEAD 的部分改动；且设备上装的是
> 本地这份的同一个二进制。**它验证的是「已装 APK 的运行时行为」，不是本轮源码的逐字节
> 产物。** 二者在同步相关代码上是同一套（`vulkan_sync_core.*` 本轮未改），但严格来说
> 真机证据对应的是「已交付构建」，不是「本轮 HEAD 重建的构建」。

### 4.2 真机运行日志（渲染路径）

```
I MagicBlocks: [swapchain] 2160x1440 images=5 preTransform=0x1
I MagicBlocks: [swapchain] 深度图 5 张 @2160x1440 samples=4
I MagicBlocks: attachSurface 2160x1440 -> true
I MagicBlocks: MSAA 请求 4x → 实际 4x（支持: [1, 4, 8]）
I MagicBlocks: 上屏分辨率 2160x1440 × 100% → 2160x1440
I MagicBlocks: 材质预设 16 个
I MagicBlocks: 预设模型 5 个: bunny, cube, panel, sphere, teapot
I MagicBlocks: GPU 指标本机不可得（将显示 n/a）: dumpsys 里没有 GPU HISTOGRAM...

I MB_PERF : window_ms=1003 frames=61 fails=0 fps=60.78 ms_avg=15.87 ms_max=19.9 msaa=4 cpu=38% status=frames=159 ... depth=on
I MB_PERF : window_ms=1015 frames=63 fails=0 fps=62.06 ms_avg=15.63 ms_max=18.0 msaa=4 cpu=37% status=frames=222 ... depth=on
I MB_PERF : window_ms=1008 frames=60 fails=0 fps=59.52 ms_avg=16.29 ms_max=23.6 msaa=4 cpu=41% status=frames=401 ... depth=on
I MB_PERF : window_ms=1015 frames=51 fails=0 fps=50.23 ms_avg=19.12 ms_max=21.5 msaa=4 cpu=50% status=frames=705 ... depth=on
I MB_PERF : window_ms=1008 frames=50 fails=0 fps=49.60 ms_avg=19.40 ms_max=21.4 msaa=4 cpu=50% status=frames=805 ... depth=on
```

**读法**：
- `ms_avg ≈ 19ms` 而 `ms_max` 只有 `21ms` ⇒ **没有 1 秒量级的长尾**。若存在每帧
  `vkDeviceWaitIdle`，`ms_max` 会跟着 GPU 抖动冲到几十~几百 ms，`fails` 也会涨。
- `cpu=50%` 而 `fps≈50` ⇒ **CPU 与 GPU 重叠**。如果是串行（每帧 CPU 等 GPU 跑完），
  渲染线程在等 fence 时睡眠，CPU 占用率应该明显更低、且 fps 严格等于 GPU 帧时间。
- `fails=0`、`surface=ok` 全程无 `acquire 超时` / `present 失败` / 交换链重建 ⇒
  信号量配对链没有死锁、也没有 `VUID-vkQueueSubmit-pSignalSemaphores-00067`。

`GPU 指标本机不可得` 是真机 `dumpsys gfxinfo` 服务缺失导致的，与引擎无关；因此
**无法从设备侧直接读到 GPU 帧时间**，上面「CPU/GPU 重叠」的推断依据是 CPU 占用率 +
`ms_max` 分布，不是 GPU 计数器。**这是真机证据的一个已知缺口。**

### 4.3 画面证据（材质面板参数 → 画面）

**载体同样是上面那台真机。** 步骤：`am force-stop` → `logcat -c` →
`am start -n com.magicblocks.pad/.MainActivity` → 等 16s → `screencap` → `input tap`
材质预设 → 等 2s → `screencap`。

| 截图 | 操作 | 结果 |
|------|------|------|
| `.probe-q4/q4_a0.png` | 冷启动 | 立方体可见，`fps 62 / MSAA 4x / 2160x1440 depth=on`，材质高亮「白漆」 |
| `.probe-q4/q4_a1.png` | tap「光滑塑料」(2100,2330) | 立方体仍在、`fps 62 / 15.6ms`，**但材质高亮没有变，画面内容没有变** |
| `.probe-q4/q4_a2.png` | tap「陶瓷」(1660,2580) | 同上，高亮仍是「白漆」 |

**结论：我没能证明「材质面板参数变化反映到画面」。** 两次 tap 之后
（a）材质按钮的选中态没变，(b) 立方体颜色/高光没变。可能原因有两个：坐标没打中按钮，
或者按钮打中了但材质切换在本构建里没有接通。**这两者我无法区分，所以不下结论。**

另外记录两个**确实观察到**的现象（与本任务无关但影响可信度）：

1. **`input tap` 曾在 5 秒内把整个 App 杀掉**：`am_kill [0,32336,com.magicblocks.pad,905,remove task]`
   + `wm_destroy_activity [... finish-imm:remove-task]`，且 logcat 里**没有** `AndroidRuntime`
   FATAL、没有 tombstone。随后一次 `am_pss` 记录显示进程 **4.9 GB RSS**
   （`am_pss: [32336,30303,...,4909290496,4895526912,...]`）。这是**独立的严重问题**
   （内存暴涨 + 静默退出），建议单独立项，不该混在同步审计里判定。
2. **内置立方体渲染成一整块黄褐色实心方块 + 黑边**（`q4_a0/a1/a2` 一致）。
   与「同步是否正确」无关（同步错会是花屏/撕裂/画面冻结），更像光照/材质/几何问题，
   同样建议独立立项。

第一次尝试时我用 `adb exec-out screencap -p > file` 在 PowerShell 里重定向，
产物是 **UTF-16LE**（首字节 `FF FE`）、不是 PNG —— 这就是历史上「同字节数全零图」的
同一类坑。改用 `System.Diagnostics.Process` + `StandardOutput.BaseStream` 拿二进制后
首字节为 `89 50 4E 47`，后续所有截图都用这个方式。**若有人拿 `> xxx.png` 的截图当证据，
那是不成立的。**

### 4.4 全量测试 + `[vk-ERROR]` 闸门

**构建**（自己的 BuildDir，全量重建）：

```
powershell -NoProfile -ExecutionPolicy Bypass -File MagicBlocks\tools\build.ps1 `
  -BuildDir E:\workspace\myspace\Mine\.probe-q4\build -RefreshTests
→ [153/153] Linking CXX executable magicblocks_test.exe
→ exit 0
```

**注意**：`run_tests.ps1` 不带 `--gtest_filter` 时会在 `SceneRenderer*Pipeline.*` 那组
`std::abort()` 里崩（`code=-1073741819`），所以必须排除：

```
--gtest_filter=-SceneRendererModelPipeline.*:SceneRendererPbrPipeline.*:SceneRendererCubePipeline.*:SceneRendererPipelines.*
```

**结果（HEAD + 工作树）**，连跑 2 次，**两次同样的 15 条红**：

```
[==========] 896 tests from 112 test suites ran. (46013 ms total)   ← 第一次
[==========] 896 tests from 112 test suites ran. (35388 ms total)   ← 第二次
[  PASSED  ] 880 tests.
[  SKIPPED ] 1 test, listed below:
[  SKIPPED ] VertexLayoutGate.EmptyLayoutIsAcceptedWhenReflectionAlsoEmpty
[  FAILED  ] 15 tests, listed below:
[  FAILED  ] Offscreen.MatchesGoldenSingleBaseline
[  FAILED  ] Offscreen.FrameIndexChangesOutput
[  FAILED  ] Command.RecordsAllOps
[  FAILED  ] SyncModel.UiAndSdkChannelsStayIndependent
[  FAILED  ] DescriptorSlots.LegacyPathUnchangedOnDevice
[  FAILED  ] L1ShaderProgramDevice.PbrProgramRaisesZeroLayout07991_FIXME_ORDINAL_PREEXISTING
[  FAILED  ] ui_Offscreen.RendersDeterministicFrame
[  FAILED  ] ui_Offscreen.MatchesGolden
[  FAILED  ] Recorder.RecordsAllElevenCommandTypes
[  FAILED  ] L2Golden.MatchesL2Baseline
[  FAILED  ] SteadyState.InstancedDrawDoesNotAllocateAfterWarmup
[  FAILED  ] SteadyState.InstanceBufferGrowsOnlyWhenCapacityExceeded
[  FAILED  ] MsaaSwapchain.MsaaPagesReleasedOnRebuild
[  FAILED  ] MsaaSwapchain.UnsupportedLevelRejectedAtSwapchain
[  FAILED  ] MsaaPixel.DefaultPath_UiOffscreenRealSizeEdgeAntialiases
```

**`[vk-ERROR]` 计数 = 27，闸门 exit 1（失败）**：

```
python tools\check_no_vk_error.py --input .probe-q4\run_full_stderr.txt
→ 结论: 失败 —— 有 27 条未解释的 [vk-ERROR](共 27 条,其中负面对照 0)
→ exit 1
```

27 条按签名归并：

| 次数 | 签名 | 与本任务的关系 |
|------|------|---------------|
| 11 | `vkCreateGraphicsPipelines pStages[1] ... "pbrSceneFSuIrradiance" VkDescriptorType mismatch` | 无关（描述符类型，L1/L3） |
| 7 | `vkCreateGraphicsPipelines pStages[0] ... "l3SceneVSpc" binding 未在 pSetLayouts 声明` | 无关（描述符布局） |
| 2 | `vkDestroySwapchainKHR: Couldn't find VkSwapchainKHR` | 无关（但见下） |
| 1 | `vkDestroySwapchainKHR: swapchain Invalid VkSwapchainKHR` | 无关（但见下） |
| 1 | `vkQueueSubmit pCommandBuffers[0] ... is unrecorded and contains no commands` | **同步相关**：提交了空命令缓冲 |
| 1 | `vkEndCommandBuffer ... now in an invalid state` | **同步相关**：同一条命令缓冲的连带 |
| 1 | `vkQueueSubmit ... 期望 VkImage 在 SHADER_READ_ONLY_OPTIMAL，实际 UNDEFINED` | **同步相关**：缺一次布局转换 |
| 1 | `vkDestroyBuffer ... in use by VkDescriptorSet ... in use by VkCommandBuffer` | **同步相关**：在飞时销毁（生存期） |
| 1 | `vkUpdateDescriptorSets descriptorType (STORAGE_BUFFER) != pBindings[0] (UNIFORM_BUFFER)` | 无关 |
| 1 | `vkUpdateDescriptorSets pBufferInfo[0].buffer usage 不匹配` | 无关（上一条的连带） |

**与同步直接相关的 4 条**（unrecorded / invalid state / 缺布局转换 / 在飞销毁），
以及**该失败的 `SyncModel.UiAndSdkChannelsStayIndependent`**
（`sdk_lu[0]` 期望 ≥200 实际 0；`ui_is_green` false；即 SDK 通道目标读回全黑、
UI 通道目标也没画出绿色），是本轮同步主题真正需要跟进的红。

**`VUID-vkCmdDraw-renderPass-02684` 命中 0 次**（R3 判据成立）。
**`VUID-vkQueueSubmit-pSignalSemaphores-00067` 命中 0 次**（信号量复用风险未发生）。

### 4.5 clean-HEAD 对照（确认红线不是本会话造成的）

把三处未提交改动 stash 掉后另建 `build-clean` 全量重建、全量跑：

```
git -C MagicBlocks stash push -- src/backend/vulkan/vulkan_texture.cpp src/backend/vulkan/vulkan_texture.h tests/magicblocks_l1_test.cpp
→ build-clean: [153/153] Linking CXX executable magicblocks_test.exe, exit 0
→ 896 tests, PASSED 879, SKIPPED 1, FAILED 16
```

clean HEAD 的 16 条红里，**15 条与工作树完全相同**，唯一多出来的是
`DescriptorSlots.FlushedTextureDrawsWithoutLayoutError` —— 它正是当前工作树里
`vulkan_texture.cpp` 在修的那一块。**这说明：§4.4 的 15 条红是 HEAD 就有的存量问题，
不是「HEAD + 在途改动」引入的新问题。** 之后已 `git stash pop` 完整恢复三处改动，
`git status` 复核仍为那三个文件，无丢失。

---

## 5. 差距清单：离用户要求还差哪几条

按「用户原话的四件套 + 联动」逐条给差距和补法。

| # | 差距 | 现状证据 | 补法 | 严重度 |
|---|------|---------|------|--------|
| **D1** | **同步与渲染图完全没有联动** | `render_graph_impl.cpp` 全域无 barrier/subpass/sync 代码；`render_graph.h:41-46` 明文声明本层不碰同步 | 在 L2 增加一个「同步计划」推导：拿 `GraphAnalysis::edges` + `ResourceLifetime` 推出每对(写者,读者)的 `VkImageMemoryBarrier`，交给 L1 在 pass 边界下发。**必须仍然不在 L2 里等待**（保持 R1） | **高** |
| **D2** | **没有多 subpass 合并** | 全仓 5 处 `subpassCount = 1`，无一例外 | 把「只被本 pass 写、只被相邻 pass 读，且无 CPU 依赖」的 pass 合并成一个多 subpass render pass，用 `VkSubpassDependency` 描述内部依赖。省 tile 回写/重读 | 中 |
| **D3** | 两处无界 `vkWaitForFences(UINT64_MAX)` | `vulkan_command.cpp:1491`、`vulkan_resource_common.h:105` | 统一改成 1s 有界，超时返回 `DeviceLost`（与 `submit_and_wait_directed` 对齐） | 中 |
| **D4** | 接口名 `wait_idle()` 残留 | `render_device.h:99`，实现已改为 drain | 改名（如 `drain_frames()`）或标注 deprecated，避免读代码的人误判 | 低 |
| **D5** | `SyncModel.UiAndSdkChannelsStayIndependent` 红 | SDK 通道读回全黑、UI 通道没画出绿色 | 这是**同步正确性**的直接反例，必须修 | **高** |
| **D6** | 4 条同步相关 `vk-ERROR` | 空命令缓冲提交 / invalid state / 缺布局转换 / 在飞销毁 | 逐条定位修复；修完 `check_no_vk_error.py` 必须 exit 0 | **高** |
| **D7** | 剩余 23 条 `vk-ERROR` 非同步 | 描述符类型/布局 18 条 + 交换链销毁 3 条 + 其他 2 条 | 不属本任务范围，但**闸门不绿就不能放行** | 高（阻塞验收） |
| **D8** | 真机 GPU 帧时间不可得 | `dumpsys gfxinfo` 服务缺失 | 用 `VK_EXT`/`atrace` 或 Mali 的 HW counters 补；或改用 AVD+SwiftShader 做对照 | 低（证据质量） |

**不存在违规项**：❌ 类计数 = 0。waitIdle 这件事上，代码是干净的。

---

## 6. 命令与退出码清单

| # | 命令 | 退出码 | 结论 |
|---|------|--------|------|
| 1 | `git -C MagicBlocks rev-parse HEAD` | 0 | `ae78a0fac97dbcad17517e510891f03f3f7ff110` |
| 2 | `build.ps1 -BuildDir .probe-q4\build -RefreshTests` | 0 | `[153/153] Linking` |
| 3 | `magicblocks_test.exe --gtest_filter=-SceneRenderer*Pipeline...`（全量，第 1 次） | 1 | 896 跑 / 880 绿 / 15 红 / 1 skip |
| 4 | `run_tests.ps1 -BuildDir .probe-q4\build -Filter <同上>`（全量，第 2 次） | 1 | **同样 15 条红**（非偶发） |
| 5 | `python tools\check_no_vk_error.py --input .probe-q4\run_full_stderr.txt` | **1** | **27 条未解释 `[vk-ERROR]`** |
| 6 | `magicblocks_test.exe --gtest_filter=SyncModel.*:FrameSync.*:...:Sync*` | 1 | 19 条跑 / 18 绿 / **1 红**（`SyncModel.UiAndSdkChannelsStayIndependent`） |
| 7 | `git stash push` + `build.ps1 -BuildDir .probe-q4\build-clean` + 全量跑 | 0 / 1 | clean HEAD：**16 红**（含本工作树多出的 1 条）→ 15 红为存量 |
| 8 | `git stash pop` | 0 | 三处改动完整恢复 |
| 9 | `adb -s XCD1205AF826201978 install`（已是同 sha256，未重装） | — | `sha256sum` 与本地一致 |
| 10 | `am start -n com.magicblocks.pad/.MainActivity` | 0 | `topResumedActivity=.../MainActivity` |
| 11 | `logcat -d > .probe-q4\logcat_a.txt` | 0 | MB_PERF 稳态 `fps≈50 / ms_max 21ms / cpu 50%`，`fails=0` |
| 12 | `screencap` → `q4_a0/a1/a2.png` | 0 | 材质 tap 后**画面未变**（负结论） |

产物清单（均在 `E:\workspace\myspace\Mine\.probe-q4\`）：
`run_full_stdout.txt`、`run_full_stderr.txt`、`run_tests2_out.txt`、`run_tests2_err.txt`、
`clean_full_out.txt`、`clean_full_err.txt`、`logcat_a.txt`、`logcat_run1.txt`、
`syncmodel_out.txt`、`syncmodel_err.txt`、`shot_run1b.png`、`q4_a0.png`、`q4_a1.png`、
`q4_a2.png`。

---

## 7. 一句话总结

> **waitIdle 已经清干净了**（只剩 2 处销毁豁免、`vkQueueWaitIdle` 代码 0 处），
> **fence / semaphore / 屏障 三件套真落地且有真机运行证据**，
> **subpass 只做了依赖声明没做合并**，
> 而**用户最在意的「同步与渲染图联动」目前是 0 —— 渲染图只算顺序和裁剪，不产生任何同步**。
> 另外，本轮全量测试与 `[vk-ERROR]` 闸门**都不绿**（15 红 / 27 条未解释 VUID），
> 其中 4 条 VUID + 1 条红用例是同步正确性本身的直接反例。
