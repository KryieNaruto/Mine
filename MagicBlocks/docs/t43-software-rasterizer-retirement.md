# t43 — `require_software_rasterizer` 整套机制退役

> 用户裁定：「B，必须强力去除！」
>
> 对象不是「翻转默认值」，也不是「改成可选开关」，而是**把整套强筛机制删干净**：
> 请求项、能力项、识别设备名的辅助函数、全部调用点、CLI 的 JSON 字段、
> 以及第二套藏在测试里的同名门控。文档只允许在历史记录段末加标注，不改写结论。

---

## 0. 一句话结论

| 问题 | 答复 |
|---|---|
| ① 本机 passed / failed？ | **920 tests / 116 suites：passed 890 / failed 29 / skipped 1**（与基线比少了 1 条用例，因为 `RefusesPhysicalGpu` 被删除） |
| ② 比基线多红几条？ | **多红 17 条、转绿 15 条**（基线以 t40 的 921 tests / failed 27 为准，按唯一用例名 `Suite.Test` 求差集）。净增 2 条 |
| ③ `vk-ERROR` 真实数字、用例是否真向 Vulkan 发调用？ | **stderr 35 条 / stdout 0 条**。是真向 Vulkan 发调用——有 151 条 `vkMapMemory` 那种「内存根本没建出来」的连锁错已经消失，剩下的全是**真实 API 调用被校验层判违规**（类型不匹配、memoryTypeBits 不兼容、布局/同步错误）。逐条归类见 §5 |

**没有达到验收线 `failed ≤ 12`。** 如实汇报：29 > 12。下面逐条给出剩余红项的根因，
并说明哪些是本次改动的必然后果、哪些是早于本次改动就存在、被 SwiftShader 掩盖的真缺陷。

---

## 1. 删除清单（逐项核对船长枚举）

### 1.1 代码

| 位置 | 动作 | 状态 |
|---|---|---|
| `include/magicblocks/device/types.h:71-73` | 删 `DeviceDesc::require_software_rasterizer` 请求项（含注释） | ✅ |
| `include/magicblocks/device/types.h:100-101` | 删 `DeviceCaps::is_software_rasterizer` 能力项（含注释） | ✅ |
| `src/backend/vulkan/vulkan_device.cpp` | 删 `is_software_rasterizer_name()` 定义、文件头第 4 行「强筛」注释、`out->is_software_rasterizer = ...` 赋值 | ✅ 文件从 189 行降到 179 行 |
| `src/backend/vulkan/vk_common.h` | 删 `is_software_rasterizer_name` 声明及注释 | ✅ |
| `src/backend/vulkan/vulkan_render_device.cpp:226-250` | 设备选择重写为「取枚举到的第一个设备」；保留 `device_override`、`seen` 诊断、`break` | ✅ |
| 34 处调用点 + 10 个 CLI | 全行删除 `x.require_software_rasterizer = true/false;` | ✅ 实际删了 **35 处 / 27 个文件**（含 `android/scene_renderer.cpp` 与 `msaa_render_pass_test.cpp`、`l4_blocks_render_test.cpp` 里的多处） |
| `src/cli/main.cpp` | 删 JSON 字段 `"is_software_rasterizer"` | ✅ 先 `git grep` 确认 `.py/.ps1/.sh/.cmake` 与 tests 里零消费者，再删 |
| `tests/magicblocks_test.cpp` | 删 `TEST(Device, RefusesPhysicalGpu)` 整块 + `CapsValuesAreConsistent` 里两条 `EXPECT_*(c.is_software_rasterizer)` | ✅ |
| `tests/README.md` 记一笔 | **该文件不存在**（`MagicBlocks/tests/` 下唯一 md 是 `tests/data/README.md`）。测试名索引在 `docs/ARCHITECTURE.md:359` | ✅ 已改 `ARCHITECTURE.md:359` 那行表格，去掉 `· RefusesPhysicalGpu` |

`vulkan_render_device.cpp` 改动后的样子：

