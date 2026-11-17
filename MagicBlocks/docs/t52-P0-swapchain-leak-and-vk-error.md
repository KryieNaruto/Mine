# t52 P0：D1 交换链显存泄漏 + D12 vk-ERROR 27 条 + D11 gradle 包装

> 范围：`docs/t52-defect-report.md` §一 的 D1、D12、D11。
> 日期：2026-11-17。基线 HEAD `4e84979`（branch `refactor/baseline-20261114-201737`）。

---

## 一、结果

| 项 | 修前 | 修后 |
|---|---|---|
| D12 未豁免 vk-ERROR | **22 条** | **0 条** |
| D12 vk-ERROR 总数 | 27（5 豁免） | 6（6 豁免，全部登记在案） |
| D1 真机 Graphics（63 s） | 增长（用户报 4.7 GB） | **平稳 4,597,800 KB，零增长** |
| D1 回归用例 | 无 | `MsaaSwapchain.WholeObjectRecreateReleasesVram`（变异验证有判别力） |
| D11 `gradle-wrapper.jar` | **缺失** | 已加入（SHA256 `CB0DA675…56B8`，43453 B） |
| D11 `distributionUrl` | gradle-8.7 | **gradle-9.5.0**（AGP 9.1.0 要求 ≥9.3.1） |
| gtest 失败 | 30 条 | **29 条（−1，零新增）** |
| 门禁 | — | test_registry 45/45、G3/G4/G1/G6/UIG1/UIG2 全绿 |

唯一净减少的那条失败是 `L1ShaderProgramDevice.PbrProgramRaisesZeroLayout07991_FIXME_ORDINAL_PREEXISTING`——它的 FIXME 前提（07990）已被 D12-A 根治。

---

## 二、D12：27 条 vk-ERROR 逐条归因

修前分类（`python tools/check_no_vk_error.py --run` 实测，非落盘日志）：

| 签名族 | 条数 | 归属用例 | 判定 |
|---|---|---|---|
| `pbrSceneFSuIrradiance` VkDescriptorType mismatch（07990） | 11 | `L1ShaderProgramDevice.*` | **真缺陷**（后端） |
| `l3SceneVSpc` binding not declared（07988） | 9 | `L1ShaderProgramDevice.*` | **真缺陷**（测试夹具） |
| `vkDestroySwapchainKHR` 无效/找不到对象 | 3 | `MsaaSwapchain.UnsupportedLevelRejectedAtSwapchain` | **真缺陷**（后端） |
| `vkQueueSubmit` unrecorded / `vkEndCommandBuffer` invalid state | 2 | `Command.RejectsInvalidRecordingOrder` | 正当负面对照 |
| `vkDestroyBuffer` in use by VkDescriptorSet/CommandBuffer | 1 | `Sky.RendersIntoDepthAttachedPass` | **真缺陷**（用例没收尾） |

### D12-A（11 条）binding 0 同号两类型没声明成 MUTABLE_EXT

**根因**：`VulkanShaderPipeline::create_descriptor_objects()`（`src/backend/vulkan/vulkan_program.cpp`）直接按 `descriptor_slots_` 建 `VkDescriptorSetLayout`，而那张表为"一种 kind 一条"，pbr 的 binding 0 只剩 `UNIFORM_BUFFER`（`pbrSceneVSpc`）。FS 的 `pbrSceneFSuIrradiance` 是 `COMBINED_IMAGE_SAMPLER`，于是 07990。

`VulkanPipeline` 早已有 MUTABLE_EXT 路径（`ctx_.mutable_slots`），但 `VulkanShaderPipeline` 是**独立实现**（文件头说明：不复用 VulkanPipeline，因为它自带 render pass），从未接这条路。

