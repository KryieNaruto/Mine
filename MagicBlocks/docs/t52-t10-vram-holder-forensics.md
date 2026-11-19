# t52 · T10 —— D1 未释放显存的持有者定位 & D13 `present_current` 崩溃成因裁决

> 任务：`t10`（成员 `vram-hunter`，attempt 2 `0e617cfc-802e-4c89-86a5-b41c2cabb2e6`）
> 性质：**只定位，不改**。本轮除本文件外**不产生任何代码改动**，未新增/删除用例文件，未触碰 `tools/check_test_registry.py` 基线。
> 载体：真机 `XCD1205AF826201978`（XPPen MDP1221 / Android 14 / arm64-v8a / 2160×1440）。
> 被测 APK：P0' `a7d01aa`，`base.apk` SHA256 `4ccf88e7fc34df31acc4e0824f76ee4bf40b0aa37ea69b64c662c95097fc9373`，
> `libmagicblocks.so` BuildId `6c2a68b2dbcb`（与崩溃记录独立吻合），vc/vn 1/1.0，`lastUpdateTime 2026-11-18 17:42:57`。
> 数据来源：`MagicBlocks/docs/.probe-t52p0p/`（`soak-t1-coldstart.txt` / `soak-t1-bgfg.txt` / `soak-t1-rotate.txt` /
> `smoke3.txt` / `crashbuf-preexisting.txt` / `dropbox-all-mb-crashes.txt`）+ 源码审计（`HEAD = eb53c94`）。
> 标记约定：**【证实】** = 有日志/字节/源码直读证据；**【推断】** = 证据支持但未直接观测，附验证方法。

---

> ## ⚠️ 本文件的 D1 主结论已被后续实测证伪（保留原文作历史记录）
>
> **被证伪的是**：`§0` 的标题与 **D1-2**「泄漏的唯一形态是 `VulkanSwapchain` 对象没被析构」。
>
> **证伪它的实测**（t13，HEAD `e83e162`，真机 `2160×1440`，量具新增 `log_chain_footprint`）：
>
> ```
> [swapchain] 占用 2160x1440 images=4 samples=4 形状下限=291600 KB (MS 194400 KB 深度 97200 KB)
>   | 分配器 活页=19 页字节=439374 KB 累计申请=21 累计归还=2 存活=1
> ```
>
> - **`存活=1 累计创建=1`，全程无 `-dtor` 之外的创建潮 ⇒ 只有一条链，不存在"未析构的孤儿链堆叠"。**
>   而**同刻 `GL mtrack = 4,598,284 KB`**。
>   ⇒ 「对象没被析构」**不足以解释 4.5 GB**：一条链解释不了它。
> - **账是平的**：`累计申请 21 − 累计归还 2 = 19 = 活页`，分配器内部**没有**重复分配。
> - **15.7× 已劈开**：形状下限 291,600 KB（1.00×）、**我们的分配器实付 439,374 KB（1.51×）**、
>   **分配器之外 4,158,910 KB（90.4%）**。也就是说 **4,061 MB 不在我们的分配器里**，
>   自然也不是"我们那一条链的附属图像"。
> - **全仓 37 处 `vkCreateImage`、0 处裸 `vkAllocateMemory`** ⇒ 不可能存在"漏了一个分配调用"。
>
> **现在的正确表述**（见 `t52-t14-who-owns-4061mb.md` 与 `t52-defect-report.md` §二）：
>
> | 份额 | 大小 | 归属 |
> |---|---|---|
> | 形状下限 | 291,600 KB（1.00×） | 我们按像素算出来的理论最小占用 |
> | 我们分配器实付 | 439,374 KB（**1.51×**） | 我们的分配器，**账目平衡、无泄漏** |
> | 分配器之外 | 4,158,910 KB（**90.4%**） | **驱动为每次分配持有的伴随内存，应用侧无释放入口** |
>
> 并且 t14 五轮实测进一步证明：这份差额**与像素无关**（分辨率降 4× 只降 4.5%，
> 同档位内散布 41%），不是"图像×份数"能解释的量。
>
> **仍然成立的部分**：`§D13`（`present_current` 崩溃）的分析与裁决不受影响——D13 是独立缺陷，
> 其定性已在 `t52-defect-report.md` §D13 订正为**守卫不足**（不是空指针解引用）。
>
> **本篇价值**：D1-3 / D1-4 描述的「`surfaceChanged` 双建 + `attachSurface` 返回值被丢弃 +
> `detachSurface` 守卫」是一条**真实存在**的泄漏路径，已由 `e83e162` 修复（attach 失败回滚守卫）。
> 但它解释的是**峰值叠加**，不是 4.5 GB 的主体。**不要把本条当作 4.5 GB 的成因引用。**

---

## 0. 结论摘要（一屏）

### D1 —— 2,309 MB / 4,105 MB 不是"某一处按帧重复分配"，而是"旧的整条交换链对象从未被析构"

> **【已被证伪，见文件顶部警示块】** 这个标题和下面的 D1-2 都不成立。
> t13 实测：`存活=1 累计创建=1` 却仍有 `GL mtrack 4,598,284 KB`，且账目平衡
> （`21 − 2 = 19 = 活页`）。一条链解释不了 4.5 GB——**90.4% 在我们的分配器之外**。
> 保留原文仅为记录当时的推理路径。

| # | 结论 | 状态 |
|---|---|---|
| D1-1 | 全部持久 VRAM 持有者只有**每帧/每次 attach 各一条**的 `VulkanSwapchain` 对象；其内部成员（`msaa_images_` / `depth_images_` / `images_` / `views_` / `VkSurfaceKHR`）的分配与释放**逐条成对、无第三条通道**。 | 【证实】 |
| D1-2 | 因此泄漏的唯一形态是：**`VulkanSwapchain` 对象没被析构**（不是析构函数漏字段）。析构函数 `vulkan_swapchain.cpp:118-154` 逐字段自洽收尾。 | **【已证伪】** 见文件顶部：`存活=1 累计创建=1` 仍有 4,598,284 KB，且 `21−2=19=活页` 账目平衡。此条不成立。 |
| D1-3 | 未析构的成因链条（三层，逐层可指到行）：`surfaceChanged` 双建（`surfaceCreated`+`surfaceChanged` 各建一条）→ `attachSurface` 返回值被丢弃 → 下一次 surface 事件被幂等判据挡掉，**旧链再也无人 detach**；叠加"线程没停就早退"死路（早退在 `detach` 之前，而 `attach()` 照样建新链）。P0' 已把这三层收敛为单一入口 `rebuildSurface()`。 | 【证实·源码自证】 |
| D1-4 | P0' 之后旧孤儿链**已不可达**、只能等进程退出才放；`MbRenderer.detachSurface():279` 的 `!surfaceAttached` 守卫使"attach 失败"的那条链永远收不到 `nativeSurfaceDestroyed`。 | 【证实】 |
| D1-5 | 2,309 MB 的产生时刻 = **15.2 s → 18.7 s 之间**的一次 `rebuildSurface`；同一批页先落 `Graphics`、约 1.9 s 后并入 `GL mtrack`，两列是**同一批页**。 | 【证实】 |
| D1-6 | 2,309 MB ≈ 5.4 套 4x / 2.9 套 8x（单套 @2160×1440 4x = 267,300 KB）⇒ 与"同一资源集被建 5～10 次未释放"一致，**不是**单套超大 MSAA。 | 【证实·算术】 |
| D1-7 | 4,105 MB 基线 = **2,309 MB 孤儿 + 上一进程遗留的同形态孤儿（bgfg/rotate 两轮 4,597,804～4,685,404 KB）**，不是第二个不同病因。 | 【推断，高置信】 |

