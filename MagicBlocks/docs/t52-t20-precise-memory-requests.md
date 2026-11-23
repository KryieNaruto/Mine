# T52 · t20 精确内存请求 —— 全量分配清单与四项治理

> 状态：**①②③④ 四项全部完成实测 + D1 已定案**。
> ② 否决（不省反涨）、① 否决（小则 OOM、大则更贵）、③ 三组持平且 `gpufix=1` 显存更贵、④ 无泄漏无需改动。
> **D1 结案为【已知约束】：4.2 GB 的持有者是 `/dev/mali0` 的 17×256 MB 段，与我们资源量基本无关（见 §7.2）。**
> 真机在测量窗口后半段曾被第三方 DEBUG 应用 `com.dsh.pbrviewer` 占用（BUSY，48~63% CPU），
> 未获授权处置，等待空闲。**所有未测项一律留空，不填估计值。**

- 任务：t20（显存重复分配定位者）
- 真机：`XCD1205AF826201978`，Mali-G57 MC2 / MT8781，Android Vulkan 1.1.177，UMA
- APK：`SHA256=8F77E4244277E9D25A6E2E2A17309CC90AF7BCF53B878D5C26B19F9A0D504109`
  （`versionCode=1`，`lastUpdateTime=2026-11-20 11:59:36`，`primaryCpuAbi=arm64-v8a`）
- 构建方式：`gradle clean assembleDebug --offline`（**增量构建产出异常 APK，必须 clean**）
- 工作树状态：**未提交**，diff 留在工作区（见 §6）

---

## §1 全量分配清单（19 条，真机实测）

两次独立冷启（`base-r1` / `base-r2`）读数**字节一致**，下表取自 one 轮，两轮无差异。

### 1.1 设备内存类型（先看这张，否则下面的 `type=` 无从解释）

| Type | propertyFlags | 字节数 | 含义 |
|---|---|---|---|
| 0 | `0x7` = DEVICE_LOCAL \| HOST_VISIBLE \| HOST_COHERENT | — | **全部 640 MB 落这里** |
| 1 | `0xb` = DEVICE_LOCAL \| HOST_VISIBLE \| HOST_CACHED | 0 | 未使用 |
| 2 | `0x11` = DEVICE_LOCAL \| LAZILY_ALLOCATED | 0 | 未使用（② 要用） |

**本机没有"纯 DEVICE_LOCAL、CPU 不可见"的类型。** 这一点决定了 ③ 的形态：
"不要 HOST_VISIBLE" 在本机物理上办不到，只能在 Type 0 / Type 1 之间选。

### 1.2 逐条清单

| # | name | 大小 KB | Type | 请求 usage | req flags | pref | 实际 flags | 用途 | 真需 CPU |
|---|---|---|---|---|---|---|---|---|---|
| 0 | buffer.Vertex#0 | 65,536 | 0 | GPU_ONLY | 0x1 | 0x0 | 0x7 DL\|HV\|HC | 顶点 | **否** |
| 1 | buffer.Index#1 | 65,536 | 0 | GPU_ONLY | 0x1 | 0x0 | 0x7 | 索引 | **否** |
| 2 | buffer.Staging#2 | 8,192 | 0 | CPU_TO_GPU | 0x6 | 0x0 | 0x7 | staging | **是** |
| 3 | staging#3 | 1 | 0 | CPU_TO_GPU | 0x6 | 0x0 | 0x7 | staging | 是 |
| 4 | staging#4 | 0 | 0 | CPU_TO_GPU | 0x6 | 0x0 | 0x7 | staging | 是 |
| 5 | buffer.Texture#5 | 8,192 | 0 | CPU_TO_GPU | 0x6 | 0x0 | 0x7 | 纹理 | 是 |
| 6 | image#6 | 260 | 0 | GPU_ONLY | 0x1 | 0x0 | 0x7 | 其他 | 否 |
| 7 | image#7 | 6 | 0 | GPU_ONLY | 0x1 | 0x0 | 0x7 | 其他 | 否 |
| 8 | image#8 | 24 | 0 | GPU_ONLY | 0x1 | 0x0 | 0x7 | 其他 | 否 |
| 9 | image#9 | 6 | 0 | GPU_ONLY | 0x1 | 0x0 | 0x7 | 其他 | 否 |
| 10 | image#10 | 6 | 0 | GPU_ONLY | 0x1 | 0x0 | 0x7 | 其他 | 否 |
| 11 | image#11 | 6 | 0 | GPU_ONLY | 0x1 | 0x0 | 0x7 | 其他 | 否 |
| 12 | image#12 | 6 | 0 | GPU_ONLY | 0x1 | 0x0 | 0x7 | 其他 | 否 |
| 13 | swapchain.ms#13 | 48,600 | 0 | GPU_ONLY | 0x1 | 0x0 | 0x7 | MSAA 颜色 | **否** |
| 14 | swapchain.ms#14 | 48,600 | 0 | GPU_ONLY | 0x1 | 0x0 | 0x7 | MSAA 颜色 | **否** |
| 15 | swapchain.ms#15 | 48,600 | 0 | GPU_ONLY | 0x1 | 0x0 | 0x7 | MSAA 颜色 | **否** |
| 16 | swapchain.ms#16 | 48,600 | 0 | GPU_ONLY | 0x1 | 0x0 | 0x7 | MSAA 颜色 | **否** |
| 17 | swapchain.depth#17 | 24,300 | 0 | GPU_ONLY | 0x1 | 0x0 | 0x7 | 深度 | **否** |
| 18 | swapchain.depth#18 | 24,300 | 0 | GPU_ONLY | 0x1 | 0x0 | 0x7 | 深度 | **否** |
| 19 | swapchain.depth#19 | 24,300 | 0 | GPU_ONLY | 0x1 | 0x0 | 0x7 | 深度 | **否** |
| 20 | swapchain.depth#20 | 24,300 | 0 | GPU_ONLY | 0x1 | 0x0 | 0x7 | 深度 | **否** |

（`#` 列是审计行的出现序，共 21 行；VMA stats 里 `allocs=19` 是因为 2 条 staging
落在 `create_resources` 采样点、且其中 1 条释放后不计入 swapchain 采样点。两套口径
在 §1.4 里对齐。）

### 1.3 两条 SUMMARY（脚本自动算的）

```
[ALLOC] create_resources SUMMARY count=5 totalReq=139265KB devlocalReq=131072KB needCpu=8193KB 白要HOST_VISIBLE=131072KB
[ALLOC] swapchain      SUMMARY count=16 totalReq=300110KB devlocalReq=291918KB needCpu=8192KB 白要HOST_VISIBLE=291918KB
```

**"白要 HOST_VISIBLE" 合计 = 131,072 + 291,918 = 422,990 KB。**
这就是"用途根本不需要 CPU 访问、却拿到了 CPU 可见内存"的量：
顶点 65,536 + 索引 65,536 + MSAA 颜色 194,400 + 深度 97,200 = 422,672，余数落在
image#6-12 等小图上。

### 1.4 块级几何（VMA stats JSON）

```
pool Type 0  PreferredBlockSize=268435456
  block[0] 128 MB  Unused=0 KB       Allocations=2
     buffer.Vertex#0 64 MB @0 / buffer.Index#1 64 MB @64MB
  block[1] 256 MB  Unused=2,442 KB   Allocations=15
     buffer.Staging#2 8 MB / buffer.Texture#5 8 MB / image#6 260 KB / image#7,9-12 6,912 B
     image#8 25,344 B / 未命名填充 1,280 B ×5 / swapchain.ms#13-16 49,766,400 B ×4
     swapchain.depth#17-18 24,883,200 B ×2 / 未命名 2,490,368 B
  block[2] 256 MB  Unused=213,544 KB Allocations=2      ← 浪费就在这里
     swapchain.depth#19 24,883,200 B / swapchain.depth#20 24,883,200 B
     未命名空洞 218,669,056 B (208.5 MB)
UnusedRangeSizeMax = 218,669,056 B = 208.5 MB
```

块/页倍数：`create_resources` 282%、`swapchain` 149%。即**每 1 字节真实需求对应
1.49~2.82 字节的 VkDeviceMemory**。

---

## §2 LAZILY_ALLOCATED 探针与 ② memoryless —— **能力通过，实测否决（不采用）**

能力探针全部通过，代码也真的生效了，**但真机实测两个口径同向变差**。

### 实测数据（同一设备、同一解锁条件）

| 口径 | 不打开 memoryless | 打开 memoryless | 变化 |
|---|---|---|---|
| VMA `blockBytes` | 655,360 KB | **786,432 KB** | **+128 MB** ❌ |
| VMA `unusedBytes` | 215,985 KB | **347,057 KB** | **+131 MB** ❌ |
| VMA `blocks` | 3 | **4** | +1 ❌ |
| `GL mtrack` | 4,600,332 KB | **4,629,956 KB** | **+29,624 KB** ❌ |
| `allocs` | 19 | 19 | 0 ✅ |

memoryless 打开时的 VMA 明细：
```
swapchain total      allocs=19 blocks=4 blockBytes=786432KB allocationBytes=439374KB unusedBytes=347057KB
swapchain memoryType[0] allocs=11 blocks=2 blockBytes=393216KB allocationBytes=147774KB unusedBytes=245441KB
swapchain memoryType[2] allocs=8  blocks=2 blockBytes=393216KB allocationBytes=291600KB unusedBytes=101616KB
```

**291,600 KB 精确落进了 Type 2（LAZILY_ALLOCATED）** = MSAA 194,400 + 深度 97,200 →
**能力层面完全成立，`swapchain.ms#13-16` 与 `swapchain.depth#17-20` 确实变成了 memoryless 图像。**

