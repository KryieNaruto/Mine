# T52 · t17：BLAST 合成层"每秒只取 4~5 帧"到底断在哪

> 任务：`t17`（取证，不改代码）
> 设备：XCD1205AF826201978（**本次未接触**，用户占用中；本轮是纯静态取证 + 既有日志）
> 主证据：`docs/.probe-t52t13/t13-logcat-all.txt`（1,265,676 B / 3,769 行 / 11-19 06:01:04.143 → 06:02:20.869，76.7 s）
> 辅证：`.probe-tmp/t14-*.txt`（6 次冷启动台账 + 两份 SurfaceFlinger dump）、AOSP 源码、本仓 Kotlin/C++ 源码
> 本轮**没有任何源码改动、没有提交、没有碰真机**。唯一的产出是本文件。

---

## 0. 一句话结论（先说最重的）

**题目里的前提是错的：「BLAST 合成层每秒只取 4~5 帧」不成立【已证实】。**

我们这一层的帧，**是真的上了屏的**，而且是**以 43.6~52.3 fps 的速率**上的屏——
这不是我们自己的账本，是**面板侧 HWC 自己的计数器**（`hwcomposer` 的 `[HWCDisplay] [Display_0 (type:1)] fps:…`，58 个稳态窗口，均值 **48.92**，最小 **43.63**，最大 **52.29**），
它和我们的 BLAST `queueBuffer: fps`（62 个窗口，均值 **48.09**）**逐窗对得上（|Δ| ≤ 0.1）**。

那条"4~5 fps"的读数，来自**另一个队列**：`FramebufferSurface`（GPU 合成兜底通路，全 run 只打了 5 条：0.24 / 3.46 / 0.16 / 0.30 / 17.59），
以及**另一条图层**：`MainActivity#9634`（View 树根图层，57 个窗口，均值 3.04）。
这两条都不是"我们的画面"。**把它们当成"合成器只取了我们 4~5 帧"是把两条不同的流水线串成了一条。**

那真正的断点在哪？**在我们这一侧的"节拍锁"上，不在合成器上。** 具体三处，按证据强度排序：

| # | 断点 | 性质 | 证据强度 |
|---|---|---|---|
| **1** | 引擎出的帧被**手机平台的帧率控制（MTK FPSGO）压到 48~52 fps**，而面板是 **60.00 Hz**。`FRAME_BUDGET_MS = 1L`、`ms_avg ≈ 19.5 ms` ⇒ **我们根本没在争取 60**，掉的那 8~12 帧是**预算外**的，不是被别人抢走的 | 节奏/预算问题（我们侧） | 【已证实】+【推断】拆开写，见 §3 |
| **2** | `NO_BUFFER_AVAILABLE` **1,870 次 / 62.9 s / 平均 33.7 ms 一次**，签名 100% 是 `(f:1,a:2)`。它是 BLAST 在"3 槽队列里没有空闲槽"时的**高频重试**，**没有**造成掉帧（同刻面板仍在 48~52 出图） | 噪声/可维护性，**不是**掉帧原因 | 【已证实】见 §2.2 |
| **3** | `FramebufferSurface` 只在启动期被用过（最后一条 `06:01:19.484`，此后 **66 s 静默**），之后我们的层是 **HWC 直出**（overlay / DEVICE 合成） | 结论：合成器**不**是我们的瓶颈 | 【已证实】+【推断】见 §2.3 |

**一句话**：不是"合成层只取 4~5 帧"，是"**我们从来没往 60 去，而平台把我们钉在 48~52**"。这是一个**帧预算/节拍问题**，不是一个"合成器吞帧"问题。

---

## 1. 三条假设的逐一判决

任务要求区分三种可能。判决如下：

| 假设 | 判决 | 决定性的那条证据 |
|---|---|---|
| **(a) 两个生产者抢一条 BufferQueue**（我们的 SurfaceView vs View 树） | **不成立**（形态存在，但不是掉帧原因） | View 图层**根本没有向 BLAST 队列投过 buffer**：它走 `SurfaceControl.setBuffer` 事务路径，物理上无法 `queueBuffer` 进 `#9640`（§1.1）。而且它自己也饿着（`DequeueBufferDuration=2220231 ns`） |
| **(b) 我们既 `lockCanvas` 又走 Vulkan，同一块 Surface 两个生产者** | **不成立**（源码级排除） | 全仓 `MagicBlocks/android` + `MagicBlocks/src` 下 `lockCanvas` / `unlockCanvasAndPost` **0 处**；`invalidate()` 三个 app 文件 **0 处**；唯一的生产者是 `MbRenderer.render → nativeRenderFrame → vkQueuePresentKHR → queueBuffer`（§1.2） |
| **(c) BLAST 的 buffer 数/超时策略让消费者跟不上（系统行为）** | **部分成立，但方向要改**：buffer 数确实是 3 槽上限，`(f:1,a:2)` 正是它的签名；**但消费者并没有跟不上**——面板以我们交的速率在扫出。所以它不是"跟不上"，是"**我们交得比 60 少，而队列在每次重试时都会记一条 E 级日志**"（§2） | HWC `Display_0 fps` 48.92 与 BLAST `48.09` 逐窗相等；同刻 1,870 次 NO_BUFFER ⇒ 二者**共存**，不是因果 |

**给 captain 的一个明确纠正**：题目里"BLAST 合成层每秒只取 4~5 帧"这句话如果写进任何报告，都是**把真因写反了**。
真因不在"合成层取帧慢"，在"**我们交帧的节拍被钉在 48~52 fps**"。下面的证据链把这条钉死。

---

### 1.1 假设 (a)：View 树抢 BLAST 队列 —— 不成立

**为什么形态上很像**：`BufferQueueDebug` 的完整生命周期（`t13:164–215`）显示平台为我们这个 Activity 建了**五条** BufferQueue：