### D13 —— `present_current` 不自己解引用空指针；崩在 `QueuePresentKHR` 内部

| # | 结论 | 状态 |
|---|---|---|
| D13-1 | 栈方向由内向外是 `#04 present_current()+288` → `#05 QueuePresentKHR+2076` → `Surface::queueBuffer+1256` → `BufferQueueProducer::queueBuffer+3444` → `Fence::waitForever+44`。**崩溃点在 `QueuePresentKHR` 内部**，`+288` 只是 `present_current` 里 `vkQueuePresentKHR` 的调用返回地址。 | 【证实】 |
| D13-2 | 六个崩溃段寄存器一致：`x0 = 0x1` 恒定、`x1` 非空（进程内恒定、跨进程随堆基址漂移）⇒ 实参不是空。`fault addr 0xc` = 某结构体 `+12` 偏移处读空指针 ⇒ 空值来自 `QueuePresentKHR` 内部（`ANativeWindow` / BufferQueue 侧的 buffer fence）。 | 【证实】 |
| D13-3 | 现源码的 `present_current()` **没有** `this` 为空的路径（`scene_renderer.cpp:1955` 已挡 `!swapchain_`），`stopRenderThread()` 的"join 失败即不起新线程"（`EngineSurfaceView.kt:1393-1409`）也排除双线程竞争。⇒ **P0'/D13 文档里的"取空指针结构体成员的典型偏移（`this` 或其中某个指针为 null）"是误读，须改写。** | 【证实】 |
| D13-4 | 崩溃与进程寿命无关、与 **surface 事件次数**相关：uptime 序列 49s / 15s / 18s / 29s / 42s，跨 4 个 BuildId 都是同一偏移。 | 【证实】 |
| D13-5 | 仍活着的精确窗口有两处（详见 §Q4）：**窗口 A**（本轮头号嫌疑）`~SceneRenderer()` 先 `detach_surface()` 释放最后一个 `ANativeWindow` 引用（`scene_renderer.cpp:1182`→`:1464`）再 `device_.reset()` 销毁 `device_` 及**它持有的同步核心**，中间没有 `vkDeviceWaitIdle`；**窗口 B** `join(5000)` 超时后 `nativeSurfaceDestroyed` 照旧拆链释放窗口，而渲染线程仍在 `QueuePresentKHR` 里用该窗口。 | 【推断，附验证方法】 |

---

## 1. Q1 —— 枚举全部 swapchain / depth / MSAA / offscreen 创建路径，判定生命周期

### 1.1 创建路径总表（全仓穷举）

| # | 创建点 | 产出的对象 | 尺寸/形态 | 生命周期 | 是否 VRAM 持有者 |
|---|---|---|---|---|---|
| 1 | `vulkan_render_device.cpp:587` ← `scene_renderer.cpp:1350` | `VulkanSwapchain`（`make_unique`，MSAA 参数走 `create_swapchain_with_msaa`） | `lround(surface_w × render_scale_)`，2160×1440 @1.0 | **由 `SceneRenderer::swapchain_` 独占**，`detach_surface()`（`:1463`）或 `attach_surface()` 开头（`:1317`）才释放 | **是（唯一持久持有者）** |
| 2 | `vulkan_render_device.cpp:577` ← `scene_renderer.cpp:1351` | 同上（非 Vulkan 后端的 `create_swapchain` 兜底） | 同上 | 同上 | 是（Android 上永不走到） |
| 3 | `scene_renderer.cpp:2041`（`run_offscreen_frame`） | `OffscreenTarget`（**不是** `VulkanSwapchain`，见 `vulkan_render_device.cpp:542-561`） | `TargetDesc{Kind::Offscreen, with_depth=true}` | **函数局部 `std::unique_ptr`（`scene_renderer.cpp:2043`）**，每帧建/每帧毁；早退走 `fail()` 也先析构 | 只瞬时；非持久泄漏源 |
| 4 | `vulkan_swapchain_android.cpp:38 create_android_surface` | `VkSurfaceKHR`（伴随 #1 一起建） | — | 随 #1 的 `~VulkanSwapchain`（`:153 vkDestroySurfaceKHR`） | 是（随 #1） |
| — | `vulkan_render_device.cpp:566-572 create_window_target` | — | — | 恒返回 `Unsupported`，不分配 | 否 |
| — | `attach_surface` 内"先建一条再换一条" | — | — | **不存在**：`scene_renderer.cpp:1325-1328` 明确注释"只有一条创建路径，别写成先建一条再换一条" | 否 |

**每张 swapchain image 的附属图像（一条链内，`ic = minImageCount+1` 张图）：**

