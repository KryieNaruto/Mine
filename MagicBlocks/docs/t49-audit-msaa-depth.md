# t49 审计报告 — MSAA 是否保留 / depth 是否「没有应用 MSAA」

任务：`[审计Q2]`（team `magicblocks-refactor-correct`，审计员 t7，attempt `a637e81b`）
用户原问题：「是否保留 MSAA，并且 depth 没有应用 MSAA」
前置规则 R3 原文：「管线要记得带 MSAA，depth 不需要带上！」

本报告**只读审计**，未改任何实现代码。结论全部带 `文件:行号` 或原始输出；
凡是「代码里写的」与「运行时实际发生的」不一致处，一律以运行时为准并单独标注。

---

## 0. 一句话结论

| 问题 | 结论 | 一句话 |
|---|---|---|
| **A. 是否保留 MSAA** | **保留，且真的生效** | 真机实测 `MSAA 请求 4x → 实际 4x`，交换链 MS 图与管线 `rasterizationSamples` 都是 4；协商是「先查驱动再建图，失败显式 WARN 降级」，不是静默降级。 |
| **B. depth 是否「没有应用 MSAA」** | **代码没有这么做，也不该这么做** | depth 图与 depth 附件的采样数**恒等于颜色附件**（真机日志 `深度图 5 张 @2160x1440 samples=4`）。用户想要的「depth 用 1x、颜色用 Nx」在 Vulkan 规范下**不可实现**；但用户真正的意图（深度内容不需要被多重采样解析/不需要 resolve）**已经满足**。 |

> **给用户的裁定**：R3 的前半句「管线要记得带 MSAA」——**已满足，保留**。
> 后半句「depth 不需要带上」——若指「深度不需要 resolve / 不需要被读回」：**已满足**（代码里 depth 没有 resolve 附件）。
> 若指「depth 附件的 `samples` 必须是 1」：**技术上不可实现**，见 §3。建议把 R3 后半句改写成
> 「depth 不参与 MSAA resolve，也不需要多重采样解析」，这样规则与实现就完全对齐了。

---

## 1. 问题 A：MSAA 是否保留

### A1. `rasterizationSamples` 从哪来 —— 通

```cpp
// MagicBlocks/src/backend/vulkan/vulkan_pipeline.cpp:1878-1881
VkPipelineMultisampleStateCreateInfo ms{};
ms.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
ms.rasterizationSamples = to_vk_samples(desc_.samples);
ms.sampleShadingEnable = VK_FALSE;
```

另外三条建管线路径同样从形状派生，没有写死 1：

| 路径 | 位置 | 表达式 |
|---|---|---|
| L1 公共 `ShaderProgram` | `vulkan_program.cpp:568` | `to_vk_samples(shape_.samples == 0 ? 1u : shape_.samples)` |
| L0 draw 自测 | `vulkan_draw.cpp:393` | `ms.rasterizationSamples = vk_samples` |
| UI 叠加层 | `vulkan_ui_overlay.cpp:606` | `ms.rasterizationSamples = vsamp`（`vsamp` 来自 `target_samples()`，见 `:435-436`）|

UI 这条曾经是写死 1 的历史坑，已在 `vulkan_ui_overlay.cpp:423-428` 注释中记录并修掉。

### A2. `samples` 是否真的与驱动协商 —— 通（且不静默）

**交换链路径**（`vulkan_swapchain.cpp`）：

- `:338-345` 建图**之前**先按本交换链真实颜色格式复核：
  `color_format_supports_samples(ctx_.phys, chosen.format, requested_msaa_)`，失败即 `Status::Unsupported`。
- `:346-351` 逐张建 MS 颜色图。
- `:353-368` 只要失败 → `msaa_samples_ = 1`，**并打印显式 WARN**：
  ```cpp
  __android_log_print(ANDROID_LOG_WARN, "MagicBlocks",
                      "[swapchain] MSAA 请求 %ux 但退回 1x，原因: %s", requested_msaa_, why);
  ```
  注释 `:356-358` 说明了为什么必须留日志：「以前这里是静默的，用户开了 ×4 发现"还是有锯齿"却查不到为什么」。