| 行 | 时间 | 名称 | 生产者 |
|---|---|---|---|
| `:165–166` | 06:01:04.766 | `1ffcf20 com.magicblocks.pad/…MainActivity#9633` | 窗口 Surface（被下面替换） |
| `:182–183` | 06:01:05.342 | `com.magicblocks.pad/…MainActivity#9634` | **View 树根图层** |
| `:208–209` | 06:01:05.453 | `Bounds for - …MainActivity#9638` | 几何缓冲（无渲染生产者） |
| `:210–211` | 06:01:05.454 | `SurfaceView[…MainActivity]#9639` | 宿主层 |
| `:212–213` | 06:01:05.454 | `SurfaceView[…MainActivity](BLAST)#9640` | **我们的 Vulkan surface 投喂的就是这条** |
| `:214–215` | 06:01:05.455 | `Background for SurfaceView[…MainActivity]#9641` | 背景层 |

（godpaint 在被销毁前有**同样的 `Background for SurfaceView` 形态**，见 `:176–177` 的 `#9614`/`#9615` `onDestructor()`
⇒ 这是平台对每个 SurfaceView 都会给的标准件，**不是我们多余的拷贝**。）

**:216** `06:01:05.456 MagicBlocks: surfaceCreated` —— 我们的 surface 在 BLAST 队列建好后 **2 ms** 就到位。

**为什么不是抢**：

1. **View 层没有向 BLAST 队列投 buffer 的通道。** `SurfaceControl.setBuffer` 的 Javadoc（`android-37.0\android\view\SurfaceControl.java:5031–5032`）写着
   「The buffer to be displayed. Pass in a null buffer to release the last displayed buffer.」，
   并在 `:5060–5065` 建议用 `releaseCallback`「when attempting to render continuously using SurfaceControl transactions instead of through Surface」——
   即 **View 侧是"事务附 buffer"，不是"往 Surface 里 queue"**。三个重载在 `:4958 / :5037 / :5079`。
   `SurfaceView` 的 BLAST 合并路径在 `SurfaceView.java:1927–1935 applyOrMergeTransaction`（注释原文「If we are using BLAST, merge the transaction with the viewroot buffer transaction.」）、
   `:2698–2702 applyTransactionOnVriDraw`、`:2732–2739 applyTransactionToFrame → mBlastBufferQueue.mergeWithNextTransaction(transaction, frameNumber)`。
   **→ 结论：`#9634` 的 `queueBuffer`（57 次）进的是它自己的队列，不是 `#9640`。**

2. **两条队列是各自独立地饿着，不是一方拖累另一方。** View 树渲染线程自己也在等 buffer：
   - `t13:438` `06:01:17.857 OpenGLRenderer: Davey! duration=13226ms; … DequeueBufferDuration=942538, QueueBufferDuration=513539, DisplayPresentTime=0`
   - `t13:499` `06:01:18.182 OpenGLRenderer: Davey! duration=13365ms; Flags=0, … PerformTraversalsStart=56408340690438, DrawStart=56408341812592, DequeueBufferDuration=2220231, QueueBufferDuration=312000, DisplayPresentTime=0`
   → `DequeueBufferDuration = 2,220,231 ns = 2.22 s`：View 侧的 `dequeueBuffer` **等了 2.22 秒**才拿到一块。
   若 View 层在抢我们的队列，它不该在自己的队列上发生 2.22 s 的 dequeue 饥饿。**两条队列同时饿 = 同一个上游（主线程/引擎初始化）的两个后果，不是彼此的原因。**

3. **数量级不成比例**：View 层 57 个窗口贡献 ≈173 帧，我们 ≈2,982 帧（**6.0 %**）。就算它真有产出，也撑不起 52 与 60 之间那 8 帧。

4. **它的节拍来源已定位**：`EngineSurfaceView.kt:746–749` 的 `if (now - lastStatusAt > 500) { lastStatusAt = now; onStatus?.invoke(session.status()) }`
   → `MainActivity.kt:204–217`（`205 statusText = s`；`208–216 runOnUiThread { 209–215 写 msaaLevels/msaaCurrent/renderSize/perf }`），
   注释 `:213` 原文「fps 每秒更新一次，这里 500ms 采一次快照就够了」。
   这是**我们故意每 500 ms 触发一次 Compose 重组**（`:85` 注释「用 mutableStateOf 是为了值变化能触发重组」）。
   → View 层 `max ≈ 499~567 ms` 的固定节拍就是它。**这是我们自己设的，不是别人抢的。**

**判决**：假设 (a) —— **形态存在（5 条队列），但没有"两个生产者抢一条队列"这回事**。
View 层是一个 3 fps 的、我们主动驱动的 UI 图层；它既不能、也确实没有往 BLAST 队列里投帧。

---

### 1.2 假设 (b)：同一 Surface 既 lockCanvas 又走 Vulkan —— 不成立（源码级）

| 检查项 | 结果 |
|---|---|
| `lockCanvas` / `unlockCanvasAndPost` / `lockHardwareCanvas` | **0 处**（`MagicBlocks/android` + `MagicBlocks/src` 全树） |
| `invalidate()` | `EngineSurfaceView.kt` **0 处**、`MainActivity.kt` **0 处**、`MbRenderer.kt` **0 处**；只有 `SketchCanvasView.kt:63/212/342/568/569` 有，而该类**本轮未挂载** |
| `HardwareBuffer` / `AHardwareBuffer` / `USAGE_COMPOSER_OVERLAY` / `createVirtualDisplay` | `MagicBlocks/android` + `MagicBlocks/src` **0 处**（仅有 `scene_renderer.cpp:2686`、`vulkan_allocator.h:161`、`vulkan_swapchain.cpp:490`、`image_io.cpp:159/163`、`l3_cli/main.cpp:2959` 等无关命中） |
| 我们自己的 `queueBuffer` 来源 | **唯一一条**：`MbRenderer.kt:304–306 render() → nativeRenderFrame → scene_renderer.cpp:1986 present_current() → vulkan_swapchain.cpp:734 vkQueuePresentKHR → BufferQueueProducer::queueBuffer` |
| `attachSurface` 调用点 | **唯一一处**：`EngineSurfaceView.kt:441`（在 `attach()` 内，被 `rebuildSurface()` 在 `:397` 调用） |

顺带把"是不是我们多喂了几份"也答掉（任务第 2 问）：

- **没有每秒刷新的 View 层重绘**：`EngineSurfaceView.kt` 里没有任何 `invalidate()`（0 处），也没有任何周期性 View 绘制触发。
- **`onStatus` 是 500 ms 一次，不是 1 秒**：`EngineSurfaceView.kt:746` 的门限是 `> 500`（ms），`:748` 是唯一一处 `onStatus?.invoke`。
  Handler 在 `MainActivity.kt:204–217`，写 5 个 `mutableStateOf` 字段 ⇒ **每秒约 2 次 Compose 重组**，对应实测 View 层 3.04 fps（重组不一定每次产生新帧）。