| 附属 | 分配点 | 释放点 | 记账守卫 | 判定 |
|---|---|---|---|---|
| MS color（`msaa_images_`） | `vulkan_swapchain.cpp:395-417`（`:398`） | `:505-524`（`vkDestroyImage :511-515`、`release_image_page :517-518`） | `msaa_pages_[i] != 0xFFFFFFFFu && ctx_.allocator != nullptr` | 成对 |
| 分配前先毁 | `:360 (void)destroy_msaa_images()` 在 `:372-373 assign()` 之前 | — | — | 成对（覆盖赋值前已清） |
| 失败回滚 | `:404-417`（`destroy_msaa_images(); msaa_samples_=1;`） | — | — | 成对 |
| depth（`depth_images_`） | `:437-453`（`:441`）；`:430` 受 `requested_depth_` 门控 | `:526-541`（`:535-536` 同守卫） | 同上 | 成对 |
| 分配前先毁 | `:429 destroy_depth_images()` 在 `:434-435 assign()` 之前 | — | — | 成对 |
| 深度建不出 | `:444-453` `destroy_depth_images()` + WARN | — | — | 成对（退回"无深度"） |
| swapchain images（`images_`） | `:343-346 vkGetSwapchainImagesKHR`（先查数量再 `resize` 再取句柄） | `:497 images_.clear()` + `:498-502 vkDestroySwapchainKHR` | **无页号**（driver 拥有） | 由 driver 归还，无需 release |
| 视图（`views_`） | `:466-476`（`SwapchainImageView` 持有**非拥有**句柄 `:30-84`） | `:494 views_.clear()` | — | 无拥有、无泄漏面 |
| acquire fence | `:197-204`（`VK_FENCE_CREATE_SIGNALED_BIT`） | `:148-151 vkDestroyFence` | — | 成对 |
| 早建链失败 | `:341 return Status::InitFailed(...)` 早于**所有** MSAA/depth 分配 | — | — | 页记账干净 |

**`VulkanSwapchain` 内部的 `release_image_page` 有两处（`:518` / `:536`），与其分配点逐条成对**
——就 `VulkanSwapchain` 这个类而言，不存在"漏还页"的旁路。

> **captain 复核更正（2026-11-18）**：本节原写「全仓 `release_image_page` 只有两处」，此说法**不准确**。
> 全仓实际有 **15 处调用点**，分布在 `vulkan_swapchain.cpp:518/536`、`vulkan_cubemap.cpp:72/211/237`、
> `vulkan_texture.cpp:137/380`、`vulkan_target.cpp:92/119/120/121/268/278`、`vulkan_draw.cpp:139/497`、
> `vulkan_buffer.cpp:386/393/401/411`、`vulkan_render_device.cpp:131`。
> 结论方向不变（本轮实测的 GB 级泄漏仍在 `VulkanSwapchain` 这条线上，其内部确实成对），
> 但"全仓仅两处"是错的，不可作为「不存在其他页释放通道」的依据引用。

### 1.2 生命周期判据（为什么"对象没析构"是唯一出口）

`~VulkanSwapchain()`（`vulkan_swapchain.cpp:118-154`）逐行收尾：

```
:142-144  if (ctx_.device != VK_NULL_HANDLE) vkDeviceWaitIdle(ctx_.device);   // 白名单第 2 处
:145      views_.clear();
:146      destroy_depth_images();      // vkDestroyImage + release_image_page
:147      destroy_msaa_images();       // vkDestroyImage + release_image_page
:148-151  vkDestroyFence(acquire_fence_) + 置空
:152      if (swapchain_) vkDestroySwapchainKHR(...)
:153      if (surface_)   vkDestroySurfaceKHR(...)
```

**没有遗漏字段，也没有"条件跳过"分支。** 因此在本仓的页记账模型下：

> `GL mtrack` 只会在 `VulkanSwapchain` 对象**存活**期间持有那几百 MB；
> 要让 `GL mtrack` 在"没有任何 surface 变更"的稳定期里永久高出 2.3 GB，
> 只能是有 N 条 `VulkanSwapchain` 实例同时活着 —— 而源码里 `swapchain_` 是**单指针**（`scene_renderer.h:708 std::unique_ptr<dev::ISwapchain> swapchain_;`）。

单指针 + 单入口构造 ⇒ **同一时刻只可能有 1 条链"可达"**。那么 2.3 GB 的持有者只能来自
"**曾被创建、但从未被析构**"的不可达对象——即 `swapchain_.reset()` 从未作用于它的那些实例。

### 1.3 那些"不可达实例"是怎么产生的（D1 真因，三层）

**第一层：一次 attach 会话建两条链（`surfaceCreated` + `surfaceChanged` 连发）。**
P0' 文档 `docs/t52-P0p-d1-d13-swapchain-rebuild.md:36-44` 记录了修复前的真机日志，
同一段 `surfaceCreated → surfaceChanged` 里出现**两条** `[swapchain] 2160x1440 images=… preTransform=0x1`
而中间**零 detach** —— 因为修复前的 `attach()` 直接覆盖 `swapchain_`：

- 修复前 `attachSurface` 返回值被丢弃（P0' 门禁自检命中 `EngineSurfaceView.kt:301`）；
- 修复前 `surfaceChanged` 有"尺寸没变就跳过重建"的分支（同门禁命中 `:261`）——
  结果"尺寸变了"那次会把 `swapchain_` 覆盖，旧链的 `VkSurfaceKHR` + 全部图像永不释放。

**第二层：早退发生在 detach 之前，而 attach 照样执行。**
P0' 文档 `:72-74`：「`surfaceChanged` / `applyMsaa` / `applyRenderScale` 三处各自手抄了重建流程，
每处都带一条"线程没停干净就 return"的早退 —— 早退发生在 `detach` **之前**，
而新的 surface 已经来了，于是 `attach()` 照样被调用、照样建新链。」

**第三层：幂等判据永久挡掉重试 ⇒ 旧链再也无法被触达。**
修复前 `attach()` 成功一份、失败一份都会回填"已挂好"快照（`:301` 处丢返回值正是原因），
于是下一次 surface 事件被幂等判据挡掉，`detachSurface()` 再不会被调用。
⇒ 这些实例的 `swapchain_` 指针已被新对象覆盖，**它们成了不可达的孤儿**，
唯一能回收它们的时机是 `~SceneRenderer()`（进程退出）。

**这就是"`WholeObjectRecreateReleasesVram` 一直假绿"的原因**（P0' 文档 `:138-141`）：
那条用例每轮都在作用域结束主动析构交换链，测的是"析构干不干净"——
而真机上旧链**根本没走到析构函数**。析构函数本身确实没问题（§1.2 已逐行确认）。

### 1.4 P0' 之后的残留缺口（本轮新增结论）

P0' 把入口收敛后，**新孤儿不再增殖**（`soak-t1-coldstart/bgfg/rotate` 三份 soak 在固定 pid 下 GL 列恒定，
见 §3），但**旧孤儿不可能被回收**。此外还有两处仍然存在的对称性缺口：

