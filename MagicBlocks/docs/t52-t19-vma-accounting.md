# t19 —— 用 VMA 真实账本给 4,600,332 KB 的 GL mtrack 溯源

**任务**：接住用户的反问「有 VMA，你无法溯源显存的占用吗？」

**结论先行**：用户是对的，我错了。t14/t15/t18 里「剩下的 3.7 GB 在驱动侧伴随内存，应用侧无法溯源」这句话**作废**。VMA 一直握着完整账本，我从没问过它。现在问了，答案明确且可交叉验证：

> **GL mtrack 的 4,600,332 KB 里，只有 655,360 KB（640 MB，14.25%）是我们向 Vulkan 申请的显存。剩下的 3,944,972 KB（3,852.5 MB，3.76 GB）不在任何 Vulkan 分配账本里 —— 但这不是「无法溯源」，而是「不属于 Vulkan 显存」。**

---

## 0. captain 独立复核（2026-11-20 11:04~11:07，真机）

结论主体**采纳**，但有一条**必须订正**：成员建议「任何以 `GL mtrack` 为验收 KPI 的条目必须作废」。
**captain 不采纳这条**，因为它把一个"口径不同"误判成了"指标无效"。

### 0.1 VMA 账本：captain 逐字节核对，干净

从 `t19-r1/r2-vma-stats-swapchain.json`（两份 SHA-256 逐字节相同 `D4BB96DA…E05976`）：

| 项 | 值 | 换算 |
|---|---|---|
| `Total.BlockBytes` | 671,088,640 B | **655,360 KB = 640 MB** |
| `Total.AllocationBytes` | 449,919,488 B | **439,374 KB** |
| `Heap 0.Budget.UsageBytes` | 671,088,640 B | **与 BlockBytes 完全相等**（驱动经 `VK_EXT_memory_budget` 上报） |
| `BlockCount` / `AllocationCount` | 3 / 19 | — |
| `Heap 0.Size` | 8,160,727,040 B | **≈7.6 GB 堆，VMA 只用了 7.8%** |

`AllocationBytes` 439,374 KB 与我们的 `total_page_bytes()` **逐字节相等**
⇒ **我们的记账没有错，VMA 账本也没有漏。** 这坐实了"分配器侧无泄漏"。

### 0.2 但 `GL mtrack` 也是真的 —— captain 用系统 Free RAM 验了它

成员据此认为 `GL mtrack` 不反映真实占用。**captain 用系统级读数直接验了一次，结论相反：**

| 时刻 | 系统 `Free RAM` |
|---|---|
| 冷启动前 | **6,449,755 KB** |
| 冷启动后 30 s | **1,126,092 KB** |
| **实际消耗** | **5,323,663 KB ≈ 5.08 GB** |

而 `GL mtrack` 从 0 → 4,600,332 KB，**正是这 5.08 GB 的主体。它不是虚数，也不是别人的账。**

反向验证（进程自身内核态）：

```
VmRSS:    4,838,812 kB
RssAnon:    103,888 kB   ← 匿名页，很小
RssFile:  4,733,004 kB   ← 97.8% 是 file-backed 页
```

`RssFile` 4,733,004 KB 与 `GL mtrack` 4,600,332 KB **仅差 2.9%**。

⇒ **Mali 的 `/dev/mali0` mmap 计入进程 `RssFile`。`GL mtrack` 量的正是这批
file-backed 图形页；VMA 量的只是经 `vkAllocateMemory` 的那部分。两个都准确，
量的是不同集合。**

### 0.3 因此正确的三方结论是（三个口径同时成立，互不矛盾）

| 口径 | 数值 | 含义 |
|---|---|---|
| VMA `BlockBytes` | **640 MB** | 经 VMA 的 Vulkan 分配，账目干净 |
| `GL mtrack` | **4,492 MB** | 本进程 file-backed 图形页总量（含驱动的 mmap） |
| 差值 | **≈3.85 GB** | 驱动在 VMA 之外为该进程映射的图形内存 |

这也解释了 t14 的怪现象：分配量从 136 MB→429 MB（差 293 MB）时 `GL mtrack` 纹丝不动
—— 因为 640 MB 与 4.5 GB 是两个池子，前者的变化淹没在后者里。

### 0.4 对 D1 的修正（重要）