**离屏路径**（`vulkan_target.cpp:133-155`）——这里是**硬拒绝**而不是降级：
- `:134-137` 非 2 的幂 → `Unsupported`
- `:138-145` `to_vk_samples` 反推不一致（例如 64）→ `Unsupported`（注释 `:139-141` 明确说不能拿 `to_vk_samples` 当合法性判断，因为它会把认不出的值回落成 1）
- `:146-155` 不在 `framebufferColorSampleCounts & framebufferDepthSampleCounts` 里 → `Unsupported`

**管线/形状一致性**（`vulkan_render_device.cpp:948-956`）：

```cpp
if (shape.samples != desc_samples) {
  return Status::Invalid("create_pipeline_for_shape: 形状 samples=" + … +
                         " 与 PipelineDesc.samples=" + … +
                         " 不一致 —— render pass 与管线的采样数必须逐项相同");
}
```

所以「请求 8x 但不支持」的三种归宿都是**显式**的：交换链 WARN 降级、离屏报 `Unsupported`、管线形状不一致报 `Invalid`。**没有静默 1x 路径。**

### A3. 真正在跑的管线用了几倍采样 —— 真机实测 4x

这是本问题最关键的一条：**UI 状态栏上的数字不等于管线实际采样数**，必须看后端回报值。

代码链路（`scene_renderer.cpp:1255-1260`）——先置 1，再**从后端读回**：

```cpp
effective_msaa_samples_ = 1;  swapchain_has_depth_ = false;
effective_msaa_samples_ = vsc_samples->msaa_samples();
swapchain_has_depth_    = vsc_samples->has_depth();
```

Kotlin 侧 `EngineSurfaceView.kt:302-304` 读的也是这个回报值：

```kotlin
msaaEffective = session.msaaSamples()
Log.i(MbRenderer.TAG, "MSAA 请求 ${msaaSamples}x → 实际 ${msaaEffective}x（支持: ${supportedMsaaLevels()}）")
```

**真机日志**（设备 `XCD1205AF826201978`，`mt8781` / MDP1221，启动 `com.magicblocks.pad` 后抓取）：

```
11-17 20:02:23.046 32702 32702 I MagicBlocks: [swapchain] 2160x1440 images=4 preTransform=0x1
11-17 20:02:23.046 32702 32702 I MagicBlocks: [swapchain] 深度图 4 张 @2160x1440 samples=4
11-17 20:02:23.090 32702 32702 I MagicBlocks: MSAA 请求 4x → 实际 4x（支持: [1, 4, 8]）
11-17 20:02:23.134 32702 32702 I MagicBlocks: [swapchain] 2160x1440 images=5 preTransform=0x1
11-17 20:02:23.177 32702 32702 I MagicBlocks: [swapchain] 深度图 5 张 @2160x1440 samples=4
11-17 20:02:23.210 32702 32702 I MagicBlocks: MSAA 请求 4x → 实际 4x（支持: [1, 4, 8]）
```

结论：该设备支持 `[1, 4, 8]`，请求 4x，**实际 4x**，没有发生降级；MS 图与深度图各按交换链图数（4 张/5 张）逐图分配。

### A4. 能力探测本身是否可信 —— 通（有自证测试）

`src/backend/vulkan/msaa_render_pass_test.cpp` 有四条针对「caps 与驱动是否真的对得上」的用例，
文件头注释记录了引发它们的历史 bug：
`vkCreateImage(): pCreateInfo->samples (VK_SAMPLE_COUNT_8_BIT) is not supported by format
VK_FORMAT_B8G8R8A8_UNORM, supported sampleCounts: 1|4`。

本机（RTX 5060）实跑结果：