### 为什么还是更贵

1. memoryless 图像**仍按 `PreferredBlockSize`（192 MB）预留逻辑块**，Type 2 那两个块里
   `unusedBytes=101,616 KB` 全是浪费；
2. **驱动的 LAZILY 分配并没有真的按需释放物理页** —— `GL mtrack` 是硬证据：它涨了 29,624 KB。

⇒ 在 UMA + Mali-G57 MC2 这个驱动上，给交换链 MSAA/深度加 `TRANSIENT_ATTACHMENT`
**不能降低实际驻留，反而更贵**。

### 处置

- `allow_transient_attachment` 默认 `false`，**两处调用点都显式传 `false`**；
- 代码路径**保留**（三道闸门 + 降级日志 + 回落重试），并在
  `vulkan_swapchain.cpp` 的调用点上方注释实测数据表 —— 换驱动/换设备时改回 `true`
  即可复测，不必重写；
- 这是"精准请求内存"的一次**有价值的否证**，已写入 §5【已证实】。

### 【重要】不要写成"预期会省"

本报告初稿曾写"物理驻留可能下降（LAZILY 由驱动按需分配）"。**实测没有下降。**
凡是"memoryless 省物理内存"的说法在本机均**不成立**。

### 2.1 设备类型（探针）：能力全部具备

原计划"若不支持就如实报不支持"，实测结果是**全部支持**。

```
[LAZY] memoryType[0] heap=0 flags=0x7|DEVICE_LOCAL|HOST_VISIBLE|HOST_COHERENT
[LAZY] memoryType[1] heap=0 flags=0xb|DEVICE_LOCAL|HOST_VISIBLE|HOST_CACHED
[LAZY] memoryType[2] heap=0 flags=0x11|DEVICE_LOCAL|LAZILY_ALLOCATED   ← 存在
```

### 2.2 逐格式 `VK_FORMAT_FEATURE_TRANSIENT_ATTACHMENT_BIT`

| 格式 | 角色 | optimalTilingFeatures | TRANSIENT_ATTACHMENT | COLOR_ATT | DEPTH_STENCIL_ATT |
|---|---|---|---|---|---|
| R8G8B8A8_UNORM | msaa-color | `0x6dd83` | **1** | 1 | 0 |
| B8G8R8A8_UNORM | msaa-color | `0x6dd83` | **1** | 1 | 0 |
| R16G16B16A16_SFLOAT | msaa-color | `0x6dd83` | **1** | 1 | 0 |
| D16_UNORM | depth | `0xde01` | **1** | 0 | 1 |
| D24_UNORM_S8_UINT | depth | `0xde01` | **1** | 0 | 1 |
| D32_SFLOAT | depth | `0xde01` | **1** | 0 | 1 |

**六个格式全 1。** `swapchain` 实际用的是 `R8G8B8A8_UNORM`（颜色）+ `D16_UNORM`（深度），
两者都支持 → ② 的可回收上限 **291,600 KB 是真实存在的**（MSAA 194,400 + 深度 97,200）。

### 2.4 头文件缺失记录（防止后人重踩）

- `VK_FORMAT_FEATURE_TRANSIENT_ATTACHMENT_BIT`：**NDK sysroot `vulkan_core.h` 里没有**
  （`ndk\28.2.13676358\...\vulkan\vulkan_core.h`，grep 零命中）。用字面值
  `0x00000400u`，出处写在代码注释里。
- `VkPhysicalDeviceFeatures::lazilyAllocated`：**不存在**（`error C2039`）。
  memoryless 能力由「memoryType 的 LAZILY_ALLOCATED 位」+「格式的 TRANSIENT_ATTACHMENT 位」
  共同决定，不是 feature 开关。
- `VK_IMAGE_USAGE_TRANSIENT_ATTACHMENT_BIT`（0x40）与
  `VK_MEMORY_PROPERTY_LAZILY_ALLOCATED_BIT`（0x10）**都有定义**。

### 2.5 resolve 路径核查（② 原本的风险点，结论仍然有效）

**结论：帧内 resolve 用的是 `pResolveAttachments`（render pass 内隐式 resolve），
不是 `vkCmdResolveImage`，也不采样、不拷贝 MSAA 图。**

证据：
- `vulkan_draw.cpp:209` `VkAttachmentReference resolve_ref{1, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};`
  `:214` `sub.pResolveAttachments = resolve ? &resolve_ref : nullptr;`
- `vulkan_pass.cpp:99` / `vulkan_pipeline.cpp:1758` 同样写法，三处一致。
- 全仓 grep `vkCmdResolveImage`：**零命中**。
- 交换链 MSAA 建图（`vulkan_swapchain.cpp:397`）usage 只有
  `VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT` —— **没有 TRANSFER 位**。
- 交换链深度建图（`:460`）usage 只有 `VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT`
  —— **也没有 TRANSFER 位**。
- `msaa_images_` / `depth_images_` 只在附件位置被引用，从不作为 SAMPLED 或 TRANSFER 源。

**对比：`OffscreenTarget` 那条路不能 memoryless。** `vulkan_target.cpp:195` 深度图
usage 带 `VK_IMAGE_USAGE_TRANSFER_SRC_BIT`（读回要用），`:176` MSAA 颜色带
`TRANSFER_DST_BIT`。这两条与 memoryless 互斥 —— 已由实现的闸门一自动降级。
**② 只对交换链那 8 张图有效，不能推而广之**（这条边界已写进代码注释）。
---

## §3 ① 专用 VMA Pool —— **实测否决（不采用）**

### 3.1 机制

`swapchain.depth#19,20`（各 24,883,200 B，共 47.5 MB）孤零零落在一个 256 MB 块里，
形成 208.5 MB 空洞，利用率 18.5%。

做法：给图像页建一个专用 `VmaPool`，`blockSize` 按需（32 MB）+
`VMA_POOL_CREATE_IGNORE_BUFFER_IMAGE_GRANULARITY_BIT`。

### 3.2 `pool=0` 干净基线（**已确认，可用于对比**）

条件：内存无关改动全部关闭（`allow_transient_attachment=false`、无 flag 文件）、
设备已解锁（`isKeyguardShowing=false`、`mCurrentFocus` 是本应用）、
`allocs=19`（有效性条件成立）。

```
[VMA] swapchain total allocs=19 blocks=3 blockBytes=655360KB allocationBytes=439374KB unusedBytes=215985KB unusedRanges=8 我们的页字节=439374KB 块/页倍数=149/100
GL mtrack  4600332 KB
EGL mtrack   85064 KB
Graphics:  4685396 KB
MB_PERF: frames=51 fails=0 fps=50.39 ms_avg=19.07 ms_max=22.0 msaa=4 cpu=49%
```

**与 t19 基线逐字节一致**（655,360 / 439,374 / 215,985 / 8），说明关闭 memoryless 后
分配行为已回到原状，这份基线可信。

### 3.3 上一次 `pool=1` 的读数 —— **作废，不计入结论**
### 3.3 真机实测结果 —— **① 不采用**（两种块大小都试过）

> 以下每一轮都满足三条硬条件：同一构建（`lastUpdateTime=2026-11-20 12:28:34`）、
> 门禁 `exit 0`、以及**`allocs` 有效性检查**。并且我在 2026-11-23 修好了三类
> "看起来跑了其实没跑"的失效通道（见 3.3.1），此后 flag 生效与否有 app 亲打的日志为证：
> ```
> [FLAGS] 已读取 mb_t20_flags.txt: pool=1 block_mb=32 gpufix=0 parse_ok=1
> [POOL] 建池成功 blockSize=32768KB memoryTypeIndex=0 ignoreGranularity=1 handle=0x...
> [ALLOC] t=swapchain name=swapchain.depth ... pool=1     ← 审计表逐行可见
> ```

#### 3.3.1 `block_mb=32`：**直接 OOM，渲染崩坏**

| 轮次 | `[POOL]` | OOM | `allocs` | MSAA | `fails` |
|---|---|---|---|---|---|
| v4 | 建池成功 32768KB | **1** | 15 | 4x→**1x** | **44** |
| v8 | 建池成功 32768KB | **1** | 15 | 4x→**1x** | 0 |
| v9 | 建池成功 32768KB | **1** | 15 | 4x→**1x** | **44** |

三轮全部复现，日志原文：

```
[POOL] 建池成功 blockSize=32768KB memoryTypeIndex=0 ignoreGranularity=1
[swapchain] MSAA 请求 4x 但退回 1x，原因: create_image: [vk] vmaAllocateMemory(图像页): VK_ERROR_OUT_OF_DEVICE_MEMORY
[VMA] swapchain total allocs=15 blocks=3 blockBytes=425984KB allocationBytes=174702KB unusedBytes=251281KB
MB_PERF ... frames=0 fails=44 fps=0.00 msaa=1 ... last_error=绑定场景 UBO: bind_buffer: 页 18 所在页没有登记 VkDeviceMemory
I/lowmemorykiller: Kill 'com.tct.systemservice' ... to free 58892kB rss
```

**所以那个 `allocs=15` 从来不是"少分配了 4 条"，而是 4 条分配失败了。**
之前两次把它当成"数据不自洽"整组作废，方向是对的，但原因判断错了 ——
它的成因是**池块装不下**，不是设备被占用、也不是 flag 没生效。