1. 「应用侧不可溯源」**撤回**。能溯源，且已用 VMA 溯源完毕。
2. 但溯源结果**没有让 D1 变成可修**：VMA 账本干净（439,374 KB = 我们记账），
   4 GB 是驱动在 VMA 之外为进程映射的页，应用侧仍无释放入口。
   **区别在于：这句话现在有 VMA 读数与系统 Free RAM 双重撑腰，不再是凭空推断。**
3. **优化显存的真实收益上限 = VMA 的 640 MB，不是 4.5 GB。**
   其中交换链 291,600 KB（MS 4×48,600 + 深度 4×24,300）占 **45.6%**，是唯一值得动的。
4. `GL mtrack` **仍是**真机上唯一能反映整体占用的外部指标，**不能作废**；
   但验收具体优化项时应改用 `total_page_bytes()` / VMA `BlockBytes` 作细粒度指标。
   **这是"分工"，不是"作废"。**

### 0.5 t18 结论不变，但理由要改写

defer engine creation 零收益 —— 不是因为"驱动侧伴随内存不受影响"，
而是因为**引擎资源落在 640 MB 池子里，对 4.5 GB 的 file-backed 总量影响可忽略**。

### 0.6 两处数字口径说明

- 成员报的「3.76 GB」= 4,600,332 − 655,360 = 3,944,972 KB；本文「≈3.85 GB」用
  4,492 MB 基线。同一量的两种算法，差异来自取哪一次 GL 读数，非矛盾。
- 成员报告的第一版 APK 30 s 内连崩两次（`Fence::waitForever` ← `queueBuffer` ←
  `QueuePresentKHR` ← `present_current()+288`）后续四版未复现，**未定位**，
  与 D13 主题相关，建议单开任务。captain 记录在此，不作结论。

---

下面给出证据、方法与判定。

---

## 0. 一句话答案

| | 数值 | 占 GL mtrack |
|---|---|---|
| **A** `GL mtrack`（`dumpsys meminfo`） | **4,600,332 KB** = 4,492.5 MB | 100% |
| **B** VMA `total.BlockBytes`（我们持有的全部 `VkDeviceMemory`） | **655,360 KB** = 640.0 MB | **14.25%** |
| **C** VMA `total.AllocationBytes`（其中被 allocation 占住） | **439,374 KB** = 429.1 MB | 9.55% |
| **D** 我们的 `total_page_bytes()`（自己的记账） | **439,374 KB** = 429.1 MB | 9.55% |
| **A − B** VMA 之外 | **3,944,972 KB** = 3,852.5 MB | **85.75%** |

**关键交叉验证**：VMA 在 JSON 里记录的 `Heap 0.Budget.UsageBytes = 671,088,640 B = 655,360 KB`，与它自己的 `total.BlockBytes` **逐字节相同**。这个 `UsageBytes` 来自 `VK_EXT_memory_budget` 扩展 —— 那是**驱动上报**的堆用量，不是我们自己算的。也就是说：

- 驱动自己说：「这个进程在这个堆上用了 **640 MB**」。
- `dumpsys meminfo` 说：「这个进程的 GL mtrack 是 **4,492 MB**」。

两个数字差了 3,852 MB。**它们量的根本不是同一件事** —— 见 §5。

---

## 1. 为什么这个实验必须做（以及我之前错在哪）

t14 末尾我写下：

> 「Q1 已证实：GL mtrack 与渲染分辨率不成比例」
> 「剩下的 4,061 MB 在驱动侧伴随内存、应用侧无法溯源」

第一句是对的（分辨率降 4 倍，GL mtrack 几乎不动）。第二句是**未经验证的推断**，而且错在两处：

1. **`total_page_bytes()` 不是 VMA 的账本**。它只是把 `Impl::pages[].page_size` 加起来 —— 那是*我们的*记账，只记录了「我们自己 create_page 出的页有多大」。VMA 可以在页之外持有东西（块内碎片、未归还的空闲区间、以及将来任何绕过页路径的分配），这部分 `total_page_bytes()` **结构上看不见**。
2. **VMA 的标准账本 API 一次都没被调用过**。全仓搜索 `vmaBuildStatsString` / `vmaCalculateStatistics` / `vmaSetAllocationName` 命中 **0 次**。也就是说，我们连「VMA 手里到底有多少」这个最基本的问题都没问过，就下了「应用侧无法溯源」的结论。

这正是用户的反问戳中的地方。

---

## 2. 做了什么（instrumentation，只读，不改策略）