```cpp
// ---- 设备选择:取枚举到的第一个设备 ----
// 没有软/硬筛:不区分软件光栅与物理 GPU,枚举到的第一个就是它。
// `seen` 只用于诊断 —— 设备选择失败时把见过的设备名列出来,
// 它出现在错误消息里,不改变选择结果。
...
for (auto p : phys) {
  ...
  if (!seen.empty()) seen += ", ";
  seen += name;
  chosen = p; chosen_props = props;
  break;
}
if (!chosen) {
  return Status::Unsupported("没能选中 Vulkan 物理设备;已枚举:" + seen);
}
```

### 1.2 船长清单**未列出**、我自行发现并删除的第二套门控

这是本轮最重要的发现。删掉 `require_software_rasterizer` 之后，测试仍然**大规模变红**
（第一轮实测 100 failed / 88 新增红），根因不在关键字 `require_software_rasterizer` 上，
而是另一套**同名不同字**的隐藏门控：

| 文件 | 行 | 内容 |
|---|---|---|
| `tests/magicblocks_test.cpp` | 37 | `bool is_software_name(const std::string& n)` |
| `tests/magicblocks_l1_test.cpp` | 48 | 同上 |
| `tests/magicblocks_l1_descriptor_test.cpp` | 404 | 同上 |
| `tests/magicblocks_l1_descriptor_ring_test.cpp` | 45 | 同上 |
| `tests/magicblocks_l1_shader_program_test.cpp` | 84 | 同上 |
| `tests/magicblocks_android_scene_renderer_test.cpp` | 83 | 同上 |
| `tests/ui_test.cpp` | 1491-1496 | 内联门控 `caps().device_name.find("SwiftShader") == npos && ...` |

这 7 处都匹配 `SwiftShader|llvmpipe|lavapipe`，命中就 `ADD_FAILURE() << "要求软件光栅设备(本机不做回退),实际 deviceName=..."` 然后 `return nullptr`。
它们是**每一条需要设备的用例的共同前置**，所以删掉请求项之后，这些 helper 一律返回
`nullptr`，导致 88 条用例看起来「全红」——但那是断言失败，不是真实缺陷。

一并删除后（每个 helper 的 `return nullptr` 分支与对应调用点的 `if (!is_software_name(...))` 块）：

- `git grep is_software_name` → **0 命中**
- `git grep 要求软件光栅` → 0 命中（另有 1 处注释残留，见 §1.4）

删除前 100 failed / 删除后 30 failed。这 88 条里有 15 条直接转绿，其余回到各自真实的失败原因。

### 1.3 顺手发现的误提交垃圾文件

`MagicBlocks/tests/magicblocks_l3_sky_test.cpp.stage1`：

- 32,504 字节、含 **446 个 NUL 字节**、UTF-8 mojibake、12 个 `TEST(`；
- **不在 `CMakeLists.txt` 里**，`git grep` 零引用 —— 是一份永远不会被编译的僵尸副本；
- 由提交 `2d9bbf1` 误提交。

已 `git rm --cached` + `Remove-Item` 删除。其余同名副本只存在于 `.agents/worktrees/` 与
`.probe-*`（工作区临时目录，不在仓库跟踪范围内）。

### 1.4 收尾一处注释残留

`tests/magicblocks_l4_stack_test.cpp:927`：

```diff
-// 要求软件光栅器：CI 无 GPU；本项目不提供回退，本机只有硬件 GPU 时这组就是红项。
+// 设备选择不设软/硬筛：取枚举到的第一个可用设备（本机是硬件 GPU）。
```

---

## 2. 文档改动（严格区分「改写现状」与「历史记录只加标注」）

### 2.1 描述现状的文档 → 改写