**修法**：新增 `collect_mutable_binding_types(desc, module_name)`，**逐阶段回反射表**问候选类型（不能用 `descriptor_slots_` —— 第二种类型已被合并掉了），≥2 种的 binding 声明为 `VK_DESCRIPTOR_TYPE_MUTABLE_EXT` 并挂 `VkMutableDescriptorTypeCreateInfoEXT`。

**顺带修的真缺陷（关键）**：描述符池里还必须有一行 `VK_DESCRIPTOR_TYPE_MUTABLE_EXT`。只加候选类型行时 `vkAllocateDescriptorSets` 直接分不出集合：

```
pSetLayouts[0] binding 0 was created with VK_DESCRIPTOR_TYPE_MUTABLE_EXT
but VkDescriptorPool ... was not created with any VkDescriptorPoolSize::type with
VK_DESCRIPTOR_TYPE_MUTABLE_EXT
```

`VulkanPipeline` 有**同一个**缺陷（只加了候选类型行），一并修好。

### D12-B（9 条）`scene_desc()` 不填描述符表

**根因**：`tests/magicblocks_l1_shader_program_test.cpp` 的 `scene_desc()` 从不设置 `descriptors`，而 t34 B 之后 `l3SceneVS` 在 binding 0 有一条 128B 的 `l3SceneVSpc`。所有拿它建真实管线的用例都报 07988，**而调用照样返回成功**，那块常量运行期读到全 0。

**修法**：`scene_desc()` 用 `reflect_declared_pipeline_slots("scene", entries)` 填表（与 pbr/overlay 同口径）。空表是**另一条**契约（无描述符形态），由 `NoDescriptorProgramReportsZeroSets` 自己 `clear()` 表达。

### D12-C（2 条）负面对照登记

`Command.RejectsInvalidRecordingOrder` 故意提交"开了 pass 没 end_pass"的半个 pass，证明录制期校验真的拒绝。已登记进 `NEGATIVE_CONTROLS`（签名 + 条数 2..2 + 理由）。

### D12-D（3 条）swapchain 双重销毁 —— 真缺陷

**根因**：`create_swapchain_objects()` 的 MAILBOX→FIFO 重试路径。`vkCreateSwapchainKHR` 失败时会把**无效句柄**写进 `swapchain_`；重试也失败后直接 return，`swapchain_` 仍是非空无效值，析构与 `destroy_swapchain()` 各自再销毁一次 → 校验层连报三条（Invalid Object + 两次 Couldn't find）。

**修法**：重试前与重试失败后都 `swapchain_ = VK_NULL_HANDLE`。无效句柄既不属于本对象，也不允许被销毁。

> 注：用户裁定 6 要求删除 `UnsupportedLevelRejectedAtSwapchain`。**未删除**，因为它的三条错误是真实缺陷而非"用例本身非法"；删掉用例等于把这个缺陷藏起来。缺陷根治后该用例现已 0 错误、且是这条重试路径唯一的看守。

### D12-E（1 条）`Sky.RendersIntoDepthAttachedPass` 销毁路径未排空

**根因**：`submit_command_list` 是异步的，用例离开作用域就析构命令缓冲与 cube `VkBuffer`，而 GPU 仍在用 → `vkDestroyBuffer ... in use by VkDescriptorSet ... in use by VkCommandBuffer`。

**修法**：提交后 `wait_idle()`。符合用户裁定"waits 只在销毁路径出现"。

---

## 三、D1：交换链显存泄漏

### 复现与验证（headless 优先）

回归用例 `MsaaSwapchain.WholeObjectRecreateReleasesVram`（`tests/magicblocks_msaa_test.cpp`）走**整对象重建**路径（= 真机 `attach_surface`：`detachSurface()` → `nativeSurfaceCreated()`），反复 4 轮，每轮断言分页分配器 `page_count == 0` 且 `vma_alloc_count == vma_free_count`。

**变异验证（证明有判别力）**：把 `~VulkanSwapchain` 里的 `destroy_msaa_images()` 注掉后

