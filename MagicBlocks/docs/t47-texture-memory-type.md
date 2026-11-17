# t47 —— 2D 纹理图像绑定忽略 `memoryTypeBits`（VUID-vkBindImageMemory-memory-01047）

- 任务：t46（用户裁定「1. 修复」）
- 分支：`refactor/baseline-20261114-201737`
- 前置：`ed2d55c`（t43/t44 立方体贴图）、`ae78a0f`（t46 门控分流）
- 改动提交：见本报告同批提交（3 个文件，+265 / −26）

---

## 1. 缺陷本体

`VulkanTexture::create_image_object()` 建好 `VkImage` 之后，把它绑到
`MemoryKind::Texture` **桶页**上按 `id_.offset` 定位：

```cpp
// t47 之前（vulkan_texture.cpp）
Status s = bind_image_memory(ctx_.device, vk_image_, id_);
```

这一步**从不问 VkImage 自己要什么**。全仓没有任何 `vkGetImageMemoryRequirements`
调用被用在这条路径上。校验层报：

```
[vk-ERROR][VALIDATION] vkBindImageMemory(): image require memoryTypeBits (0x3)
  but (VkDeviceMemory 0xd000000000d) was allocated with memoryTypeIndex (4)
  with memoryTypeBits (0x7).
VUID-vkBindImageMemory-memory-01047
```

### 为什么桶页必然选到非法类型

| 内存类型 | flags | 堆 |
|---|---|---|
| type0 | `0x0` | 1 |
| type1 | `0x1` (DEVICE_LOCAL) | 0 |
| type2 | `0x6` (HOST_VISIBLE\|HOST_COHERENT) | 1 |
| type3 | `0xe` | 1 |
| **type4** | `0x7` (DEVICE_LOCAL\|HOST_VISIBLE\|HOST_COHERENT) | 0 |

- 图像自己只允许 `memoryTypeBits = 0x3` → 合法类型只有 **type0 / type1**。
- 桶页由 `alloc_page_storage()` 申请，那里**没有 VkImage 可参照**，所以
  `req.memoryTypeBits` 恒为 `0xFFFFFFFF`（源码注释原话：「页是后端自造的裸内存，
  不对应任何 VkBuffer/VkImage，所以『全部内存类型都允许』」），同时
  Host 分支硬性要求 `HOST_VISIBLE|HOST_COHERENT`（`0x6`）。
- VMA 于是在「无类型限制 + 必须含 0x6」里挑中 **type4**（flags `0x7`）。
- 绑定那一刻才拿到 `0x3` 的约束 → 交集为空 → 违反 01047。

**这是「静默」的**：没有任何单测因此变红（校验层之外没人检查绑定合法性），
所以它能一直活到 t43 才被顺带发现、t45 才被确证。

---

## 2. 方案选择：为什么是 A，不是 B

| | 方案 A（采用） | 方案 B（否决） |
|---|---|---|
| 做法 | 2D 纹理另要一张**按真实 `VkMemoryRequirements` 申请的专用图像页**，与立方体贴图（t44）同路 | 让**桶页本身**满足图像的 `memoryTypeBits` |
| 否决/采纳理由 | 见下 | 见下 |

### 方案 B 被否决的硬理由

1. **桶页的创建入口拿不到图像的约束。**
   `reserve_pages(MemoryKind kind, u32 count)` 是桶页的**唯一**创建者，签名里没有
   任何 `memoryTypeBits` 参数。调用方预取页的时候，纹理对象往往还没建
   （`sky_cli` 是先 `reserve_pages(Texture, 4)` 再加载立方体贴图）。
   分配器在页创建时刻**结构上不可能**知道将来要绑什么图像。
2. **给桶页加约束会污染整个桶。**
   `MemoryKind::Texture` 桶不止服务 2D 纹理；一旦把桶页收窄到「图像合法类型」，
   所有该桶用户都得接受更差的落点，而其中大部分根本不绑 VkImage。
3. **想让它"恰好"成立的代价是放弃 Host 可见。**
   就算把约束前馈进去，NVIDIA 上「`bits=0x3` ∩ 含 `HOST_COHERENT`」= **空集**，
   `vmaAllocateMemory` 直接 `VK_ERROR_FEATURE_NOT_PRESENT` —— 这不是分配失败，
   是"这个请求永远不可能成立"。想留 `HOST_VISIBLE` 就只能放宽 `HOST_COHERENT`，
   那是另一条未经验证的路，且与 t42 修掉的 `vkMapMemory` VUID-00682 直接冲突。