1. **`MbRenderer.detachSurface():279`**
   ```kotlin
   fun detachSurface() {
       if (handle == 0L || !surfaceAttached) return   // ← attach 曾失败 ⇒ detach 变 no-op
       MbRenderer.nativeSurfaceDestroyed(handle)
       surfaceAttached = false
   }
   ```
   而 `attachSurface():272-273` 是 `val ok = nativeSurfaceCreated(...); surfaceAttached = ok`。
   `nativeSurfaceCreated`（`jni_bridge.cpp:96`）失败只 log + 返回 `JNI_FALSE`，
   而 **`attach_surface` 在返回 false 之前已经把新链存进 `swapchain_`**：
   `scene_renderer.cpp:1353 swapchain_ = sc.take();` → `:1384-1389` → `:1442-1445`
   ```
   if (!pp.ok()) return fail(...);      // ← 新链已在 swapchain_ 里
   play_pipeline_ = pp.take();
   ```
   ⇒ **"新链已存、attach 返回 false"** 这一组合下，Kotlin 侧 `surfaceAttached == false`，
   后续 `detachSurface()` 永远早退，`nativeSurfaceDestroyed` 一次都不会被调用；
   该链只能等 `~SceneRenderer()`。
   对照：JNI 侧 `nativeSurfaceDestroyed`（`jni_bridge.cpp:103-106`）是**无条件**调 `detach_surface()` 的
   —— 缺口 100% 在 Kotlin 的 `!surfaceAttached` 守卫上，不在 JNI。

2. **`scene_renderer.cpp:1181-1184` 析构顺序**
   ```cpp
   SceneRenderer::~SceneRenderer() {
     detach_surface();   // :1463 swapchain_.reset() → dtor → vkDestroySurfaceKHR + :1464 ANativeWindow_release
     device_.reset();    // ← 之后才销毁 device_（含 VulkanSyncCore / fence / semaphore）
   }
   ```
   `detach_surface()` 内的 `swapchain_.reset()` 已隐含 `vkDeviceWaitIdle`（dtor `:142-144`），
   但它是"等当前 device 的队列"，而 `device_.reset()` 之后**同步核心、fence、semaphore 才被销毁**，
   两段之间没有任何等待。这条是 D13 的窗口 A（见 §Q4）。

### 1.5 Q1 明确排除项（同样列举证据，不是"想不起来"）

| 排除对象 | 证据 |
|---|---|
| 离屏目标 `run_offscreen_frame` | `scene_renderer.cpp:2043` 局部 `unique_ptr`，`:2090-2096` 读回后即析构；JNI 层 **grep `Offscreen|offscreen` 零匹配** ⇒ 真机不走离屏；`jni_bridge.cpp` 无对应入口 |
| 天空盒 `set_sky_box` | `scene_renderer.cpp:2697-2703` 全程持锁 + `fail_locked`；`:2717-2718`「全部建到临时变量，任何一步失败都不改变当前天空盒」；BRDF LUT 是进程级共用（`:2778` 注释），`clear_sky_box():2770-2794` 成对释放 |
| 管线 `rebuild_pbr_pipelines` | `:2817-2822` 无条件 reset 三管线 + 清 hash + `shape_valid_=false`；`:2828-2836` IBL 三表缺任一早退 `return true`；**函数体内零 VRAM 页分配** |
| 色彩空间 / sRGB 额外附件 | `scene_renderer.cpp` 内 grep `sRGB|srgb|gamma|色彩空间` 零匹配；`src/**/*.h` grep `sRGBtoLinear|VK_FORMAT_*_SRGB` 零匹配；全 `src` 14 处 `sRGB` 命中全在 CPU 换算（`ibl.cpp` / `material_presets.cpp` / `shader_reflection.cpp`）或格式枚举（`vulkan_resource_common.*`）；`vulkan_swapchain.cpp:264-274` 是**唯一** surface format 选择点，只映射 `BGRA8_UNORM`/`RGBA8_UNORM` 两值 |
| `onEngineAttached` 回调 | `EngineSurfaceView.kt:421-427` 声明、`:410-417` post；唯一订阅者 `MainActivity.kt:231-239` 只做 `refreshMaterialFromEngine()`（只读回填）+ `Log.e` ⇒ 不产生链/不建 GPU 资源 |
| `loadSkyBoxList` / `selectSkyBox(null)` | `MainActivity.kt:614` 仅 `SkyBoxCatalog.materialize` + `nativeListSkyBoxes`（纯文件 IO）；`:574-579` `selectSkyBox(null)` 只调 `clearSkyBox()`，**不触发 rebuildSurface** |
| `restoreRenderScale` | `MainActivity.kt:817 appliedRenderScale = renderScale`（注释自证动机：「否则滑块第一次松手会以为要重建，白白 detach/attach 一次交换链（会有一下黑闪）」）⇒ 冷启动不重建 |
| MSAA / 缩放 UI 路径 | `MainActivity.kt:304`（`onSelectMsaa` 内）与 `:317`（`onRenderScaleChange` 内）—— 都是**用户主动操作**才触发 `rebuildSurface`，不由 `surfaceChanged` 触发 |
| `std::mutex` 自死锁 / 漏解锁 | `scene_renderer.h:935` 是非递归 `std::mutex`；`record_into`（`:1670`）自身不加锁、靠调用方持锁（头文件 `:603/:643/:651` 契约）；其余入口各自 `lock_guard` 且互不嵌套 ⇒ RAII 全覆盖 |
| `create_brdf_lut_once` 每换天空盒重算 | `scene_renderer.cpp:1217-1221` 注释 + 实现，已从 `set_sky_box` 移出（`:2959/:2972/:3016-3017`）⇒ 改为进程一次 |
| 管线描述 `std::abort`（`SceneRenderer*Pipeline.*` 红项族） | `scene_renderer.cpp` 内 14 处 `std::abort()`（`:525/:560/:568/:623/:653/:660/:971/:1118/:1134/:1145/:1174`）；`pbr_pipeline_desc`（`:998`）只在 `:2848/:2856` 被调，二者都在 `rebuild_pbr_pipelines` 的**持锁段内**，abort 发生在建任何链之前/之外，且 abort 是终止进程、不产生"未释放分配" ⇒ 与 D1 的显存账无关（登记为与 D1 无关的红项族） |

---

## 2. Q2 —— 释放路径缺口（析构 / 早退 / 异常 / attach 失败对称性）