全部改动都是**只观测、不改变任何分配行为**：不碰页大小、不碰桶策略、不碰 `VmaAllocationCreateInfo` 的 usage/flags，只增加命名和读数。

### 2.1 `VulkanPagingAllocator::log_vma_stats(const char* tag, bool dump_json)`

`MagicBlocks/src/backend/vulkan/vulkan_allocator.cpp`（新增，约 190 行）

- `vmaCalculateStatistics(vma, &ts)` → 打 `total` 汇总行 + 逐 `memoryType[i]` + 逐 `memoryHeap[i]`。
- `vmaBuildStatsString(vma, &json, VK_TRUE)` → `detailedMap=true`，得到逐块、逐分配的 JSON；写完 `vmaFreeStatsString`。
- 返回 `total.BlockBytes`（纯软件态返回 0，单测不受影响）。

**踩到的坑（VMA 3.5.0 结构体布局）**：`VmaTotalStatistics::total` 的类型是 `VmaDetailedStatistics`，而 `blockCount`/`blockBytes`/`allocationCount`/`allocationBytes` 在**里层**的 `VmaStatistics statistics` 里，`unusedRangeCount` 在外层。VMA 3.5.0 **没有** `VmaStatInfo` 这个类型（那是 2.x）。按 2.x 的写法写会得到 `C2039 "unusedBytes" 不是 "VmaDetailedStatistics" 的成员`。

### 2.2 给分配命名（这是能逐条追溯的前提）

- 新增 `name_allocation()` 包装 `vmaSetAllocationName`（VMA 自己复制字符串，传临时 `std::string::c_str()` 安全）。
- **桶页**（`create_page`）：`"buffer.Vertex#0"` / `"buffer.Index#1"` / `"buffer.Staging#2"` / `"buffer.Texture#5"`。
- **图像页**（`allocate_image_page`）：`ImagePageRequest` 新增 `const char* name`；`vulkan_target.cpp::create_image` 新增末尾默认参数 `const char* name = nullptr`，交换链传 `"swapchain.ms"` / `"swapchain.depth"`，读回缓冲传 `"readback.color"`。
- 未命名的（VMA 内部给 VkImage 找位置时产生的占位）在 JSON 里显示为空 —— 见 §3 里的 `<unnamed>`。

### 2.3 三个采样点

| 采样点 | 位置 | 含义 |
|---|---|---|
| `create_resources` | `scene_renderer.cpp::create_resources()` 末尾（`return true` 前） | 只有资源，**还没有交换链** |
| `swapchain` | `vulkan_swapchain.cpp::log_chain_footprint()` 末尾 | 资源 **+** 本帧交换链（`dump_json=true`） |
| `dtor-before-free` / `dtor-after-free` | `~VulkanPagingAllocator()` 归还前 / 归还后 | 归还前应等于最后一次；归还后必须归零 |

### 2.4 取数通道：logcat 分片（三次路径失败后被迫改法）

真机上「应用可写 + 宿主可读」的位置**不存在**，三次实测全是失败：

| 路径 | 结果 |
|---|---|
| `/data/local/tmp/` | `drwxrwx--x shell:shell`，app 非 shell 组 → `fopen` EACCES |
| `/data/user/0/<pkg>/files/` | app 能写；但 `adb run-as` 的身份是 `u:r:runas_app:s0`，SELinux 把 app data 判为 sensitive → **读不到** |
| `/sdcard/Android/data/<pkg>/files/` | 本包 `requested permissions:` 为**空**，即没有申请任何存储权限 → 目录建成 `shell:ext_data_rw` 后 app 写仍 EACCES |

**最终方案**：把统计 JSON 切片灌进 logcat（应用一定能写、宿主一定能读），抓下来按序拼回。

**踩到的坑**：`logcat` 对单条消息有 **1024 字节硬上限**，超出**静默截断**、不报错。第一次用 1800 字节切片，拼回来的 JSON 是坏的（`':' or '}' expected near ...`），而**日志上完全看不出问题**。改成 **800 字节**切片 + 每段带 4 位长度校验（拼装侧比对 `declared` vs `got`），才拿到完整可解析的 5,908 字节 JSON。

---

## 3. 实测数据

### 3.1 环境与构建指纹（必核）