- **`stepMotion` 的 `requestRender()`（`:1335`）不是周期源**：它受 `motionRunning` 门控（`:1342–1346`），且本轮 `play=none`。
- **没有 app 侧 fps 上限**：`EngineSurfaceView.kt:1840` `const val FRAME_BUDGET_MS = 1L`；`renderLoopBody()` `:1470–1479` 只 `sleep(1 - elapsed)`，`elapsed ≈ 19.5` ⇒ **`sleep` 分支从不进入**（`:1472 if (sleepMs > 0)`）。
  这条很重要：**我们的渲染线程是"跑到被人挡住为止"，不是"跑到 55 就停"。**

**判决**：假设 (b) —— **不成立**。只有一条生产者、一块 Surface、一条 BLAST 队列。

---

### 1.3 假设 (c)：BLAST 的 buffer 数/超时策略 —— 成立的是"上限"，不成立的是"消费者跟不上"

**成立的半句：队列确实是 3 槽、`(f:1,a:2)` 就是它的签名。**

- `NO_BUFFER_AVAILABLE`：**1,870 条**，首条 `06:01:17.934`（`t13:480`），末条 `06:02:20.869`（`t13:3769`，文件最后一行），跨度 **62.935 s**，平均间隔 **33.67 ms**（最小 16 ms，最大 201 ms）。
- 签名 **100 % 统一**：`BLASTBufferQueue: [SurfaceView[com.magicblocks.pad/com.magicblocks.pad.MainActivity]#1](f:1,a:2) acquireNextBufferLocked: Failed to acquire a buffer, err=NO_BUFFER_AVAILABLE`。全文件没有第二种 `(f:N,a:M)`。
- 平台里的同构样本：`t14-sf.txt:1231` `- BufferQueue mMaxAcquiredBufferCount=2 mMaxDequeuedBufferCount=1`（`FramebufferSurface`，`:1232 mDequeueBufferCannotBlock=0 mAsyncMode=0`，`:1233 mQueueBufferCanDrop=0 mLegacyBufferDrop=1`，`:1238–1241` 三槽 1 ACQUIRED + 2 FREE）。
- HWC 自己的输出队列也是 3 槽：`06:01:17.853 hwcomposer: [DBQ] (q2:0xb400007250bf6000) Buffer queue is created with size(3), m_id(2808), q2`，随后 `Reallocate Slot(0/1/2) … size(0 -> 12441600)` + `Alloc Slot(0/1/2) … w=1440 h=2160 … usage=0x800`（`12441600 = 1440×2160×4`）⇒ **面板侧三缓冲**。
  与 `NUM_FRAMEBUFFER_SURFACE_BUFFERS=3`（`t14-sf.txt:1` 构建配置；`:1642/1644/1648` 三行 `FramebufferSurface`）一致。
- **`ViewRootImpl` 不是设这个上限的人**：`ViewRootImpl.java`（android-34 与 android-37.0 两份）对 `mMaxAcquiredBufferCount|MAX_ACQUIRED_BUFFERS|setMaxAcquiredBufferCount` 匹配数 **0**；`ThreadedRenderer.java` 对 `queueBuffer|swapBuffers|BufferCount|setSync` 匹配数 **0** ⇒ 上限来自 `Surface` / BLAST 自身。
- **没有任何"真的卡死"的痕迹**：`dequeueBuffer: timeout` **0**、`can't cancel buffer` **0**、`BufferQueue has been abandoned` **0**、`deadObject` **0**（全 t13 计数）。

**不成立的半句：消费者没有跟不上。** 见 §2.1–2.3。

---

## 2. "谁在拖谁"——三层 fps 的并列读数

### 2.1 四条独立口径都在说"我们交了 48~52"

| 口径 | 测量对象 | 样本 | 均值 | 区间 |
|---|---|---|---|---|
| **app `MB_PERF`**（我们自己打） | 渲染线程完成的帧 | 61 窗口 | 49.79 | 27.55 → 54.16（稳态 48.7~49.3） |
| **BLAST `queueBuffer: fps`**（`BufferQueueProducer`，pid 830 = SurfaceFlinger） | 我们**交给合成器**的帧 | 62 窗口 | 48.09 | 21.00 ~ 52.23 |
| **HWC `[HWCDisplay] [Display_0] fps`**（pid 808 = `android.hardware.graphics.composer`） | **面板实际扫出的帧** | 67 窗口（稳态 58） | 45.41 / 稳态 **48.92** | 稳态 43.63 ~ 52.29 |
| **MTK `libPerfCtl: xgfGetFPS pid:27071 fps:N`**（pid 817 = `libPowerHal`） | 平台视角下**本进程**的帧率 | 63 采样（每 ~1.000 s） | — | 33 → 34/41/53/53/54 → 稳态 48~52 |

**BLAST ↔ HWC 逐窗配对**（按时间戳一一对应，62 对全部配上，稳态 |Δ| ≤ 0.1）：

| ts | BLAST | HWC | Δ |
|---|---|---|---|
| 06:01:18.738 | 21.00 | 38.275799 | **−17.28**（首窗，窗口边界未对齐，不可比） |
| 06:01:19.753 | 26.59 | 28.562759 | −1.97 |
| 06:01:20.768 | 44.34 | 45.332073 | −0.99 |
| 06:01:21.784 | 52.19 | 52.202095 | −0.012 |
| 06:01:22.799 | 51.24 | 51.227581 | +0.012 |
| 06:01:30.971 | 43.62 | 43.62981 | −0.010 |
| 06:01:33.001 | 52.23 | 52.285954 | −0.056 |
| 06:02:03.526 | 50.24 | 50.234089 | +0.006 |
| 06:02:20.835 | 48.26 | 48.259151 | +0.001 |

（全 62 对见 `.probe-t52t13/t13-logcat-all.txt`；BLAST 有 62 窗口、HWC 有 67 窗口，多出的 5 条在启动期 `04.175 / 05.358 / 08.344 / 14.295 / 17.695`。）