### 方案 A 的代价（如实登记）

纹理**失去桶内子分配**，改为**一张纹理 = 一张专用页**。
`allocate_image_page` 每次是一次 `vmaAllocateMemory`，因此：

- 2D 纹理的 `vma_alloc_count` 从「共享 8 MiB Host 页里的一个 64 KiB 槽」
  变成「每张纹理一次整页分配」；
- 页数随之上升（典型 2D 纹理很小，一页只装一张）。

这是有意的取舍：**正确性 > 分配密度**。VUID-01047 是内存安全级别的违规，
不能用"省几页"去换。另外这条路的"每张图一整块"本来就是 `allocate_image_page`
的既有语义（`vulkan_target.cpp` 的离屏附件、`vulkan_cubemap.cpp` 的立方体贴图都这么用），
不是为 t47 新造的机制。

---

## 3. 实现要点

### 3.1 `allocate_image_backing()`（新）

```cpp
VkMemoryRequirements mem{};
vkGetImageMemoryRequirements(ctx_.device, vk_image_, &mem);   // ← t47 之前没有这一步
req.size = mem.size;
req.alignment = mem.alignment;
req.memory_type_bits = mem.memoryTypeBits;    // ← 真实约束前馈给 VMA
req.device_local = true;
paging->allocate_image_page(req) → bind_image_page() → sync_page_memory()
```

`device_local = true` 的理由与 t44 **同源但表述需要修正**：
t43 报告里写的「`device_local=true` 能成是因为 type1 满足 `DEVICE_LOCAL`」是**错的**。
正确机制是：`VMA_MEMORY_USAGE_GPU_ONLY` 的 `FindMemoryPreferences` 只做
`preferredFlags |= DEVICE_LOCAL`，**从不碰 `requiredFlags`**
（`vk_mem_alloc.h:4298-4303`）。所以 **`HOST_COHERENT` 是不是硬约束**才是分水岭：

- Host 分支把 `HOST_VISIBLE|HOST_COHERENT` 放进 `requiredFlags` → 候选集为空 → 必然失败；
- GPU_ONLY 分支把 `DEVICE_LOCAL` 放进 `preferredFlags` → `bits=0x3` 时落到
  type1(`flags=0x1`)，**绑定必然合法**。

（顺带纠正 t43 报告的一个归因：当时探针里那行 `dl=1` 来自
`vulkan_target.cpp:82` 的离屏附件，不是立方体贴图；每个调用点传的
`(bits, dl)` 组合都不同，只有立方体贴图的 `(0x3, false)` 是空交集。）

### 3.2 像素走 Staging scratch

`id_` 那个 Texture 桶子块**不再被 VkImage 绑定**，它现在是「CPU 侧像素影子」
（整级替换语义 + 软件态读回）。设备态像素必须先落到一块 Staging scratch，
再由 `submit_pending()` 的 `vkCmdCopyBufferToImage` 搬进图像：

1. 图像页是 `DEVICE_LOCAL`，CPU 映射不上；
2. 就算能映射也没用 —— `VkImage` 是 `OPTIMAL` tiling，CPU 按紧凑行序写进去的
   字节与 GPU 眼中的排布无关。

scratch **覆盖一整条 mip 链、只切一次、反复复用**（不是每级一块、也不是每次一块）：
分配器子块粒度 64 KiB（裁定 3），按级切会把 Host 页（8 MiB = 128 槽）迅速吃光。
这与 t44 立方体贴图「六面共用一块 scratch」是同一手法。

### 3.3 两个伴随修复（都是 t47 引入的真实缺陷，不是顺手改）

- **`readback_rgba8` 前先 `submit_pending()`。**
  以前 `upload()` 直接写进纹理子块，而 VkImage 恰好绑在同一块内存上 ——
  于是"没 flush"与"flush 过"读到的字节一样，**读回替上传兜了底**。
  t47 把两者内存分开后，不 flush 就读回会拿到从未写入的图像内容
  （实测 memcmp 第 1 个字节就不等）。现在读回前把排队写入落地；
  调用方显式 `flush()` 过则队列已空，这一步是空操作，不多一次 fence 往返。