| 项 | 值 |
|---|---|
| 设备 | `XCD1205AF826201978`（MDP1221），2160×1440 |
| GPU / 驱动 | **Mali-G57 MC2**，Vulkan 1.1.177 |
| 安装包 | `versionCode=1`，`versionName=1.0`，`primaryCpuAbi=arm64-v8a`，`lastUpdateTime=2026-11-20 10:58:55` |
| APK SHA-256 | `272FAF86B1F89427EC6C1CB92436CBD187917AEF269085F7765F1B2E2E216C24` |
| APK 大小 | 33,457,253 B |

> 本任务期间共构建 5 版 APK（JSON 落地路径迭代 ×3、logcat 分片大小迭代 ×1），**最终测量用的是第 5 版**（800 B 分片 + 长度校验）。前四版只用于定位取数通道，其数据不进入本报告结论。五版哈希全部记录在 `docs/.probe-t52t19/t19-apk-hashes.txt`。
>
> 五版逐版用途：v1 `99FC2D48…`（写 `/data/local/tmp`）、v2 `42061215…`（写 `files/`）、v3 `9FAA7AE0…`（写 `/sdcard/…/files/`）、v4 `64E87E0E…`（logcat 分片，1800 B 切片 → 段间丢字符）、v5 `272FAF86…`（800 B 切片 + 4 位长度校验 → 完整）。

### 3.2 三轮独立进程启动（稳定性）

协议：`check-device-free.ps1` 门（exit 0）→ `am force-stop` 三个污染源 → 核 `pidof` 为空 → `logcat -c -b all` → `am start`（**不用 `-W`**）→ 等 30 s → 同一时刻取 `dumpsys meminfo` + logcat。

| 轮 | pid | GL mtrack (KB) | EGL mtrack | Graphics | Native Heap | TOTAL PSS | VMA BlockBytes (KB) | VMA AllocBytes (KB) |
|---|---|---|---|---|---|---|---|---|
| r1 | 16753 | **4,600,332** | 85,064 | 4,685,396 | 25,231 | 4,773,399 | 655,360 | 439,374 |
| r2 | 16954 | **4,600,332** | 85,064 | 4,685,396 | 25,151 | 4,773,009 | 655,360 | 439,374 |
| r1 复启 | 17124 | （同 r1 口径，见 logcat） | — | — | — | — | 655,360 | 439,374 |

**三轮所有数字完全一致；r1 与 r2 的 VMA 统计 JSON SHA-256 逐字节相同**（`D4BB96DA29BCBE33FF52E01414B146B20BBEE06D8B37D1A3C4C73C3E78E05976`）。t14/t18 里 2 MB~41% 的抖动在这一档没有出现 —— 因为这次采的是**同一进程同一帧内**两个独立来源的数，不是两次运行之间的比较。

### 3.3 两个采样点的差分（谁占了那 640 MB）

| 采样点 | allocs | blocks | BlockBytes | AllocationBytes | 我们的页字节 | 块/页倍数 |
|---|---|---|---|---|---|---|
| `create_resources`（无交换链） | 3 | 2 | **384 MB** | 136 MB | 136 MB | 282% |
| `swapchain`（含 4 MS + 4 深度） | 19 | 3 | **640 MB** | 429 MB | 429 MB | 149% |

差分 = 256 MB，正好是交换链那 4 张 MS(48,600 KB) + 4 张深度(24,300 KB) 加上 VMA 的块对齐余量。

### 3.4 逐条分配清单（VMA JSON 原文，`swapchain` 采样点）