**HWC 的 `min` 字段**在稳态几乎每个窗口都是 **14.35~15.9 ms** ⇒ 相邻两次扫出之间只有**一个 vsync（16.7 ms）**；`max` 在稳态 33~50 ms（≈2~3 个 vsync）。**从来没有 200 ms、也没有 500 ms 的空档。**
（这与 View 层的 `max ≈ 499~567 ms` 形成鲜明对比——那才是"半秒一帧"的东西。）

**结论【已证实】**：我们交多少，面板就扫出多少。**合成链路上没有任何一处"吞帧"。**

### 2.2 `NO_BUFFER_AVAILABLE` 到底是什么

它是 **BLAST 在 3 槽全占时的高频重试**，与"我们出了多少帧"无关：

- **零帧对照（最强）**：`t14` run6 在 `09:07:09.860 surfaceDestroyed` → `09:07:10.732 [swapchain] -dtor 存活=0` 之后**一帧都没渲染**，`NO_BUFFER_AVAILABLE` 仍然出现 **13 条 / 848 ms（09:07:09.753 → 10.601）**，签名同样 `(f:1,a:2)`。
- **不随 VRAM 变**：显存在 3.2~4.6 GB 之间大幅变动（`t14` §2.3），报错率基本不变（run2 879/28 s、run4 1,781/33 s、run5 1,519/28 s、run7 1,301/24 s、run1 3,177）。
- **随我们 fps 变**：周期 33.7 ms（本 run，≈48 fps）↔ 18.3~18.6 ms（run4/5/7，≈55~57 fps）⇒ **报错频率 ∝ 我们交帧频率**，正是"每次 acquire 探空就记一条"的形态。
- **它没有挡住出图**：`t13:3766/3767/3768/3769` 是连续四行——`06:02:20.835 BLAST queueBuffer: fps=48.26` → `06:02:20.839 HWC fps:48.259151` → `06:02:20.847 NO_BUFFER` → `06:02:20.869 NO_BUFFER`。
  即**报错与 48 fps 的稳定出图在同 34 ms 内共存**。

**判决**：这是**噪声 + 可维护性问题**（E 级日志，每秒 30 条），**不是掉帧原因**。把它当根因会走错方向。

> 可维护性建议（不改，只记）：这是**我们自己**进程里打的 E 级日志（pid 27071 / tid 27125，即 `mb-render`），全 run 3,769 行里 1,870 行是它。
> 真要降噪，只能由我们的 present 节拍侧消掉（例如让 `render_frame` 在 acquire 前先看队列水位，而不是每帧无脑 deque），
> 或者接受它是一条平台噪声、用 `logcat` 过滤。**但这条与"掉帧"无关，不该单独立项为缺陷。**

### 2.3 合成路径：启动后是 HWC 直出，不是 GPU 合成

- `FramebufferSurface` 的 fps ring **只有 5 条**，全在启动期：`06:01:04.299 fps=0.24`（`dur=4138.88`）、`08.343 fps=3.46`、`14.489 fps=0.16`（`dur=6146.38`）、`17.835 fps=0.30`、`19.484 fps=17.59`。**此后 66 s 再没出现。**
  ⇒ `FramebufferSurface` 是**GPU 合成兜底**（`t14-sf.txt:1227 Composition RenderSurface State: … FramebufferSurface`），只有走 CLIENT 合成时才被写。
- 与此同时 HWC 在 `06:01:19.484` 之后一直以 48~52 fps 扫出 ⇒ **我们的层在这段时间不走 `FramebufferSurface`**。
- **【推断·高置信】**：我们的 BLAST 层是 **overlay / DEVICE 合成**（HWC 直接吃我们的 buffer）。
  证据等级：**不是直接 dump 出来的**（`t14` 的两份 SF dump 分别是 godpaint 前台与 TCL launcher 前台，**没有 `magicblocks` 的图层行**，见 `t14-sf.txt:1606–1648` 全表里无 magicblocks 行），
  所以这里给的是"只有这一种解释能同时满足 FramebufferSurface 静默 + HWC 48~52"，**不是**"看到了 DEVICE 二字"。
- 反过来，`t14-sf.txt:1486/1489` 显示 godpaint 的 BLAST 层与前台 Activity 层**都是 `CLIENT`**，且 `forceClientComposition=false`（`:1270/1275`）⇒ **那一次是 HWC 拒绝了**（不是 SF 主动要 CPU 合成）。
  说明设备**能**做 DEVICE，但也**会**掉回 CLIENT。**本轮没有我们的层的合成模式直接证据，如实标注。**

---

## 3. 真正的断点：48~52 fps 的钉子在哪

### 3.1 先排除掉"我们的渲染慢"

| 读数 | 值 | 含义 |
|---|---|---|
| `MB_PERF ms_avg` | 均值 **19.46 ms**（首 35.25 → 末 19.75） | 渲染线程每帧占用（录 + 提交 + 等 + present） |
| `MB_PERF ms_max` | 均值 23.97 ms，最大 **100.9 ms**（首帧） | 无长尾 |
| `MB_PERF fails` | **61 窗口总和 = 0** | 没有一次 render 失败 |
| `status=frames=` | 52 → 3,091（61 窗口，61.6 s） | 平均 50.1 帧/秒 |
| `status=surface=ok` | 每行都是 `ok` | surface 全程有效 |
| CPU | 均值 51.7 %，峰 84 % | **不是 CPU 饱和** |
| `EngineSurfaceView.kt:1840` | `FRAME_BUDGET_MS = 1L` | **没有 app 侧上限** |

`ms_avg 19.46 ms` 换算成上限是 **51.4 fps**，而实测 **48~49 fps** ⇒ 差的那 2~3 fps 是 `sleep`/调度开销（`ms_avg` 是"线程占用"，不含被抢占的时间）。**渲染线程本身就是这个节拍。**

### 3.2 那么 `19.46 ms` 里被谁占着？