- **`Texture.CreateUploadAndReadbackRoundTrip` 显式预取 Staging 页。**
  设备态上传现在要用 Staging 桶的 scratch，而分页分配器的铁律是
  `allocate()` 从不自己触发 VMA。t47 之前纹理上传是这条铁律的唯一例外
  （它拿自己的 HostVisible 子块当暂存），现在不是了。
  该用例本来就在断言之后为读回预取 Staging，只是晚了 4 行 —— 把它提到上传之前，
  并在注释里写明"同一条契约现在同时覆盖上传与读回"。

**没有**做的事：不改金标准、不放宽任何断言、不碰
`tools/check_no_vk_error.py` 的豁免表（那是 t45/t46 的领域）。

---

## 4. 正反对照（原始输出）

**对照方法**：`git stash` 掉全部改动 → 干净重建 → 跑同一条用例 → `git stash pop` 还原。
这是 **A/B 对照**，不是"看日志猜"。

### 反：还原缺陷后（基线 `ae78a0f` + 无 t47 改动），`--gtest_filter=Texture.*`

```
[ RUN      ] Texture.CreateUploadAndReadbackRoundTrip
[       OK ] Texture.CreateUploadAndReadbackRoundTrip (187 ms)      ← 用例照样绿
[ RUN      ] Texture.RejectsInvalidDescAndDepthReadback
[       OK ] Texture.RejectsInvalidDescAndDepthReadback (83 ms)
[  PASSED  ] 2 tests.
```

**这正是缺陷的要害：用例全绿，违规照发。** 校验层同时报：

```
[vk-ERROR] 次数 : 2          （vkBindImageMemory 字符串出现 4 次 = 2 条 × 2 行）
```

```
[vk-ERROR][VALIDATION] t=167007288015 vkBindImageMemory(): image require memoryTypeBits (0x3)
  but (VkDeviceMemory 0xd000000000d) was allocated with memoryTypeIndex (4)
  with memoryTypeBits (0x7).
The Vulkan spec states: memory must have been allocated using one of the memory types
  allowed in the memoryTypeBits member of the VkMemoryRequirements structure returned
  from a call to vkGetImageMemoryRequirements with image
  (https://docs.vulkan.org/spec/latest/chapters/resources.html#VUID-vkBindImageMemory-memory-01047)
[vk-ERROR][VALIDATION] t=167007378840 vkBindImageMemory(): ... (同上，第 2 条)
```

### 正：应用 t47 后，同一条 `--gtest_filter=Texture.*`

```
[       OK ] Texture.CreateUploadAndReadbackRoundTrip (182 ms)
[       OK ] Texture.RejectsInvalidDescAndDepthReadback (80 ms)
[  PASSED  ] 2 tests.

vk-ERROR 次数 : 0  (其中负面对照豁免 0,未豁免 0)
结果: 通过 —— 阳性路径零 [vk-ERROR];负面对照 0 条全部落在豁免表内
```

`vkBindImageMemory` 计数：**4 → 0**。

### 全量对照

| 指标 | 基线 `ae78a0f` | t47 后 | 变化 |
|---|---|---|---|
| 用例通过 | **901** | **904** | **+3** |
| 用例失败 | **18** | **15** | **−3** |
| `[vk-ERROR]` 总数 | **47** | **27** | **−20** |
| 其中 `vkBindImageMemory` | **20**（10 条独立错误 × 2 行） | **0** | **−20** |
| 未豁免 vk-ERROR（门禁口径，`--run` 逐组） | 35（t45/t46 记录） | **27** | −8 |

> 失败的 18 → 15 是**同一集合减去 3 条**，这 3 条正是被 01047 拖红的：
> `PipelineSampledTexture.RejectsOutOfRangeSlot`、
> `PipelineSampledTexture.RecordsIntoCommandStream`、
> `DescriptorSlots.FlushedTextureDrawsWithoutLayoutError`。
> 其余 15 条与基线**逐名一致**（`SteadyState.*` 在基线与 t47 后**都红**，不属于变化）。
> **没有新增红**，也没有删改任何一条既有判据。

---

## 5. 验证命令与结果

### 测试

```
# 干净重建（改过头文件，必须 -t clean；t44 踩过陈旧目标文件的坑）
cd MagicBlocks/build-t1merge
cmd /c "vcvars64.bat && ninja -t clean && ninja"        # 153/153，11 个 exe 全出

magicblocks_test.exe
  [==========] 920 tests from 116 test suites ran.
  [  PASSED  ] 904 tests.
  [  FAILED  ] 15 tests
  exit=1
```

连跑两次结果一致（904 / 15，无崩溃）。

### 13 道门控