> **⚠ 措辞修正（captain 指出）：这里是"补充第二个成因"，不是"推翻"旧结论。**
>
> `fails=44` 有**两个独立成因**，症状相同：
> **(a) 锁屏** —— `surfaceCreated` 不触发，渲染线程不启动；
> **(b) `pool=1;block_mb=32` 的 OOM** —— MSAA 4x 降 1x、深度页拿不到内存。
>
> **原结论 (a) 依然成立**（captain 已实测：解锁后同一 APK `fails=0`），
> 现在补充成因 (b)。**不得把 (a) 划掉**，也不得说 (a) 被推翻 ——
> 读者看到"推翻"会以为锁屏那条作废了，而它是有实测、可复现的。
>
> 教训：**措辞的强度必须匹配证据的强度。** 发现第二个成因 ≠ 否证第一个成因。

**因果链（已由三处独立证据闭合）：**

1. `swapchain.depth` 走 `create_image` → `allocate_image_page` → **确实进了池**
   （审计表 11 行 `pool=1`：7 条 `other#6-12` + 4 条 `swapchain.depth`）；
2. 池 `blockSize=32 MB`，却要装 **4 条 ≈23.7 MB 的深度图 ≈ 95 MB**，一块装不下；
3. VMA 扩块 → **`VK_ERROR_OUT_OF_DEVICE_MEMORY`**；
4. MSAA 图像创建失败 → `4x→1x`（少 4 条分配，`allocs` 19→15）；
5. 深度页记录已建、物理内存没拿到 → `页 18 没有登记 VkDeviceMemory` → `fails=44`；
6. 连带触发系统 `lowmemorykiller` 杀后台进程。

**回答 captain 的问题「① 的设计是否选错了对象」：没有选错。**
`swapchain.depth#19,20` **确实走 `create_image` → `allocate_image_page`，能进池**。
失败的直接原因是**块大小与真实需求不匹配**，不是目标空洞指错了。

#### 3.3.2 `block_mb=128`：OOM 消失，但**账面与实测双双上涨**

把块调到 128 MB 后 OOM 消失（`MSAA 4x → 实际 4x`，`fails=0`），但代价是：

| 指标 | 基线 `pool=0` | `pool=1;128MB` 第1次 | 第2次 | 变化 |
|---|---|---|---|---|
| `allocs` | 19 | 19 ✓ | 19 ✓ | 有效 |
| `blocks` | 3 | **5** | **5** | **+2 ↑** |
| `blockBytes` | 655,360 KB | **786,432 KB** | **786,432 KB** | **+131,072 KB ↑** |
| `allocationBytes` | 439,374 KB | 439,374 KB | 439,374 KB | 不动 |
| `unusedBytes` | 215,985 KB | **347,057 KB** | **347,057 KB** | **+131,072 KB ↑** |
| 块/页倍数 | 149% | **178%** | **178%** | 更差 |
| `GL mtrack` | 4,600,332 KB | **4,729,628 KB** | **4,731,676 KB** | **+129,296 / +131,344 KB ↑** |

两次独立复跑，VMA 四个数字**逐字节一致**（786,432 / 439,374 / 347,057 / 5）。

**按 captain 判定表：**

| `blockBytes` | `GL mtrack` | 判定 |
|---|---|---|
| **不降（反而 +131 MB）** | **任何（这里是 +131 MB）** | **不采用** |

**① 裁定：不采用。**

#### 3.3.3 `blocks 3→5` 的真正原因（**已查清，并非"块大小不匹配"**）

> **修正记录**：本节初版把根因写成"本机分配大小跨度 6 KB ~ 23.7 MB（近 4000 倍），
> 单一 `blockSize` 无法同时适配两端 —— 小则碎、大则涨"。**该解释是错的，已删除。**
> 它描述的"小图切碎块"现象**在本机数据里不存在**：池内 7 张小图合计只有 **267 KB**，
> 占池内需求（285.1 MB）的 **0.09%**，**根本不构成浪费来源**。
> 成因不是"跨度"，而是**池圈进来的东西太多**（见下）。

**池内到底装了什么**（`[VMAJSON]` → `CustomPools` → `Type 0` → `Blocks`，逐条提取）：

```
CustomPools.Type0.Blocks：3 个块 × 128 MB = 384 MB

池内 Suballocations（15 条）：
  image#6            260 KB
  image#7 ~ image#12   6 ~ 25 KB × 6
  swapchain.ms#13   48,600 KB      swapchain.ms#15   48,600 KB
  swapchain.ms#14   48,600 KB      swapchain.ms#16   48,600 KB
  swapchain.depth#17 24,300 KB     swapchain.depth#19 24,300 KB
  swapchain.depth#18 24,300 KB     swapchain.depth#20 24,300 KB
```

**实算（可从 JSON 复算）：**

```
池内真实需求 = 4×48,600 + 4×24,300 + 267      = 291,918.5 KB = 285.1 MB
池实际开了   = 3 × 128 MB                      = 384.0 MB
浪费         =                                 101,266 KB  = 98.9 MB
```

**为什么是 3 个块而不是 2 个**：一个 128 MB 块最多装 **2 张 48,600 KB 的 MSAA**
（2×47.5 MB = 95 MB，加第三张就超），而池里有 **4 张 MSAA + 4 张深度**，
块尺寸与单条 47.5 MB 的 MSAA **不成整数倍**，凑不出紧凑排布 ⇒ 必须开到第 3 块。

**基线为什么反而更省**：不开池时，这些图落在默认池的 **256 MB 块**
（`PreferredBlockSize=268435456`）里，2 个 256 MB 块就能装下这 285.1 MB 的需求。
**开池后块尺寸从 256 MB 缩到 128 MB，小块的容纳效率更差** —— 这才是
`blockBytes` 655,360 → 786,432（+128 MB）的真正机制。

**修正 A19 的口径**：`pool=1` 不是只收了深度图，而是收了 **15 条**
（7 小图 + 4 MSAA + 4 深度），另 4 条 buffer 走默认池，合计 19 条。

**这改变了 ① 的性质** —— 见 §7.1。

#### 3.3.3 这一轮暴露的仪器缺陷（已修，防止再被骗）

| 缺陷 | 后果 | 修法 |
|---|---|---|
| `apply_t20_flags` 无任何日志（`(void)any;`） | 无法区分"flag 没读到"与"读到了没生效"；脚本 summary 里的 `flags=` 是**脚本自己的变量**，不是 app 读到的 | 补 `[FLAGS] ... pool=%d block_mb=%llu parse_ok=%d` |
| `ensure_image_pool` 三条出路全静默 | 池建失败时"池没用上"和"池用了没效果"看起来一样 | 补 `[POOL] 建池成功/失败 r=%d/前置条件不满足` |
| 审计表没有 pool 字段 | 只能靠对比 `blockBytes` 间接猜池是否生效（v2 就是这样被骗的） | `[ALLOC]` 行尾加 `pool=%d` |
| flag 写入通道三次失败 | 实验轮实际跑的是基线（v2/v3） | push 重试至设备端 `ls` 可见 + `cp` + **回读校验，不成则 exit 3** |

#### 3.3.4 顺带发现的门禁盲区（**未修，交给 captain**）

`GATE exit=0 :: FREE 屏幕已熄灭` —— **屏幕熄灭被判为 FREE**。
`check-device-free.ps1` 目前只查"画面静止 + CPU 低 + 非锁屏"，屏幕灭了这两条都天然满足。
后果：`dumpsys meminfo` 里 `EGL mtrack` 为空、`GL mtrack` 偏低（实测 1,740,936 KB，正常 4,600,332 KB）。

**建议加判据**：`dumpsys power | grep 'mWakefulness='` 必须是 `Awake`，否则 `exit 3`。
（按 AGENTS.md 规则 4，`mWakefulness=Awake` 单独不足以证明有人用，但**熄灭一定不可测**。）
本次 v8/v9 两轮即因此读数失真 —— 好在 OOM 结论不依赖 `GL mtrack`。

### 3.4 重测判据（captain 裁定，照办）


---

## §4 ②③④ 设计与实测读数

### ② memoryless（已实现，**已实测否决，见 §2**）

**实现**（`vulkan_target.cpp` / `vulkan_allocator.cpp`）：
1. `create_image(... , bool allow_transient_attachment = false)` 新增末位参数，
   缺省 false → 既有调用点逐字节不变。
2. **三道闸门，任一不过就降级并打日志（绝不静默）**：
   - 闸门一：`usage` 含 `TRANSFER_SRC/DST` → 降级（memoryless 不能做传输源/目的）；
   - 闸门二：`vkGetPhysicalDeviceFormatProperties(fmt).optimalTilingFeatures`
     不带 `0x400` → 降级；
   - 闸门三：分配器里检查设备是否真有 `LAZILY_ALLOCATED` 的 memoryType，
     没有 → 降级。
3. 分配：`usage = VMA_MEMORY_USAGE_UNKNOWN`，
   `requiredFlags = DEVICE_LOCAL | LAZILY_ALLOCATED`。
4. **分配失败不连坐**：退回普通 DEVICE_LOCAL 重试一次，并打
   `[MEMLESS] ... LAZILY_ALLOCATED 分配失败(VkResult=N)，回落普通 DEVICE_LOCAL 重试`。
5. 无论走哪条路都打一条定论行：`[MEMLESS] <name> 结果=MEMORYLESS|FALLBACK type=N size=..KB`。
6. 交换链 MSAA（`:399`）与深度（`:442`）**曾**传 `allow_transient_attachment=true`，
   实测否决后**已改回 `false`**，并把实测数据表写进调用点上方注释（见 §2 与本节末尾）。

**桌面构建**：`t19-build-scene.bat` → `EXITCODE=0`；`t19-build-tus.bat` → `EXITCODE=0`；
NDK `gradle clean assembleDebug` → `BUILD SUCCESSFUL`。