**判定依据**：`renderOnce()` 的计时窗口是 `EngineSurfaceView.kt:655–658`
（`val t0 = System.nanoTime(); val ok = session.render(...); val costNs = System.nanoTime() - t0`），
注释 `:652–654` 原文「计时包住 `session.render()`：这段时间 = 录制 + 提交 + 等 GPU 完成 + present，也就是这一帧让渲染线程占用了多少」。
而 `present_current()` 的尾段是 `vkQueuePresentKHR`（`vulkan_swapchain.cpp:734`），
BLAST 侧 `queueBuffer` 后由消费端 fence 决定返回时机；`EngineSurfaceView.kt:293` 注释原文写着
「那一瞬 `mb-render` 还卡在 QueuePresentKHR 里等 BufferQueue 的 fence」。

⇒ **【推断·中高置信】`ms_avg ≈ 19.5 ms` 的主要成分是"等 present 的 fence"，总量由消费端（合成/面板）的节拍决定。**
**这条不能升格为【已证实】**，因为本轮没有 present 阶段的细分计时（要拆成"提交 vs present 等待"，需要埋点，属改动，本轮不做）。
**这一条正是"要不要立项"的关键歧义点**：如果 present 等待占大头，那 48 fps 的钉子**在消费端节拍**上（我们要么被动、要么可解）；如果录制/提交占大头，钉子在我们自己的 GPU 工作上（可通过降分辨率/关深度解）。**目前只有总量，没有分解。**

### 3.3 平台侧有一把明显的、可测量的手：MTK FPSGO

- `t13:1351` `06:01:17.711 FPSGO: fpsgo_boost_sched_idle_prefer:1`、`:1352 perfLockAcq hdl:210605`、`:1353 fpsgo_boost_sched_rate_ns:0`、`:1355 perfLockAcq hdl:210606`。
- 从 `06:01:17.745` 起，`libPowerHal` 以 **每秒一条以上** 的频率反复 `perfLockAcq idx:2 hdl:… duration:30000 lock_user:fpsgo` + `[PE] fpsgo update cmd:1408300, param:100` / `[PD] fpsgo update cmd:1408300 param:0`，一直持续到日志末尾 `06:02:20.365`（`libPowerHal` 共 378 行）。
- 我们进程的 fps 从 `17.493` 的 `xgfGetFPS pid:27071` 缺失 → `18.493 fps:35` → 稳态 **48~52**，与 FPSGO 开始介入的时刻**同窗**。
- 反证（说明"低帧率不一定被 FPSGO 钉"）：launcher `pid:1780` 的 `xgfGetFPS` 全程 `fps:-1`（**29 条**，`-1` = 拿不到）。

**【推断·中】**：MTK 的 FPSGO 动态帧率策略把本进程的目标帧率锁在 48~52（其反馈量来自消费端/合成器侧）。
**判定依据不足的部分**：`param:100` / `cmd:1408300` 是厂商私有编码，日志里**没有**打印"目标 fps = N"，
所以**不能**说"FPSGO 把目标设成 48"。只能说"FPSGO 在我们起稳态的那一刻开始持续介入，且我们稳态恰在 48~52"。
**要把它变成【已证实】，需要一个开关实验**（§4 的 E4）。

### 3.4 面板侧也没有余量线索 —— `HWC min duration = 23,000,000 ns`（**重要旁证**）

`t14-sf.txt:43`：`HWC min duration:  23000000 ns`（= **23.00 ms**，对照 `:38 SF duration: 15666667 ns`、`:56 VSYNC period: 16666667 ns`）。

**这是什么**：`HWC min duration` 是 SF 对 HWC 合成一次所估计的最小耗时。**23.00 ms 已经大于一个 vsync（16.67 ms）**，
而 **`1000 / 23.00 ms = 43.5 fps`** —— 与实测 **HWC 稳态最小值 43.63 fps** 几乎重合。

⇒ **【推断·强】设备在启动之后把面板的"可提交节拍"降到了 ~43.5 fps 这一档**（而不是 60），
这正好解释了为什么我们的 48~52 fps 在 `HWC min duration` 只允许 43.5 的地方依然稳定（因为我们本来就在这附近，不是在被压到 43.5 以下），
也解释了为什么**面板从没接近 60**：`HWC missed frame count: 332959`（`:120`）、`GPU missed frame count: 110459`（`:121`）、`Total 439788`（`:119`）。
`Scheduler` 段里 `app duration: 16666667 ns` / `SF duration: 15666667 ns` / `app phase: 1000000 ns`（`:37–38`）说明**期望节拍是 60 Hz**，但 HWC 的**实际最小合成耗时**只允许 ~43.5。

> 这条**独立于我们**：`t14-sf.txt` 那次 dump 是在 **godpaint** 前台下取的（`:1485–1523` 全 5 层是 godpaint + 状态栏），
> 也就是说 **`HWC min duration = 23 ms` 不是我们的应用造成的**。这是设备/驱动/温控的既有状态。

### 3.5 我们这边的真实代价：`1,870` 条 E 级日志、每秒 30 条

如果把 `NO_BUFFER_AVAILABLE` 归为噪声，需要回答"那它为什么每秒 30 条"：
因为 BLAST 的 `acquireNextBufferLocked` 在 3 槽全占时**每次尝试都记一条 E**，而我们每秒尝试 48~50 次。
**这是我们进程在打日志**（tid 27125 = `mb-render`），不是 SF。日志本身在 logcat 侧有 IPC/序列化成本（未量化，本轮未测）。

---

## 4. 最小可验证实验设计（**本轮不实施**）

目的：把 §3.2 的歧义（present 等待 vs 自身 GPU）和 §3.3/3.4 的钉子（FPSGO vs HWC min duration）分开。
**每条都写明"改什么 / 看哪个数 / 什么结果算通过"。全部需要真机（AVD 是 swiftshader，本 APK 在 AVD 上会冻死，见 t15）。**

