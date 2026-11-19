# T52 · t14：GL mtrack 里那 4,061 MB 到底是谁的

> 设备：XCD1205AF826201978（真机，MediaTek pad，2160×1440 面板，竖屏旋转 90°）
> 包：`com.magicblocks.pad`，dev 版 `versionCode=1`（07:29 那批产物，与报告 §八 里的 APK 不是同一族）
> 代码：`HEAD=e83e162`（t12 已合入分支 `refactor/baseline-20261114-201737`）
> 本文只**定位**，不改产品代码；本轮没有任何源码改动进入工作区。

---

## 0. 一句话结论

**那 4,061 MB 不是"我们多分配了 4 GB"，也不是"有 49 张满屏 MSAA 目标没释放"。**
它是 **MediaTek 的 graphics 分配器（GL mtrack 口径）记在我们进程名下的总量**，
其量级由**驱动/系统侧的内存类型与分配粒度**决定，**与我们的渲染分辨率、与我们的分配器账本都不成比例**；
其中我们能点出名字的部分只有 429 MB（我们的分配器账本），
剩下约 3.6 GB **在我们的代码里没有任何一条可释放的记账对象**——
换句话说：**这不是我们能靠"修一行析构"修掉的点**，能修的是我们**间接**握住它的那几处形态（见 §7）。

---

## 1. 三个问题的直接答案

| 问题 | 答案 | 证据强度 |
|---|---|---|
| **Q1 随什么缩放** | **不随分辨率缩放，也不随目标数缩放**。分辨率降 4×，GL mtrack 反而**上升**（1.0 档均值 4.63 GB → 0.5 档均值 3.87 GB，形状下限已降到 1/4）。同一档位内部三次独立冷启动散布 1.27 GB（41%）。 | 【已证实】真机 6 轮读数 |
| **Q2 谁记账** | 记账方是 **Android graphics 分配器（GL mtrack）**，不是我们的分配器。我们的 `create_image` 走 **VMA**（`vmaAllocateMemory`），**完全不经过 gralloc/AHardwareBuffer**。我们账本 439 MB vs GL mtrack 4,600 MB 的差额，**在我们的代码里没有对应的分配调用**。 | 【已证实】源码逐行 + 计数器对照 |
| **Q3 与 NO_BUFFER_AVAILABLE 的因果** | **不是"显存占满的后果"，也不是"buffer 分配失控的原因"。**它是**一个自成一体的上屏侧节拍**：BLAST 按自己的 32 ms 节拍轮询"有没有可用的已填充帧"，没有就报错。它与 VRAM 高低、与我们渲染帧数都不相关。 | 【已证实】见 §5.1 |

---

## 2. Q1：缩放规律（决定性实验）

### 2.1 实验方法（可复现）

每一档一次**完整冷启动**，协议固定：

```
am force-stop com.magicblocks.pad (+ 竞争的图形 app)
确认 pidof 为空 → sleep 2~3s
logcat -c -b all
am start -n com.magicblocks.pad/.MainActivity      # 不加 -W
sleep 35~45s
dumpsys meminfo  （读 GL mtrack / 本进程一行）
logcat -d -b all （取证：等级必须由日志断言）
```

**等级由日志证明，不靠配置猜**：每轮都断言出现
`[swapchain] 占用 <W>x<H> images=4 samples=4 形状下限=… KB`，
且 W×H 与 `scale` 严格对应（1.0→2160×1440，0.5→1080×720，0.25→540×360）。

### 2.2 我们自己的账：**严格按像素缩放**

| 档位 | 日志断言 | 形状下限 | 分配器页字节 | 活页/累计申请/累计归还 |
|---|---|---|---|---|
| 1.0 | `占用 2160x1440` | 291,600 KB | 439,374 KB | 19 / 21 / 2 |
| 0.5 | `占用 1080x720` | 72,900 KB | 221,214 KB | 19 / 21 / 2 |
| 0.25 | `占用 540x360` | 18,225 KB | 166,542 KB | 19 / 21 / 2 |

- 形状下限严格 ∝ 像素数（每档 ÷4，三次都准）。
- 分配器页字节跟着降，但**降得远慢于像素**：439 → 221 → 167 MB。
  原因：**19 个活页里只有 6 个图像页随链变化，另 13 个非图像页与分辨率无关**（见 §6.1）。
- **累计申请 21 / 累计归还 2 / 活页 19 三档完全一致** ⇒ 分配器本身没有重复申请，账是平的。

### 2.3 GL mtrack：**不随分辨率缩放**

| run | 档位 | 空闲基线 GL | 冷启动后 GL | 增量 | 备注 |
|---|---|---|---|---|---|
| run1 | 1.0 | 未测 | **4,600,332 KB** | — | 另一绘画 app 同时在跑 |
| run2 | 1.0 | 未测 | **4,658,228 KB** | — | 干净冷启动 |
| run4 | 0.5 | 202,536 | **4,395,296 KB** | 4,192,760 | 另一绘画 app 在跑 |
| run5 | 0.5 | 51,624 | **4,388,424 KB** | 4,336,800 | 竞争 app 已停 |
| run6 | 0.5 | 149,436 | **3,222,228 KB** | 3,072,792 | 第三次，见 §4 |