```
Total: BlockCount=3  BlockBytes=671,088,640 B (640.0 MB)
       AllocationCount=19  AllocationBytes=449,919,488 B (429.1 MB)
       UnusedRangeSizeMax=218,669,056 B (208.5 MB)   <- 块内一块 208 MB 的空洞

pool Type 0   PreferredBlockSize = 268,435,456 (256 MB)
 block[0]  TotalBytes=128 MB  Unused=0 KB   allocations=2
    off=0           67,108,864 ( 65,536 KB)  buffer.Vertex#0
    off=67,108,864  67,108,864 ( 65,536 KB)  buffer.Index#1
 block[1]  TotalBytes=256 MB  Unused=2,442 KB  allocations=15
    off=0            8,388,608 (  8,192 KB)  buffer.Staging#2
    off=8,388,608    8,388,608 (  8,192 KB)  buffer.Texture#5
    off=16,777,216     266,240 (    260 KB)  image#6
    off=17,043,456       6,912 (      7 KB)  image#7
    off=17,050,368       1,280 (      1 KB)  <unnamed>     <- VMA 内部对齐占位
    off=17,051,648      25,344 (     25 KB)  image#8
    off=17,076,992       3,328 (      3 KB)  <unnamed>
    off=17,080,320       6,912 (      7 KB)  image#9
    off=17,087,232       1,280 (      1 KB)  <unnamed>
    off=17,088,512       6,912 (      7 KB)  image#10
    off=17,095,424       1,280 (      1 KB)  <unnamed>
    off=17,096,704       6,912 (      7 KB)  image#11
    off=17,103,616       1,280 (      1 KB)  <unnamed>
    off=17,104,896       6,912 (      7 KB)  image#12
    off=17,111,808       1,280 (      1 KB)  <unnamed>
    off=17,113,088  49,766,400 ( 48,600 KB)  swapchain.ms#13
    off=66,879,488  49,766,400 ( 48,600 KB)  swapchain.ms#14
    off=116,645,888 49,766,400 ( 48,600 KB)  swapchain.ms#15
    off=166,412,288 49,766,400 ( 48,600 KB)  swapchain.ms#16
    off=216,178,688 24,883,200 ( 24,300 KB)  swapchain.depth#17
    off=241,061,888 24,883,200 ( 24,300 KB)  swapchain.depth#18
    off=265,945,088   2,490,368 (  2,432 KB)  <unnamed>
 block[2]  TotalBytes=256 MB  Unused=213,544 KB  allocations=2
    off=0           24,883,200 ( 24,300 KB)  swapchain.depth#19
    off=24,883,200  24,883,200 ( 24,300 KB)  swapchain.depth#20
    off=49,766,400 218,669,056 (213,544 KB)  <unnamed>     <- 208 MB 空洞
```

**这张表就是用户要的「溯源」**：4,600,332 KB 里那 640 MB，一条一条都点得出名字 —— 顶点 64 MB、索引 64 MB、暂存 8 MB、纹理 8 MB、4 张 4x MSAA 各 48.6 MB、4 张 D16 深度各 24.3 MB、以及零碎 image 若干。

### 3.5 堆预算（VMA 从驱动处读到的事实）

```
Heap 0  Flags=[DEVICE_LOCAL]  Size=8,160,727,040 B (7,783 MB)
        Budget.BudgetBytes = 6,528,581,632 B (6,226 MB)
        Budget.UsageBytes  =   671,088,640 B (  640 MB)   ← 与 BlockBytes 逐字节相同
```

`UsageBytes` 由 `VK_EXT_memory_budget` 提供，是**驱动侧**口径的「本进程本堆用量」。它说 640 MB。

---

## 4. 那 3,852 MB 是什么？（诚实分界）

这是本报告最关键的一节。必须把「已证实」和「推断」分清楚。

### 【已证实】

1. 它**不是** Vulkan 的 `VkDeviceMemory`。证据有两条且互相独立：
   - VMA 账本 `BlockBytes = 640 MB`，而 VMA 是本仓**唯一**持有 `VmaAllocator` 的对象（`tools/check_no_raw_alloc.py` 强制：全仓零裸 `vkAllocateMemory`）；
   - 驱动自己的 `VK_EXT_memory_budget::UsageBytes = 640 MB`。
2. 它**不是** gralloc/GraphicBuffer。t14 Q2 已证实：37 处 `vkCreateImage` 全部走 VMA，裸分配 0 处。
3. 它**不随**渲染分辨率变化（t14：分辨率降 4 倍，GL mtrack 几乎不动），**不随**引擎创建时机变化（t18：4 次运行全部 4,337,332 KB），**不随**本次 instrumentation 变化（本报告 3 轮全部 4,600,332 KB）。
4. 它**独立于**我们的分配器生命周期 —— 见 §6 的 `dtor` 观测。

### 【推断】（标出来，不当结论用）

`GL mtrack` 这个计数器在 Mali 驱动上的口径，历史上包含的是**驱动内部为该进程建立的「图形内存」记账**，其来源包括但不限于：驱动自己为命令缓冲/描述符/着色器/tile 中转分配的内存、`vkAllocateMemory` 之外通过其它路径拿到的 DMA-BUF、以及**驱动为该进程预留但未提交**的地址空间/池。