| ID | 改动（最小） | 断言指标 | 通过判据 |
|---|---|---|---|
| **E1** | 在 `present_current()`（`vulkan_swapchain.cpp:734` 前后）加两段 `nanoTime`，把 `ms_avg` 拆成 **`submit_ms` / `present_ms`** | `MB_PERF` 加两个字段 | 若 `present_ms > 0.6 × ms_avg` ⇒ 钉子在消费端节拍；否则在我们自己的 GPU 工作 |
| **E2** | 把 `render_scale` 从 1.0 降到 0.5（**已有 UI 开关，零代码**） | `MB_PERF fps` / `ms_avg` / BLAST `queueBuffer: fps` / HWC `Display_0 fps` | 若 `ms_avg` 明显降而 **fps 仍 48~52** ⇒ 钉子在外部节拍（FPSGO/present fence），**不是我们画的慢**；若 fps 随之升 ⇒ 我们 GPU-bound |
| **E3** | 关深度（`set_requested_depth(false)`，`SceneRenderer` 已有接口）+ 关 MSAA | 同上 | 同上，用于排除"MSAA 4x 的高带宽拖慢 present" |
| **E4** | 厂商侧 `FPSGO` 开关（`debug.hwui.*`/vendor prop 或 `dumpsys` 侧操作，**需厂商支持**） | 同上 + `xgfGetFPS pid:<ours>` | 若关掉后 fps 冲向 57~60 ⇒ §3.3 成立（平台锁帧）；若不动 ⇒ 钉子在我们/HWC |
| **E5** | 换一个「原生 60 fps 的第三方 app」在同一机器跑同一采集（已有对照：godpaint） | HWC `Display_0 fps` | 若对照 app 也在 48~52 ⇒ **HWC min duration 43.5 是设备级，与我们无关**；若对照能到 57~60 ⇒ 钉子在我们 |
| **E6**（噪声，可选） | 在 `render_frame` acquire 前加"队列水位"判断，避免每帧无脑 deque | `NO_BUFFER_AVAILABLE` 条数 | 若不掉帧地降到 0 ⇒ 确认它是纯噪声；若掉帧 ⇒ 说明它其实在起背压作用（那就不能删） |

**目前**：`NO_BUFFER_AVAILABLE` **不要求**降到 0；只要 **掉帧（`MB_PERF fails`、`ms_max`、HWC `max`）不变**，0 或 1,870 都一样。

---

## 5. 与 D1（4,061 MB）有没有因果关系

**独立判断结果：没有因果关系，但有共同的"上游"（引擎初始化时机），而且我认为 captain 那句"同一来源、合成层的问题"里的后一半需要修正。**

### 5.1 没有因果关系【已证实】

三条互斥证据：

1. **量级不匹配**：合成侧能借用的内存是三缓冲：HWC 输出 3 × 12,441,600 B = **35.6 MB**（`[DBQ] size(3)` + `Alloc Slot(0..2)`）；`FramebufferSurface` 3 × 12,150 KiB = **36.5 MB**（`t14-sf.txt:1604 Total allocated by GraphicBufferAllocator (estimate): 36450.00 KB`）。
   加起来 **< 72 MB**，对 4,061 MB 的贡献 < 1.8 %。
2. **不随 GC/分辨率/合成路径变化**：`t14` §2.3 实测分辨率降 4×，GL mtrack **不降**（0.5 档 3.2~4.4 GB）；`t14` §4 在**链已销毁、一帧未渲染**后仍占 3,229,564 KB。
   而合成侧的一切都是**跟着我们出帧**才动的。
3. **物理上分层**：我们的图像走 **VMA / `vmaAllocateMemory`**（`vulkan_target.cpp:82 → vulkan_allocator.cpp:1533`），**不经过 gralloc / AHardwareBuffer**（`t14` §3.1 逐行读过，`MagicBlocks/src/backend/vulkan` 下 37 处 `vkCreateImage/View`、**0 处裸 `vkAllocateMemory`**）。
   合成侧只在我们 `queueBuffer` 之后才看见我们的 buffer。

### 5.2 有共同上游【已证实】

12.04 s 的黑屏窗内，主线程被引擎初始化占死，**同一段时间里**：

- `06:01:05.456 surfaceCreated` → `06:01:17.492 引擎就绪` = **12.036 s**（`Looper: Slow dispatch took 13061ms` `:414`、`ViewRootImpl: Slow delivery took 13078ms` `:416`、`Choreographer: Skipped 784 frames!` `:430`）
- `06:01:17.853–17.893` HWC 建 3 槽输出队列（`:452–468` 一带）
- `06:01:17.934` 首条 `NO_BUFFER_AVAILABLE`（`:480`）
- `06:01:18.282–18.506` Splash Screen 才被撤下、`starting_reveal` 动画层才被销毁（`:428`、`:506`）

⇒ **"合成/上屏链路是在引擎初始化期间被配置好的，随后立刻开始报错"**，这就是 captain 说的"同一来源（引擎/UI 首帧时序）"——**这一半我同意**。

### 5.3 需要修正的那一半："合成层的问题"

- **合成层没有多取、没有少取**（§2.1：HWC 48.92 ≈ BLAST 48.09 ≈ MB_PERF 49.79）。
- 那份 `t14` 文档 `:338` 的原文断言「我们 → BLAST 是 52 fps，BLAST → SurfaceFlinger 4.85 fps，SurfaceFlinger → 屏幕 0.1~3.5 fps。断点在我们 queueBuffer 之后」** 这句是错的，必须撤回**：
  - `4.85 fps` 是 **View 树根图层 `#9634`** 的 fps，**不是** BLAST → SF 的速率；
  - `0.1~3.5 fps` 是 `FramebufferSurface`（**GPU 合成兜底**）的速率，只在启动期被写，**不是**"SF → 屏幕"。
  - 真正的"SF/面板 → 屏幕"是 `hwcomposer [Display_0]` 的 **48.92 fps**，同一文件里就有，只是当时没被读出来。
- 所以：**D1 与帧率的关系是"两个独立缺陷碰巧同窗"，不是"D1 拖慢合成"或"合成慢导致 D1"。**
  但**帧率这条也不是"合成层的缺陷"**：它是我们自己的帧预算/节拍 + 平台 FPSGO/HWC 节拍共同形成的**性能上限**。

### 5.4 顺手补一条 t14 里没有的外部旁证：系统真的感到内存压力

`TGuardMemoryManager`（TCL 的内存守护，pid 1731）：

- `06:01:10.127` `com.magicblocks.pad avgPss is 646246 predictSize is 646246`
- `06:01:40.158` 同样一行；`:159 unit(kb),need=646246,lost=0,swapFree=2754116,memAvail=1400612,WarningThreshold=917213,realAvail=483399,realNeed=162847`
  （`realAvail` **483,399 KB** < `WarningThreshold` **917,213 KB**）