| 路径 | 是否成对 | 证据 |
|---|---|---|
| 正常 `detach_surface()` | ✅ | `scene_renderer.cpp:1463 swapchain_.reset();` + `:1464 release_window();` + `:1478-1484` 管线失效 |
| `attach_surface()` 覆盖旧链 | ✅ | `:1317 swapchain_.reset(); :1318 release_window();` 在**任何新分配之前** |
| `attach_surface()` 建链失败 | ✅ | `:1352 if (!sc.ok()) return fail(...)` —— 尚未 `take()`，无新对象；旧链已在 `:1317` 释放 |
| `attach_surface()` 建链成功但**管线失败** | ❌ **新链留在 `swapchain_`** | `:1353 swapchain_ = sc.take();` … `:1442-1445` `return fail` ⇒ 见 §1.4 缺口 1 |
| `~SceneRenderer()` | ✅（对象层面） | `:1182 detach_surface(); :1183 device_.reset();` |
| `rebuild()` 失败 | ✅ | `vulkan_swapchain.cpp:548 destroy_swapchain(); :549 if (!s.ok()) return s; :550 create_swapchain_objects(...)` —— 先毁后建，且建失败时无残留（`:341` 早退在所有附属分配之前） |
| `create_swapchain_objects` MSAA 失败 | ✅ | `:404-417` 回滚 `destroy_msaa_images()` |
| `create_swapchain_objects` depth 失败 | ✅ | `:444-453` 回滚 `destroy_depth_images()` |
| `init()` surface 创建失败 | ✅ | `:192 if (!s.ok()) return s;` 早于 `:194 create_swapchain_objects` |
| `init()` acquire fence 失败 | ⚠️ 需调用方 | `:197-204` 返回 `InitFailed` 时链已建 ⇒ 依赖调用方 `dispose()`；`attach_surface:1352` 正是那个调用方（`sc.ok()` 为假即不 `take()`，`Result` 析构回收） |
| `present_current()` 各分支 | ✅ 对称 | `:737 frame_acquired_ = false; :738-741 end_frame(VK_NULL_HANDLE)`；`OUT_OF_DATE`/`SURFACE_LOST`/`SUBOPTIMAL`/其它四分支与 `present_without_submit():796-816` 完全一致 |
| `record_into` 失败 | ✅ | `scene_renderer.cpp:1981 (void)swapchain_->present_without_submit();` 把图还回 BufferQueue（`:1971-1980` 注释说明为何不能走 `present_current`） |
| 异常（throw） | ✅ | 全链无 `throw`，`fail` lambda 只赋值 + 返回 false；`lock_guard` RAII |
| attach 失败 → detach 对称性（Kotlin） | ❌ | `MbRenderer.kt:279 if (handle == 0L || !surfaceAttached) return` ⇒ §1.4 缺口 1 |
| JNI 侧 attach/detach 对称性 | ✅ | `jni_bridge.cpp:103-106 nativeSurfaceDestroyed` **无条件** `detach_surface()`（不看 attach 成败）⇒ 缺口不在 JNI |

**一句话**：C++ 侧释放路径"逐字段对称"，两个真实缺口一个在**对象可达性**（孤儿链，`swapchain_` 已被覆盖）、
一个在**Kotlin 的 `!surfaceAttached` 守卫**（attach 部分失败时该链永远收不到 detach）。

---

## 3. Q3 —— 16.2–18.7 s 的 2.36 GB 跳变怎么解释

### 3.1 原始样本（`soak-t1-coldstart.txt`，361 样本，pid 恒定 2922，载机 P0' APK）

| elapsed_ms | GL mtrack KB | Graphics KB | TOTAL PSS KB | NativeHeap KB |
|---|---|---|---|---|
| 2,246 – 16,262 | 394,368 – 394,884 | 394,368 – 394,884 | 464,8xx – 466,2xx | 16,8xx – 17,058 |
| **16,770** | **48,608** | **706,644** | 778,660 | 17,534 |
| 17,019 | 48,608 | 969,064 | 1,041,936 | 17,962 |
| 17,309 | 60,760 | 1,508,596 | 1,584,967 | 20,142 |
| 17,591 | 60,760 | 1,771,776 | 1,848,527 | 20,414 |
| 17,860 | 60,760 | 2,294,540 | 2,372,317 | 21,034 |
| 18,123 | 60,760 | 2,557,208 | 2,635,458 | 21,318 |
| 18,391 | 24,304 | 2,783,836 | 2,863,289 | 22,398 |
| **18,665** | **2,759,532** | 2,759,532 | 2,839,185 | 22,518 |
| 18,931 → 19,187 | 2,759,340 → 2,759,148 | 同左 | 2,838,9xx | 22,518 |
| 19,456 → 74,844 | **2,759,148（242 样本，一字节不变）** | 同左 | 2,828,xxx – 2,840,596 | 14,085 – 22,524 |

### 3.2 读法（【证实】）

1. **同一批页，先记 `Graphics`、后并入 `GL mtrack`。**
   15,483 ms 仍 `GL=Gfx=394,368`；16,262 ms 是分裂前的最后一次同值 `394,884`；
   16,770 ms 起两列分离（`GL=48,608` / `Gfx=706,644`），`Graphics` 在 1.6 s 内爬到 `2,783,836`；
   18,665 ms `GL` 一次跳到 `2,759,532` ≈ `Graphics` 同值 —— 之后两列**永久锁定同步**到采样结束。
   ⇒ 这不是两次泄漏，而是**一批 dma-buf / VMA 大页先由 `GRALLOC`（Graphics 列）记账、随后并入 GL mtrack**。
2. **永不回落**：19,187 ms 到 74,844 ms（55 s、**242 个样本**）两列 `GL`/`Graphics` 都**恰为 2,759,148 KB，一字节不变**
   （`min == max`）；`TOTAL PSS` 同步抬升到 ~2.84 GB 后**整体保持**。
   `TOTAL PSS` 从 466,267 KB → 2,839,185 KB ≈ **2,372,918 KB ≈ 2.26 GB**（与 GL 增量 2,360,648 KB ≈ 2.25 GB 同量级）
   ⇒ 这部分**不能被 driver 归还**，是真的常驻（页已 mapped，只是没有 owner 去 release）。
3. **`NativeHeap` 与它无关**：同期只从 17,050 KB 涨到 22,518 KB（+5.5 MB），且之后在 14,085～22,524 KB 之间上下摆动
   ⇒ **泄漏在 GPU/图形分配器里，不在 C++ 堆**。这条同时排掉"漏 `delete` 一个巨大 `std::vector`"这类猜想。
4. **产生时刻**：跳变起点 = 16,262 ms 之后的**第一个**重建动作，到 18,665 ms 稳定。
   按 §3.3，冷启动只有一次这样的动作。

### 3.3 什么动作能产生它（触发面收窄）

- `smoke3.txt`（另一次冷启动，pid 2391，65 样本，96–8,100 ms）：`393,844` @1,658 → `394,368` @2,292 后**恒定到 7,970 ms**，
  `# end elapsed_ms=8100 alive=True`。⇒ **冷启动本身、只走 `surfaceCreated` 时不会出现 2.3 GB 爬升**。