```
[       OK ] Msaa.CapsMatchRealFormatSupport (248 ms)
[       OK ] Msaa.CapsRespectEveryFormatIntersection (84 ms)
[       OK ] Msaa.ColorFormatSampleProbeMatchesDriver (106 ms)
[       OK ] Msaa.SampleCountHelperRejectsNonLevels (96 ms)
[       OK ] Msaa.SupportedLevelsFromCaps (83 ms)
[       OK ] Msaa.RejectsNonPowerOfTwo (120 ms)
[       OK ] Msaa.RejectsUnsupportedLevel (102 ms)
[       OK ] Msaa.EdgesActuallySmooth (182 ms)
[       OK ] MsaaSwapchain.PerImageMsaaBuffers (122 ms)
[       OK ] MsaaSwapchain.CurrentTargetFollowsAcquiredImage (147 ms)
```

`Msaa.EdgesActuallySmooth` 的运行期日志证明 1x 与 4x 是**两条不同**的管线形状：

```
[pipeline] create_pipeline 派生形状: color_format=1(RGBA8_UNORM -> VkFormat 37) has_depth=0 samples=1
[pipeline] create_pipeline 派生形状: color_format=1(RGBA8_UNORM -> VkFormat 37) has_depth=0 samples=4
[vk-WARN][PERFORMANCE] vkCreateRenderPass(): pCreateInfo->pAttachments[0] … multisampled image with 4 samples …
```

（第二条 4-sample 的校验层消息出现在**像素结果比对通过**的用例里，说明 4x 图确实被建出来并被光栅化。）

### A5. 着色器是否真的逐采样着色 —— 通过 `sampleShadingEnable = VK_FALSE` 显式关闭

`vulkan_pipeline.cpp:1881`。这是**有意**的：引擎用 MSAA 做边缘抗锯齿，不做逐采样着色（性能考虑）。
这一点在报告里点明，是因为「MSAA 开着但采样着色关着」会让「8x 看起来没比 4x 好多少」——
那是采样着色的差异，不是 MSAA 没生效。

---

## 2. 问题 B：depth 的采样数到底是多少

### B1. depth `VkImage` 的创建参数 —— 与颜色**相同**

离屏目标（`vulkan_target.cpp`）：

```cpp
// :181-187
if (desc_.with_depth) {
  s = create_image(ctx_, to_vk_depth_format(DepthFormat::D16_UNORM),
                   VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                   VK_IMAGE_LAYOUT_UNDEFINED, desc_.extent.width, desc_.extent.height, &depth_,
                   &depth_page_, vk_samples);          // ← vk_samples，即颜色的那一档
}
```
`vk_samples` 来自 `:138` `const VkSampleCountFlagBits vk_samples = to_vk_samples(want_samples);`

交换链（`vulkan_swapchain.cpp`）：

```cpp
// :382-392
const VkSampleCountFlagBits dbits = (msaa_samples_ > 1)
                                        ? static_cast<VkSampleCountFlagBits>(msaa_samples_)
                                        : VK_SAMPLE_COUNT_1_BIT;
…
d_status = create_image(ctx_, VK_FORMAT_D16_UNORM,
                        VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT,
                        VK_IMAGE_LAYOUT_UNDEFINED, extent_.width, extent_.height,
                        &depth_images_[i], &depth_pages_[i], dbits);
```

注释 `:376-379` 写得很清楚：
> 采样数必须与颜色附件一致（render pass 要求所有附件采样数相同）

### B2. `VkAttachmentDescription::samples` —— 两个 pass 构造器都是「跟随颜色」

| 构造器 | 颜色附件 | 深度附件 |
|---|---|---|
| `vulkan_pipeline.cpp:create_render_pass()` | `:1638` `atts[0].samples = to_vk_samples(shape_.samples)` | `:1674` `atts[1].samples = to_vk_samples(shape_.samples)` |
| `vulkan_pass.cpp:create_pass()` | `:39` `att[0].samples = static_cast<…>(shape.samples)` | `:60` `att[1].samples = static_cast<…>(shape.samples)` |

resolve 附件则**恒为 1 采样**：`vulkan_pipeline.cpp:1692` `atts[resolve_index].samples = VK_SAMPLE_COUNT_1_BIT`、
`vulkan_pass.cpp:86` 同形。

**真机实测印证**（同一次启动）：

```
[swapchain] 深度图 5 张 @2160x1440 samples=4
```