我倾向于「驱动侧固定池 + 我们的分配落在其中，而不是额外叠加」这一解释，理由是：`GL mtrack` 在同档位是**近常数**（t18 四次运行、两种 APK、四个 pid 全部 4,337,332 KB；本次三 pid 全部 4,600,332 KB），而我们的分配从 136 MB 变到 429 MB 时它**纹丝不动**。一个真的「我们的分配 + 驱动开销」的加法型计数器，不可能在 293 MB 的分配量变化下保持常数。

**但这一条我没有直接证据**（没有拿到驱动的 `dma_buf` 清单，也没读 Mali 闭源驱动会计逻辑），所以它只是推断，不是结论。要证实它需要一个独立的观测通道 —— 见 §7。

### 一句话纠正

原来那句「剩下 3.7 GB 在驱动侧伴随内存、**应用侧无法溯源**」应改为：

> 「3.7 GB 不在 Vulkan 分配账本内，VMA 与驱动 `memory_budget` 两个来源一致地把我们自己的显存用量钉在 **640 MB**。这个 3.7 GB 是驱动为该进程持有的非 Vulkan 显存记账，其构成需要 Mali 驱动侧观测，**但『我们自己用了多少』这个问题已经有确定答案，不再是未知**。」

---

## 5. 为什么 A 和 B 能差 7 倍还是都对

`GL mtrack` 和 `VK_EXT_memory_budget::UsageBytes` 都是「显存用量」，但它们量的东西不同：

| | `GL mtrack`（`dumpsys meminfo`） | `UsageBytes`（`VK_EXT_memory_budget`） |
|---|---|---|
| 提供方 | Android `libmemtrack` HAL ← GPU 驱动 | Vulkan 驱动 |
| 语义 | 该进程占用的**图形内存**（驱动自定义口径） | 该进程在该 **VkDeviceMemory 堆**上的分配量 |
| 本机实测 | 4,600,332 KB | 655,360 KB |

同一份 `dumpsys meminfo` 里还并列着 `EGL mtrack = 85,064 KB` —— 那是另一个 HAL 通道，比 `GL mtrack` 小 54 倍。三个数同时存在、互不矛盾，说明它们各自有各自的定义域。**拿 `GL mtrack` 当「我们申请了多少显存」来对表，从一开始就是口径错误** —— 这是 t14~t18 所有「对不上」的总根源。

---

## 6. `dtor` 采样点与 present 崩溃（独立发现）

### 6.1 `dtor` 观测

`~VulkanPagingAllocator()` 里加了 `dtor-before-free` / `dtor-after-free` 两个采样点，预期是「归还前 = 最后一次 swapchain 采样」「归还后 BlockBytes = 0」。

**实测**：r1/r2 在本轮 30 s 窗口内**没有出现 `-dtor`** —— 进程全程存活，`swapchain` 只创建了一次（`累计创建=1`），应用正常渲染（`MB_PERF fps=22.90`）。因此 `dtor` 的两个点在这一轮**未被触发**，属于未覆盖项，见 §7。

### 6.2 present 崩溃（第一版 APK 观测到）

第一版 APK 在 30 s 窗口内连续崩了两次（pid 14661、14821），每次崩溃栈**完全一致**：

```
Fatal signal 11 (SIGSEGV), code 1 (SEGV_MAPERR), fault addr 0xc
  #00  libui.so      android::Fence::waitForever(char const*)+44
  #01  libgui.so     android::BufferQueueProducer::queueBuffer(...)+3444
  #02  libgui.so     android::Surface::queueBuffer(...)+1256
  #03  libvulkan.so  vulkan::driver::QueuePresentKHR(VkQueue_T*, VkPresentInfoKHR const*)+2076
  #04  libmagicblocks.so  magicblocks::backend::VulkanSwapchain::present_current()+288
  #05  libmagicblocks.so  magicblocks::android::SceneRenderer::render_frame(...)+1036
```

`Fence::waitForever` 在 `fenceFd = -1`（或该 fd 已失效）时会解引用 `0xc` —— 这正是 `SEGV_MAPERR @ 0xc` 的签名。也就是：**present 时交给 `queueBuffer` 的 acquire fence 是无效 fd**。

**重要限定**：这一现象在**第一版 APK**（`99FC2D48…`）上稳定复现两次；在后续四个版本上**未再复现**（v2~v5 都跑满 30 s 正常渲染）。我**没有**定位到 v1 与 v2 之间哪一处改动让它消失（v2 只改了 JSON 落地路径），所以**不能**声称这是 instrumentation 引入的，也**不能**声称是既存缺陷。**如实记为「观察到但未定位」，不进入 D 系列**，见 §7 待办。