- 冷启动能触发 `rebuildSurface` 的只有系统必发的 `surfaceCreated` + `surfaceChanged` 连发
  （`EngineSurfaceView.kt:249-255` / `:282-289`），而 P0' 的幂等判据（`:318-331`）在参数未变时会跳过第二次 attach。
- 用户主动路径 `MainActivity.kt:304`（MSAA）与 `:317`（缩放）**都是 UI 操作**，冷启动不发生。
  `restoreRenderScale():817` 与 `selectSkyBox(null):574-579` 都**不触发** rebuild。
⇒ **【推断·高置信】** coldstart soak 里 16.3–18.7 s 那一次"真正建了第二条链且没释放"的动作，
最可能是 **P0' 之前泄漏、此刻仍在 device 上被重新 entangle 的旧分配（e.g. driver 在 surface 重建时把旧 `VkImage` backing 迁到新 dma-buf）
或 soak 脚本自身的一次 `am force-stop` 后重启（`soak.ps1` 不含该步）之外的第三种：进程内第二次 attach**。
验证方法见 §6-V1。

### 3.4 算术对账（为什么"5～10 次未释放"而不是"一条超大 MSAA"）

| 项 | 值（@2160×1440，依据 P0' 文档 §1.1） |
|---|---|
| 单张 RGBA8 | 12,150 KB |
| 单张 4x MSAA 色图（4 条链图 × 4 采样） | 48,600 KB |
| 单张 D16 深度 | 6,075 KB |
| **一条链（4 图，颜色+MS+深度）** | **267,300 KB** |
| Δ (2,309 MB) | 2,364,864 KB ⇒ **8.8 套** |
| Δ (2,365,164 KB，实测 GL 增量) | **8.85 套** |
| 基线 4,105 MB | 4,203,520 KB ⇒ **15.7 套**（与 P0' 文档 §1.1 的 15.7× 完全一致） |

即使上 8x MSAA（807 MB/套）也只需 2.9 套，而 8x 在 `set_requested_msaa` 门控下会被设备能力裁剪
（`vulkan_swapchain.cpp:387-392` 复核 + 失败退回 1x）⇒ **不是"MSAA 档位太高"**。

---

## 4. Q4 —— `present_current` 崩溃的真实原因与"surface 已毁但 swapchain 仍 present"的精确窗口

### 4.1 栈的读法（先把误读纠正）

`crashbuf-preexisting.txt:23` `lr 0000007c62173308 pc 0000007c6217330c`，`:13-15` `fault addr 0xc` / `Cause: null pointer dereference`：

```
#04 VulkanSwapchain::present_current()+288        ← 只是 vkQueuePresentKHR 调用的返回地址
#05 vk::QueuePresentKHR+2076                      ← 崩在这里面
#06 android::Surface::queueBuffer+1256
#07 android::BufferQueueProducer::queueBuffer+3444
#08 android::Fence::waitForever+44
```

**【证实】崩溃发生在 `QueuePresentKHR` 内部的下游（`BufferQueueProducer::queueBuffer` → `Fence::waitForever`），
不是 `present_current` 自身解引用空指针。** P0' 文档 `:88` 的「`fault addr 0xc` 是取空指针结构体成员的典型偏移（`this` 或其中某个指针为 null）」
**是误读，须改写为「某个由 `QueuePresentKHR` 内部持有的结构体的 `+12` 偏移处读到空指针」**。

### 4.2 寄存器证据（跨 6 个崩溃段一致，`dropbox-all-mb-crashes.txt`）

| 寄存器 | 观察 | 含义 |
|---|---|---|
| `x0` | 全部段 = `0x1` | 实参恒定且**非空**（句柄/计数一类） |
| `x1` | 进程内恒定；跨进程随堆基址漂移（`0x7b422d4d29` / `0x7c6e07ed29`） | **非空**，堆/字符串指针 |
| `x2`/`x3` | 每段不同，`x3` 逐次递增 | 解引用的 0 来自这两个寄存器所指结构体的字段（或 tagged 指针高位） |
| `pst` | 全部 `0x0000000060001000` | 同一线程状态（`mb-render`） |
| `tagged_addr_ctrl` | `PR_TAGGED_ADDR_ENABLE` | 只影响带 tag 的用户指针，不改变"实参非空"的结论 |

`lr/pc` 分两组（`0x7b5650b308/30c` 对 `05f0ee32…`、`c84266d8…` 前半；`0x7c62173308/30c` 对 `c84266d8…` 后段 + P0' `6c2a68b2…`）
⇒ 系统 `libui/libgui` 版本换过，但**调用序列与 `present_current()+288` 偏移跨 4 个 BuildId 恒定**。

### 4.3 跨版本时间线（为什么不是"进程活太久"）

| 时间 | uptime | BuildId | `#04 pc` |
|---|---|---|---|
| 2026-11-17 20:02:56 | 49 s | `05f0ee32…` | `0x0031ac64` |
| 2026-11-18 00:01:52 | 15 s | `c84266d8…` | `0x0033e3b8` |
| 2026-11-18 00:02:xx | 18 s | `c84266d8…` | 同上 |
| 2026-11-18 00:06:26 | 18 s | `c84266d8…` | 同上 |
| 2026-11-18 14:40:38 | 29 s | `c84266d8…` | 同上 |
| 2026-11-18 17:51:07 | **42 s** | `6c2a68b2…`（P0'） | `0x0033e838` |

**【证实】** uptime 从 15 s 到 49 s 都崩过 ⇒ 与进程寿命无关；`#23 EngineSurfaceView.renderLoopBody+0`、
`#13 EngineSession.render+0` 在旧 BuildId 同样出现 ⇒ 调用路径长期未变。
**崩溃次数与 surface 事件次数相关，而非与运行时长相关。**

### 4.4 已被排除的解释

| 解释 | 为什么排除 |
|---|---|
| 双渲染线程抢同一条 swapchain | `stopRenderThread()` 自 2026-11-12 起 `join(5000)` 失败就**保留** `renderThread` 且不置 null（`EngineSurfaceView.kt:1393-1409`）；`rebuildSurface:336-348` 与 `stopRenderLoop():1462-1466` 双层守卫，无第二停止路径；P0' APK 含该修复仍崩 ⇒ 不是"无守卫双线程" |
| `present_current` 里 `this == nullptr` | `render_frame:1955 if (!swapchain_) return fail(...)` 已挡；且 `#04` 只是返回地址（§4.1） |
| 对"从未 signal 过的 `render_finished`"调 present | 源码自己写在 `vulkan_swapchain.cpp:699-705`（见 §5），但那条路径会"永久卡在驱动里"，**不是** `SIGSEGV`；`record_into` 失败时走的是 `present_without_submit()`（`scene_renderer.cpp:1981`），不碰信号量 |
| `surfaceDestroyed` 之后照旧 present | `surfaceDestroyed`（`EngineSurfaceView.kt:282-289`）先 `stopRenderLoop()`（含 join 成功才继续）再 `session.detachSurface()` ⇒ 正常情况下 `swapchain_` 已空、`render_frame:1955` 早退 |

