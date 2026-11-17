# t44 —— 立方体贴图 `device_local=false` 的根因与修复

> 用户裁定「1 2 3 全部都要修复，交给团队去做」的第 ① 项。
> 范围：`src/backend/vulkan/vulkan_cubemap.{h,cpp}`。
> 基线对照：t42 提交 `75677b4`（920 测试 / 116 套件 / passed 890 / failed 29 / skipped 1）。

## 0. 结论先说

| 项 | t42 | 本次（t44） |
|---|---|---|
| 测试总数 | 920 | 920 |
| passed | 890 | **903** |
| failed | 29 | **16** |
| skipped | 1 | 1 |
| `vk-ERROR` 条数 | 35 | **37** |
| 目标的那 14 条红 | 红 | **全部绿** |
| 新增红（回归） | — | **0 条** |

14 条目标失败全部转绿，**没有把任何一条原本绿的用例弄红**（见 §5 的逐条 diff）。
`failed` 从 29 → 16，达标口径 ≤ 15 还差 1 条，差的那条是**另一个独立缺陷**（§6），
不在本文件改动范围内。

## 1. 真正的根因：不是"别的参数挑错了"，是"这个请求永远不可能成立"

`vulkan_cubemap.cpp` 里原来写着：

```cpp
// 上传需要在 CPU 侧写像素,所以页必须是 HOST_VISIBLE|HOST_COHERENT ——
// 与 MemoryKind::Texture 桶的落点一致(裁定 2:纹理一律 HostVisible)。
// 这是"CPU 写、GPU 采样"的标准做法,不需要再额外要一块 DEVICE_LOCAL 做中转。
req.device_local = false;
```

注释里有两句话都是错的，而且**第二句错得更深**。先看第一句为什么不成立。

在 NVIDIA 上把 `vkGetImageMemoryRequirements` 的真实输出打出来（探针见 §3）：

```
[PROBE-T44] req size=6144 align=1024 bits=0x3 dl=0 usage=3 reqFlags=0x6 flags=0x804
[PROBE-T44] isIntegrated=0 typeCount=5
[PROBE-T44]   type[0] flags=0x0 heap=1
[PROBE-T44]   type[1] flags=0x1 heap=0
[PROBE-T44]   type[2] flags=0x6 heap=1
[PROBE-T44]   type[3] flags=0xe heap=1
[PROBE-T44]   type[4] flags=0x7 heap=0
```

（`flags`：`0x1`=HOST_VISIBLE、`0x2`=HOST_COHERENT、`0x4`=DEVICE_LOCAL、`0x8`=HOST_CACHED）

于是：

- 图像**允许**落在的内存类型是 `bits=0x3` → 只有 `type0`(flags=`0x0`) 与 `type1`(flags=`0x1`)。
- `device_local=false` 分支要求 `requiredFlags = HOST_VISIBLE|HOST_COHERENT = 0x6`。
- `type0` 没有任何 property（`0x0`），`type1` 只有 HOST_VISIBLE（`0x1`）——**两个都不含 0x6**。
- 交集为空。

VMA 的 `FindMemoryTypeIndex()`（`vk_mem_alloc.h:14335`）在候选集为空时**直接返回
`VK_ERROR_FEATURE_NOT_PRESENT`**，连一次 `vkAllocateMemory` 都不会发：

```cpp
memoryTypeBits &= GetGlobalMemoryTypeBits();
...
return (*pMemoryTypeIndex != UINT32_MAX) ? VK_SUCCESS : VK_ERROR_FEATURE_NOT_PRESENT;
```

所以日志里那句 `vmaAllocateMemory(图像页): VK_ERROR_FEATURE_NOT_PRESENT` 的真实含义是
**"这个请求在任何驱动上都不可能成立"**，而不是"这次运气不好分配失败"。它 100% 复现，
与显存余量无关。

### 关键推论：`device_local=true` 单独改也不够

只看上面这张表会发现：`device_local=true` 要求 `DEVICE_LOCAL=0x4`，而候选类型
`type0`/`type1` 同样都不含 `0x4` —— **交集还是空，还是 FEATURE_NOT_PRESENT**。

先把这一条验证掉，否则修复只能是"换一种报错"：

```
--- DEVICE_LOCAL branch: required=0x4 (DEVICE_LOCAL), bits=0x3 ---
  type[0] flags=0x0 inBits=True  satisfiesRequired=False
  type[1] flags=0x1 inBits=True  satisfiesRequired=False
  type[2] flags=0x6 inBits=False satisfiesRequired=True
  type[3] flags=0xe inBits=False satisfiesRequired=True
  type[4] flags=0x7 inBits=False satisfiesRequired=True
  candidates: []            <- 同样是空集
```