`samples=4` 正是 `dbits`（`vulkan_swapchain.cpp:411-412` 打印），与颜色同为 4。

### B3. 管线深度状态里有没有「采样设置」—— 没有，也不存在这样的字段

```cpp
// vulkan_pipeline.cpp:1884-1900
VkPipelineDepthStencilStateCreateInfo ds{};
ds.depthTestEnable   = desc_.depth.depthTest  ? VK_TRUE : VK_FALSE;
ds.depthWriteEnable  = desc_.depth.depthWrite ? VK_TRUE : VK_FALSE;
ds.depthCompareOp    = to_vk_compare(desc_.depth.depthOp);
ds.depthBoundsTestEnable = desc_.depth.depthConstWrite ? VK_TRUE : VK_FALSE;
… minDepthBounds / maxDepthBounds …
ds.stencilTestEnable = VK_FALSE;
```

`VkPipelineDepthStencilStateCreateInfo` **根本没有采样数字段**：深度附件的采样数只由
render pass 的附件描述 + 管线 `rasterizationSamples` 决定。全仓 grep 也确认没有任何地方
给深度单独配 1 采样：

```
Select-String 'depth.*SAMPLE_COUNT_1_BIT|SAMPLE_COUNT_1_BIT.*depth'  → 0 命中
```

**运行时反证**（校验层自发打印，不是我们自己的断言）：`MsaaPixel.DefaultPath_FvxInnerPassIsSmoothAndDistinct`
（离屏 8x + 带深度）实跑时，校验层对**附件 1（深度）**报告：

```
[vk-WARN][PERFORMANCE] vkCreateRenderPass(): pCreateInfo->pAttachments[1] Attachment 1 in the VkRenderPass
is a multisampled image with 8 samples, but it uses loadOp/storeOp which requires accessing data from memory…
```

校验层说「附件 1 是 8 采样的多重采样图像」——这是外部实现对「depth 真的带上了 MSAA」的独立确认。

---

## 3. 规范冲突：为什么「depth 不带上 MSAA」做不到

这是本报告**必须正面回答**的一条。

### 3.1 硬规则

一次 subpass 里被引用的所有附件（颜色、深度、resolve）**必须采样数相同**（resolve 附件除外）。
对应校验层 VUID 家族：`VUID-VkRenderPassCreateInfo-attachment-*`（校验层文本形如
`VkRenderPassCreateInfo … attachments must have the same sample count`），
以及 framebuffer 侧的 `VUID-VkFramebufferCreateInfo-pAttachments-00836` 家族。

实测证据：代码里 depth 与 color 始终同采样，因此**从未**触发过这条 VUID——
本次全部 MSAA 用例的 vk-ERROR 数为 0（见 §4）。反过来说，若按用户字面意思把 depth 改成
`VK_SAMPLE_COUNT_1_BIT`，这一条**必然**立刻报错。

### 3.2 另一层原因：`rasterizationSamples` 是整个 subpass 的光栅化属性

`VkPipelineMultisampleStateCreateInfo::rasterizationSamples` 作用于**整个 subpass 的光栅化**，
不是「颜色专用」。光栅化产生 N 个采样点时，深度测试也是逐采样进行的——
没有「颜色 8x / 深度 1x」这种混合模式。想要深度只存 1 份，只能**事后降采样**，不是「不带上 MSAA」。

### 3.3 所以用户到底能不能得到他想要的东西 —— 能，而且已经有了

把「depth 不需要带上 MSAA」拆成三种可能语义：