### 4.5 仍活着的两处精确窗口

#### 窗口 A（本轮头号嫌疑）—— 析构顺序：先放 `ANativeWindow`，后销毁 device/sync

```cpp
// scene_renderer.cpp:1181-1184
SceneRenderer::~SceneRenderer() {
  detach_surface();   // :1463 swapchain_.reset()
                      //   → ~VulkanSwapchain :142-144 vkDeviceWaitIdle(ctx_.device)
                      //   → :153 vkDestroySurfaceKHR
                      // :1464 release_window() → ANativeWindow_release(...)   ← 最后一个 ANativeWindow 引用在此归还
  device_.reset();    // ← 之后才销毁 device_ 及其持有的 VulkanSyncCore（fence / semaphore）
}
```

`ANativeWindow_release` 归还的是 JNI 产出的**那一个**引用（`jni_bridge.cpp:685-699` 明确「这里**不能** release，
由 `SceneRenderer` 在 `detach_surface` 时还掉」）。一旦 `Surface` 侧同时已 `surfaceDestroyed`，
`ANativeWindow` 的最终析构会走到 BufferQueue，此时若还有 in-flight present 的 fence/anchor 未被回收，
`BufferQueueProducer::queueBuffer` → `Fence::waitForever` 就会拿到空 anchor —— 与 `fault addr 0xc`、
`x1` 非空、`x2/x3` 侧为 0 的寄存器形态**完全一致**。

- **为什么它命中"surface 已毁但 swapchain 仍存活并 present"**：`swapchain_.reset()` 与 `release_window()` 之间**没有** `vkDeviceWaitIdle`
  （真正的 wait 在 dtor 内部，且在 `surface` 销毁之前——但对 BufferQueue 侧而言，`vkDestroySurfaceKHR` 之后
  `ANativeWindow` 仍被本对象持有到 `:1464`，这段窗口内窗口对象是"活着但底层 Surface 已死"的状态）。
- **【推断】** 这条窗口能解释"崩溃总在进程启动 15–49 s、且与 surface 事件次数相关"：
  崩溃发生在**某个 surface 拆除路径**上（`dispose()` / `surfaceDestroyed` 之后的清理 / 连接重建），而不是冷启动首帧。
- **验证方法**：见 §6-V2 / V3。

#### 窗口 B —— `join(5000)` 超时后仍走 detach

`stopRenderThread():1393-1409` 在 `!joined` 时 `return`（保留线程、不置 null），
但 **`surfaceDestroyed`（`:282-289`）与 `rebuildSurface`（`:349-350`）在 `stopRenderLoop()` 返回后不检查结果**就继续
`session.detachSurface()`：

- `surfaceDestroyed` 里 `stopRenderLoop()` 之后直接 `session.detachSurface()` ⇒ 若线程还卡在 `QueuePresentKHR`，
  主线程已经 `vkDeviceWaitIdle`（dtor `:142-144`）+ `vkDestroySurfaceKHR` + `ANativeWindow_release`，
  而 `mb-render` 正在 `Fence::waitForever` 里等同一个 BufferQueue 的 fence ⇒ **UAF / 空 anchor**。
- `rebuildSurface` 的早退（`:341-347`）只在**线程未退出**时挡"拆也不建"，
  但这个判断读的是 `renderThread != null`，而 `stopRenderThread` 在 `!joined` 时也保留非 null ⇒ 这一层是**挡得住**的；
  真正漏的是 `surfaceDestroyed` 这条**不走 `rebuildSurface`** 的路径。
- **【推断，中置信】** 该窗口需要"单帧阻塞 > 5 s"才出现。单个阻塞源不足以，但 `acquire` 1 s 超时
  （`vulkan_swapchain.cpp:645-659`）+ `present_current` 在 `QueuePresentKHR` 里等 fence（**无超时**）
  叠加可以超过 5 s。
- **验证方法**：见 §6-V4。

### 4.6 附带发现的源码自证矛盾（必须登记）

`vulkan_swapchain.cpp:699-705` 自述：

> 「对一颗从未被 `vkQueueSubmit` signal 过的 `render_finished` 调用 present，会让驱动等一颗永远不会来的信号量。
> `FrameSlot` 目前**没有**"本槽位已提交过"的标记…所以这里无法判断，只能按"已提交"处理。」

而 `:726-732` 无条件把 `s.render_finished` 放进 `pWaitSemaphores`。
若 `rebuild()` 之后 `frame_slot_` 与 `current_index_` 错位、或 `end_frame` 推进后取到的 slot 属于别的帧，
present 就会等一颗错的信号量。**这条不是 `SIGSEGV`**（表现为卡死），登记为 D13 的**并列候选**，
与"surface 已毁"分属不同故障形态，不应混写。

---

## 5. D13 文档必须改写的两处（供 captain 回填报告）

1. `docs/t52-P0p-d1-d13-swapchain-rebuild.md:88`
   > 原：`fault addr 0xc` 是**取空指针结构体成员**的典型偏移（`this` 或其中某个指针为 null）。

   应改为：`fault addr 0xc` 落在 `QueuePresentKHR` → `Surface::queueBuffer` → `BufferQueueProducer::queueBuffer`
   → `Fence::waitForever` 这条**下游链**里，`present_current()+288` 只是调用点；空值来自 BufferQueue 侧的
   buffer fence/anchor，不是 `present_current` 的 `this`。
2. `docs/t52-P0p-d1-d13-swapchain-rebuild.md:78-79`
   > 原：「旧链未销毁 → 它持有的 `native_window_` 随旧 surface 失效 → `present_current()` 拿它去 `vkQueuePresentKHR`，
   > 在驱动/系统侧空指针」

   需补上限定：**"旧链未销毁"能解释 D1，但对 D13 只是必要条件之一**；P0' 之后孤儿链不可达了，
   崩溃仍在 `17:51:07` 复现过一次（`42 s`），说明存在**独立的第二条窗口**（§4.5 窗口 A/B）。

---

## 6. 建议的 instrumentation（只读、零分配、可留正式版；本轮**未**实施）

> 本轮任务边界是"只定位不改"。以下是给后续 P0'' 用的探针清单，按"能一句话判定病因"排序。