- `06:01:40.160` 起 `tguard-kill`：`prepare package: com.android.chrome, rank = 0, reason = tguard-kill` → `Killing 26663:com.android.chrome/u0a160 (adj 975): tguard-kill` → `am_kill : [0,26663,com.android.chrome,975,tguard-kill]`，随后 `com.android.documentsui`。
- 同一 run 的 `am_pss` 前后对照：`06:01:14.315 [27071,10304,com.magicblocks.pad,475938816,467628032,149504,594309120,0,2,13]`（≈453.8 MB PSS）
  → `06:01:40.257 [27071,10304,com.magicblocks.pad,4888102912,4877336576,181248,5018378240,0,2,17]`（≈**4,661.7 MB** PSS，26 s 内 +4.2 GB）。

⇒ **D1 的真实压力是系统可见的**，而且它就发生在帧率稳态的同一段时间里——**这是"同事不同因"最直接的写照**：
内存侧在爆炸（+4.2 GB / 26 s），帧率侧在稳定输出（48~49 fps 不掉帧）。

---

## 6. 结论（分【已证实】/【推断】）

### 【已证实】

1. 我们的帧**上了屏**，且是 **43.6~52.3 fps** 上的（HWC `Display_0`，58 个稳态窗口，均值 48.92）。
   与 BLAST `queueBuffer: fps`（62 窗口，均值 48.09）逐窗相等（稳态 |Δ| ≤ 0.1）。
2. 题目里「BLAST 合成层每秒只取 4~5 帧」**不成立**。4~5 fps 属于 `FramebufferSurface`（GPU 合成兜底，5 条，全在启动期）与 View 树根图层 `#9634`（57 窗口，均值 3.04），**都不是"我们的画面"**。
3. 假设 (a) **形态存在但不成立**：平台为我们建了 5 条 BufferQueue（`#9634/#9638/#9639/#9640/#9641`），但 View 层走 `SurfaceControl.setBuffer` 事务路径，**无法** `queueBuffer` 进 `#9640`；且 View 层自己也在饿（`DequeueBufferDuration=2,220,231 ns`）。
4. 假设 (b) **不成立**：`lockCanvas`/`unlockCanvasAndPost` 0 处、`invalidate()` 0 处（3 个 app 文件）、`HardwareBuffer` 0 处；唯一生产者是 `MbRenderer.render → vkQueuePresentKHR → queueBuffer`。
5. `NO_BUFFER_AVAILABLE` = **1,870 条 / 62.9 s / 33.67 ms 一条**，签名 100 % `(f:1,a:2)`；**与出帧无关**（零帧对照 run6 仍 13 条）、**与 VRAM 无关**（3.2~4.6 GB 都一样的率）、**与 fps 成正比**。
6. 没有真卡死的痕迹：`dequeueBuffer: timeout` / `can't cancel buffer` / `BufferQueue has been abandoned` / `deadObject` 全 **0**。
7. 我们侧没有 fps 上限：`FRAME_BUDGET_MS = 1L`，`ms_avg 19.46 > 1` ⇒ `sleep` 分支从不进入。
8. 24 条 fps 读数之外的**第 5 条独立旁证**：`HWC min duration = 23,000,000 ns`（`t14-sf.txt:43`），取自 **godpaint 前台**的 dump，`1000/23.00 = 43.5 fps`，与实测 HWC 稳态最小 43.63 重合。
9. D1 与帧率**无因果**：合成侧总量 < 72 MB（3+3 槽 × 12.4 MB），量级不足 1.8 %；我们的图像走 VMA，不经 gralloc。
10. D1 的**系统级压力真实存在**：`am_pss` 26 s 内 +4.2 GB；TGuard `realAvail 483,399 < WarningThreshold 917,213`，并在 `06:01:40.160` 起杀 chrome/documentsui。

### 【推断】

| # | 推断 | 等级 | 缺什么 |
|---|---|---|---|
| I1 | 我们的 BLAST 层在启动后是 **overlay/DEVICE 合成**（HWC 直吃我们的 buffer） | **高**（FramebufferSurface 自 `06:01:19.484` 静默 66 s + HWC 持续 48~52） | 我们的层的合成模式**没有直接 dump**（两份 SF dump 都是别的 app 在前台） |
| I2 | `ms_avg ≈ 19.5 ms` 的主成分是 **present 等 fence**，不是我们自己的 GPU 工作 | **中高** | 没有 present 阶段细分计时（需 E1 埋点） |
| I3 | 设备的**可提交节拍在启动后被降到 ~43.5 fps 一档**（`HWC min duration 23 ms`），与我们的应用无关 | **强** | 该 dump 取自 godpaint 前台 ⇒ 归属不是我们；但没有第二份"同为 60 Hz 期望下的"对照 dump |
| I4 | MTK **FPSGO** 持续介入，把我们的目标帧率压在 48~52 | **中** | 日志只打私有编码 `cmd:1408300 param:100`，**没有**打印目标 fps；需 E4 开关实验 |
| I5 | View 层 3.04 fps 的节拍来自我们自己的 **500 ms** `onStatus` 快照（`EngineSurfaceView.kt:746–748` → `MainActivity.kt:204–217`） | **高**（代码 + 实测 `max ≈ 499~567 ms` 吻合） | — |

---

## 7. 直接回答任务的四个问题

**① 链路机制，三种假设各自判据**

- (a) 两生产者抢一条队列：**形态有、事实无**。5 条队列清单、事务路径的 AOSP 引用、View 层的 2.22 s dequeue 饥饿、6 % 的帧量占比——四条并列否掉。
- (b) 同 Surface 既 lockCanvas 又 Vulkan：**源码级排除**，0 处。
- (c) BLAST 的 buffer 数/超时策略：**上限确实是 3 槽**（`[DBQ] size(3)`、`mMaxAcquiredBufferCount=2`、`(f:1,a:2)`），**但"消费者跟不上"不成立**——HWC 以我们交的速率扫出，`NO_BUFFER` 与 48 fps 出图共存（`t13:3766–3769`）。

**② 我们是不是"喂了多份"**

**不是。** 单一生产者、单一 Surface、单一 BLAST 队列。
View 层确实每 **500 ms** 被我们主动刷新一次（`EngineSurfaceView.kt:746–748` → `MainActivity.kt:205/211/212/215`，5 个 `mutableStateOf`），
但它走事务、不进 BLAST 队列，且量只有我们的 6 %。
`EngineSurfaceView.kt` **没有** `invalidate()`；`MbRenderer` 只有一条 `queueBuffer` 来源（`vulkan_swapchain.cpp:734`）。