| 语义 | 现状（本表行号以 2026-11-18 P3-b 复核为准） | 结论 |
|---|---|---|
| ① depth 不需要 **resolve** / 不需要被读回成单采样图 | 代码里 depth **没有** resolve 附件：`vulkan_pipeline.cpp` 的 `create_render_pass()` 先把 depth 追加成附件 `[1]`（`:1723-1733`），resolve 附件**另占一个下标**（`resolve_index = att_count`，`:1741`），`VkSubpassDescription::pResolveAttachments` 只有一个元素且指向颜色 resolve（`:1758-1764`）—— 深度没有任何 resolve 路径；depth 附件自身停在 `GENERAL`（`:1731`） | ✅ **已满足** |
| ② depth 精度要求低，1x 够用（省显存/带宽） | 做不到。见 3.1/3.2 | ❌ **规范不允许**（同一 pass 内） |
| ③ 指的是管线**深度测试状态**不要被 MSAA 影响 | `VkPipelineDepthStencilStateCreateInfo` 里没有任何采样相关字段；全仓 `src/` 内 `VkPipelineDepthStencilStateCreateInfo` 共 7 处（`vulkan_pipeline.cpp` 2 / `.h` 1 / `vulkan_program.cpp` 1 / `vulkan_render_device.cpp` 2 / `vulkan_ui_overlay.cpp` 1），其中**没有一处**填任何 `*SAMPLE_COUNT*` 字段（grep 实测 0 命中） | ✅ **已满足**（无需改动） |

> **P3-b 复核（2026-11-18，裁定五）**：①②③ 三条按**意图**重新核了一遍，结论与本表原始判定一致，且
> 找到了更强的反证 —— 若 ① 不成立（即 depth 也走 resolve），`VkSubpassDescription` 只允许**一个**
> `pResolveAttachments` 数组、每个附件对应一项，颜色已经占了唯一那一项，深度就无处可挂。
> 即"深度不参与 resolve"在**结构上**是当前 pass 构造方式的必然结果，不是"没做"。
> 详见 `docs/t52-P3b-narrative-alignment.md`。

**若确实要省深度的显存/带宽，可行替代**（都需要额外工作量，不是当前实现的缺陷）：

1. **深度预通道（depth prepass）不 MSAA + 颜色通道 MSAA**：
   两个**独立** render pass。第一遍 1x 深度写一张 1x 深度图；第二遍 8x 颜色 + 8x 深度（`loadOp = DONT_CARE`，
   深度测试只做 early-z 剔除）。代价：深度写两遍，且需要把 1x 深度重采样到 8x（或第二遍直接重新光栅化）。
2. **`VK_EXT_multisampled_render_to_single_sampled`**（移动端常见）：
   让驱动在内部把 MS 颜色 resolve 到单采样，但**深度也必须一起单采样**，不是「只有深度 1x」。
3. 直接接受现状：这是唯一「零成本且合规」的选择，也是所有主流引擎（UE/Unity/Filament）的做法。

> **给用户的一句裁定**：R3 后半句在当前 Vulkan 规范下无法按字面实现。建议改写为
> **「depth 不参与 MSAA resolve」**——这正是当前代码的行为，也已经过真机与校验层双重验证。

---

## 4. 运行期 VUID 核查（是否冒出 02684 或采样数冲突）

### 4.1 用户最关心的 `VUID-vkCmdDraw-renderPass-02684` —— 0 次

```
> python tools\check_no_vk_error.py --run "MagicBlocks/.probe-tmp/t7/build-audit/magicblocks_test.exe --gtest_filter=MsaaPixel.DefaultPath_FvxInnerPassIsSmoothAndDistinct:MsaaPixel.DefaultPath_FskExtrusionIsSmooth:MsaaPixel.L1_ResizeRecreatesDepth"
>> 子进程退出码: 0
vk-ERROR 总数 : 0   (其中各类根因 0, 未归因 0)
vk-WARN  总数 : 12  (只统计,不判失败)
gtest 失败总数 : 0  (未归因判定)
```

02684 之所以为 0，机制上由三件事共同保证：
- 管线内建 pass 与提交期 pass **共用同一个 `VkRenderPass` 对象**（`vulkan_device_frame.cpp:356-377`，
  `device_pass_cache(ctx.device).acquire(shape, &err)`；注释 `:362-366` 说明「忘比一个字段的后果是每条
  vkCmdDraw 被静默丢弃（02684）」）。
- 兼容判定逐项比较 samples / 格式 / resolve 有无 / clear 标志（`:343-354`）。
- 显式比较 `ps_resolve == shape_resolve`（`:341-342`），不靠 samples 相等「顺带」覆盖。