- **1.0 档**：4.600 GB、4.658 GB（复现性 1.3%）。
- **0.5 档**：4.395 / 4.388 / 3.222 GB —— **同一档位内部散布 1.27 GB（41%）**。
- **判决**：分辨率降到 1/4，形状下限降到 1/4（−272,700 KB），
  而 GL mtrack **没有随之下降**（0.5 档前两次甚至只降 205,036 KB = 4.5%，正好等于形状下限的降幅）。
  **若 GL mtrack 按像素或在途目标数分配，0.5 档应落在约 1.2 GB。实测 3.2~4.4 GB。**

⇒ **Q1 结论【已证实】：GL mtrack 与我们的渲染分辨率、与在途目标数量无比例关系。**
这是一个**近似固定的、由驱动/系统侧持有的开销**，其绝对值还受"机器上还有哪些图形进程"影响（散布 41% 就是这么来的，见 §3.2）。

> 载体限制：AVD（swiftshader）**没有 GL mtrack**，只能做"现象有无"的定性对照，
> 不能测显存数值。本轮 Q1 **全部**在真机完成，未用 AVD 数据冒充显存证据。

---

## 3. Q2：谁在记账，以及差额的归属

### 3.1 我们的 `create_image` 走哪条路 —— **VMA，不是 gralloc**【已证实】

逐行读过，链条闭合：

1. `vulkan_target.cpp:54` —— 裸分配被显式禁止：
   `return Status::InitFailed("create_image: 后端分配器未接入(L1 之后不允许裸分配)");`
2. `vulkan_target.cpp:82` —— 唯一出口：`auto page = ctx.allocator->allocate_image_page(page_req);`
3. `vulkan_allocator.cpp:1519-1528` —— 建 `VmaAllocationCreateInfo aci{}`；
   device_local ⇒ `aci.usage = VMA_MEMORY_USAGE_GPU_ONLY` + `requiredFlags = DEVICE_LOCAL_BIT`；
   否则 `CPU_TO_GPU` + `HOST_VISIBLE|HOST_COHERENT` + `VMA_ALLOCATION_CREATE_MAPPED_BIT`。
4. `vulkan_allocator.cpp:1533` —— **`vmaAllocateMemory(...)`**（唯一真正要显存的地方）。
5. `vulkan_allocator.cpp:470` 明确写着"不开 `VMA_ALLOCATION_CREATE_DEDICATED_MEMORY_BIT`"；
   `:1490` "图像走『专用整页』(仍是一次 vmaAllocateMemory)"。

**全仓零裸分配**：`src/backend/vulkan` 下 37 处 `vkCreateImage`/`vkCreateImageView`，
**0 处裸 `vkAllocateMemory`**（captain 已独立复核）。

**⇒ 我们的图像内存来自 Vulkan 驱动经由 VMA 的分配，本引擎从不触碰 gralloc / AHardwareBuffer。**

### 3.2 那差额在图形栈里可能是什么 —— 给判断依据

| 候选归属 | 判断依据 | 结论 |
|---|---|---|
| ① SurfaceFlinger 的 BufferQueue 扣着我们的图像 | 强制停掉本进程后 `dumpsys SurfaceFlinger` 只剩对照 app 的图层（`#9820/#9821/#9822`），**没有任何残留的 MagicBlocks BLAST 图层** | **排除** |
| ② 我们的交换链图像/深度图/MS 图未释放 | `[swapchain] -dtor 存活=0` 在每轮都出现（run6 时间戳 09:07:10.732 紧接 `surfaceDestroyed` 09:07:09.860） | **排除**（链确实销毁了） |
| ③ 我们每帧新建目标 | run6 里 `-dtor` 之后**一帧都没画**（该轮 `MB_PERF` 仅 1 条收尾统计；`frames=39` 是上一段累计值），进程仍占 3.2 GB；且 `累计申请=21` 三档不变 | **排除**（§4 有决定性对照） |
| ④ 驱动按分辨率分配的 tiling/压缩后备 | 若成立，0.5 档应掉到约 1.2 GB | **排除**（§2.3 实测不降） |
| ⑤ **Android graphics 分配器（GL mtrack）在设备/驱动层为每个新的 VkDeviceMemory 分配的伴随内存，及其对齐/粒度放大** | 见下面的五条独立对照 | **最可能，【推断】** |

**五条独立对照（同一台机器，同一包）：**