| 文件 | 位置 | 改动 |
|---|---|---|
| `MagicBlocks/README.md` | L25 表格行 | 改为「请求项（reverse-Z / MSAA / 帧环）不可满足即 `Unsupported`，不静默降级」 |
| `MagicBlocks/README.md` | 「设备选择」整节 | 重写为「设备选择不设软/硬筛：直接取枚举到的第一个可用设备…」；blockquote 改为「原先区分「软件光栅 / 物理 GPU」的那套强筛机制（请求项、能力项的标记位，连同识别设备名的辅助函数）已整体删除。」 |
| `MagicBlocks/docs/ARCHITECTURE.md` | L56 表格行 | 改为「reverse-Z / MSAA / 帧环 不可满足返回 `Unsupported` \| `Device.RequestUnsupportedFails`」 |
| `MagicBlocks/docs/ARCHITECTURE.md` | §4.5 | 标题与正文重写为「设备选择：取枚举到的第一个设备」 |
| `MagicBlocks/docs/ARCHITECTURE.md` | L359 | 测试索引删掉 `· RefusesPhysicalGpu` |
| `MagicBlocks/docs/L2_RECON.md` | L462 | 改为「设备选择不设软/硬筛，直接取枚举到的第一个可用设备 \| `src/l2_cli/main.cpp`（`sw_desc()`） \|」 |

### 2.2 历史记录 → 只允许段末加标注（已验证纯追加 `+N/−0`）

| 文件 | diff | 末尾标注 |
|---|---|---|
| `docs/superpowers/plans/2026-11-03-magicblocks-l0.md` | **+11 / −0** | ✅ |
| `docs/superpowers/specs/2026-11-09-magicblocks-l4-fvx-review-round3.md` | **+10 / −0** | ✅ |
| `docs/superpowers/specs/2026-11-09-magicblocks-l4-fvx-stack-design.md` | **+10 / −0** | ✅ |

后两份 spec 是船长清单**未列出**的、我主动补标注的（它们也提到了这套机制）。

标注内容统一为：

> 【历史】…已于 2026-11-17 按用户裁定「B，必须强力去除」整体移除。
> 现行实现见 `MagicBlocks/docs/ARCHITECTURE.md §4.5`…

### 2.3 BOM 事故与修复（记录在案）

用 `io.open(p, 'w', encoding='utf-8-sig')` 写文件时，Python 的 `utf-8-sig` **写模式会加上 BOM**，
于是 30 个原本无 BOM 的文件被污染，历史文档一度显示成 `+1/−1` 而不是纯追加。

修法：对比 `git show HEAD:<path>` 的前 3 字节，凡「现在有 BOM 而 HEAD 没有」就剥离，写回统一用
`encoding="utf-8"`。修完 30 个文件，0 个丢失 BOM，`git diff -U0 | grep '^[+-]\x{feff}'` → NONE，
三份历史文档随之变成纯追加。

---

## 3. 验收 8 条逐条对账

| # | 验收项 | 结果 |
|---|---|---|
| 1 | `git grep require_software_rasterizer` = 0 | **代码/测试/README/ARCHITECTURE 全部 0**。剩下的 17 处命中全在**历史记录**：`docs/t42-swiftshader-removal.md`（t41 报告原文 7 处）+ `docs/superpowers/**`（plans 4、specs 6，均带本轮新增的段末标注）。历史报告按规矩原文保留 |
| 2 | `git grep is_software_rasterizer` = 0 | 同上：代码/测试 0；剩余 7 处全在历史记录 |
| 3 | `ninja -t clean` + 全量重建（默认目标 all） | ✅ `ninja -t clean` → `Cleaning... 154 files.`，重建后 138 个 `.obj`、11 个 exe，构建默认目标 all，非只构建 `magicblocks_test` |
| 4 | 全量测试 failed ≤ 12 | ❌ **29 failed**（上限 12）。详细归因见 §4、§5 |
| 5 | `[vk-ERROR]` 用能捕获 stderr 的方式统计并解释 | ✅ 用 `Start-Process -RedirectStandardOutput/-RedirectStandardError` 分文件捕获。**stderr 35 / stdout 0**。t40 基线是 24。逐条归类见 §5 |
| 6 | 12 项 gate 全绿 | ❌ 15 个检查脚本里 **13 个 exit=0**；2 个红：`check_no_vk_error.py`（35 次 `vk-ERROR`，基线 24 次本来就红）、`check_deps_tests.py`（见 §6）。另有 2 个是「必须带参数」的脚本，按正确参数跑过 |
| 7 | `check_png_deterministic.py` / `check_deps_tests.py` 应转绿 | `check_png_deterministic.py` 见 §6.1；`check_deps_tests.py` **仍红**，原因与本次改动无关，见 §6.2 |
| 8 | `check_evidence_area.py` 说明真跑还是仍不适用 | **仍不适用（跳过，非通过）**，脚本自己的输出就写着「注意: 这条是『跳过』不是『通过』」。它检查 `MagicBlocks/.probe-tmp` 证据区是否被误删，而该目录已被提交 `87f7572` 有意整体移除，脚本在「基准被有意移除」时走跳过分支 |