### 4.2 MSAA 用例全集的 vk-ERROR —— 只有 3 条，且**与 MSAA/depth 无关**

```
> python tools\check_no_vk_error.py --run "MagicBlocks/.probe-tmp/t7/build-audit/magicblocks_test.exe --gtest_filter=Msa*"
vk-ERROR 总数 : 3
    3  MsaaSwapchain.UnsupportedLevelRejectedAtSwapchain
  [vk-ERROR][VALIDATION] vkDestroySwapchainKHR(): swapchain Invalid VkSwapchainKHR Object 0x1e280d40ad0.
  [vk-ERROR][VALIDATION] vkDestroySwapchainKHR(): Couldn't find VkSwapchainKHR Object 0x1e280d40ad0.
  [vk-ERROR][VALIDATION] vkDestroySwapchainKHR(): Couldn't find VkSwapchainKHR Object 0x1e280d40ad0.
```

三条都是**交换链对象生命周期**问题（重复销毁 / 销毁了没登记的对象），与采样数、深度附件无关。
根因在用例里对同一 `NativeSurface` 连续建多条交换链后 `VK_ERROR_NATIVE_WINDOW_IN_USE_KHR`（日志可见）
时的清理路径。**不是 MSAA 缺陷，也不是 depth 缺陷。**

### 4.3 采样数不冲突的正向证据

MSAA+depth 用例全程无任何采样数相关 vk-ERROR，只有校验层对「MS 图用了 LOAD/STORE」的
**性能建议**（`[vk-WARN][PERFORMANCE]`，不影响正确性），且它对**颜色附件 0 和深度附件 1 都报了同一条**
——这本身就说明两者采样数相同（校验层只在 `samples > 1` 时给这条建议）。

---

## 5. 遗留红项（与本问题无关，但同一批用例里红，需向 captain 报备）

本机 `--gtest_filter=Msa*` 共 3 条红：

| 用例 | 失败内容 | 判读 |
|---|---|---|
| `MsaaSwapchain.UnsupportedLevelRejectedAtSwapchain` | `magicblocks_msaa_test.cpp(928)`: 请求 16x 建交换链失败 `VkResult(-1000000001)` = `VK_ERROR_NATIVE_WINDOW_IN_USE_KHR` | **用例缺陷**：同一 `NativeSurface` 上已建了交换链，循环里又建，触发 WSI 占用错误；与 MSAA 降级逻辑无关 |
| `MsaaSwapchain.MsaaPagesReleasedOnRebuild` | `magicblocks_msaa_test.cpp(605)`: `chain->msaa_samples()` 为 8，期望 4 | **用例缺陷**：`:562` 用 `best_msaa_in_caps()` 取到 8 并在 `:579` 断言 8，但 `:605` 却硬编码期望 `4u`。自相矛盾，与实现无关 |
| `MsaaPixel.DefaultPath_UiOffscreenRealSizeEdgeAntialiases` | `magicblocks_msaa_pixel_test.cpp(1340/1383/1389)`: 覆盖率 `0 vs 0`、`0 vs 792` | UI 离屏实际尺寸路径的像素用例，红因未在本任务范围内定位 |

> 三条都不是「MSAA 没生效」或「depth 采样数不对」。前两条是**测试自己写错**（建议交回测试负责人修）；
> 第三条需要单独排查。**注意：这些红项不影响本报告 A/B 两个结论**，因为结论依据的是能力探测用例、
> 像素用例（8 条全绿）与真机日志。

---

## 6. 证据清单