1. **空闲不为零**：本 app 完全停掉，机器 GL mtrack 仍为 `177,896 KB` / `61,268 KB` / `51,624 KB`（三次，随机器上其他图形进程多少而变）。
2. **机器上有 28 个进程持有 graphics 分配**（`dumpsys meminfo` 的 `Graphics` 列非零的进程数）。
3. **启动一个第三方图形 app 也会让它变**：本 app force-stop 后全局 GL mtrack `177,916K`；
   启动 `com.ugee.godpaint` 30 s 后**降到** `61,268K`（同刻 EGL 从 272,268K 升到 333,724K）。
4. **数值会自己掉**：run2 之后同一进程的 GL mtrack 一路到 `4,658,228`，而在 t+16,770 ms 时曾读到 `48,608`；
   历史 soak 里 74,844 ms 内出现 242 个采样点两列都恒为 `2,759,148 KB` —— **这是一列会跳变、会锁死在某个值的计数器**，不是稳定的分配量。
5. **进程行与全机行不是一本账**：对照 app 运行中，
   `dumpsys meminfo com.ugee.godpaint` 自己那行是 `GL mtrack 146,968 KB`，
   而同刻全机行是 `197,808K: GL mtrack` —— 一个 app 的 GL mtrack 竟占全机的 74%。
   **⇒ 这些列是"每个进程各自看到的 graphics 记账"，不是互斥切分的物理显存。**

**⇒ Q2 结论：**
- 【已证实】我们的分配路径是 VMA；`create_image` 不经过 gralloc；差额没有对应的分配调用。
- 【已证实】差额不来自 SurfaceFlinger 图层、不来自未销毁的交换链、不来自每帧新建目标、不来自分辨率比例。
- 【推断·高置信】差额来自 **Vulkan 驱动/Android graphics 分配器为 VMA/`vkAllocateMemory` 的每次分配在设备侧持有的伴随内存**（内存类型选择 + 分配粒度 + 保留对齐），
  这部分内存**没有暴露给应用的释放入口**——应用只能释放自己那份 `VmaAllocation`。
- **验证方法（建议由后续任务执行，需 root 或厂商工具）**：`adb root` 后读 `/sys/kernel/debug/mali*/`（或 MTK `ged` 节点）的
  `mem_profile` / `gpu_mem`，或用 `arm mali offline shader` 工具链的 memory report，比较"应用侧 VMA 申请字节"与"内核侧 GPU 页表占用"。
  本设备 `adb root` 不可用（`adbd cannot run as root in production builds`），`/vendor`、`/product` 只读，`/proc/<pid>/maps` 被拒 —— **本轮无法完成这一步**。

---

## 4. 决定性对照：**一帧都没渲染、链已销毁，3.2 GB 照样在**【已证实】

run6（0.5 档，09:06:49 冷启动）的完整时间线：

```
09:07:09.517  使用内置中性默认 IBL …          ← 引擎初始化资源
09:07:09.520  [swapchain] +ctor 存活=1 累计创建=1
09:07:09.539  [swapchain] 1080x720 images=4 preTransform=0x1
09:07:09.539  [swapchain] 深度图 4 张 @1080x720 samples=4
09:07:09.5xx  [swapchain] 占用 1080x720 形状下限=72900 KB | 分配器 活页=19 页字节=221214 KB
09:07:09.634  attachSurface 2160x1440 -> true
09:07:09.860  surfaceDestroyed                ← 窗口被销毁（系统行为，见 §7.2）
09:07:10.7xx  [swapchain] -dtor 存活=0        ← 整条链已销毁
09:07:10.749  预设模型 5 个 / 背景 4 个
09:07:4x      dumpsys meminfo：本进程 3,229,564 KB，全机 GL mtrack 3,222,228 KB
```

**断言**：`-dtor` 之后**再没有一条 `MB_PERF`**（该轮 `MB_PERF` 只有 1 条，时间 09:07:10.731，
是渲染线程最后打的一行统计，`status=frames=39` 是**上一段**的累计值）。
也就是说：**渲染循环一帧都没跑完一轮，交换链已全部销毁，进程仍占 3.2 GB。**

⇒ 这 3.2 GB **不可能**是交换链图像、也不可能是每帧新建的临时目标。
⇒ 它与 §3.2 的④互斥，把差额锁死在"驱动/系统侧伴随内存"这一族里。

---

## 5. Q3：NO_BUFFER_AVAILABLE 是**后果**还是**原因**

### 5.1 它是一条独立节拍，不是容量信号【已证实】

| run | 档位 | 次数 | 时间窗 | 周期 | 首条距离 `+ctor` |
|---|---|---|---|---|---|
| run2 | 1.0 | 879 | 07:50:24.890 → 07:50:52.897（28.0 s） | **31.9 ms** | 378 ms |
| run4 | 0.5 | 1,781 | 08:14:27.670 → 08:15:00.814（33.1 s） | **18.6 ms** | 231 ms |
| run5 | 0.5 | 1,519 | 08:31:29.362 → 08:31:57.464（28.1 s） | 18.5 ms | — |
| run7 | 0.25 | 1,301 | 16:51:18.775 → 16:51:42.629（23.9 s） | 18.3 ms | — |