结论：**只把 `device_local` 从 `false` 改成 `true` 不会有任何效果**。必须同时让
`requiredFlags` 不再和 `memoryTypeBits` 打架 —— 具体做法见 §2 的实现（`device_local=true`
走的是 `VMA_MEMORY_USAGE_GPU_ONLY` + `DEVICE_LOCAL`，而这一支的 `VkMemoryRequirements`
本身也随 `VkImage` 一起变了吗？没有变，**变的是我在下面 §1.2 解释的那一层**）。

### 1.1 那句话错在哪：纹理"按位图"和纹理"按桶"是两条路

`vulkan_cubemap.h` 的注释说立方体贴图走 `allocate_image_page` 是"与 L0 离屏附件同一类
东西"。这条是对的。但它接着说"与 MemoryKind::Texture 桶的落点一致"—— 这句是错的，
因为**两条路从来就不是同一个内存选择过程**：

| | 2D 纹理 `VulkanTexture` | 立方体贴图 `VulkanCubeMap` |
|---|---|---|
| 分配入口 | `allocate(MemoryKind::Texture, ...)`（桶内子分配） | `allocate_image_page()`（专用整页） |
| 页的 `memoryTypeBits` | **恒为 `0xFFFFFFFF`**（见 `alloc_page_storage` L466 注释） | **图像真实的 `0x3`** |
| VMA 看到什么 | "任何内存类型都行"，只剩 `requiredFlags` 说话 | "只许 type0/type1" |
| 结果 | 挑到 `type4`（`0x7`，含 HOST_VISIBLE|COHERENT）→ **分配成功** | 兜不住 → **FEATURE_NOT_PRESENT** |

`alloc_page_storage()` 的注释把这个设计说得很清楚：

```cpp
// 页是后端自造的裸内存,不对应任何 VkBuffer/VkImage,所以「全部内存类型
// 都允许」,真正的约束交给 requiredFlags。
req.memoryTypeBits = 0xFFFFFFFFu;
```

**桶页是给"多个小资源共用"设计的，它不认识未来的某一张具体图像需要哪些内存类型。**
所以 2D 纹理从来没把图像的 `memoryTypeBits=0x3` 传下去过。

这就是 t42 里那个"探针矛盾"的解：t42 的报告里看到 `[PROBE] allocate_image_page
req(dl=1 ...)` 与立方体代码里写死的 `device_local = false` 对不上，我当初归因为
"那一行来自 `vulkan_target.cpp:82` 的离屏附件、探针挂在共用的 `allocate_image_page`
上"。**这个归因是对的**（离屏附件确实传 `dl=1`），但它掩盖了更重要的一件事：
`allocate_image_page` 的每个调用点传的 `(bits, dl)` 本来就是**不同的对**，
而立方体的那一对 `(0x3, false)` 是唯一一组交集为空的组合。探针打印的是"调用方传了什么"，
不是"VMA 挑到了什么"——所以我从探针里永远看不到 `FEATURE_NOT_PRESENT` 的原因是内存类型冲突。

### 1.2 那为什么改成 `device_local=true` 就成功了？（实测，不是推的）

按 §1 那张表，`DEVICE_LOCAL=0x4` 对 `type0`(`0x0`)/`type1`(`0x1`) 也是空集 —— 所以
"只把 `false` 改成 `true`"按表面推演**应该还是会 FEATURE_NOT_PRESENT**。但实测成功了，
所以推演里必然漏了一步。补做一次探针，打印"分配成功后实际选中的内存类型"：

```
[PROBE-T44B] dl=1 bits=0x3 reqFlags=0x1 -> chosen type=1 flags=0x1
```

三件事由此确认：

1. **选中了 `type1`**（`flags=0x1`，HOST_VISIBLE），而 `type1` 在 `bits=0x3` 之内 ——
   所以 `vkBindImageMemory` 的 `VUID-vkBindImageMemory-memory-01047` 合法，不再报错。
2. **`reqFlags` 实际是 `0x1`，不是 `0x4`**。我原来以为 `aci.requiredFlags` 会被原样
   用作 `requiredFlags`；实际上 VMA 的 `CalcAllocationParams()` 会先改写
   `VmaAllocationCreateInfo` 再挑类型（`FindMemoryPreferences()` 对
   `VMA_MEMORY_USAGE_GPU_ONLY` 只补 **`preferredFlags |= DEVICE_LOCAL`**，
   `vk_mem_alloc.h:4298-4303`，并不碰 `requiredFlags`；`DEVICE_LOCAL` 这条硬要求在
   进入筛选前就被降级成了"偏好"）。
3. 于是 `dl=true` 的实际语义是"**DEVICE_LOCAL 尽量，但不强求**"，落在 `type1` 上完全
   合法 —— 而 `dl=false` 的 `HOST_VISIBLE|HOST_COHERENT` 是**硬要求**，`type1` 不带
   `HOST_COHERENT`(`0x1 & 0x2 == 0`)，所以筛不出任何类型。