**实测读数（2026-11-23，见 §2 完整数据表）：**
- `[MEMLESS]` 行**全部** `结果=MEMORYLESS`、`type=2` —— 能力链路可用（A16）；
- `blockBytes` **没有**下降，反而 **655,360 → 786,432 KB（+128 MB）**；
- `GL mtrack` **4,600,332 → 4,629,956 KB（+29,624 KB）** —— 不是"基本不动"，是**涨了**；
- 画面正常（resolve 路径无回归），但**代价大于收益**。
- ⇒ **处置：`allow_transient_attachment` 改回 `false`，代码保留供换驱动复测。**

### ③ GPU_ONLY 类型选择 —— **实测：三者性能持平（≤0.3%），`gpufix=1` 显存更贵**

详见 `t52-t20-fix3-experiment-design.md`。要点：

| 组 | flag | 行为 |
|---|---|---|
| 对照 | 无 / `gpufix=0` | VMA 自选（实际落 Type 0） |
| 实验 1 | `gpufix=1` | 钉 `memoryTypeBits = 1<<1`（Type 1 HOST_CACHED） |
| 实验 2 | `gpufix=2` | 钉 `memoryTypeBits = 1<<0`（Type 0 HOST_COHERENT） |

**三维判定指标**（只看显存会被误导，三组容量可能完全一样）：
- A 每类资源实际 `type=` 落点（证明 flag 真生效）；
- B `blockBytes` / `AllocationBytes` / `GL mtrack`；
- C 帧时间。

**⚠ 关于 C 的更正（我曾判断错误，已纠正）**：我最初在 `MagicBlocks/src`（纯 C++ 目录）
下 grep `MB_PERF` / `ms_avg` 零命中，就断言"埋点不存在"。**这是错的。**
它真实存在于
`MagicBlocks/android/app/src/main/java/com/magicblocks/pad/EngineSurfaceView.kt:729-737`：

```kotlin
Log.i("MB_PERF",
      "window_ms=... frames=$frameCount fails=$renderFailCount fps=... " +
      "ms_avg=${"%.2f".format(perf.frameMsAvg)} ms_max=... msaa=... cpu=... status=${session.status()}")
```

**判据就是用 `MB_PERF`**（我们自己打的，最直接）：`fps` / `ms_avg` / `ms_max` / `cpu` /
`status=frames=N`。`dumpsys gfxinfo` 仅作**交叉验证** —— 两路对不上就说明有一路在骗人。

#### 3.1 实测结果（2026-11-23，同一构建，每类 2 轮，只取 `status=frames>200`）

每轮 32 个稳态样本。**`APP_FLAGS` 一行是 app 自己打的，不是脚本变量** ——
这是本轮相对早期几次的关键区别，它证明 flag 真的被读进去了：

```
[FLAGS] 已读取 mb_t20_flags.txt: pool=0 block_mb=0 gpufix=1 parse_ok=1
```

| 组 | 轮次 | `fps` | `ms_avg` | `GL mtrack` KB | 落点（A 项自检） |
|---|---|---|---|---|---|
| `gpufix=0` | r1 | 50.81 | 18.93 | 4,600,332 | type0 `allocs=19 blocks=3 blockBytes=655,360` |
| `gpufix=0` | r2 | 50.80 | 18.93 | 4,600,332 | 同上，逐字节一致 |
| `gpufix=1` | r1 | 50.95 | 18.90 | **4,762,460** | **type1 `allocs=15 blocks=3 blockBytes=425,984`** ✓ |
| `gpufix=1` | r2 | 50.84 | 18.94 | **4,764,508** | 同上，逐字节一致 |
| `gpufix=2` | r1 | 50.86 | 18.90 | 4,600,332 | type0 `allocs=19 blocks=3 blockBytes=655,360` |
| `gpufix=2` | r2 | 50.83 | 18.92 | 4,600,332 | 同上，逐字节一致 |

**A 项（落点自检）**：`gpufix=1` 确实把 15 条搬到了 `memoryType[1]`，`allocs=15 ≠ 0`
⇒ **flag 生效，该轮有效**。（`gpufix=2` 与对照组结果相同是正确的 —— Type 0 本来就是默认落点。）

**C 项（帧时间）——这是本题的核心结论：**

| 组 | `fps` 两轮均值 | `ms_avg` 两轮均值 |
|---|---|---|
| `gpufix=0` | 50.805 | 18.93 |
| `gpufix=1` | 50.895 | 18.92 |
| `gpufix=2` | 50.845 | 18.91 |

**三组极差：`fps` 0.09（0.18%）、`ms_avg` 0.02 ms（0.1%）。全部在测量噪声内。**

⇒ **结论：无性能差异，选哪个都不影响帧率。**
这与"有收益/无收益"不是一回事 —— 按 captain 裁定的第三种情形如实记录：
**持平本身就是有效结论，不为了写出一条结论而挑一个。**

**B 项（显存）——`gpufix=1` 明显更贵，而且我初版写错了**

> **修正记录**：初版我写"`gpufix=1` 使 `blockBytes` **降 224 MB**"。
> **这是错的** —— 我只看了 `memoryType[1]` 一项，没加 `memoryType[0]`。
> captain 要求补分项，补算后**合计是涨的**。下表为准。

| 组 | `type0 blockBytes` | `type1 blockBytes` | **合计** | `GL mtrack` |
|---|---|---|---|---|
| `gpufix=0` | 655,360 KB（type0 装全部 19 条） | — | **655,360 KB** | 4,600,332 KB |
| `gpufix=1` | **393,216 KB**（4 条 buffer，`allocs=4`） | **425,984 KB**（15 条，`allocs=15`） | **819,200 KB** | **4,763,484 KB** |
| 变化 | −262,144 | +425,984 | **+163,840 KB（+160 MB）** | **+163,152 KB（+3.5%）** |

**所以这不是"账从 Type0 挪到 Type1"的守恒位移，而是两边都占**：
Type0 只让出 256 MB，Type1 却新开 416 MB（3 个块），**净增 160 MB**。

而且注意一个巧合级的一致性：**`blockBytes` 净增 163,840 KB，`GL mtrack` 净增 163,152 KB，
两者只差 688 KB（0.4%）。** 这说明这次 `GL mtrack` 的上涨**确实**由 VMA 块增加引起 ——
与 ② memoryless（`blockBytes` +128 MB 但 `GL mtrack` 只 +29 MB）不同。
**同是"账面涨、物理也涨"，但传导比例差 4 倍，说明这两个口径的关系不是固定的。**

按 captain 判定表：**`blockBytes` 涨 ⇒ 不采用**（且 `GL mtrack` 同向涨）。
**这坐实了"账面数字不能直接当收益"** —— 但方向不是位移，而是**两头都涨**。

#### 3.2 裁定：**不采用，保留默认（Type 0）**

- 性能：三组持平，**没有任何一组更快** ⇒ 改成 `gpufix=1` 换不来帧率；
- 显存：`gpufix=1` 的 `GL mtrack` 比基线高 3.5% ⇒ **只有代价，没有收益**；
- `gpufix=2` 与默认落点完全相同 ⇒ **无需改动**。

**代码处置**：`apply_gpu_only_type()` 保持现有默认（`gpu_only_memory_type_index = 0`），
`if (type_index == 0 || type_index > 2) return false;` **短路不动** —— 即该实验路径
**默认不启用**，仅由 flag 显式开启，供换设备复测。

### ④ staging 复用（判据已加强为比值型）

**真实行为（读完代码后的结论，不是猜）**：
`vkCmdCopyBuffer` 的目标是不可映射的 device 页，Vulkan 要求源可映射，所以
`VulkanBuffer::flush_pending_device_pages()`（`vulkan_buffer.cpp:372-444`）**每次 flush
都建一个临时 staging 图像页，拷完立刻 `release_image_page()`**。

所以"复用"的正确含义是：**页被回收、不随帧累积**，而**不是**"同一个页反复用"。

`release_image_page()`（`vulkan_allocator.cpp:2295-2334`）确实 `vmaFreeMemory` +
清空 `host_storage` + 归还页槽位，**回收路径是真的**。

**ⓘ 判据（captain 修正了我最初的设计）**：只跑 60 秒、只看"累计条数不变"**不够** ——
若 30 秒与 180 秒都只有 2 条，可能只是**没发生上传**，不是"复用得好"。

改为：
- 跑 **≥180 秒**，中途取 **≥3 个时间点**（30 s / 90 s / 180 s）；
- 每个点报 `staging` 累计条数 **与该时刻的 `status=frames=N`**；
- **判据：`staging 条数 / frames` 比值必须随时间下降或持平，不能上升**；
- 同时报三个时间点的 `GL mtrack` —— **staging 若真泄漏，`GL mtrack` 会单调涨**。

脚本：`MagicBlocks/.probe-tmp/t20-fix4-long.ps1 -Tag fix4-long -TotalSec 180`。
旧的离线分析脚本 `t20-fix4-staging-reuse.ps1` 保留作 raw row 抽取用。

**冷启窗口内的既有观察**（仅作参照，**不构成 ④ 的结论**）：

```
purpose=staging total : 3
  buffer.Staging#2  8192 KB  type=0
  staging#3            1 KB  type=0
  staging#4            0 KB  type=0
```

**实测读数（2026-11-23，`-TotalSec 185`，三点 30/92/185 s）：**

| t (s) | staging 累计 | status=frames | staging/frames | GL mtrack (KB) |
|---|---|---|---|---|
| 30 | 3 | 789 | 0.003802 | 4,600,332 |
| 92 | 3 | 3,879 | 0.000773 | 4,600,332 |
| 185 | 3 | **8,267** | **0.000363** | 4,600,332 |