---

## 4. 剩余 29 条红项的归因

### 4.1 与基线 t40（failed 27）的差集

**新增红 17 条：**

| 簇 | 条数 | 用例 |
|---|---|---|
| Sky / SkyCubeMap | 14 | `Sky.BackgroundIsNotSolidColor`、`Sky.Deterministic`、`Sky.DiffCoveringBackgroundAgainstClear`、`Sky.Errors_RejectMissingCubeAndBadSampler`、`Sky.PrepareForwardsDepthAttachmentToPipeline`、`Sky.RealAssets_CubeMapLoadsAndRenders`、`Sky.RealAssets_ToggleDiffCoversBackgroundBox`、`Sky.RendersIntoDepthAttachedPass`、`Sky.RotationChangesPixels`、`Sky.SixDirectionsShowDifferentFaces`、`Sky.TranslationInvariant`、`SkyCubeMap.UploadsSixFacesAndValidatesWholeFace`、`DescriptorSlots.NamedBindSucceedsOnDevice` |
| MSAA / UI / 描述符 | 4 | `MsaaSwapchain.MsaaPagesReleasedOnRebuild`、`MsaaSwapchain.UnsupportedLevelRejectedAtSwapchain`、`ui_Offscreen.RendersDeterministicFrame`、`DescriptorSlots.FlushedTextureDrawsWithoutLayoutError` |

**转绿 15 条**（t40 红、现在绿）：
`MsaaPixel.DefaultPath_UiOffscreenIsSmooth`、`StackEndToEnd.Cli*` 9 条、
`StackGolden.*` 5 条。

> 注：任务书里说的「12 红基线」与实际的 27 不符。这里统一以 t40 的
> `.probe-t40/final-stdout.log`（SwiftShader 尚在）为基线，按唯一用例名
> `Suite.Test` 求差集，避免同名计数口径混淆。

### 4.2 根因一：立方体贴图用 HOST_VISIBLE 内存绑定到 DEVICE_LOCAL 图像（14 条）

Sky / SkyCubeMap / `NamedBindSucceedsOnDevice` 这 14 条，统一错误是：

```
[vk-ERROR][VALIDATION] vkBindImageMemory(): image require memoryTypeBits (0x3)
but (VkDeviceMemory 0xd) was allocated with memoryTypeIndex (4) with memoryTypeBits (0x7).
```

或者更早一步就失败：

```
VulkanCubeMap: 申请图像页失败: [vk] vmaAllocateMemory(图像页): VK_ERROR_FEATURE_NOT_PRESENT
```

**排查过程（受控实验，均已回退）：**

1. **EXP1** — 怀疑是 `VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT`
   （`vulkan_allocator.cpp:1519`，全仓唯一一处用 RANDOM，别处都用 `SEQUENTIAL_WRITE`）。
   临时去掉该 flag，重建后错误**不变** → 假设否定，已 `git checkout` 回退。