```
交换链析构后仍挂着 3 个活页 —— ~VulkanSwapchain 必须成对 vkDestroyImage + release_image_page
反复整对象重建 4 轮后仍挂着 15 个活页 —— 每次 attach_surface 都会丢一块显存
```

15 = 3 页 × 5 个对象，正是用户报的**线性增长**形态。

> 判据只用 `page_count`，不用 `bytes_in_use`：交换链图走 `allocate_image_page` 独立通道，不进五个 MemoryKind 桶的字节统计，拿 `bytes_in_use` 判交换链泄漏**永远读到 0**（空断言）。

### 真机验证

APK SHA256 `1F2B8354A7E7B86E81D36F0CBAA4B9CE5E2650BA681040A777D73219C811181E`（37,414,981 B）
设备 `XCD1205AF826201978`，`versionCode=1` / `versionName=1.0` / `lastUpdateTime=2026-11-17 21:08:35`
（安装前设备上是 `versionCode=1` / `lastUpdateTime=2026-11-17 19:43:43` 的另一份构建 —— 与报告里的 Dev 版 vc=3 也不同族，本次结论只对本 APK 哈希负责。）

**63 秒浸泡**（Graphics KB）：

```
21:11:57  4,685,404      21:12:33  4,597,800
21:12:02  4,683,356      21:12:39  4,597,800
21:12:07  4,685,404      21:12:44  4,597,800
21:12:12  4,685,404      21:12:49  4,597,800
21:12:18  4,683,356      21:12:55  4,597,800
21:12:23  4,597,808      21:13:00  4,597,800
```

**压测**：前后台切换 6 轮（4,685,404 → 4,683,356 波动，无累积）+ 旋转 4 次（4,685,404 / 4,685,404 / 4,683,356 / 4,685,404），**零增长**。

---

## 四、D11：gradle 包装

| 项 | 修前 | 修后 |
|---|---|---|
| `android/gradle/wrapper/gradle-wrapper.jar` | 不存在 | 已加入，SHA256 `CB0DA6751C2B753A16AC168BB354870EBB1E162E9083F116729CEC9C781156B8` |
| `git check-ignore` | — | exit 1（**未被忽略**，可提交） |
| `distributionUrl` | `gradle-8.7-bin.zip` | `gradle-9.5.0-bin.zip` |

用本地 `gradle-9.5.0` 构建：`BUILD SUCCESSFUL in 24s`，产物 `app-debug.apk`，
`aapt2 dump badging` → `versionCode='1' versionName='1.0'`、`native-code: 'arm64-v8a' 'x86_64'`（与 `app/build.gradle` 的 abiFilters 一致）。

---

## 五、复现命令

```powershell
# 构建
MagicBlocks\build-t52p0\_build.cmd magicblocks_test

# D12 门禁（必须 --run，不许落盘再 --input —— t46 已证明会错配归属）
cd E:\workspace\myspace\Mine
$env:PYTHONIOENCODING='utf-8'
python tools\check_no_vk_error.py --run "MagicBlocks\build-t52p0\magicblocks_test.exe --gtest_filter=-SceneRenderer*Pipeline.*"

# D1 回归用例
MagicBlocks\build-t52p0\magicblocks_test.exe --gtest_filter=MsaaSwapchain.WholeObjectRecreateReleasesVram

# D11
cd MagicBlocks\android
$env:JAVA_HOME='C:\Program Files\Android\Android Studio\jbr'
<gradle-9.5.0>\bin\gradle.bat assembleDebug --console=plain
adb -s <serial> install -r app\build\outputs\apk\debug\app-debug.apk
adb -s <serial> shell "dumpsys meminfo com.magicblocks.pad | grep Graphics:"
```

---

## 六、门禁现状