**判定：PASS，无每帧泄漏。**

- **比值单调下降**：0.003802 → 0.000773 → 0.000363（每段的比率再降约 5 倍、2 倍）；
- **`staging` 条数三点恒为 3**，而 `frames` 从 789 涨到 8,267（**10.5 倍**）；
- **`GL mtrack` 三点完全相同**（4,600,332，delta = 0）—— 真泄漏的话这里必然单调涨；
- 三点 `frames` 都在涨，**证明采样时刻确实在渲染**，排除"条数不变只是因为没上传"这个陷阱
  （这正是 captain 让我用比值而不是绝对条数的原因）。

**结论：`flush_pending_device_pages()` 每次 flush 建临时 staging 页、拷完立刻
`release_image_page()` 的回收路径是有效的。累计 3 条是冷启期的一次性分配，不随帧累积。**
⇒ **④ 无需改动代码**（现状已经是正确的"用完即还"）。
`t52-t20-fix3-experiment-design.md` 里曾讨论的"复用同一个 staging 页"优化，
在本机**没有收益空间** —— 因为根本不存在随帧增长。

---

## §5 【已证实】/【推断】分区

### 5.1 【已证实】—— 有真机读数、可复现

| # | 结论 | 证据 |
|---|---|---|
| A1 | 全部 19 条 VMA 分配都落在 **Type 0**（DL\|HV\|HC），无一例外 | `[ALLOC]` 表，两次冷启一致 |
| A2 | **422,990 KB 的分配用途不需要 CPU 访问，却拿到了 HOST_VISIBLE** | 两条 SUMMARY 的 `白要HOST_VISIBLE=` |
| A3 | 本机**没有**纯 DEVICE_LOCAL、CPU 不可见的 memoryType | `[LAZY] memoryType[0..2]` |
| A4 | 设备**有** LAZILY_ALLOCATED 类型（Type 2） | 同上，`flags=0x11` |
| A5 | 六个候选格式的 `TRANSIENT_ATTACHMENT` **全部为 1** | `[LAZY] fmt=... TRANSIENT_ATTACHMENT=1` ×6 |
| A6 | 帧内 resolve 走 `pResolveAttachments`，**不调用** `vkCmdResolveImage` | `vulkan_draw.cpp:209/214`、`vkCmdResolveImage` 全仓零命中 |
| A7 | 交换链 MSAA / 深度 usage **不含 TRANSFER 位** → 可 memoryless | `vulkan_swapchain.cpp:397`（仅 COLOR_ATTACHMENT）、`:440`（仅 DEPTH_STENCIL_ATTACHMENT） |
| A8 | `OffscreenTarget` 的深度带 `TRANSFER_SRC`、MSAA 颜色带 `TRANSFER_DST` → **不可** memoryless | `vulkan_target.cpp:195`、`:176` |
| A9 | 基线可复现：**三次**冷启 VMA 五项（`allocs=19 blocks=3 655,360/439,374/215,985`）**逐字节一致**；`GL mtrack` 4,600,332 / 4,600,332 / 4,598,284 KB（第三轮差 2,048 KB = 0.04%，驱动侧噪声） | `base-r1`/`base-r2`/`baseline-r3` |
| A10 | 块/页倍数**按账本分**：`create_resources` **282%**（`393,216/139,264`）、`swapchain` **149%**（`655,360/439,374`） | 两条 `[VMA] ... total` 行，均为 2026-11-23 干净基线 `pool=0` 复现 |
| A11 | `block[2]` 256 MB 只装 47.5 MB（利用率 18.5%），空洞 208.5 MB | `UnusedRangeSizeMax = 218,669,056 B` |
| A12 | **~~专用池把 `blockBytes` 从 655,360 降到 425,984 KB~~ —— 已被 A18 推翻，见 §5.2.1** | 原依据是一轮 `allocs=15` 的作废样本 |
| A13 | `flush_pending` 每次建临时 staging 页并在拷完后释放，回收路径真实存在 | `vulkan_buffer.cpp:372-444` + `vulkan_allocator.cpp:2295-2334` |
| A15 | **memoryless 在本机省不了内存，反而更贵**：`blockBytes` +128 MB、`GL mtrack` +29,624 KB | §2 实测数据表（两口径同向变差） |
| A16 | memoryless 能力链路**完全可用**：291,600 KB 精确落进 Type 2 | `[VMA] memoryType[2] allocs=8 allocationBytes=291600KB` |
| A17 | 本驱动**不**因 LAZILY_ALLOCATED 而释放物理页 | `GL mtrack` 4,600,332 → 4,629,956（涨了，没降） |
| A18 | **专用 VMA 池在本机不可用**：`block_mb=32` 三轮全部 `VK_ERROR_OUT_OF_DEVICE_MEMORY`（`allocs` 15、MSAA 4x→1x、`fails=44`）；`block_mb=128` 消除 OOM 但 `blockBytes` 655,360→**786,432 KB**、`unusedBytes` 215,985→**347,057 KB**、`blocks` 3→**5**、`GL mtrack` +129,296 KB | §3.3.1 / §3.3.2（两次独立复跑逐字节一致） |
| A19 | `pool=1` 收进了 **15 条**分配（7 小图 + **4 条 `swapchain.ms` ×48,600 KB** + 4 条 `swapchain.depth` ×24,300 KB），另 4 条 buffer 留在默认池，合计 19 条。**不是"只收深度图"** | `[ALLOC] ... pool=1` ×15（`pool=1;128MB` 轮）+ `CustomPools` 15 条 Suballocations |
| A24 | **`pool=1` 多开 2 块 = 开了池反而块更小所致**：池内需求 291,918.5 KB = 285.1 MB，128 MB 块**装不下 3 张 47.5 MB 的 MSAA** ⇒ 必须开 3 块 = 384 MB，浪费 98.9 MB；而不开池时这些图落在 **256 MB** 块（`PreferredBlockSize=268435456`）里，2 块即可装下 ⇒ **块尺寸从 256 缩到 128，容纳效率更差** | `CustomPools.Type0.Blocks` 逐块 + `[VMAJSON]` 默认池 `PreferredBlockSize` |
| A25 | **7 张小图不是浪费来源**：池内小图合计 **267 KB**，占需求 285.1 MB 的 **0.09%** | 同 A24 的 Suballocations 逐条 |
| A20 | **③ 三组帧时间持平**：`gpufix=0/1/2` 的 `fps` 50.805/50.895/50.845、`ms_avg` 18.93/18.92/18.91；极差 0.18% / 0.1%，均属噪声 | §4 ③ 实测表（每类 2 轮 × 32 稳态样本） |
| A21 | `gpufix=1` 落点自检通过：15 条迁至 `memoryType[1]` | `[FLAGS] ... gpufix=1` + `memoryType[1] allocs=15` |
| A22 | **`gpufix=1` 两头都涨**：`blockBytes` **合计** 655,360→**819,200 KB**（type0 393,216 + type1 425,984），`GL mtrack` 4,600,332→**4,763,484 KB**（+3.5%）。两者增量 163,840 / 163,152 KB，仅差 0.4% ⇒ 这次 `GL mtrack` 上涨**确实**由 VMA 块引起 | `t20-fix3-v6-results.csv` 的 type0/type1 分项 |
| A23 | **④ 无每帧 staging 泄漏**：185 s 内 `staging` 恒为 3，`frames` 789→8,267（10.5×），比值 0.003802→0.000363 单调降，`GL mtrack` 三点 delta=0 | §4 ④ 实测表 |

**A15/A17 是本次"精准请求内存"最有价值的否证**：它证明在 UMA + Mali-G57 MC2 上，
给交换链 MSAA/深度加 `TRANSIENT_ATTACHMENT` 这条标准优化**对实际显存占用无效**。
**A18 是同类的第二个否证**：VMA 专用池这条标准优化在本机同样无效（小则 OOM，大则更贵）。
后人不必再试，除非换驱动的设备。

### 5.2 【推断】—— 未直接证实，不得当结论用

| # | 推断 | 依据 | 为何未证实 |
|---|---|---|---|
| B1 | Type 1（HOST_CACHED）对 GPU_ONLY 资源更慢 | CPU 缓存维护对纯 GPU 访存无益；顶点/索引是 GPU 顺序读热数据 | **已测：持平**（`fps` 差 0.18%）。但 `GL mtrack` 高 3.5%，故不采用 |
| ~~B2~~ | ~~专用池在满 19 条分配时仍能省块~~ | ~~上一次形态下 `blocks` 未增~~ | **已删除**：`block_mb=128` 在 `allocs=19` 下实测 `blocks` 3→5，方向相反 |
| B3 | 复用 staging 页可以省内存 | `flush_pending` 每次新建临时页 | **已测：无收益空间** —— 不存在随帧增长的泄漏（A23），现状已是"用完即还" |
| B4 | staging 累计条数在长窗口下不增长 | **已测**：185 s 三点恒为 3 | **已升格为 A23** |
| B5 | 这 3 条 staging 是冷启期一次性分配、非稳态现象 | 三点恒定 + `GL mtrack` delta=0 | 未逐条追踪归属；不影响"无泄漏"结论 |

**B3 已删除** —— 原推断"memoryless 能让 `blockBytes` 降 291,600 KB"**已被实测证伪**，
移入 §5.1 作为已证实结论的反面。

### 5.2.1 被实测推翻的推断（留档，不许再写）