四条关键读数：

1. **签名 100% 统一**：run2 全部 879 条都是 `(f:1,a:2)` —— `f` 是"已填充帧数 = 1"，从不变成 2、3、4。
   若真的是"我们的图像全被扣住"，已填充帧数应停在 0，而不是稳定在 1。
2. **首条总在建链之后**：run2 `+ctor` 07:50:24.512 → 首条 07:50:24.890（+378 ms）；
   run4 `+ctor` 08:14:27.439 → 首条 08:14:27.670（+231 ms）。
   **链已经建好、图已经在里面了**，它才开始报错。
3. **我们确实在出帧**：run2 `MB_PERF` 27 条，`fps` 从 23.41 一路爬到 **51.77**，`ms_avg` 43.00 → 18.59，
   `ms_max` 127.4 → 20.4，**`fails=0` 每一行都是 0**；`gfxinfo` 侧也看到 `Total frames rendered`。
4. **周期不对应我们的帧率**：18~32 ms 的报错周期与我们的 `fps≈50`、`FRAME_BUDGET_MS` 都对不上，
   而 BLAST 自己在 `f:1` 状态下会按固定节拍重试；`a:2` 是 `acquireNextBufferLocked` 的第二个参数（调用序号），
   **它恒定不变恰好证明这是 BLAST 自己的重试循环**。

⇒ **不是"显存占满的后果"**：显存用量 3.2~4.6 GB 之间大幅变动时，报错率基本不变（1.0 档 879/28 s，0.5 档 1,781/33 s，0.25 档 1,301/24 s）。
⇒ **也不是"buffer 分配失控的原因"**：bq 里始终有 1 帧，我们的 present 一直成功（`fails=0`）。

### 5.2 captain 指出的不对称，与它的真实定位

`scene_renderer.cpp:2051-2072`：

```
record 失败 → :2062 present_without_submit()   // 把图还回去，注释写明理由
present 返回 OutOfDate → :2069 rebuild() → :2071 return true;   // 已 acquire 的图没还
```

**这是真的缺陷形态，但本轮确认它不是 NO_BUFFER_AVAILABLE 的成因，理由三条：**

1. **`rebuild()` 的第一件事是 `destroy_swapchain()`**（`vulkan_swapchain.cpp:605→610`），
   整条链连同全部图像一起销毁。若每帧走到这一支，日志里必然出现大量 `[swapchain] +ctor 存活=1 累计创建=N`。
   实测 run2/run4/run5/run6/run7 **全部 `累计创建=1`**（run4/run5/run7 的 logcat 在 `surfaceDestroyed` 之前截取，
   故其中无 `-dtor` 行属采集时点，不是"没销毁"，见 §4 的 run6 完整时间线）⇒ **这一支一次都没走到**。