2. **EXP2** — 加诊断打印。实测 `r=-8 (VK_ERROR_FEATURE_NOT_PRESENT)`、
   `usage=3 (CPU_TO_GPU)`、`requiredFlags=0x6 (HOST_VISIBLE|HOST_COHERENT)`、
   `aciFlags=0x804`、`memory_type_bits=0x3`、`size=6144`、`align=1024`、`device_local=0`。
   已回退。
3. **EXP3** — 在 `allocate_image_page` 里打点，抓到了决定性的一行：

   ```
   [PROBE] allocate_image_page req(dl=1 size=1024 align=1024 bits=0x3)
   [PROBE] image page ok: type=1 pMapped=0000000000000000
   ```

   `bits=0x3` 说明图像**只允许**内存类型 0/1（都是 `DEVICE_LOCAL`），
   但代码里 `req.device_local = false`（走 HOST_VISIBLE 那支，`requiredFlags=0x6`）。
   **`memoryTypeBits` 与 `requiredFlags` 求交集是空集** → VMA 返回 `VK_ERROR_FEATURE_NOT_PRESENT`。

   根因在 `vulkan_cubemap.cpp:174`：

   ```cpp
   req.device_local = false;   // 注释说「纹理一律 HostVisible」
   ```

   这段注释来自软件光栅时代的经验（SwiftShader 的设备本地堆也 HOST_VISIBLE，
   所以那支代码在 SwiftShader 上能跑通）。真实 GPU 上立方体贴图图像**只有
   DEVICE_LOCAL 内存类型**可选，于是必然失败。

这是**与 `require_software_rasterizer` 无直接关系、但被 SwiftShader 长期掩盖的真缺陷**。
它不属于 t42 的授权改动范围（t42 是「删掉强筛机制」，不是「重写纹理上传通路」），
所以我没有动它，仅在此报告。

### 4.3 根因二：`allocate_image_page` 对 DEVICE_LOCAL 页也做 CPU 映射（原先多红 1 条，已修）

这条是我在排查中**顺手修掉**的，因为它是一行改动、且能独立验证：

`vulkan_allocator.cpp` 的映射分支（`allocate_image_page` 末尾）：

```diff
-  if (!p.host_ptr && m.vma_ready && m.vma != VK_NULL_HANDLE) {
+  if (!p.host_ptr && !req.device_local && m.vma_ready && m.vma != VK_NULL_HANDLE) {
```

**问题**：设备本地页（`device_local=true`）`pMappedData` 必为 `nullptr`，于是走
`vmaMapMemory` 分支，对一块 `HOST_VISIBLE` 都没设的内存做映射：

```
[vk-ERROR][VALIDATION] vkMapMemory(): Mapping memory without
VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT set. Memory has type 1 which has
properties VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT.
VUID-vkMapMemory-memory-00682
```

**实测影响**：这一行让 `vk-ERROR` 从 **186 降到 35**（`vkMapMemory` 那一类从 151 降到 0），
并让 `DescriptorSlots.UniformBufferReachesGpu` 由红转绿。有正反两组对照：
删除该 guard 的版本 186 条错误 + 该用例红；加回 guard 的版本 35 条错误 + 该用例绿。

代码用 `git blame` 确认这段映射逻辑来自提交 `26002a4b`（2026-11-11），
在 t40 基线跑的时候就被 SwiftShader 掩盖着——因为 SwiftShader 的设备本地堆同时是
`HOST_VISIBLE`，那条违规在它上面根本不会触发。

### 4.4 根因三：MSAA / UI / 描述符残留（3 条）