| 原推断 | 实测 | 处置 |
|---|---|---|
| "memoryless 物理驻留可能下降（LAZILY 由驱动按需分配）" | `GL mtrack` **+29,624 KB**，没降 | **推翻**。本机驱动不省物理页 |
| "memoryless 能省 291,600 KB" | `blockBytes` **+128 MB** | **推翻**。账面反而更贵 |
| **全仓不存在 `MB_PERF` 埋点（grep 零命中）** | 存在于 `MagicBlocks/android/app/src/main/java/com/magicblocks/pad/EngineSurfaceView.kt:729-737`；真机 logcat 有数十条实例 | **已删除**。成因：grep 只扫了 `MagicBlocks/src`（C++），漏掉 `MagicBlocks/android`（Kotlin） |
| "专用池把 `blockBytes` 从 655,360 降到 425,984 KB（方向已确认）" | 那次是 `allocs=15` 的 OOM 轮次；干净复测 `block_mb=128` 是 **786,432 KB（+131 MB）** | **推翻**。见 A18；原 A12 已改写为"被推翻" |
| **"`GL mtrack` 4.6 GB 是虚报，页从未驻留"**（captain 提出，后又撤回） | 杀进程 `MemFree` 释放 **4,509 MB**（captain）/ **4,137 MB**（本轮），三次测量一致 | **推翻**。这 4.6 GB 是真实驻留的物理内存 |
| **"Mali 预分配 GPU VA、物理按需落页"**（captain 提出，后又撤回） | `MemFree` 掉幅**与块数成正比**：8 块时掉 1,798 MB，17 块时掉 4,137 MB。若只是 VA 预留，`MemFree` 不该动 | **推翻**。是逐块真实落页 |
| "`smaps` 逐 mapping 归账能查到 3.76 GB 的持有者" | 2,704 个 mapping 合计仅 **213,048 KB**，最大单个 11 MB；mali0 段 `Rss` 全为 **0** | **推翻**。`smaps` 查不到，是 `/proc/<pid>/maps` 查到的（见 §7.2） |
| "3.76 GB 至今没有持有者" | 持有者是 `/dev/mali0` 的 17×256 MB 段（见 §7.2） | **推翻**。已找到持有者并完成与 VMA 三块的精确配对 |

**共同成因之一**：前四条是"一个只能返回单一答案的探针"——
只扫一个目录、只测一种块大小、只信一轮样本。

**共同成因之二（后四条）**：**都是"用一个不能区分 A/B 的观测点去下 A 或 B 的结论"**。
`smaps` 的 `Rss` 对 `rw-s` 共享映射天然为 0，它**区分不了"页不存在"与"页在但不在进程页表"**；
`VmRSS` 与 `Rss` 同源，两者相减**不构成独立验证**。
**正解是找一条不依赖该口径的独立证据**——最终是 `MemFree`（系统级，与进程记账无关）
和 `/proc/<pid>/maps`（虚拟地址空间必须登记）把结论钉死的。

### 5.3 明确声明：这些修复**不解决 D1**

- t19 已确证：`GL mtrack` 4,600,332 KB 中，只有 **655,360 KB（14.25%）** 是 VMA 块，
  剩下 **3.76 GB 不是 VkDeviceMemory**。
- 本节 ①②③④ 治理对象是**那 655,360 KB**。② 已实测否决（不省反涨）；
  **① 也已实测否决**（小则 OOM 崩渲染，大则 `blockBytes` +131 MB、`GL mtrack` +129 MB）。
  **四项里已有两项被实测排除，且都是双向变差，不是"收益不大"而是"反向"。**
- **`GL mtrack` 预期几乎不动。** 绝不能拿本节任何读数冒充 D1 已解决。
- **D1 的持有者后来已找到**（见 §7.2）：`/dev/mali0` 的 17×256 MB 段，
  其中 3 段是我们的、15 段不是。**本节初版写"至今没有持有者"已被推翻。**

---

## §6 仪器缺陷更正记录（假绿模式复盘）

这次埋点自己产出过一份**假的正确结果**。单独列出来，供后来人防重犯。

### 6.1 假证据：`actual=0x0[0]` 整张表

**症状**：第一版 `[ALLOC]` 表 5 行全部印成
`req(usage=GPU_ONLY required=0x1 ...) actual=0x0[0]`。

**根因**：填充 memoryType 缓存的代码写成
```cpp
aci.pVulkanFunctions = &vma_funcs;          // vma_funcs 是本函数的栈变量
vmaCreateAllocator(&aci, &vma);
if (aci.pVulkanFunctions->vkGetPhysicalDeviceMemoryProperties != nullptr) { ... }
                                        // ↑ vmaCreateAllocator 返回后这个指针已悬空
```
`aci.pVulkanFunctions` 的生命周期只到 `vmaCreateAllocator` 返回为止。之后经它回调是
**悬空指针** → `vkGetPhysicalDeviceMemoryProperties` 根本没被调用 → `vma_type_flags`
全 0 → 每一行的"实际属性"都是 0。

**危害等级**：最高。它没有报错、没有崩溃，只是安静地给出 0 —— 而 `0x0` 恰好是个
合法值（无任何属性位）。若不复核，整份报告会基于一张全假的表。

**修法**：直接调 loader 的 `vkGetPhysicalDeviceMemoryProperties(
reinterpret_cast<VkPhysicalDevice>(handles.physical_device), &mp);`，不再经 VMA 的
函数表。修后表里出现 `actual=0x7[DEVICE_LOCAL|HOST_VISIBLE|HOST_COHERENT]`。

**处置**：**第一版审计表整张作废，已重测。** 本报告 §1 全部来自修后版本。

### 6.2 只打一次的审计表 → 漏掉一半分配

**症状**：日志里只有 5 条 `[ALLOC]`，交换链那 8 张图一条都没有。

**根因**：`audit_logged` 布尔量让审计表**只打印一次**，而第一次 `log_vma_stats` 调用在
`create_resources` 末尾 —— 那时交换链还没建。

**修法**：改成**水位增量打印**（`audit_printed` 记录上次打到哪里，每次只打新增的）。
信息不丢、也不刷屏。

### 6.3 其他两个仪器问题

- **名称重复**：`record_audit` 给已经带 `#<id>` 的名字又追加了一次 → `buffer.Vertex#0#0`。
  已改为不再追加。
- **flag 文件通道**：`ro.debuggable=0` 导致 env 传不进 app 进程；`/data/local/tmp` 应用不可读；
  `run-as ... sh -c "printf > 文件"` 在 adb 三层引号下反复失败（曾把文件写到 `/mb_t20_flags.txt`）。
  最终走 **主机写临时文件 → `adb push` 到 `/data/local/tmp`（shell 可写）→ `run-as cp` 进 app 目录**，
  全程无重定向、无嵌套引号。已跑通（`READBACK='pool=1||block_mb=32'`）。

### 6.4 桌面绿、NDK 红：`EXITCODE=0` 不能当作"可上真机"的证据

**这条是本轮最重要的过程教训。**

我在 `vulkan_target.cpp` 的 memoryless 分支里用了 `__android_log_print` /
`ANDROID_LOG_WARN`，但**漏了 `#include <android/log.h>`**。结果：

- `t19-build-scene.bat`（桌面 MSVC）→ **`EXITCODE=0`**
- `t19-build-tus.bat`（桌面 MSVC）→ **`EXITCODE=0`**
- `gradle clean assembleDebug`（NDK）→ **`error: use of undeclared identifier 'ANDROID_LOG_WARN'`**

原因：桌面构建里 `#if defined(__ANDROID__)` 整块被预处理掉，那行代码**根本没参与编译**。
所以桌面 TU 检查对 Android 专属分支**完全无覆盖能力**。

**由此产生的一个必须澄清的事实**：12:07 与 11:59 那两份 APK **都不含** memoryless 改动
（它编译不过）。因此"`fails=44` 是 memoryless 导致的"从一开始就不成立 ——
真机跑的是改动之前的产物。

**⇒ 升级为纪律**：任何成员改到 Android 专属分支（`#if defined(__ANDROID__)`、
JNI、Kotlin/Java），**必须跑 `gradle clean assembleDebug`**，桌面 TU 检查不覆盖它。

### 6.5 检索范围错误：断言"`MB_PERF` 不存在"

我用 `grep` 在 `MagicBlocks/src`（纯 C++ 目录）下搜 `MB_PERF` / `ms_avg`，零命中，
就断言"该埋点不存在，captain 记错了"。

**这是错的。** 它在 `MagicBlocks/android/app/src/main/java/com/magicblocks/pad/EngineSurfaceView.kt:730`，
正文 `ms_avg=...` 也在同一处。**Kotlin 在 `MagicBlocks/android/` 下，不在 `src/`。**

**教训**：断言"某东西不存在"之前，必须确认检索范围覆盖了**所有语言与目录**，
而不是只搜自己熟悉的那个。**"零命中"只有在范围明确且有界时才等于"不存在"。**

### 6.6 给后人的四条硬规矩

1. **埋点第一次跑出结果时，先看它是不是"全是同一个值"**。全 0、全相同、全部合格
   都是可疑信号，要反查埋点自己。
2. **不要信任经由第三方库结构体传出来的函数指针**，除非确认其生命周期覆盖使用点。
3. **桌面 `EXITCODE=0` ≠ 能上真机**。改 Android 专属分支必须跑 NDK 构建（§6.4）。
4. **"grep 零命中"先确认范围**（§6.5）。另外：`grep` 会命中自己 ——
   用 `top | grep 包名` 判占用时，第一条匹配永远是 `grep` 自己的 0.0%（见 U6）。

### 6.7 单点证据不可下结论（三次误判的记录）

本周同样模式的误判已发生三次：D14、`GL mtrack` 判假、以及把 12:07 那次异常运行
当成"t20 回归"。三次的共同点是**用一个采样点否定一整条链路**。