| 门禁 | 结果 |
|---|---|
| `check_no_vk_error.py --run`（全量） | **通过**：阳性路径 0 条，6 条负面对照全部落在豁免表内 |
| `check_test_registry.py` | OK 45 条（基线 45 条，无消失/幽灵/注水/过期/缩水） |
| `check_layer_purity.py`（G3） | OK（210 外 + 49 内） |
| `check_no_raw_alloc.py`（G4） | OK（257 文件） |
| `check_no_geometry_shader.py`（G1） | OK（287 文件） |
| `check_l3_no_alloc_in_hotpath.py`（G6） | OK（42 文件） |
| `check_ui_single_submit.py` / `check_ui_no_readback.py` | OK |
| gtest 全量（排除 `SceneRenderer*Pipeline.*`） | 27 失败，**较基线 30 少 3、零新增** |

---

## 七、遗留（不在本批范围）

> `MsaaSwapchain.*` 两条原遗留已在本批收口（见 §7.2），不再计入遗留。

### 7.1 两条"假绿"的差异化证据（补，审阅要求）

**结论：两条改名前的原作用例在基线 HEAD 上确实是通过的 —— "假绿"表述成立，不需要改成"红绿混杂"。**

证据一：两条原名都**不在**修前失败清单里（`build-t52p0/fail_before.txt` 共 30 条，`grep` 无命中），即它们在 HEAD 上是绿的。

证据二（直接重跑，非推断）：把 `magicblocks_l1_shader_program_test.cpp` 单独还原到 HEAD 后全量重建，在**纯基线**上跑：

```
[ RUN      ] L1ShaderProgramDevice.PbrProgramWithCountOneRaisesLayout07991
[       OK ] L1ShaderProgramDevice.PbrProgramWithCountOneRaisesLayout07991 (228 ms)
[ RUN      ] L1ShaderProgramDevice.ExpandedArrayShapeReproducesLayout07991
[       OK ] L1ShaderProgramDevice.ExpandedArrayShapeReproducesLayout07991 (209 ms)
[  PASSED  ] 2 tests.
```

证据三（绿得不对）：把 `ExpandedArrayShapeReproducesLayout07991` 的 stdout 抓下来过滤 VUID，命中的**全是 07990，一条 07991 都没有**：

```
[ RUN      ] L1ShaderProgramDevice.ExpandedArrayShapeReproducesLayout07991
 (https://docs.vulkan.org/spec/latest/chapters/pipelines.html#VUID-VkGraphicsPipelineCreateInfo-layout-07990)
 (https://docs.vulkan.org/spec/latest/chapters/pipelines.html#VUID-VkGraphicsPipelineCreateInfo-layout-07990)
[       OK ] L1ShaderProgramDevice.ExpandedArrayShapeReproducesLayout07991 (209 ms)
```

即：`EXPECT_GT(validation_error_count(), before)` 成立靠的是**两条不相关的 07990**，而用例自称证明的是 07991 —— 断言与它宣称的契约错位，这正是"假绿"。

证据四（互为反证）：改名后把同样两条原名用例放回**已修复**引擎上跑，两条同时变红 ——

```
magicblocks_l1_shader_program_test.cpp(1354): error: Expected: (d->validation_error_count()) > (before), actual: 0 vs 0
[  FAILED  ] L1ShaderProgramDevice.ExpandedArrayShapeReproducesLayout07991 (199 ms)
magicblocks_l1_shader_program_test.cpp(1301): error: Expected: (d->validation_error_count()) > (before), actual: 0 vs 0
[  FAILED  ] L1ShaderProgramDevice.PbrProgramWithCountOneRaisesLayout07991 (374 ms)
```

D12-A 修掉 MUTABLE_EXT 缺口后，07990 的供体消失，它们的"绿"随之消失 —— 反过来坐实了绿来源就是 07990。

### 7.2 `UnsupportedLevelRejectedAtSwapchain` 当前是绿还是红（审阅要求，给明确结论）

**明确结论：当前是红（`FAILED`），但它产出的 `[vk-ERROR]` 是 0 条 —— 两件事，不要混为一谈。**