---

## 7. 未覆盖 / 待办（不掩盖）

1. **`dtor` 两个采样点未触发**。本轮窗口内分配器没有析构。要覆盖需要「启动 → 渲染 → 退出应用」的完整流程，但那会触发 §6.2 的 present 崩溃路径（v1 实测），两者纠缠。建议单独起一个任务做「生命周期采样」。
2. **3,852 MB 的构成未证实**。只能证明「不在 Vulkan 账本内」，不能证明「是驱动的固定池」。需要 Mali 侧观测（如 `dumpsys gpumem` / kgsl / mali 的 debugfs，本机是否有需另行确认）。
3. **present fence 崩溃未定位**（§6.2）。有明确栈、可复现（v1），但跨版本消失了，需要单独排查。
4. **`create_resources` 采样点没有落 JSON**（只打了汇总行）。第二轮我没给它 `dump_json=true`，因为交换链那份 JSON 已经回答了核心问题；若后续要「逐条列出资源期分配」，需补一次。
5. **未覆盖 0.5/0.25 分辨率档**。本次只做 1.0 档（2160×1440）。t14 已证实 GL mtrack 与分辨率无关，本次的目的不是重测那条，而是溯源，故未重复。

---

## 8. 判定：三种可能结果里的哪一种

任务里给了三种可能，实测落在**第三种**：

| 情形 | 判定 | 本次是否成立 |
|---|---|---|
| (i) VMA `blockBytes` ≈ GL mtrack | 「找到持有者了，就是 VMA」 | ❌ 差 7.0 倍 |
| (ii) VMA `blockBytes` ≫ 我们的页字节 | 「我们的记账漏了」 | ❌ 640 MB vs 429 MB，差的 211 MB 是 VMA 块对齐余量（149%），账是平的 |
| **(iii) VMA `blockBytes` ≪ GL mtrack** | **「我们没用那么多；GL mtrack 与 Vulkan 分配是两个口径」** | ✅ **14.25%** |

**第三种成立。** 且这次不是「推断第三种」，而是有**驱动侧独立背书**：`VK_EXT_memory_budget::UsageBytes` 与 VMA `BlockBytes` 逐字节相同。

---

## 9. 对 D 系列修复的含义

1. **「优化显存占用」这个方向需要重新定标。** 我们能优化的只有那 640 MB（其中交换链 4 MS + 4 深度 = 291,600 KB 形状下限占大头）。即使把这 640 MB 全砍掉，`GL mtrack` 大概仍是 4,600,332 KB 量级 —— **因为它在两个差 293 MB 的分配量下纹丝不动**（§4 已证实第 3 条）。
2. **任何以 `GL mtrack` 为验收指标的方案都要作废**，包括 T52 报告里若有用它当 KPI 的条目。替代指标应是我们自己的 `total_page_bytes()` 或 VMA `BlockBytes` —— 两者在本机逐字节相等（429,374 KB），任取其一即可，且可直接进 gtest。
3. **交换链是唯一值得动的一块**：`swapchain.ms#13~#16` 各 48,600 KB、`swapchain.depth#17~#20` 各 24,300 KB，合计 291,600 KB = 640 MB 的 45.6%。减少 image 数或降深度格式（D16 已是较省的）是仅有的真实收益点。
4. **报告 §7.2-A 的 t18 结论不变**（defer engine creation 对 GL mtrack 零收益），但现在原因更明确：不是「驱动侧伴随内存不受影响」，而是「GL mtrack 压根不反映我们的分配」。

---

## 10. 纪律与现场清理

- **未提交任何代码**。改动留在工作区（见 §11 文件清单与 `docs/.probe-t52t19/t19-diff.txt`）。
- 桌面端编译通过：`vulkan_allocator.cpp` / `vulkan_swapchain.cpp` / `vulkan_target.cpp` / `scene_renderer.cpp` 四个 TU 全部 `EXITCODE=0`。
- **污染源只 `force-stop`、从未重启**（`com.godpaint.app` / `com.hipaint.app` / `com.hsjpro.app`）。
- **一个诚实的偏差**：真机上还活着一个 `com.ugee.godpaint`（`versionName=0.1.0`，`firstInstallTime=2026-11-17 16:37:17`）—— 这是**用户自己的应用**，包名与我脚本里列的 `com.godpaint.app` **不同**，所以 `force-stop` 没命中它，`POLLUTION alive_lines=1` 记的就是它。
  - 实测它 `%CPU = 0.0`，不在前台（前台是 `com.dsh.pbrviewer` 或我们的应用），且 t19 的核心结论（VMA `BlockBytes` vs `GL mtrack` 的口径差）是**进程内自洽的账本对比**，不依赖「设备上有几个别的进程」。
  - 但我**没有**重启或强停用户这个应用（遵守「污染源只 force-stop 已知那三个、绝不重启」的纪律，也不应擅自处置用户自己的 app）。这一条作为**未覆盖项**如实记录。