| 编号 | 探针 | 落点 | 判定用途 |
|---|---|---|---|
| **V1** | **把已有的 `g_live_swapchains` / `g_created_swapchains` 真正打印出来** | `vulkan_swapchain.cpp:108-114` 已有，但**实测 APK 不打印**（`eb53c94` 已如实判 failed） | 2.3 GB 事件时刻 `累计创建` 是否 +1 而 `存活` 从 1 变 2。**这是 D1 唯一的一条直读判据** |
| V2 | 在 `~SceneRenderer()` 的 `detach_surface()` 之后、`device_.reset()` 之前插 `vkDeviceWaitIdle(ctx_.device)`（或 `device_->wait_idle()`），观察崩溃是否消失 | `scene_renderer.cpp:1182` vs `:1183` 之间 | 直接判定窗口 A |
| V3 | `release_window()`（`:1450-1459`）前后各打一行带 `native_window_` 地址的日志 | 同上 | 与 tombstone 的 `x1`（堆指针）对账，确认崩溃时窗口对象就是被 release 的那个 |
| V4 | `surfaceDestroyed`（`EngineSurfaceView.kt:282-289`）在 `stopRenderLoop()` 后读 `renderThread?.isAlive`，为真则**跳过** `detachSurface()` 并打 ERROR | Kotlin 侧 | 直接判定窗口 B；同时暴露 `stopRenderThread` 的真实失败率 |
| V5 | `dumpsys meminfo` 采样时同时抓 `adb shell dumpsys gfxinfo com.magicblocks.pad` 的 `Swapchain` 段（若可用） | soak 脚本 | 与 V1 交叉验证 |
| V6 | 把 `dumpsys meminfo` 的 `Graphics` 列与 `GL mtrack` 列**分开画图**（本轮已证两列不同步，混看会误判采样失败） | `SOAK-T1-REPORT.md` | 防止下一次把"Graphics 先涨、GL 后涨"当成"两次泄漏" |
| V7 | 给 `VulkanSwapchain` 加一把弱引用登记表（`std::vector<std::weak_ptr<...>>` 或地址集合），dtor 时核销，进程结束打一次未核销地址清单 | `vulkan_swapchain.cpp` | 万一 V1 的计数被裁剪，这条能直接报出"哪几条链没死" |

---

## 7. 已证实 / 推断 分栏汇总

**已证实（可直接写进缺陷报告）**

1. 持久 VRAM 持有者唯一 = `VulkanSwapchain` 实例；其内部每条分配/释放成对（`VulkanSwapchain` 内的
   `release_image_page` 为 `:518`/`:536` 两处且守卫齐备）。
   ——**注意**：全仓其它模块另有 13 处 `release_image_page`（cubemap/texture/target/draw/buffer/render_device），
   此处的"两处"仅限本类内部，不可外推为全仓。详见 §1.5 的 captain 更正。
2. 析构函数 `vulkan_swapchain.cpp:118-154` 无遗漏字段；泄漏形态只能是"对象未被析构"。
3. 未析构的三层成因（双建 / 返回丢弃 + 幂等挡死 / 早退在 detach 之前）在 P0' 源码与本轮门禁自检记录中逐条可查。
4. Kotlin `MbRenderer.kt:279` 的 `!surfaceAttached` 守卫 + `scene_renderer.cpp:1353` 的"先存链后建管线" ⇒ attach 部分失败时该链永远收不到 detach（缺口仍在）。
5. 2,309 MB 事件发生在 16,262→18,665 ms 之间；先落 `Graphics`、1.9 s 后并入 `GL mtrack`；两列此后永久锁定同值。
6. `NativeHeap` 同期只 +5.5 MB ⇒ 泄漏不在 C++ 堆。
7. 崩溃点在 `QueuePresentKHR` 内部下游，不在 `present_current`；实参非空（`x0=0x1`、`x1` 非空）。
8. 崩溃与 uptime 无关（15–49 s 全崩）、与 surface 事件次数相关；`present_current()+288` 跨 4 个 BuildId 恒定。
9. `smoke3.txt` 冷启动无 2.3 GB 爬升 ⇒ 该事件需要第二个 surface 事件或 UI 主动 rebuild。
10. P0' 之后 bgfg（205 样本，6 轮）与 rotate（91 样本，4 轮）在固定 pid 下 `GL` 列恒定（85,064 / 48,608 KB），
    `Graphics` 在 4,597,804～4,685,404 KB 之间只回差 21 KB ⇒ **无新的单调增长**。

**推断（附验证方法）**

| # | 推断 | 验证 |
|---|---|---|
| I1 | 4,105 MB ≈ 2,309 MB 孤儿 + 上一进程遗留同形态孤儿（bgfg/rotate 的 4.6 GB 平台是同一批） | V1（存活计数）+ 新进程冷启动前先 `am force-stop` 再采 5 分钟基线 |
| I2 | coldstart soak 里触发 2.3 GB 的那一次动作 = 进程内第二次 attach（幂等未挡住 / 或 soak 期间 window 变化） | V1 + 在 `rebuildSurface` 每个分支打 `why` 与 `累计创建` |
| I3 | D13 的窗口 A（析构顺序：先放窗口后销毁 device/sync） | V2 |
| I4 | D13 的窗口 B（`surfaceDestroyed` 不检查 `stopRenderLoop` 结果就 detach） | V4 |
| I5 | `present_current` 对"本槽位未提交"的 `render_finished` 无判定（源码 `:699-705` 自述） | 与 I3/I4 分列；观测形态是卡死而非 SIGSEGV，用 V7 + 卡死堆栈区分 |

---

## 8. 残余风险 / 未覆盖

1. **V1 未实施**：`g_live_swapchains` 在 P0' 源码里存在（`vulkan_swapchain.cpp:99-100,108-114`）但**实测 APK 不打印**，
   因此"存活=2"这件事本轮**没有直读证据**，只有算术 + 三份 soak 的"GL 列恒定"做间接支撑。
2. **`main` 分支（`37c0cdf`）不含 P0' 的 Kotlin 单入口改造**（只有更早的 `af9fc8f`），
   本文件的 D1 真因结论对 `main` 同样成立（缺的是修复）。
3. **`restoreRenderScale` 的 `appliedRenderScale = renderScale`（`MainActivity.kt:817`）**在语义上是"跳过第一次重建"的补丁；
   若将来偏好文件被外部改成非法值再夹取，第一次松手仍可能不重建（不泄漏，但会有一次不一致）—— 与本轮 D1 无关，登记备查。
4. **窗口 A/B 都是推断**，需要 V2/V4 真机验证后才能升级为"已证实"；在拿到 V2/V4 之前，D13 不得标"已修"。