| # | 门控 | 结果 |
|---|---|---|
| 1 | `check_deps_tests.py` | exit 0 —— 14 个文件与清单一致，`ran=266 failed=0 skipped=0`（t46 修好） |
| 2 | `check_evidence_area.py` | exit 0 —— **跳过，不是通过** |
| 3 | `check_l3_command_parity.py` | exit 0 —— G8 42 文件解耦 |
| 4 | `check_l3_no_alloc_in_hotpath.py` | exit 0 —— G6 42 文件零堆分配 |
| 5 | `check_l3_no_gameplay_names.py` | exit 0 —— G7 42 文件 |
| 6 | `check_layer_purity.py` | exit 0 —— G3 backend 外 210 / 内 49 |
| 7 | `check_no_geometry_shader.py` | exit 0 —— G1 287 文件 |
| 8 | `check_no_raw_alloc.py` | exit 0 —— G4 257 文件零裸分配 |
| 9 | `check_offscreen_first.py` | exit 0 —— R1 |
| 10 | `check_scene_no_clock.py` | exit 0 —— L2 14 文件 |
| 11 | `check_test_registry.py` | exit 0 —— 45 条与基线一致 |
| 12 | `check_ui_no_readback.py` | exit 0 —— UIG1 |
| 13 | `check_ui_single_submit.py` | exit 0 —— UIG2 |

需要参数的两道：

```
# vk-ERROR 门控：必须用 --run（门禁按 [ RUN ] 归属错误，
# 而 stdout/stderr 是两条独立流、无法可靠交错，落盘后再喂 --input 会误归属）
python tools/check_no_vk_error.py --run ".../magicblocks_test.exe --gtest_filter=Texture.*"
  → vk-ERROR 次数 : 0 (未豁免 0)  结果: 通过

python tools/check_no_vk_error.py --run ".../magicblocks_test.exe --gtest_filter=DescriptorSlots.*"
  → vk-ERROR 次数 : 3 (负面对照豁免 3, 未豁免 0)  结果: 通过
    ✓ UnflushedTextureDrawRaisesLayoutError 命中 1 条(期望 1..1)
    ✓ WrongDescriptorTypeIsObservable       命中 2 条(期望 2..2)

# PNG 确定性
python tools/check_png_deterministic.py --cli .../magicblocks-l3-cli.exe \
    --sub paint --width 64 --height 64 --outdir <tmp>
  → 通过: 'paint' 确定性(scha256=a40df948cc881cca...)   exit=0
```

---

## 6. 遗留问题（本任务范围外，如实登记）

1. **`[vk-ERROR]` 未归零（27 条）。** t47 只根治 `vkBindImageMemory`。
   剩下 27 条是另外四类缺陷：`vkCreateGraphicsPipelines` 18 条
   （`l3SceneVSpc` binding 未声明 / `pbrSceneFSuIrradiance` descriptorType 不匹配）、
   `vkDestroySwapchainKHR` 3 条、`vkQueueSubmit` 2 条、`vkUpdateDescriptorSets` 2 条、
   `vkEndCommandBuffer` 1 条、`vkDestroyBuffer` 1 条。
2. **`vk-ERROR` 门禁落盘后喂 `--input` 会误归属。** stdout 与 stderr 是两条独立流，
   gtest 行没有 `t=`，无法交错；门禁按"最近一条 `[ RUN ]`"归属，会把全部错误塞给
   最后一个含匹配名的用例。**必须用 `--run`。** 这是门禁自身的既有局限，未在本任务修改。
3. **`SteadyState.*` 两条用例在基线与 t47 后都红**，与 t47 无关，只是既有债。
4. **15 条失败全部是 t47 之前就存在的**（金标准类、descriptor 类、MSAA 类、SteadyState 类），
   本任务**没有新增红**，也没有修它们。
5. **`allocate_image_page` 的 `device_local=false` 分支存在与 t47 同构的隐患**：
   它把 `HOST_VISIBLE|HOST_COHERENT` 放进 `requiredFlags`，若调用方传入真实
   `memoryTypeBits`（如图像的 `0x3`）且该平台无「bits 内且含 0x6」的类型，
   会直接 `VK_ERROR_FEATURE_NOT_PRESENT`。当前 5 个调用点里传 `false` 的都是
   buffer（读回缓冲 / 自检索引），buffer 的 bits 通常宽松，暂未暴露。
   建议后续统一收敛到「required 只放 HOST_VISIBLE」。