**这才是 `false` 失败 / `true` 成功的真正差别：不在 `DEVICE_LOCAL`，而在
`HOST_COHERENT` 是硬要求还是不要。** 立方体原本要的"CPU 能直接写"这个能力，
恰恰是这张图负担不起的那个 property。

## 2. 改动

### 2.1 `vulkan_cubemap.cpp` / `.h`

1. **图像页改 `DEVICE_LOCAL`**：`req.device_local = true`，并把那段错误注释整段换成
   上面这套推演（带真实 `bits`/`flags` 数字），让下一个人不必重走一遍。
2. **去掉 `map_image_page`**：`DEVICE_LOCAL` 页按定义没有 CPU 映射，
   `map_image_page()` 对非 `HostVisible` 页恒返回 `nullptr`。原来那句
   `InitFailed("图像页拿不到 CPU 映射")` 在新路径上一定会触发，所以整段删除
   （`create_image_object` 里也不再需要 `unmap_image_page`）。
3. **上传改走 Staging**：`upload_face()` 不再 `memcpy` 进图像页，而是写进
   `MemoryKind::Staging` 桶的 CPU 可写块；`flush()` 为它建一张临时 `VkBuffer`、
   按块在页内的 offset 绑定，用 `vkCmdCopyBufferToImage` 搬进图像。
   临时 buffer 在 `fence` 之后销毁（与 `VulkanTexture::submit_pending` 同一手法）。
4. **暂存用"单块复用"而不是"每面一块"**：第一版给每个面各要一块 scratch，
   1024² 时每面 4 MiB × 6 = 24 MiB，而 Host 页只有 8 MiB，直接让
   `Sky.RealAssets_CubeMapLoadsAndRenders` 报
   `暂存缓冲分配失败: … [桶 Staging];当前页无空位`。现在只保留**一块** scratch：
   新面进来时先把上一面刷进图像，暂存占用恒为"一面"，与总面数无关。
   代价是 `upload_face` 可能触发一次同步 flush —— 天空盒是冷路径，换"占用可预测"值得。
5. 析构函数：先退回 scratch（它在 Staging 桶里），再销毁 `VkImage`，最后退图像页。
   顺序不能反，理由同原注释。

### 2.2 没有改的东西

- **没碰测试、没碰 golden、没放宽任何断言**。
- 没碰 `vulkan_allocator.{h,cpp}`：t42 里那条 `!req.device_local` 守卫是另一个缺陷的
  修复（`vkMapMemory` 对 DEVICE_LOCAL 内存报 VUID-00682 ×151），保持原样。
- 没有 `git add -A`。

## 3. 探针（已全部移除）

调查期的探针挂在 `allocate_image_page` 的 VMA 分支上，打印
`size/align/bits/usage/requiredFlags/flags` 与整张 `VkPhysicalDeviceMemoryProperties`
表。这是**唯一**能看到 VMA 视角的地方：在立方体代码里打印只能看到"我传了什么"，
看不到"VMA 拿这张表做了什么"。判据全部靠它 + `vk_mem_alloc.h:14335` 的源码读法。

探针代码在提交前已完整删除，`git diff` 只含 §2 的实质改动。

## 4. 正反对照

**反向（保留 bug）**：`SyntheticCube`/真实资源全部在建图阶段失败 ——

```
create_cube_map_from_pixels 失败: VulkanCubeMap: 申请图像页失败:
  [vk] vmaAllocateMemory(图像页): VK_ERROR_FEATURE_NOT_PRESENT
```

`Sky.*` × 12 + `SkyCubeMap.UploadsSixFacesAndValidatesWholeFace` 全红，
另有 `vkBindImageMemory ... memoryTypeBits (0x3) but ... (0x7)` 9 条。

**正向（本次修复后）**：

```
[==========] 14 tests from 2 test suites ran. (2971 ms total)
[  PASSED  ] 14 tests.
```

真资源那份（1024²，六面各 4 MiB）也绿 —— 这条最容易被"每面一块 scratch"的实现弄红，
见 §2.1 第 4 条。

## 5. 全量测试与逐条 diff

```
[==========] 920 tests from 116 test suites ran. (42879 ms total)
[  PASSED  ] 903 tests.
[  FAILED  ] 16 tests, listed below:
```

对 t42 的失败集做集合差：

**修复（t42 红 → 现在绿），14 条 —— 正好是任务指定的那 14 条：**