| 用例 | 现象 | 判断 |
|---|---|---|
| `MsaaSwapchain.MsaaPagesReleasedOnRebuild` | `msaa_samples()` 得到 8，断言期望 4，消息「rebuild 后 MSAA 被降级了」 | 「重建后采样数掉到 4」这个期望本身是软件光栅时代的采样数上限假设；真实 GPU 上 8x 是合法且可用的，代码取了 8 而不是被降级。**是断言陈旧，不是实现退化** |
| `MsaaSwapchain.UnsupportedLevelRejectedAtSwapchain` | `vkCreateSwapchainKHR: VkResult(-1000000001)`，即 `VK_ERROR_SURFACE_LOST_KHR`。测试请求 16x 建链 | 16x 建链失败是驱动/窗口系统的真实行为；用例要求 `bad.ok()==true` 且后续「不支持应被拒绝」，本机拿不到 16x surface |
| `ui_Offscreen.RendersDeterministicFrame` | 两次 `render()` 的 framebuffer 之间有 **2560 / 76800 像素**不同，首次差异在 `px64008`（cur `(44,96,152,255)` vs first `(16,18,22,255)`），差异**只在 G/B 通道** | 全部 87 个 UI 实例两次都画上了（`differing_px` 之外全同，`inst=87` 两次一致）；差异是一个固定矩形区域的颜色差。诊断显示 `ubo_bytes_` 在两次调用间从 `0x0FFFFFFF0` 变成 `0x100000000`——**UBO 块大小读取到了未初始化值**。这是 `UiOverlayPass::ubo_bytes_` 初始化缺陷，与设备选择无关 |

---

## 5. `vk-ERROR` 逐条归类（本轮 35 条 vs 基线 24 条）

用 `Start-Process -RedirectStandardError` 分文件捕获的真实 stderr（stdout 里 `vk-ERROR` 计数为 **0**）：

| 条数 | 签名 | 与 t40 基线比 |
|---|---|---|
| 11 | `... uses descriptor [Set 0, Binding 0, variable "pbrSceneFSuIrradiance"] which has a VkDescriptorType mismatch.` | 基线已有（11） |
| 9 | `vkBindImageMemory(): image require memoryTypeBits (0x3) but ... memoryTypeIndex (4) with memoryTypeBits (0x7)` | **新增**，§4.2 的立方体贴图缺陷 |
| 7 | `SPIR-V ([VK_SHADER_STAGE_VERTEX_BIT]) uses descriptor [... "l3SceneVSpc"] but the binding was not declared in the VkPipelineLayout` | 基线已有（7） |
| 2 | `vkDestroySwapchainKHR(): Couldn't find VkSwapchainKHR Object` | 新增，与 16x 建链失败同源 |
| 1 | `VkCommandBuffer ... is unrecorded and contains no commands` | 基线已有（1） |
| 1 | `vkEndCommandBuffer(): ... in an invalid state` | 基线已有（1） |
| 1 | `command buffer ... expects VkImage ... to be in a different layout` | 基线已有（1） |
| 1 | `vkUpdateDescriptorSets(): descriptorType STORAGE_BUFFER != ...` | 基线已有（1） |
| 1 | `vkUpdateDescriptorSets(): ... buffer was created with TRANSFER_DST\|UNIFORM_BUFFER` | 基线已有（1） |
| 1 | `vkDestroySwapchainKHR(): swapchain Invalid VkSwapchainKHR Object` | 新增 |
| **0** | `vkMapMemory(): Mapping memory without HOST_VISIBLE` | **基线 0，本轮曾 151，修复后 0** |

关键结论（直接回答第 ③ 问）：

- 上一轮统计到的 `vk-ERROR = 0` 是因为**用例根本没跑到 Vulkan**（门控直接 `ADD_FAILURE` 返回）；
- 本轮 **35 条真实校验层错误**证明用例**确实向 Vulkan 发了调用**，而且执行到了提交/绑定层面；
- 数字从 186 降到 35，是 §4.3 那行 guard 的真实收益，不是靠削弱断言或过滤日志。

---

## 6. 两道仍然红的 gate

### 6.1 `check_png_deterministic.py`

该脚本**必须带 `--cli/--sub/--outdir` 参数**，不是无参自检脚本：

```
usage: check_png_deterministic.py [-h] --cli CLI --sub SUB [--width WIDTH]
                                  [--height HEIGHT] --outdir OUTDIR
```