正确做法（本次生效的）：**先二分、再断言**。把变量全部 stash 回基线 → 复测 →
若基线同样异常，则异常与改动无关。本次正是靠这个推翻了"回归"结论。

---

## §7 结论与后续

### 7.0 一句话结论

**四条路全部试完，没有一条带来实质内存下降。**

| # | 方案 | `blockBytes` | `GL mtrack` | `fps` | 裁定 |
|---|---|---|---|---|---|
| ① | 专用 VMA 池 | **+131 MB** | **+131 MB** | 正常 | **否决** |
| ② | memoryless（TRANSIT_ATTACHMENT） | **+128 MB** | **+29,624 KB** | 正常 | **否决** |
| ③ | Type1 HOST_CACHED | **+160 MB**（合计） | **+163,152 KB** | **无差异** | **否决** |
| ④ | staging 复用 | 0 | 0 | — | **无需改动**（本来就没泄漏） |

**这是有价值的否证**，不是失败：**四条"标准优化"在本机全部被实测排除，
后人不必再试**（除非换驱动/换设备）。

**更重要的是，本轮把 D1 从一个悬案查成了定论：**

| 阶段 | 认识 | 状态 |
|---|---|---|
| t19 | `GL mtrack` 4.6 GB 中 3.76 GB "没有持有者" | 已推翻 |
| 本轮排查中 | "可能是虚报/VA 预留"（captain 提出） | **已推翻**（`MemFree` 释放 4,137~4,509 MB） |
| **本轮定案** | **持有者 = `/dev/mali0` 的 17×256 MB 段；3 段是我们的、15 段不是；与资源量无关** | **【已证实】** |

**D1 不是缺陷，是【已知约束】。** 但**我们改不了它，且它真实占用 8 GB 机器的一半以上** ——
详见 §7.2.1。**"不是缺陷"与"不值得记录"是两件事。**

### 7.1 640 MB 这一层，还能做什么？

**回答：本机在这一层没有可行的优化空间。理由不是"没试够"，而是"试完了且方向是反的"。**

具体机制（三项都已实测，不是推断）：

1. **块尺寸的两难是死结。** 默认池 `PreferredBlockSize = 268,435,456`（256 MB），
   这是 Mali 驱动的推荐值。基线 `block[2]` 装两条 `swapchain.depth`（各 24,300 KB）
   浪费 208.5 MB —— 看着很浪费，但：
   - 换更小的块（①，128 MB）⇒ 因为 47.5 MB 的 MSAA 不是 128 的整除因子，
     **块数 3→5，反而 +131 MB**（A24）；
   - 换更小的块（①，32 MB）⇒ **直接 OOM 崩渲染**（3.3.1）；
   - 换 memoryless（②）⇒ 驱动不省物理页，**+128 MB**；
   - 换 memoryType（③）⇒ **+160 MB**。

   **四条路径的失败方向一致：都是"更贵"。** 这不是巧合 ——
   在 UMA + 单一 memoryType 的机器上，`256 MB @ 149%` 已经是这个驱动能给的最优解。

2. **`allocationBytes` 439,374 KB 是真实需求，压不下去。**
   其中 4×48,600（MSAA）+ 4×24,300（深度）= 291,600 KB 由分辨率 2160×1440 × 4x MSAA
   和 4 帧并发决定，属功能需求；2×65,536 KB 顶点/索引由场景决定。
   **要降只能降功能**（关 MSAA、减帧数、减分辨率）——那是产品决策，不是内存优化。

3. **若仍想再试，唯一未走过的方向**（**【推断·未验证】**，captain 在终审意见里提出）：
   > 池把不该管的也管了。目的是消灭 `block[2]` 那 208.5 MB 空洞（只装 2 条深度图），
   > 但实现上把**所有** `create_image` 的页都塞进池（实测 15 条：4 MSAA + 4 深度 + 7 小图），
   > 于是为了 2 条 24.3 MB 的图，重排了全部 285.1 MB ⇒ 净亏 128 MB。
   > **正确做法应是只让那 2 条深度图进池**，而不是全量进池。

   **但我不建议现在做**，理由有三：
   - 收益上限小：空洞 208.5 MB，最好的情况省 208.5 MB，只占 `GL mtrack` 4.6 GB 的 **4.5%**；
   - 风险不低：① 的 32 MB 版本已经证明池化路径会 OOM，选择性池化同样要处理多块扩容；
   - **对 D1 完全无帮助**（见 7.2）。
   **优先级应排在 3.76 GB 之后，而不是之前。**
### 7.2 3.76 GB 那层 —— **持有者已找到，D1 结案为"已知约束"**

> **修正记录**：本节初版写"3.76 GB 至今没有持有者"，并建议下一步查 `smaps` 逐 mapping 归账。
> **`smaps` 那条路已执行，结论是"查不到"，但 `/proc/<pid>/maps` 查到了持有者。**
> 本节按实测重写。

**持有者：`/dev/mali0` 设备映射。**（2160×1440 稳定态实测）

```
/proc/<pid>/maps 中 /dev/mali0 共 104 段，合计 4,692,156 KB = 4,582 MB
其中大段：
  17 段 × 262,148 KB  = 4,352 MB   ← 256 MB + 4 KB，占 95%
   1 段 × 131,076 KB  =   128 MB   ← 128 MB + 4 KB
```

**与 VMA 账本的精确配对**（`t20-base-r1-vma-stats-swapchain.json` 逐块读出）：

| VMA 块 | `TotalBytes` | 对应 mali0 段 |
|---|---|---|
| 块 0 | 134,217,728 B = **128 MB** | 1 段 131,076 KB（128 MB + 4 KB） |
| 块 1 | 268,435,456 B = **256 MB** | 1 段 262,148 KB（256 MB + 4 KB） |
| 块 2 | 268,435,456 B = **256 MB** | 1 段 262,148 KB（256 MB + 4 KB） |

**⇒ 18 个大段中 3 段是我们的（尺寸逐字节吻合），
剩余 15 段 × 256 MB = 3,840 MB 无法由我们的账本解释。**

#### 7.2.1 D1 结案表述

> **D1 —— 约 4.2 GB 的 GPU 内存占用（【已知约束】，非缺陷）**
>
> - **规模**：17 × 262,148 KB（256 MB + 4 KB）= **4,352 MB**，加小段合计约 4.4 GB。
> - **与资源量基本无关**【已证实】：交换链需求 285 MB → 7 MB（**40 倍**），
>   占用仅 4,518 → 4,259 MB（**降 6%**）。captain 与本轮各自独立复现。
> - **确定性行为**【已证实】：三次冷启动掉幅 4,526 / 4,521 / 4,520 MB，一致到 **0.13%**。
> - **不是泄漏**【已证实】：`frames` 942→2,510 块数不变；旋转重建 10 次恒 17 块。
> - **我们的账本干净**【已证实】：VMA 3 块 = 128+256+256 MB = 640 MB，
>   `allocationBytes` 439,374 KB 与 `total_page_bytes()` 逐字节相等；
>   **18 个大段中 3 段与 VMA 三块尺寸精确配对，剩余 15 段 × 256 MB = 3,840 MB 不在我们账本内。**
> - **不在我们的申请路径**【已证实】：全仓 **0 处**裸 `vkAllocateMemory`，
>   所有申请只经 VMA 的 5 个调用点（`vulkan_allocator.cpp:852/2249/2273`）；
>   `:1102` 有明确架构约束"绝不退化成每个资源一次裸 `vkAllocateMemory`"。
> - **无法通过 Vulkan API 控制**【已证实·代码】：`VK_EXT_memory_budget` 是**只读上报**，
>   代码接入点在 `vulkan_allocator.cpp:836/986/1732`，只能观测与给自身设限，非控制接口。
> - **驱动为何预留这个规模**【未能判定】：无 Mali 文档/vendor 支持，**不替其背书**。
>
> **产品含义**：这 4.2 GB 真实占用 8 GB 机器的**一半以上**，我们改不了。
> 在 8 GB 设备上这是**内存预算约束**，不是缺陷；若将来跑更大场景，这台机器会最先撞墙。

#### 7.2.2 已排除与未验证

**已排除**（逐条有读数）：

| 假设 | 否证依据 |
|---|---|
| "`GL mtrack` 是虚报，页从未驻留" | 杀进程 `MemFree` 释放 **4,509 MB**（captain）/ **4,137 MB**（本轮），三次一致 |
| "Mali 预分配 VA、按需落页" | `MemFree` 掉幅**与块数成正比**（8 块掉 1,798 MB，17 块掉 4,137 MB） |
| "交换链重建泄漏" | 旋转重建 10 次，17 块恒定不变 |
| "逐帧泄漏" | `frames` 942→2,510，块数不变 |
| "是 IBL 申请的" | IBL 中性配置实际只申请 **294 KB**（见 §7.2.3） |
| "`smaps` 归账能查到持有者" | 2,704 个 mapping 合计仅 213 MB，最大单个 11 MB；mali0 段 `Rss` 全为 0 |

**未验证**（如实记录，不当结论用）：

- **17→16 块那 1 块的归属**：2160×1440 比 540×360 多 1 块（256 MB），
  可能与 MSAA 相关，但**未做单变量实验**（`msaa` 不在 flag 通道里，
  加它要动 Kotlin+渲染器，超出"验证手段"边界）。**这是【未验证】的取舍，不是【已证实】的排除。**
- **`/proc/<pid>/pagemap` 的 PFN**：`run-as` 读到的 PFN 恒为 0，
  用已知驻留的 `[anon:libc_malloc]` 做对照也是 PFN=0 ⇒ **PFN 被内核屏蔽**（需 `CAP_SYS_ADMIN`），
  **这条路不可用**，不是"页不存在"。