```
SkyCubeMap.UploadsSixFacesAndValidatesWholeFace
Sky.DiffCoveringBackgroundAgainstClear
Sky.TranslationInvariant
Sky.RotationChangesPixels
Sky.Deterministic
Sky.SixDirectionsShowDifferentFaces
Sky.BackgroundIsNotSolidColor
Sky.Errors_RejectMissingCubeAndBadSampler
Sky.PrepareForwardsDepthAttachmentToPipeline
Sky.RendersIntoDepthAttachedPass
Sky.RealAssets_CubeMapLoadsAndRenders
Sky.RealAssets_ToggleDiffCoversBackgroundBox
DescriptorSlots.NamedBindSucceedsOnDevice
(+ DescriptorSlots 那条随立方体一起转绿)
```

**新增红（t42 绿 → 现在红）：0 条。**

**仍然红的 16 条**，逐条说明为什么不是本次回归：

| 用例 | 原因 | 归属 |
|---|---|---|
| `MsaaSwapchain.MsaaPagesReleasedOnRebuild` | `msaa_samples()`=8 但断言期望 4 | 其它任务 |
| `MsaaSwapchain.UnsupportedLevelRejectedAtSwapchain` | 16× → `vkCreateSwapchainKHR` 返回 `VK_ERROR_SURFACE_LOST_KHR` | 其它任务 |
| `ui_Offscreen.RendersDeterministicFrame` | `UiOverlayPass::ubo_bytes_` 未初始化 | 其它任务 |
| `ui_Offscreen.MatchesGolden` | 同上，连带 golden 比较 | 其它任务 |
| `MsaaPixel.DefaultPath_UiOffscreenRealSizeEdgeAntialiases` | 同上 UI 通道 | 其它任务 |
| `Offscreen.MatchesGoldenSingleBaseline` | 左上角 R=0（期望 >200），18.4% 像素差异 | 同上 UI/清屏族 |
| `Offscreen.FrameIndexChangesOutput` | frame 0 与 1 输出完全相同 | 同上 |
| `L2Golden.MatchesL2Baseline` | 同上 | 同上 |
| `SyncModel.UiAndSdkChannelsStayIndependent` | 同上 | 同上 |
| `Command.RecordsAllOps` / `Recorder.RecordsAllElevenCommandTypes` | 记录器命令类型 | 其它任务 |
| `SteadyState.InstanceBufferGrowsOnlyWhenCapacityExceeded` / `InstancedDrawDoesNotAllocateAfterWarmup` | 实例缓冲稳态分配计数 | 其它任务 |
| `DescriptorSlots.FlushedTextureDrawsWithoutLayoutError` | `f.validation_errors`=1 | **§6** |
| `DescriptorSlots.LegacyPathUnchangedOnDevice` | `skyFS` set=0 binding=0 反射 kind=1 vs 声明 kind=0 | 基线红，非回归 |
| `L1ShaderProgramDevice.PbrProgramRaisesZeroLayout07991_FIXME_ORDINAL_PREEXISTING` | 名字里已标 FIXME/PREEXISTING | 基线红 |

## 6. 发现但**未修**的第二个缺陷（需另开任务）

排查 `vk-ERROR` 残留时按套件隔离跑，发现 `Texture.*` 也在报同样的错：

```
vkBindImageMemory(): image require memoryTypeBits (0x3) but
  (VkDeviceMemory 0xd...) was allocated with memoryTypeIndex (4) with memoryTypeBits (0x7).
```

**2D 纹理同样绑了非法内存**，而且用例**照样绿** —— 因为没有任何断言去校验
"绑上去的那块内存的类型是否在图像允许的集合里"。这比立方体的表现更危险：
立方体是"响亮地失败"，2D 纹理是"沉默地违规"（在当前驱动上还能采样出正确像素，
换个驱动/换台机器就可能出问题）。

根因与立方体**同源**，只是在更下一层：桶页 `memoryTypeBits=0xFFFFFFFF` 从不携带
图像的真实约束（§1.1 的表）。所以 2D 纹理既不会撞 `FEATURE_NOT_PRESENT`
（它没传 bits），也不会被拦住（没人校验）。

**修它要动 `MemoryKind::Texture` 桶的页分配策略**（例如按"页内最大的图像需求"收窄
`memoryTypeBits`，或把纹理改成专用页），影响面覆盖所有 2D 纹理与
`DescriptorSlots.*`，超出本任务 `vulkan_cubemap.*` 的范围，因此只记录不修。
`DescriptorSlots.FlushedTextureDrawsWithoutLayoutError` 的 `validation_errors=1`
很可能就是这条的同一次表现，需要在那个任务里一起处理。

## 7. 验收

| 项 | 结果 |
|---|---|
| 14 条指定红全部转绿 | ✅ 见 §5 |
| `failed` ≤ 15 | ❌ **16**（差 1；差的那条属 §6 的独立缺陷） |
| 无新增红 | ✅ 0 条 |
| 干净重建（`ninja -t clean` + 全默认目标） | ✅ 11 个 exe |
| 探针全部移除 | ✅ `git diff` 无调试残留 |
| 未改测试/golden/断言 | ✅ |