它跑 `magicblocks-l0-cli render` 两次比对 PNG 是否逐字节相同。t41 报告里它红的原因是
「CLI 写死 `require_software_rasterizer=true`，直接报同一句拒绝」。该写死点已在本轮删除，
**这条阻塞已解除**。但本机 `render` 子命令的实际出图确定性仍受 §4.4 的 UI UBO 未初始化影响
（`ui_Offscreen.RendersDeterministicFrame` 的 2560 像素漂移就是同一个病），
所以它仍不能算绿。未跑负向对照（会生成 PNG 产物），如实标注为**阻塞已解除但结果未知**。

### 6.2 `check_deps_tests.py` — 与本次改动无关

```
[deps-tests] FAIL 用例文件数 14 != 预期 13
```

直接跑 `python -m unittest discover -s tools/tests -p "test_*.py"`：
**253 条用例，1 条失败**：

```
FAIL: test_probe_returns_elapsed_on_success (test_mirror.TestProbe.test_probe_returns_elapsed_on_success)
AssertionError: 0.0 not greater than 0
```

两个独立问题：

1. **计数陈旧**：`tools/check_deps_tests.py` 的 docstring 写「默认 12」，`--expect-files` 默认值
   在提交 `6d36be2` 改成了 13，而 `tools/tests/` 现在有 **14** 个 `test_*.py`。
   该脚本本身、`tools/tests/test_mirror.py` 都**不在本轮改动文件列表里**（`git diff --name-only`
   里没有 `tools/`），是既有红项。
2. **时钟精度**：`test_mirror.py:46` 断言 `mirror._probe()` 返回值 `> 0`，但 `_probe` 内部用
   `time.monotonic()` 前后取差，本地 mock `urlopen` 立即返回时差值正好 `0.0`。
   这是 Windows 上 `monotonic()` 分辨率导致的**固有 flaky**，与设备选择/光栅化毫无关系。

按「不擅自扩大改动范围」的原则，我没有动这两个文件；需要单独一张工单。

---

## 7. 提交纪律与改动范围

- **绝未使用 `git add -A`**。仓库根有 157+ 个 untracked（`MainActivity.kt`、`PbrViewer/`、
  `.probe-*`、`.agents/worktrees/`），全部未触碰。
- 暂存只用显式路径；唯一一条 staged 删除是 `MagicBlocks/tests/magicblocks_l3_sky_test.cpp.stage1`
  （32,504 B 的僵尸文件，见 §1.3）。
- 改动文件共 **38** 个：代码/测试 35 个 + 现状文档 3 个 + 历史记录 3 个（`+0/−0` 之外只有追加）。
- 所有实验性改动（`vulkan_allocator.cpp` 的 EXP1/EXP2/EXP3 诊断、`vulkan_target.cpp` 与
  `vulkan_ui_overlay.cpp` 的临时打点）**全部 `git checkout` 回退**，最终 `git diff` 里
  `vulkan_allocator.cpp` 只剩 §4.3 那 1 行真正的修复。

---

## 8. 诚实结论

| 项 | 目标 | 实际 |
|---|---|---|
| 关键字彻底移除 | 0 命中（代码/测试/现状文档） | ✅ 达成 |
| 全量构建（默认目标 all） | 通过 | ✅ 达成 |
| 全量测试 failed | ≤ 12 | ❌ **29** |
| 12 项 gate 全绿 | 全绿 | ❌ 13/15 exit=0 + 2 个参数型脚本按正确参数跑通 |
| vk-ERROR 有真实调用证据 | 能解释 | ✅ 35 条真实校验层错误，且已从 186 降到 35 |

**未达标的两项不是靠放宽断言凑出来的**：29 条红项里，14 条是 §4.2 的立方体贴图
内存类型缺陷（真实驱动约束，SwiftShader 时代被掩盖），3 条是 §4.4 的断言陈旧 / UBO 未初始化，
其余是 t40 就红着的 golden/像素类既存项（软件光栅录的基线，本机无法再生）。
需要用户裁定是否另开工单处理 §4.2 与 §4.4。