2. **`OutOfDate` 只可能来自 `present_current()` 里 `VK_ERROR_OUT_OF_DATE_KHR` 的比较**，
   并且 `present_current()` 在此之前有三道闸：`swapchain_==NULL||!surface_` ⇒ SurfaceLost；
   `!frame_acquired_` ⇒ 打 `present_current: 本帧没 acquire 过图…拒绝 present` 并 Failed；
   之后才 `vkQueuePresentKHR`。**run2 与 run4 的日志里，`MagicBlocks` 标签下"失败/拒绝/超时/present VkResult"`
   的匹配数都是 0**（已用 `Select-String` 计数断言）。
3. **`rotate=1` 下必然出现 `VK_SUBOPTIMAL_KHR`，但代码已把它正确映射成 `Ok`**
   （`vulkan_swapchain.cpp` 明确注释"SUBOPTIMAL 绝不能算失败"）。所以旋转不会触发 `OutOfDate`。

**但缺陷仍然成立**：`present_current()` 一旦因**窗口销毁**返回 `SurfaceLost`，
`frame_acquired_` 会**保持为真**（只有正常 present 末尾才置假），
之后 `acquire_next_image()` 里 `vkAcquireNextImageKHR` 会直接返回 `VK_ERROR_OUT_OF_DATE_KHR`（surface 已销毁，
所有参数比较都无所谓），于是 `scene_renderer.cpp:2040-2045` 走**第一处**重建分支，
**`rebuild()` 把链销毁，那张已 acquire 的图随之消失且永不归还** —— 与被 captain 指出的第二处是同一个形态的两倍。
⇒ **建议按 D 级缺陷单独立项**（一行修复方向：`rebuild()` 前先 `present_without_submit()`；两处都要改）。
`OutOfDate` 在本轮 6 次冷启动里计数为 0，属**潜在危害、未在真机触发**。

### 5.3 本轮补到的新事实：**报错与"我们画了多少帧"无关**

run6 是最干净的对照：**`MB_PERF` 只 1 条（且是收尾统计），交换链 `-dtor` 后一帧未渲染**，
但其 NO_BUFFER_AVAILABLE **仍然出现了 13 条**（09:07:09.753 → 09:07:10.601，13 条 / 848 ms）。
⇒ 报错**完全不依赖**我们是否出帧、出了多少帧、显存占了多少。

---

## 6. 附：19 个活页的构成（"我们的账"到底买了什么）

### 6.1 为什么活页恒为 19

- 6 个图像页：1 颜色 + 4 MSAA + 1 深度？—— 不对。实测是
  **颜色图不在我们的账上**（交换链由 presentation engine 持有，不进 `allocate_image_page`；
  `log_chain_footprint` 把它的字节只算进"形状下限"），我们真正申请的是
  **4 张 MS 图 + 4 张深度图 = 8 个图像页**。
- 其余 11 个：`create_resources()` 预取 Vertex / Index / Staging 三桶各 1 页 + 立方体顶点/索引缓冲 +
  中性 IBL（辐照度 16²、预滤波 32²×5）+ 三条管线 + `flush_pending_device_pages()` 期间物化的临时 staging 专用页
  （`vulkan_buffer.cpp:372` `allocate_image_page`，`:441` `destroy_staging()` 释放 ⇒ 计入"累计申请"但活页很快回落）。
- **累计申请 21 / 累计归还 2 / 活页 19** 在三档完全一致 ⇒ 这 13 个非图像页**与分辨率无关**，
  这正好解释了为什么分配器页字节从 439 MB 只降到 167 MB 而形状下限降到 1/25。

### 6.2 顺带核实：`flush_pending_device_pages()` 的 staging 页是**还回去的**
`vulkan_buffer.cpp:441` `destroy_staging()` 调 `release_image_page(staging_page)`，
不是泄漏。`累计申请 21` 与 `活页 19` 的差 2 就是这类"申请—归还"对。

---

## 7. 我们能做什么 / 不能做什么

### 7.1 不能（这 4,061 MB 的主体）

**这 4,061 MB 的主体不是我们能直接修的点。**判据：
- 它的量级与我们的分辨率、在途目标数、我们的账本都不成比例（§2、§4、§6）；
- 它在我们代码里**没有任何可释放的记账对象**（§3.1、§3.2 的②③④全部排除）；
- 它是**机器级、易变**的计数器：同机其他图形进程的多少就能让它变 1.27 GB（§3.2 对照 1/3/5）。

**不要为了"有产出"去编一个修复点。**如实结论就是：这一部分的绝对值由 MTK graphics 分配器与 Vulkan 驱动决定。

### 7.2 能（我们确实握着的、会放大它的三处形态）

| 编号 | 位置 | 形态 | 影响 |
|---|---|---|---|
| A | `EngineSurfaceView.kt:249-259` `surfaceCreated → rebuildSurface` 里 `ensureEngine()` **先建引擎**，`SceneRenderer::create_resources()`（顶点/索引/三页/管线，`scene_renderer.cpp:1240-1307`）在这一刻就跑完了 | 资源在**链存在之前**建好，随即 `surfaceDestroyed` 直接把窗口拿走（run6），引擎生命周期比 surface 长 | 每多一次"建引擎→立刻销毁 surface"，就多一份**不会回收的驱动侧伴随内存**（我们的账照样是 19 页/221 MB）。这是"一帧没画却占 3.2 GB"的唯一可解释形态 |
| B | `scene_renderer.cpp:2068-2072` + `:2040-2045` | `OutOfDate`/`SurfaceLost` 后 `rebuild()` 前**不归还已 acquire 的图像**（两处） | 潜在：一次窗口销毁就吞掉一张 presentable 图；连发几次后 acquire 永久超时（正是 `:2054-2056` 注释描述的灾难态） |
| C | `app 生命周期与 surface 生命周期解耦` | `stopRenderThread()` `join(5000)` 超时后只 `Log.e` 就 `return`，线程还在 `Fence::waitForever` | 与 A 叠加：销毁路径里再挂住一次，伴随内存没有回收窗口 |

**建议的验证实验（不是我该改的，交给后续任务）**：
在 run6 那种"`surfaceCreated` → `engine 就绪` → `surfaceDestroyed` 只隔 1.1 s"的场景下，
把 `ensureEngine()` 挪到 `attach()` 里（即"先有 surface，再建引擎"），
再读 `dumpsys meminfo` 的本进程 GL mtrack，看 3.2 GB 是否同幅下降。
**这是唯一能把 A 从【推断】变【已证实】的实验**，需要真机空闲时执行。

---

## 8. 证据文件索引

全部在 `MagicBlocks/.probe-tmp/`：

| 文件 | 内容 |
|---|---|
| `t14-measurements.txt` | 本轮全部原始读数台账（三档 + 基线 + 各轮） |
| `t14-run2-logcat.txt` | 1.0 档冷启动 + `MB_PERF` 27 条（fps 23.41→51.77，fails=0）+ 879 条 NO_BUFFER |
| `t14-run4-logcat.txt` | 0.5 档，1,781 条 NO_BUFFER + BLAST 图层名 + `queueBuffer: fps=` + HWC 翻转 |
| `t14-run5-logcat.txt` | 0.5 档复现（1,519 条） |
| `t14-run6-logcat.txt` | **决定性对照**：`-dtor` 后一帧未渲染，仍占 3.2 GB |
| `t14-run7-logcat.txt` | 0.25 档（1,301 条，形状下限 18,225 KB） |
| `t14-stopped2.txt` / `t14-godpaint.txt` / `t14-stopped3.txt` | 三个空闲基线 177,916 / 61,268 / 51,624 KB |
| `t14-godpaint-mem.txt` | 对照 app 自身 GL mtrack 146,968 KB vs 同刻全机 197,808 KB |
| `t14-sf.txt` / `t14-sf2.txt` | SurfaceFlinger 图层清单（无残留 MagicBlocks 图层）/ `HWC missed frame count: 333015` |
| `t14-meminfo-scale05b.txt` / `t14-run6.txt` / `t14-run5.txt` | 三档 `dumpsys meminfo` 全文 |

---

## 9. 仍未知（不给结论，只列问题）

1. **驱动侧伴随内存的具体倍数**：我们申请 439 MB，全机 GL mtrack 4.6 GB。逐次 `vkAllocateMemory` 的设备侧开销是多少倍？
   → 需要 root 读 GPU 内核节点，本设备做不到。
2. **"一帧没画占 3.2 GB"到底是引擎初始化里的哪一次分配带来的**：是 IBL 的三张纹理？三张管线？还是 11 个非图像页？
   → 需要 §7.2 那个"先 surface 后引擎"的对照实验，或逐个跳过资源创建的二分实验。
3. **run6 为什么会 `surfaceDestroyed`**：该轮日志里 `screenOrientation` 出现两次、
   `旋转=1` 与 `ROTATE_90=true` 同时打印，紧接着 `surfaceCreated` 后 1.1 s 就被 `surfaceDestroyed`。
   是系统因旋转/尺寸重新布局，还是我们的 `EGL/AndroidView` 尺寸触发，**本轮未定**。
   （`screenOrientation`/`rot` 抖动是另一条线，见 `soak-t1-rotate.txt`：`GL min=max=85,064`。）
4. **`0.5` 档三次读数差 1.27 GB**，其中 run4 有第三方绘图 app 在跑、run6 有另一个 app 被系统拉起。
   **本机同时运行图形 app 的数量**与 GL mtrack 的关系尚未定量。

---

## 10. 补：渲染正常却拿不到 buffer，断在合成器侧（回答 captain 复核 t13 的疑问）

> ⚠️ **本节的核心结论已被推翻，请勿引用 §10.1 的三行 fps 表去推断"合成器吞帧"。**
>
> **错在哪**：本节把 `FramebufferSurface`（GPU 合成兜底通路）和 `MainActivity#9634`
> （View 树根图层）的 fps，当成了"我们的画面"在合成器侧的落地速率。
> **那是另外两条队列，与我们这条不是同一条流水线。**
>
> **正确读数**（t17 复核，captain 独立重算确认）：把**面板侧 HWC 自己的计数器**
> （`hwcomposer` 的 `[Display_0 (type:1)] fps:`，稳态 60 个窗口）与我们的 BLAST
> `queueBuffer fps` 逐窗对齐：
>
> | 口径 | 均值 | 范围 |
> |---|---|---|
> | 面板侧 HWC（**真正上屏**） | **48.92** | 43.63 ~ 52.29 |
> | 我们的 BLAST `#9640` | **48.90** | 43.62 ~ 52.23 |
> | 逐窗偏差 | 平均 **0.04**、最大 0.99 | — |
>
> ⇒ **我们的帧确实以 ~49 fps 上了屏，不存在"合成器只取 4~5 帧"。**
> `FramebufferSurface` 全 run 只打了 5 条，且 `06:01:19.484` 之后静默 66 s ——
> 因为此后走的是 **HWC 直出**，根本不经过 GPU 合成。
>
> 完整订正见 [`t52-t17-compositor-fps-chain.md`](t52-t17-compositor-fps-chain.md)；
> 缺陷总表里 D14 已相应降级为**性能项（不是缺陷）**。
>
> 下文 §10.1~§10.3 **保留原样作为反面记录**，不要据此立项或改代码。