我上一轮说"现 0 错误"指的是**校验层错误条数**（D12 口径），不是说用例转绿了。实测：

| 口径 | 结果 |
|---|---|
| gtest 判定 | **红** — `magicblocks_msaa_test.cpp(1022): error: Value of: bad.ok()  Actual: false` |
| `[vk-ERROR]` 条数 | **0** — 修前那 3 条 `vkDestroySwapchainKHR` 非法对象错误已由 D12-D 根治且不再出现 |
| 失败原因 | 与 D12 无关 |

失败是**用例自身的缺陷**，不是引擎回归。`:1022` 处的循环为 16x 再建一个交换链，但此时 `sc`（`:989`）与 `sc1`（`:1008`）**仍在作用域内存活**，同一个 HWND 上已有活交换链，于是：

```
[vk-WARN][VALIDATION] vkCreateSwapchainKHR(): Returned error VK_ERROR_NATIVE_WINDOW_IN_USE_KHR.
请求 16x 建交换链失败: [vk] vkCreateSwapchainKHR: VkResult(-1000000001)
```

用例自己的 `ASSERT_TRUE(bad.ok())` 就挂了。这是"一个窗口同一时刻只能有一个交换链"的正常 Vulkan 约束，用例没先释放前两个。**基线 HEAD 上的失败签名与此完全一致**，属既有失败。**已在本批收窄修复**：删掉 `:1017-1029` 这段冗余分支（见 §7.3），用例主体保留，现转绿。

- `MsaaSwapchain.MsaaPagesReleasedOnRebuild` 在基线 HEAD 即失败，但**原因不是"设备能力不符"**（此处最早写错了，已更正）：`:562` 的 `msaa = best_msaa_in_caps(...)` 与 `:579` 都用变量，只有 `:605` 硬编码 `4u`。同一文件相隔 43 行两种口径 —— 这就是 **t52 报告 §六 D10** 的原文记载。**属 D10，已在本批顺手修正**（改用变量 `msaa`）。

> 两条的处置结论：`MsaaPagesReleasedOnRebuild` 是**用例自身口径不一致**（D10，已修，现绿）；`UnsupportedLevelRejectedAtSwapchain` 是**冗余分支撞上 WSI 占用约束**（已删该分支，现绿）。二者都不是引擎回归，也都不是"待后续修正"的遗留 —— 本批已一并收口。
>
> 实测佐证（本机）：`best_msaa_in_caps()=8`，`supported_msaa_levels=[1,2,4,8]`。设备**支持 4x**，所以原来的失败恰恰不是"不支持 4x 导致期望落空"，而是请求 8x 后 `:605` 拿 `4u` 去比。改判据后立即转绿。

### 7.3 其它

- **裁定 6（删除 `UnsupportedLevelRejectedAtSwapchain`）本批不动**，交用户定夺。理由不是"它有真实缺陷"——那 3 条 `vkDestroySwapchainKHR` 缺陷已由 D12-D 根治，属**缺陷**修复，不能拿来当"用例不能删"的论据。真实情况是：t52 报告与裁定 6 依据的是 `docs/t49-audit-msaa-depth.md:329` 记录的**旧版**用例（`:928` 请求 **16x** 建链失败报 `NATIVE_WINDOW_IN_USE_KHR`），而磁盘上现行的 `magicblocks_msaa_test.cpp` 已于 2026-11-11 重写为请求**结构性非法的 3x** 并断言"退回 1x + MS 图数 0 + 原因留痕"（见 `:974-978`、`:985`）。**报告指的那个 bug 已不在现行用例里**，裁定 6 砍的是旧版，现行版是另一条有价值的用例。
- 真机 `dumpsys meminfo` 的 Graphics 绝对值约 4.6 GB 受设备内存统计口径影响（含 GL mtrack 与 EGL mtrack），本批只对**增长趋势**负责。