- 每轮结束 `am force-stop com.magicblocks.pad`，设备已复位。
- 每轮开跑前跑 `tools/check-device-free.ps1`，全部 `exit 0`。
- 安装包身份每轮核对：`versionCode=1` / `primaryCpuAbi=arm64-v8a` / `lastUpdateTime` 逐轮记录在 timeline 里。

---

## 11. 改动清单（工作区 diff，未提交）

| 文件 | 改动 | 性质 |
|---|---|---|
| `MagicBlocks/src/backend/vulkan/vulkan_allocator.h` | 新增 `u64 log_vma_stats(const char*, bool = false) const`；`ImagePageRequest` 加 `const char* name = nullptr` | 只读观测 + 命名 |
| `MagicBlocks/src/backend/vulkan/vulkan_allocator.cpp` | 新增 `log_vma_stats` 实现（约 190 行）；`name_allocation()`；`Impl` 加 `vma_memory_type_count`/`vma_memory_heap_count`；`create_page`/`allocate_image_page` 处命名；`~VulkanPagingAllocator` 加两个采样点；`<cstdio>`、`<android/log.h>` | 只读观测 + 命名 |
| `MagicBlocks/src/backend/vulkan/vulkan_target.h` | `create_image` 末尾加 `const char* name = nullptr` | 命名透传 |
| `MagicBlocks/src/backend/vulkan/vulkan_target.cpp` | `create_image` 签名；`page_req.name = name`；读回缓冲 `"readback.color"` | 命名透传 |
| `MagicBlocks/src/backend/vulkan/vulkan_swapchain.cpp` | MS 传 `"swapchain.ms"`、深度传 `"swapchain.depth"`；`log_chain_footprint` 末尾调 `log_vma_stats("swapchain", true)` | 采样点 |
| `MagicBlocks/src/android/scene_renderer.cpp` | `create_resources()` 末尾调 `log_vma_stats("create_resources")`；加 `#include "backend/vulkan/vulkan_allocator.h"` | 采样点 |

**没有改**：页大小、桶策略、`VmaAllocationCreateInfo` 的 usage/flags、任何分配/释放路径的逻辑、任何测试。

---

## 12. 原始数据索引（`MagicBlocks/docs/.probe-t52t19/`）

| 文件 | 内容 |
|---|---|
| `t19-apk-hashes.txt` | 5 版 APK 的大小 + SHA-256 + 各自用途 |
| `t19-r1-summary.txt` / `t19-r2-summary.txt` | 每轮 GL/EGL/Graphics/Heap/PSS |
| `t19-r1-meminfo.txt` / `t19-r2-meminfo.txt` | 完整 `dumpsys meminfo` |
| `t19-r1-system-meminfo.txt` / `t19-r2-…` | 全系统 `GL mtrack`/`EGL mtrack`/`Graphics:` 行 |
| `t19-r1-vma-lines.txt` / `t19-r2-vma-lines.txt` | 所有 `[VMA]` + `[swapchain]` 日志行 |
| `t19-r1-vma-stats-swapchain.json` | **完整 VMA 统计 JSON（5,908 B 正文，可解析）** |
| `t19-r2-vma-stats-swapchain.json` | 同上，与 r1 **逐字节相同**（SHA-256 `D4BB96DA…E05976`） |
| `t19-r1-logcat-full.txt` / `t19-r2-logcat-full.txt` | 完整 logcat |
| `t19-r1-timeline.txt` / `t19-r2-timeline.txt` | 门禁、包身份、pid、采样时刻、JSON 拼装结果 |
| `t19-diff.txt` | 上述 6 个源文件的完整 diff |

复现脚本：`MagicBlocks/.probe-tmp/t19-one-run.ps1`（单轮采集）、`MagicBlocks/.probe-tmp/t19-parse-json.ps1`（JSON 解析成表）。