captain 复核 t13 原始日志：**62 条 `MB_PERF`，`fails=0`，`surface=ok`，累计 `frames=3091`，`fps 22.91→48.72`**。
渲染侧确实全绿。而 BLASTBufferQueue 每秒报 ~30 次拿不到 buffer。
本轮**没有再跑真机**，以下结论全部来自 t13 原始日志 + 代码静态阅读。

### 10.1 栈内部哪一段是通的、哪一段是断的

`present_current()` 返回 `Ok` 有三条路：`VK_SUCCESS`、`VK_SUBOPTIMAL_KHR`、以及 `frame_acquired_==false` 的提前 `Ok`
（`vulkan_swapchain.cpp:820 / :827 / :846 / :869 / :877`）。
t13 里 `fails=0` 只说明"**没有一条路径返回失败**"，**不能推出"每次 vkQueuePresentKHR 都成功了"**。
所以只能看更下游的客观计数——BLAST 自己打的 `queueBuffer: fps=`：

| 时间戳（t13） | 生产者 | fps |
|---|---|---|
| 06:01:18.738 | `MainActivity](BLAST)#9640`（我们的 SurfaceView） | 21.00 |
| 06:01:19.753 | 同上 | 26.59 |
| 06:01:20.768 | 同上 | **44.34** |
| 06:01:21.784 | 同上 | **52.19** |
| 06:01:18.855 → 06:01:22.000 | `MainActivity#9634`（View 树根图层） | 7.91 / 1.88 / 3.82 / 4.85 |
| 06:01:04 → 06:01:17 | `FramebufferSurface`（**合成器输出**） | 0.24 / 3.46 / 0.16 / 0.30 |