- **`/sys/kernel/debug/mali0/`**：本 ROM 上 `/sys/kernel/debug` 不可读。
- **`/sys/kernel/debug/dma_buf/bufinfo`**：不存在（`No such file or directory`）。

#### 7.2.3 顺带查出的独立缺陷：IBL 注释少算 366 KB

`scene_renderer.cpp:3082` 注释写"≈ 660KB"，实算是 **294 KB**。

`scene_renderer.cpp:3132` 的 `create_brdf_lut_once()` 用的是 **`prim::kIblDefaultConfig`**，
不是 `kIblNeutralConfig`，而 `kIblDefaultConfig.brdf_lut_size = 256`（`include/magicblocks/primitives/ibl.h:80`）。

按 `kIblNeutralConfig`（16/32/5 档）实算：

```
irradiance  16²×4B×6 面  =     6,144 B =   6.0 KB
prefilter   32²→2²×4B×6  =    32,736 B =  32.0 KB
BRDF LUT    256²×4B      =   262,144 B = 256.0 KB
─────────────────────────────────────────────
合计                      =   301,024 B = 294.0 KB
```

**注释的 660 KB 与实际 294 KB 差 366 KB**（注释把 BRDF LUT 当成了别的尺寸）。
量级很小，但**注释与代码不符**本身就是缺陷（D 类），建议单列修复。

### 7.3 给 D1 报告的移交结论

- **D1 的 4.6 GB 与本节四项无关。** 本节治理的 640 MB 只占 14.25%，
  且四项全否决 ⇒ **本节的任何读数都不能用于宣称 D1 有改善**。
- **D1 已定案为【已知约束】**（§7.2.1）：持有者 = `/dev/mali0` 的 17×256 MB 段，
  **3 段是我们的（与 VMA 三块逐字节配对）、15 段不是**，且**与我们的资源量基本无关**（40 倍跨度只差 6%）。
- **D1 的剩余调查应停止。** 现有工具已到边界：`smaps` 看不到（`Rss` 对共享映射天然为 0）、
  `pagemap` 的 PFN 被内核屏蔽、`/sys/kernel/debug` 本 ROM 不可读、`dma_buf/bufinfo` 不存在。
  **再投入需要 Mali `mem_profile` 或 vendor 支持，已超出本机能力。**
- **本轮最有价值的产出是否证清单**：memoryless、专用池、Type1 三条标准优化
  在本机全部"更贵"，已写入 §5.1（A15/A17/A18/A22），可作为换设备的基线预期。
  此外 **"虚报"与"VA 预留"两个假说也被实测否证**（§5.2.1），
  **`GL mtrack` 应继续作为有效 KPI 使用**。

---


## 附：工作树改动清单（**未提交**，按指令留在工作区）

| 文件 | 改动 |
|---|---|
| `src/backend/vulkan/vulkan_allocator.h` | `ImagePageRequest` 加 `purpose` / `needs_cpu_access` / `memoryless`；`AllocatorConfig` 加 4 个 t20 开关 |
| `src/backend/vulkan/vulkan_allocator.cpp` | 审计结构 + `[ALLOC]` 水位打印 + `[MEMLESS]` 通路与回落 + 专用 pool + `apply_gpu_only_type` + flag 文件读取 + 悬空指针修正 |
| `src/backend/vulkan/vulkan_target.h` | `create_image` 加 `allow_transient_attachment` 参数 |
| `src/backend/vulkan/vulkan_target.cpp` | memoryless 三道闸门 + 显式降级日志 |
| `src/backend/vulkan/vulkan_swapchain.h/.cpp` | `[LAZY]` 探针 + 交换链 MSAA/深度传 `allow_transient_attachment=true` |
| `src/backend/vulkan/vulkan_buffer.cpp` / `vulkan_draw.cpp` / `vulkan_render_device.cpp` | 填 `purpose` / `needs_cpu_access` |
| `.probe-tmp/t20-one-run.ps1` | 真机一轮采集脚本（含 flag 文件通道） |
| `.probe-tmp/t20-fix4-staging-reuse.ps1` | ④ staging 复用分析脚本 |

桌面 TU 编译 + `magicblocks_android_scene`：均为 `EXITCODE=0`。


## 未覆盖 / 阻塞项（如实记录）

| # | 项 | 状态 | 说明 |
|---|---|---|---|
| U1 | **真机被第三方 DEBUG 应用占用** | 阻塞 | `com.dsh.pbrviewer`（`com.dsh.*`，另一开发者，`versionName=1.0`，`DEBUGGABLE`，2026-11-20 10:47 安装，连续 40s~3min 稳定 44~74% CPU，抢前台）。**非我方进程，未处置**（未 force-stop、未重启）。t20 期间反复阻塞 |
| U1b | **门禁漏判"锁屏"** | **已修（captain `c2769bf`）** | 旧版在 `isKeyguardShowing=false` 但 `mCurrentFocus=NotificationShade` 时判 `FREE` 且 `exit 0` —— 而锁屏遮住 Activity ⇒ `surfaceCreated` 从不触发 ⇒ 渲染线程不启动、`MB_PERF` 一条不出、`rebuildSurface：尺寸非法 0x0` 还会让 MSAA 静默回落 1x。**本次 `fails=44` + `msaa=1` 的误判即由此产生。** 现退出码 `0=FREE 1=BUSY 2=离线 3=LOCKED`，`NotificationShade` 与 `isKeyguardShowing=true` 两边都查。**exit 3 同样必须停** |
| U1c | **flag 文件残留污染后续测量** | 纪律 | `/data/user/0/com.magicblocks.pad/files/mb_t20_flags.txt`（`pool=1`/`block_mb=32`）曾从 12:00 留到 12:18，导致 12:07 那次**带实验参数跑而不知**。**每轮跑完必须删该文件**，否则下一轮静默走实验路径 |
| U2 | ①②③④ 完整前后对比 | **已完成** | ① 否决：`block_mb=32` 三轮全 OOM（`allocs=15`/`MSAA 4x→1x`/`fails=44`），`block_mb=128` 消除 OOM 但 `blockBytes` +131 MB、`GL mtrack` +129 MB（两次复跑逐字节一致）。② 否决：`blockBytes` +128 MB、`GL mtrack` +29,624 KB。③ 完成：6 轮 × 32 稳态样本，三组 `fps` 极差 0.18%，`gpufix=1` `GL mtrack` +3.5% ⇒ 持平不采用。④ 完成：185 s 三点，`staging/frames` 0.003802→0.000363 单调降、`GL mtrack` delta=0 ⇒ 无泄漏。**基线三轮逐字节一致** |
| U3 | `GL mtrack` 的 3.76 GB 持有者 | **已解决** | 持有者 = `/dev/mali0` 的 **17×262,148 KB（256 MB+4KB）段 = 4,352 MB**，由 `/proc/<pid>/maps` 找到。与 VMA 三块**逐字节精确配对（128/256/256 MB）**后，**3 段是我们的、15 段（3,840 MB）不是**。**与资源量基本无关**（交换链需求 285 MB→7 MB 降 40 倍，占用仅降 6%）。**D1 结案为【已知约束】**，详见 §7.2.1 |
| U6 | 17 段中多出的 1 块（2160×1440 17 块 vs 540×360 16 块）归属 | **未验证** | 可能与 MSAA 相关，但 `msaa` 不在 flag 通道（`vulkan_allocator.cpp:304-313` 只有 `pool`/`block_mb`/`gpufix`），加它要动 Kotlin+渲染器，超出"验证手段"边界。**这是【未验证】的取舍，不是【已证实】的排除** |
| U7 | `pagemap` 读 PFN 判共享/独立 | **此路不通** | `run-as` 读到的 PFN 恒为 0；用已知驻留的 `[anon:libc_malloc]` 做对照也是 PFN=0 ⇒ **PFN 被内核屏蔽**（需 `CAP_SYS_ADMIN`）。**不是"页不存在"** |
| U8 | IBL 注释"≈660KB"与实际 294 KB 不符 | **新发现，待修** | `scene_renderer.cpp:3082` 注释写 660 KB；`create_brdf_lut_once()` 用 `kIblDefaultConfig`（`brdf_lut_size=256`），实算 294 KB，**差 366 KB**。注释与代码不符，属独立小缺陷，见 §7.2.3 |
| U4 | `dtor-before-free` / `dtor-after-free` | 未触发 | t19 遗留，析构路径没跑到 |
| U5 | AVD 替代方案 | **判定无效** | `emulator-5554` 是 x86_64 `ranchu` + SwiftShader，`memoryTypeCount=1`、`propertyFlags=15`，**没有 LAZILY_ALLOCATED、没有 Mali 的 3 类型布局与 4096 粒度**。t20 全部结论都建立在后者上，AVD 上跑出的任何数字都不构成证据 |
| U6 | 门禁脚本假 FREE | 已由 captain 修复（`5e6782f`） | 根因不是"窗口太短"，而是 **grep 命中自己**：`top ... \| grep 包名` 的第一条总是 `grep` 自己的 `0.0%`，原代码只取第一次匹配 → **只要包名存在就永远判 FREE**。修法：行末锚定 `grep '$pkg$'` + 6 次×4s 采样丢首帧取最小。验证：修复前 `FREE min=0 max=0`，修复后 `BUSY min=44.4 max=59.2` |
| U7 | `com.ugee.godpaint` | 未处置 | 用户的另一个 App，无关，未动 |
| U8 | 只测了 1.0 分辨率档 | 未覆盖 | 0.5 / 0.25 档未复测 |

---