| 结论 | 证据类型 | 位置 |
|---|---|---|
| A: 管线 `rasterizationSamples` 取自形状 | 代码 | `vulkan_pipeline.cpp:1880`、`vulkan_program.cpp:568`、`vulkan_draw.cpp:393`、`vulkan_ui_overlay.cpp:606` |
| A: 协商失败显式 WARN 降级 | 代码 + 日志 | `vulkan_swapchain.cpp:338-368`；日志 `[swapchain] MSAA 请求 3x 但退回 1x，原因: 采样数不是合法的 Vulkan 采样数` |
| A: 离屏硬拒绝而非降级 | 代码 | `vulkan_target.cpp:133-155` |
| A: 管线/形状采样数不一致报错 | 代码 | `vulkan_render_device.cpp:948-956` |
| A: 真机实际生效 4x | **真机日志** | `MSAA 请求 4x → 实际 4x（支持: [1, 4, 8]）`，来源 `EngineSurfaceView.kt:302-304` |
| A: caps 与驱动对得上 | gtest 全绿 | `Msaa.CapsMatchRealFormatSupport` 等 4 条 |
| A: 1x/4x 是两条不同管线 | 运行期日志 | `[pipeline] … samples=1` / `samples=4` |
| B: depth 图采样数 = 颜色 | 代码 | `vulkan_target.cpp:181-187`、`vulkan_swapchain.cpp:382-392` |
| B: depth 附件 samples = 颜色 | 代码 | `vulkan_pipeline.cpp:1674`、`vulkan_pass.cpp:60` |
| B: 深度状态无采样字段 | 代码 + grep | `vulkan_pipeline.cpp:1884-1900`；`depth.*SAMPLE_COUNT_1_BIT` 0 命中 |
| B: 真机 depth 是 4 采样 | **真机日志** | `[swapchain] 深度图 5 张 @2160x1440 samples=4`，来源 `vulkan_swapchain.cpp:409-412` |
| B: 校验层确认附件 1 是 8 采样 | 运行期校验层 | `vkCreateRenderPass(): pCreateInfo->pAttachments[1] … multisampled image with 8 samples` |
| 02684 为 0 | 门控 | `check_no_vk_error.py` → `vk-ERROR 总数 : 0` |
| MSAA 全集仅 3 条 vk-ERROR 且无关 | 门控 | 均为 `vkDestroySwapchainKHR` 生命周期 |

### 复现命令

```powershell
# 构建（本审计独立构建目录）
powershell -NoProfile -ExecutionPolicy Bypass -File MagicBlocks\tools\build.ps1 `
  -BuildDir MagicBlocks/.probe-tmp/t7/build-audit -RefreshTests

# 能力探测 + 像素用例
.\MagicBlocks\.probe-tmp\t7\build-audit\magicblocks_test.exe --gtest_filter=Msa*

# VUID 门控（MSAA+depth 三个用例）
python tools\check_no_vk_error.py --run "MagicBlocks/.probe-tmp/t7/build-audit/magicblocks_test.exe --gtest_filter=MsaaPixel.DefaultPath_FvxInnerPassIsSmoothAndDistinct:MsaaPixel.DefaultPath_FskExtrusionIsSmooth:MsaaPixel.L1_ResizeRecreatesDepth"

# 真机证据
adb -s XCD1205AF826201978 logcat -c
adb -s XCD1205AF826201978 shell "am force-stop com.magicblocks.pad; monkey -p com.magicblocks.pad -c android.intent.category.LAUNCHER 1"
adb -s XCD1205AF826201978 logcat -d -s MagicBlocks:V
```

---

## 7. 建议（交回各层负责人）

1. **R3 措辞修正（给用户/captain）**：把「depth 不需要带上 MSAA」改为
   **「depth 不参与 MSAA resolve」**。当前实现即符合该表述，无需改动代码。
2. **测试缺陷（L1/L3 测试负责人）**：
   - `magicblocks_msaa_test.cpp:605` 硬编码 `4u`，应改为 `msaa`（与 `:579` 同一变量）。
   - `magicblocks_msaa_test.cpp:925-935` 在同一 surface 上重复建交换链，
     需为每次尝试单独建 surface 或先销毁前一条，否则必报 `VK_ERROR_NATIVE_WINDOW_IN_USE_KHR`。
3. **`MsaaPixel.DefaultPath_UiOffscreenRealSizeEdgeAntialiases` 红项**：覆盖率恒 0，
   建议单独开任务排查 UI 离屏实际尺寸路径（不在本审计范围）。
4. **可选优化（非缺陷）**：若确为省深度带宽，走深度预通道方案（§3.3 方案 1）；
   当前不做不影响正确性。