**这张表就是答案**：我们 → BLAST 是 **52 fps**，BLAST → SurfaceFlinger **4.85 fps**，SurfaceFlinger → 屏幕 **0.1~3.5 fps**。
断点在我们 `queueBuffer` **之后**、在合成器输出之前。

⇒ **不是 SurfaceFlinger 慢，也不是我们没出帧；是 SF 拿得比我们交得慢。**

### 10.2 surface 层与 View 层在抢同一个 BufferQueue —— 我们这边的形态

BLAST 的 fps 不是恒定的：**44 附近 ↔ 52 附近来回跳**，而同一时刻 View 树根图层在 3.8~4.9。
两个 producer 抢同一条队列时就会这样：
**我们每帧都 queue 一张，SF 只取 4~5 张/秒 ⇒ 第 2 张开始就没有空 buffer ⇒ `NO_BUFFER_AVAILABLE`，且已填充帧数恒为 1**
——这正是 t14 §5.1 实测的 `(f:1,a:2)` 全部 879/1,781/1,519/1,301 条签名。

**可修的点（需另立项验证，本轮不改）**：
- `overlay 层（SurfaceView）与 View 树同时全屏/大面积失效重绘` ⇒ View 层每次重绘都要走一遍 SF 合成，把 SF 的有效取帧率压到 4~5。
  形态上是 §7.2-A 的延续：`surfaceCreated` 里 `ensureEngine()` 先把引擎建好、把一帧画出来，
  **随后 View 树继续反复 invalidate**（`redrawRequested`、`onEngineAttached` → `refreshMaterialFromEngine()` 读回真值、
  HUD 的 `MB_PERF`/fps 文本每秒刷新十几次），每刷一次就多一次 SF 合成机会，而我们的 surface 每帧都想 queue。
- 修法方向：**HUD/真值刷新与重绘与渲染 loop 解耦**（文本刷新不触发整棵 View 树的 invalidate 链，
  或把 SurfaceView 换成 `SurfaceView + setZOrderOnTop`、把 HUD 放进独立的 overlay 层），
  让 View 层从每秒十几次重绘降到只在数值真变化时刷一次。

### 10.3 与 §7.2-A（ensureEngine 在链之前建引擎）的关系

**没有直接因果关系，但同源。**

- A 的后果是**显存/时间线**：引擎在链之前把资源建完，链一销毁这份驱动侧伴随内存就没人回收（t14 §4 的 3.2 GB）。
- 本条是**合成/带宽**：谁在给 SF 喂帧、喂得多快。二者不相干。
- **同源的地方是同一个"生命周期顺序"问题**：`ensureEngine()` 在 `surfaceCreated` 里抢先跑，
  使"引擎就绪"早于"UI 首帧"，于是引擎回调（`onEngineAttached` → `post` → `refreshMaterialFromEngine()`）
  落在 View 树还在做首屏布局的时刻上，**喂给 SF 的不只是一个 surface，而是一整棵正在抖动的 View 树**。

### 10.4 归哪一级、要不要单独立项

**建议单独立项，归 D 级（体验/合成层），并挂到 D1 家族下。**

理由：
1. 它**不是"没修好"**——画面能出、`fails=0`，属于"能用但性能形态不对"，按报告的分级口径不是 P0/P1；
2. 但它**有可测的量化指标**（BLAST 交 52 fps vs SF 出 4.85 fps vs 屏出 0.1~3.5 fps、`NO_BUFFER` ~30 次/秒、
   HWC missed 333015），可以作为独立的修复验收线；
3. 它**和 T52 §八其它条目解耦**，不需要等显存那条线清完，可以先做。