**③ 最小可验证实验**：§4 的 E1~E6。核心两条：**E2（降分辨率，零代码）** 与 **E5（对照 app 同机同采）**——它们能在**不改代码**的前提下把"我们慢"与"设备/平台慢"分开。E1 才能把 present 等待量化。

**④ 与 D1 的因果关系**：**无直接因果**（合成侧 < 72 MB，图像走 VMA，量级与机制都不对）。
"同一来源"我同意，且能指到具体窗口：`surfaceCreated 05.456` → 12.04 s 引擎初始化 → `HWC 三槽 17.853` → 首条 `NO_BUFFER 17.934`。
但"**合成层的问题**"这半句要改：合成层没有多取也没有少取，**帧率上限的成因一半在我们（`ms_avg 19.5 ms` 的现况 + 从未争取 60），一半在设备（`HWC min duration 23 ms` / FPSGO）**。
另外必须撤回 `t52-t14-who-owns-4061mb.md:338` 那句「BLAST → SurfaceFlinger 4.85 fps，SurfaceFlinger → 屏幕 0.1~3.5 fps」——那是把两条不同队列的读数当成了同一条链路。

---

## 8. 要不要立项为 D 级缺陷、要不要现在修

**我的判断：不立 D 级，不现在修；但要从 t14 里撤回一条错误结论，并把下面两条降级项挂到 D1 的批次里做。**

理由：

1. **它不是缺陷，是性能上限。** 全 run `fails=0`、`surface=ok`、`ms_max` 均值 23.97 ms、面板稳定 48 fps、`dequeueBuffer: timeout` 0。
   用户看到的是"48~52 fps 的应用跑在 60 Hz 屏上"，**不是**"画面卡在 4~5 帧"。这属于**性能优化项**，不是**功能缺陷**。
2. **要修它，先要知道 `ms_avg 19.5 ms` 的成分**——这一步（E1）需要改代码埋点，属于**新的取证任务**，不该塞进 D1 批次。
3. **唯一必须现在动手的是"撤回错误结论"**：`t52-t14-who-owns-4061mb.md:338` 与 §10 的框架把两条队列串成了一条，会让后续任务去追一个不存在的"合成器吞帧"。这是**文档级缺陷**，改文档不需要等真机。

建议的两条**降级挂单**（挂在 D1 批次里，不单独立项）：

| 编号 | 内容 | 为什么归 D1 而不是新立项 |
|---|---|---|
| **σ1**（文档） | 撤回/改写 `t52-t14-who-owns-4061mb.md:338` 及 §10.1 的三行 fps 表，改为本文件 §2.1 的五口径并列 + 注明 HWC 面板侧读数 | 它正在误导后续所有"帧率"方向的判断，成本为零，收益最高 |
| **σ2**（可维护性） | 把 `NO_BUFFER_AVAILABLE` 的 `(f:1,a:2)` 从"疑似缺陷"改标为"平台噪声（3 槽队列的正常重试）"，并在 D1 批次收尾时用 E6 验证一次（不改行为，先测） | 它一度被当成 D1 的近亲证据（t14 §5 用了 4 轮它来论证"独立节拍"），需要一次性了结 |

---

## 9. 证据索引

| 文件 | 用途 |
|---|---|
| `docs/.probe-t52t13/t13-logcat-all.txt` | **主证据**。`hwcomposer` 67 条 `Display_0`（`:1702` 起）、`BufferQueueProducer` 126 条 `queueBuffer: fps`、`MB_PERF` 61 条（`:684` 起）、`BLASTBufferQueue` 1,870 条（`:480`–`:3769`）、`BufferQueueDebug` 生命周期 69 条（`:164`–`:215`）、`OpenGLRenderer Davey`（`:438`、`:499`）、`am_pss`（`:478` 附近、`:1726` 一带）、`TGuard` 杀进程（`06:01:40.160` 起）、`FPSGO`（`:1351–1355`） |
| `.probe-tmp/t14-sf.txt` | `:43 HWC min duration 23 ms`、`:119–121 missed frame count`、`:1231–1243 FramebufferSurface BQ`、`:1502–1523 HWC 层表（godpaint 前台，全 CLI）`、`:1599–1650 GraphicBufferAllocator/Imported gralloc`、`:1544–1550 fb_cache` |
| `.probe-tmp/t14-sf2.txt` | TCL launcher 前台，7/7 `DEVICE` ⇒ 设备能做 DEVICE 合成 |
| `.probe-tmp/t14-measurements.txt` | 6 次冷启动各档 GL mtrack；run6 零帧对照 |
| `docs/t52-t14-who-owns-4061mb.md` | 上游结论（§0/§4/§5 已证实部分沿用；**:338 与 §10.1 需撤回**） |
| `android-37.0` AOSP | `SurfaceControl.java:4958/5037/5079/5031–5032/5060–5065`、`SurfaceView.java:1927–1935/2698–2702/2732–2739`、`ViewRootImpl.java`（0 处 `mMaxAcquiredBufferCount`）、`ThreadedRenderer.java`（0 处） |
| 本仓源码 | `EngineSurfaceView.kt:249–259/261–284/286–307/354–410/427–464/650–755/1457–1484/1840`、`MbRenderer.kt:249–256/273–296/304–307/485–493`、`MainActivity.kt:204–217`、`vulkan_swapchain.cpp:734`、`scene_renderer.cpp:1181–1184/1461–1485/1945–1999` |

**本轮未使用的载体**：真机 XCD1205AF826201978（用户占用，**未发出任何 `adb` 命令**）、AVD `emulator-5560`（swiftshader；本 APK 在其上会冻死整个 AVD，t15 已证）。

---

**一句话判决：不立 D 级、不现在修——这是一个"48~52 fps 对 60 Hz 面板"的性能上限（我们侧 `ms_avg 19.5 ms` + 设备侧 `HWC min duration 23 ms`/FPSGO），不是合成器吞帧；唯一必须立刻做的是撤回 `t52-t14-who-owns-4061mb.md:338` 那条把两条队列串成一条的错误结论。**