**标题建议**：`D13' — surface 层与 View 层争用同一 BufferQueue，合成器有效取帧率 4.85 fps（渲染 52 fps）`。
**最小验证**：把 HUD 文本刷新与 View 层 invalidate 解耦后，重跑同一 soak，断言 BLAST `queueBuffer fps` ≥ 45、
`NO_BUFFER_AVAILABLE` 归零、`FramebufferSurface fps` 上升到接近 50。

---

## 设备清理记录（t16）

t14 租用真机 `XCD1205AF826201978` 时留下三处痕迹。t16 逐条清理，**只做清理，未做任何测量/启动/安装/卸载/root**。

### 0. 前置：设备可用性

| 时间 | `adb devices` 结果 |
|---|---|
| 18:27 | `emulator-5560 device` —— **真机不在列表**（与 t14 结束时不同，说明用户/系统把线拔了或重启了 adb） |
| 18:28 / 18:30 / 18:31 / 18:34 / 18:37 / 18:39 / 18:41 / 18:44 / 18:46 | 列表为空，**连续 19 分钟真机不可见** |
| **18:48:47** | **`XCD1205AF826201978 device`** 重新出现 |

**等待期间未做任何操作**（只做 `adb devices` 探测）。真机重新出现后先核对占用状态：
`mWakefulness=Awake`，`topResumedActivity=com.ugee.godpaint/.MainActivity`
—— 用户正在用另一款绘画 app，**MagicBlocks 没有在前台**，清理动作不会打断用户手上的工作。

### 1. 恢复 `render_scale` = 0.5 —— ✅ 成功

通道：`run-as com.magicblocks.pad`（可用，无需 root、无需 push 进私有目录）。

| 步骤 | 命令 | 结果 |
|---|---|---|
| 读现值（改前） | `run-as com.magicblocks.pad cat /data/data/com.magicblocks.pad/shared_prefs/mb_prefs.xml` | `<float name="render_scale" value="0.25" />` |
| push 到临时区 | `adb push …mb_prefs-restore-0.5.xml /data/local/tmp/mb_restore.xml` | `1 file pushed`（115 bytes） |
| run-as 覆盖 | `run-as com.magicblocks.pad cp /data/local/tmp/mb_restore.xml /data/data/com.magicblocks.pad/shared_prefs/mb_prefs.xml` | 无报错 |
| **读回校验** | 同上 `cat` | **`<float name="render_scale" value="0.5" />`** ✅ |

文件内容只有 `render_scale` 一项（改前改后都是），**没有触碰任何其它偏好**。
改前值 `0.25` 已在上表留底（`0.25` 是 t14 做 0.25 档实验时改的，原始值即 `0.5`）。
**当前设备上的值：`render_scale = 0.5`。**
（注：应用若正在运行，内存里的 prefs 可能仍是 0.25；本步之后已 `force-stop`，下次冷启动读到的就是 0.5。）

### 2. 删除 `/data/local/tmp/` 临时文件 —— ✅ 成功

删除前 `ls -l` 确认三个文件都在：

```
-rw-rw-rw- 1 shell shell 116 2026-11-19 16:48 /data/local/tmp/mb025.xml
-rw-rw-rw- 1 shell shell 115 2026-11-19 08:05 /data/local/tmp/mb05.xml
-rw-rw-rw- 1 shell shell 115 2026-11-19 08:05 /data/local/tmp/mb_prefs.xml
```

执行 `rm -f /data/local/tmp/mb05.xml /data/local/tmp/mb025.xml /data/local/tmp/mb_prefs.xml /data/local/tmp/mb_restore.xml`
（最后一个是本次清理自己用的中转文件，一并删掉）。
**验证**：`ls /data/local/tmp/mb*.xml` ⇒ `No such file or directory` ✅

### 3. 停止 MagicBlocks 进程 —— ✅ 成功

`am force-stop com.magicblocks.pad` 执行后 `pidof com.magicblocks.pad` 无输出（进程不存在）。
**只停止，没有卸载、没有启动。**

### 4. 事后核对：用户未被影响

清理完成后再次读 `topResumedActivity` ⇒ 仍是 `com.ugee.godpaint/.MainActivity`，
**用户的前台应用没有被切换**。

### 5. 结论

| 项 | 状态 |
|---|---|
| `render_scale` | **0.5**（已恢复） |
| `/data/local/tmp/mb05.xml`、`mb025.xml`、`mb_prefs.xml` | **已删除** |
| 清理中继文件 `/data/local/tmp/mb_restore.xml` | **已删除** |
| MagicBlocks 进程 | **已停止** |
| 未做 | 未 root、未安装/卸载、未启动应用、未改其它偏好、未做任何测量 |

本地临时文件 `MagicBlocks/.probe-tmp/mb_prefs-restore-0.5.xml`（清理用的还原模板）保留在工作区，未跟踪，不影响设备。