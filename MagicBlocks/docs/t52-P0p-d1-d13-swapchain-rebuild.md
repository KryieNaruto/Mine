# t52 P0' — D1 显存泄漏 + D13 present 崩溃（同源，收敛为单一重建入口）

> 批次：P0'（用户授权后新开，不并入 P3 收尾）
> 分支：`refactor/baseline-20261114-201737`
> 涉及缺陷：D1（约 4.2 GB 显存泄漏）、D13（`present_current()` 空指针 SIGSEGV）
> 验证载体：**桌面离屏 gtest + Android 虚拟设备（AVD）**。
> 真机 `XCD1205AF826201978` 本批**未使用**（用户占用），真机数据留待空闲后补验。

---

## 0. 一句话结论

D1 与 D13 是**同一个根因**的两个后果：`EngineSurfaceView` 在 surface 生命周期里
**建了新交换链却没有销毁旧的**。修复方式是把重建收敛为**唯一入口**
`rebuildSurface()`，契约只有一句：**要么完整地拆了旧的再建新的，要么什么都不做**。

- 结构层：三处手抄的"重建"分支（`surfaceChanged` / `applyMsaa` / `applyRenderScale`）
  全部并入单一入口，删掉"按尺寸跳过重建"与"线程没停就早退"两条死路。
- 运行时层：新增 `MsaaSwapchain.OnlyOneSwapchainAliveAtATime`，断言"建新链之前
  存活数必须回到基线"。**做了变异验证**——注掉先拆后建即变红。
- 门禁层：新增 `tools/check_swapchain_rebuild_single_entry.py`（R1~R4 四条静态规则）
  与 `tools/verify_swapchain_gate_discriminates.py`（门禁自检：缺陷版必红、修复版必绿）。
- AVD 端到端：`累计创建=9` 而 `存活` 始终 `0 → 1 → 0`，**从未出现 2**；60 s 浸泡
  进程不重启、无 SIGSEGV。

**诚实边界**：AVD 上**没有复现出** D13 的崩溃，因此"AVD 没崩"不作为修复证据；
D13 的修复证据是**结构性**的（单一入口 + 无跳过 detach 的分支 + 用例判别力）。

---

## 1. 根因（实测日志，不靠推断）

修复前，真机 `XCD1205AF826201978`（APK `vc=1 / v1.0 / SHA256 9AF04806…D4341`）
冷启动日志逐行对应：

```
surfaceCreated
  [swapchain] 2160x1440 images=4 preTransform=0x1
  [swapchain] 深度图 4 张 @2160x1440 samples=4
  attachSurface 2160x1440 -> true
surfaceChanged 2160x1440
  [swapchain] 2160x1440 images=5 preTransform=0x1     <-- 第二条，中间零 detach
  [swapchain] 深度图 5 张 @2160x1440 samples=4
  attachSurface 2160x1440 -> true
```

同一时刻的内存曲线（`dumpsys meminfo` 的 `GL mtrack`，逐秒）：

| 秒 | GL mtrack (KB) | 说明 |
|---|---|---|
| 1–8 | 394,368 | 基线 |
| 9 | 1,256,160 | 开始上冲 |
| 10 | 3,381,788 | |
| 11–60 | **4,697,676** | 平台，再也不降 |

增量 **≈ 4.2 GB**。`SurfaceView` 的 BLASTBufferQueue 同时开始刷
`acquireNextBufferLocked: Failed to acquire a buffer, err=NO_BUFFER_AVAILABLE`
—— 缓冲队列被吸干。

### 1.1 为什么"一条链"解释不了 4.2 GB

| 项 | 大小 |
|---|---|
| 单张 2160×1440 RGBA8 | 12,150 KB |
| 单张 4x MSAA 图 | 48,600 KB |
| 单张 D16 深度图 | 6,075 KB |
| **一条链（4 图，颜色+MS+深度）** | **267,300 KB** |
| 实测增量 | 4,206,092 KB |
| 比值 | **15.7×** |

也就是说：不是"多了一条"，而是**现场反复重建、每次都漏一条**。
`surfaceChanged` / `applyMsaa` / `applyRenderScale` 三处各自手抄了重建流程，
每处都带一条"线程没停干净就 return"的早退 —— 早退发生在 `detach` **之前**，
而新的 surface 已经来了，于是 `attach()` 照样被调用、照样建新链。

### 1.2 D13 与 D1 共享一个必要条件（**不是**"同一个根因"）

旧链未销毁 → 它持有的 `native_window_` 随旧 surface 失效 → `present_current()`
把它交给 `vkQueuePresentKHR`，崩溃发生在**驱动/系统内部**：

```
signal 11 (SIGSEGV), code 1 (SEGV_MAPERR), fault addr 0xc
VulkanSwapchain::present_current()+288
  <- SceneRenderer::render_frame
  <- nativeRenderFrame
```

> **captain 更正（2026-11-18，距首次写此节后复核）**：
> 上一行的判读**是错的**，不要据此定位。信号栈的 `#04 present_current()+288` 是**返回地址**，
> 真实崩溃点在其下游：`present_current()+288` → `vkQueuePresentKHR+2076` → `Surface::queueBuffer+1256`
> → `BufferQueueProducer::queueBuffer+3444` → `Fence::waitForever+44`。
> 寄存器 `x0 = 0x1`（非 0）、`x1` 非空 ⇒ **不是空指针解引用**；正确表述是**守卫不足**。

> **captain 更正之二（2026-11-19，措辞收紧）**：
> 原标题写「D13 是同一个根因」**过强了**，改为「共享一个必要条件」。理由：
> 1. **「旧链未销毁」只是 D13 的一个充分场景，不是必要条件本身。** 真正的必要条件是
>    **交给 present 的 `ANativeWindow` 已经失效**（或 `render_finished` 从未被 signal）。
>    旧链未销毁只是造成它的**一条**路径。
> 2. 窗口 B（`EngineSurfaceView.kt:282-289`，`surfaceDestroyed` 忽略 `stopRenderLoop` 结果）
>    也能单独造出同一个失效窗口，与"旧链是否销毁"无关。
> 3. 反过来，D1 的 4.5 GB **主体**并不由这条链解释（t13 实测：`存活=1 累计创建=1`、
>    90.4% 在我们的分配器之外）。两者共享**同一类生命周期顺序错误**，但**不是同一个根因**。
>
> ⇒ 修 D13 必须针对「保证 `ANativeWindow` 有效」或「保证 `render_finished` 被 signal」，
> **不能**只满足于"把重建收敛到单一入口"。
> 崩溃时寄存器 `x0=0x1`、`x1` 非空（堆指针），因此**不是** `this` 或成员指针为 null 的解引用，
> 而是 present 时 `ANativeWindow`/surface 一侧已失效。
> 另：本节下方「旧链未销毁 → 旧 native_window_ 失效 → present 空指针」这条因果，对 D13 只算
> **必要条件之一**——P0' 之后孤儿链已不可达，17:51:07 仍以 42 s uptime 崩过一次，故不能单靠它解释。

---

## 2. 修复

### 2.1 单一入口（`EngineSurfaceView.kt`）

新增 `rebuildSurface(holder, why)`，契约：

1. **幂等**：已 attach 且尺寸/采样数/缩放比全未变 → 直接返回
   （正是系统必发的 `surfaceCreated → surfaceChanged` 连发序列所需要的）。
   判据里**不含 `renderThread`** —— 用"是否已挂好"这个事实，而不是线程在不在。
2. **先拆后建**：`stopRenderLoop()`（内部 join）→ 检查线程确已退出 →
   `session.detachSurface()` → `attach(holder)`。
3. **线程停不干净 → 两边都不做**：既不 detach（会 UAF）也不建新链（会双链），
   直接返回等下一次 surface 事件。这是唯一允许的"什么都不做"。

四个触发点全部并入：

| 触发点 | 修复前 | 修复后 |
|---|---|---|
| `surfaceCreated` | `attach(holder)` | `rebuildSurface(holder, "surfaceCreated")` |
| `surfaceChanged` | 按尺寸跳过 + 早退 → detach/attach | `rebuildSurface(holder, "surfaceChanged")` |
| `applyMsaa` | 手抄一份 | `rebuildSurface(holder, "applyMsaa")` |
| `applyRenderScale` | 手抄一份 | `rebuildSurface(holder, "applyRenderScale")` |

### 2.2 `attach()` 的返回值不再丢弃

修复前 `session.attachSurface(...)` 的返回值被丢掉，于是"建链失败"与"建链成功"
在下游无法区分：照样起渲染线程、照样回调 `onEngineAttached`。
现在 `attach()` 返回 `Boolean`，`rebuildSurface` 用它决定要不要更新"已挂好"快照
—— 失败时不回填，下一次 surface 事件会重试（否则会被幂等判据永久挡掉）。

### 2.3 交换链存活计数（`vulkan_swapchain.h/.cpp`）

新增 `VulkanSwapchain::live_swapchain_count()` / `created_swapchain_count()`，
构造函数 `+1`、析构 `-1`，各打一行日志。**只读原子计数 + 一行日志，零分配零锁**，
可长期留在正式版。

为什么必须加：D1 的现场是"内存涨了"，但"涨了"无法区分
(a) 建了十几条都没销毁 与 (b) 只建了 1~2 条但某处按帧重复分配。
两者的修法完全不同。把存活数变成可观测的，才能让回归用例断言**真正的不变量**。

---

## 3. 红 → 绿证据

### 3.1 运行时用例：`MsaaSwapchain.OnlyOneSwapchainAliveAtATime`

**为什么已有的 `WholeObjectRecreateReleasesVram` 抓不到 D1**：它每一轮都在作用域
结束时**主动析构**交换链，测的是"析构函数里页放得干不干净"。那条断言一直是绿的
—— 而真机上旧链**根本没被析构**，从来没走到那个析构函数。P0 就是拿它当
"D1 已修"的证据，结论因此不成立。

新用例的落点改成**建新链的那一刻旧的还在不在**：

```
current.reset();                                   // 先拆
EXPECT_EQ(live_swapchain_count(), live_at_entry)   // 拆干净了吗
auto sc = create_swapchain_with_msaa(new_surface); // 再建
current = sc.take();
EXPECT_EQ(live_swapchain_count(), live_at_entry + 1);  // 只多了一条
```

每轮用**独立 HWND**：同一个 native window 上同时挂两条交换链是非法的
（`VK_ERROR_NATIVE_WINDOW_IN_USE_KHR`），真机上之所以能"建出第二条"是因为
`surfaceChanged` 给的是**新 surface**。每轮新窗口正是复刻那个时序。

基线取**进入用例那一刻**的存活数，而不是绝对 0 —— 存活计数是进程级的，
同进程里前面的用例会抬高它。第一版用绝对 0，全量跑时确实假红过。

**变异验证**（证明判别力）：把 `current.reset()` 注掉后立即红：

```
第 0 轮建新链之前，旧链仍未销毁（存活 0 条）—— 这正是 D1：旧链的图集合永远不会被释放
[  FAILED  ] MsaaSwapchain.OnlyOneSwapchainAliveAtATime
```

恢复后 5/5 通过。

### 3.2 静态门禁：`tools/check_swapchain_rebuild_single_entry.py`

四条规则：

| 规则 | 内容 |
|---|---|
| R1 | 建链之前必须已 `detachSurface`，且中间不得夹裸 `return` |
| R2 | 禁止"尺寸未变就跳过重建"的分支 |
| R3 | `EngineSurfaceView.kt` 里管重建的函数只许有一个 |
| R4 | `attachSurface(` 的返回值不得丢弃 |

判定口径有三处**故意窄化**（避免把正确写法判红）：只认调用不认定义
（`MbRenderer.kt` 的 `fun attachSurface` 是转发层定义）、"建链"只认
`session.attachSurface(`（`attach()` 是单一入口的后半段，拆由调用方负责）、
R2 要求同一行既有尺寸比较又有 `return`。

### 3.3 门禁自检：`tools/verify_swapchain_gate_discriminates.py`

**这个脚本存在的原因**：门禁写完当天发现它在**缺陷版本上也绿** —— 一个永远通过的
门禁比没有门禁更糟，会让人误以为这条不变量有人守着。

用 `git show 37c0cdf:<file>` 取出修复前源码写进临时目录，让门禁去扫：

```
== 1/2 缺陷版本（37c0cdf）→ 门禁必须判红 ==
  [OK] 门禁判红(exit=1),命中规则项: True
    EngineSurfaceView.kt:301: [R4] `attachSurface(` 的返回值被丢弃 …
    EngineSurfaceView.kt:261: [R2] 出现"尺寸未变就跳过重建"的分支 …
== 2/2 修复版本（工作树当前内容）→ 门禁必须通过 ==
  [OK] 通过(exit=0)

结论:门禁具备判别力(缺陷红 / 修复绿)。
```

两条命中**精确对应**真机日志里的两个缺陷（`:261` 是跳过重建、`:301` 是丢弃返回值）。

### 3.4b 打 APK 的两个致命陷阱（真机验证前必读）

这两个坑都会让人**拿到一份不含修复的 APK 去测**，从而得出完全错误的结论。
都是 captain 在 2026-11-18 真机验证时实测踩到的。

**陷阱一：`assembleDebug` 报 `UP-TO-DATE`，产出的却是修复前的旧包。**

实测经过：`EngineSurfaceView.kt` 的修改时间是 `15:04:46`（含 P0' 修复），
而构建出的 `app-debug.apk` 时间戳是 `14:55:31`，Gradle 却把 `packageDebug`、
`compileDebugKotlin` 全部判成 `UP-TO-DATE`，直接复用了旧产物。
用这个包去测，测的是**没修复的代码**。

判定方法（不要只看构建成功）：
```powershell
# 1) 比对源文件与 APK 的时间戳
(Get-Item ...\EngineSurfaceView.kt).LastWriteTime   # 应早于 APK
(Get-Item ...\app-debug.apk).LastWriteTime
# 2) 直接查 dex 里有没有修复引入的符号（最终判据）
#    解出 classes*.dex，ASCII 扫描 rebuildSurface / surfaceLeftAttached
```
本案只有 `classes3.dex` 命中这两个符号，确认修复确实进包。

对策：**必须 `gradle clean assembleDebug`**，不能信任增量结果。

**陷阱二：分支里选 `Release` / `RelWithDebInfo` 构建会直接失败。**

AGP 默认 `RelWithDebInfo` → CMake `_variant=relwithdebinfo`
→ 找 `third_party/_install/vma-v3.5.0/relwithdebinfo/include/vk_mem_alloc.h`
→ 但 `third_party/deps.yaml` 只声明 `variants: [release, debug]`，
构建期直接 `FATAL_ERROR: 缺少 VMA 头`。`tools/build-deps.py --variant`
也只接受 `release|debug|all`，**没有** `relwithdebinfo` 可选。

所以**当前唯一可用的 Android 构建路径是 Debug**：
```
gradle clean assembleDebug
```
（历史 Debug 缓存 `app/.cxx/Debug/67666or2/` 里确有成功产出的 `libmagicblocks.a`。）

另外，`gradlew.bat` 本身在这台机器上是坏的：wrapper 反复把腾讯镜像的
133.8 MB 发行包下成 989 B 残片并报 `zip END header not found`。
可绕过：直接用已解压的
`~/.gradle/wrapper/dists/gradle-9.5.0-bin/*/gradle-9.5.0/bin/gradle.bat`。

**APK 身份不要混淆**：§3.4 的 AVD 验证用的是 `59B0D08B…883D`（RelWithDebInfo，
回灌于成员当时的构建），真机复验用的是 `4CCF88E7…9373`（Debug）。
两者是**同一份源码 a7d01aa 的不同构建配置**，不是不同修复。

### 3.4 AVD 端到端

**载体**：AVD `dsh-verify-api36`
（`android-36;google_apis;x86_64`，Android 16 / API 36 / x86_64，
`hw.gpu.mode=swiftshader_indirect`，2160×1440，RAM 4096 MB）。

**APK 身份**：`versionCode=1` / `versionName=1.0` /
`lastUpdateTime=2026-11-18 06:55:39`（AVD UTC）/ 37,679,461 B /
**SHA256 `59B0D08BB0D7D541BB9E1E471F9C0683D262CDA2CA47121279AACAE9DACB883D`**。

修复后的生命周期日志（与 §1 的缺陷日志逐行对照）：

```
surfaceCreated
  rebuildSurface(surfaceCreated)：2160x1440 msaa=4x scale=1.0
  [swapchain] +ctor 存活=1 累计创建=1          <-- 只建一条
  [swapchain] 2160x1440 images=4 preTransform=0x1
  [swapchain] 深度图 4 张 @2160x1440 samples=4
  attachSurface 2160x1440 -> true
surfaceChanged 2160x1440
  rebuildSurface(surfaceChanged)：参数未变且已 attach，跳过重建   <-- 幂等挡住
```

8 轮前后台切换后，建链时序**始终**是：

```
-dtor 存活=0     <-- 旧的先拆
+ctor 存活=1 累计创建=N
rebuildSurface(surfaceChanged)：参数未变且已 attach，跳过重建
```

`累计创建=9` 而 `存活` 每次都是 `0 → 1 → 0`，**从未出现 `存活=2`**。

**60 s 浸泡**（口径：`dumpsys meminfo` 的 `Native Heap` 与 `TOTAL PSS`）：

| 指标 | min | max | 波动 |
|---|---|---|---|
| Native Heap | 44,850 KB | 47,734 KB | 2,884 KB |
| TOTAL PSS | 111,057 KB | 114,295 KB | 3,238 KB |
| pid | 14274（60 s 内 1 个） | | |

进程全程未重启，**无 SIGSEGV，无 present_current 相关 tombstone**。
增长约 2.9 MB，比 D1 的 4.2 GB 小三个数量级，属软件光栅的着色器/JIT 缓存。

---

## 4. 门禁结果

| 门禁 | 结果 |
|---|---|
| `check_test_registry.py` | **46/46** 一致，exit 0（本批未增删用例文件） |
| `check_no_vk_error.py --run` | **通过**，阳性 0 / 豁免 6 / 未豁免 0 |
| `check_layer_purity.py` (G3) | OK，212 外 + 49 内，分层纯净 |
| `check_no_raw_alloc.py` (G4) | OK，259 文件，零裸分配 |
| `check_ui_no_readback.py` (UIG1) | OK，零回读 |
| `check_ui_single_submit.py` (UIG2) | OK，零提交 |
| `check_offscreen_first.py` (R1) | 通过 |
| `check_ui_drag_realtime.py` (D7) | OK，3 个函数全部无条件调用 |
| `check_swapchain_rebuild_single_entry.py` **(新)** | **OK**，4 类问题零命中 |
| `verify_swapchain_gate_discriminates.py` **(新)** | **具备判别力**（缺陷红 / 修复绿） |

### 全量 gtest 对账

| 指标 | 基线（P3-c 后） | 现在 | 差 |
|---|---|---|---|
| ran | 923 | **924** | **+1**（新增用例） |
| passed | 910 | **911** | **+1** |
| failed | 12 | **12** | **0（集合完全相同）** |
| skipped | 1 | 1 | 0 |

12 条失败**逐条**与基线重合，无新增、无消失：

```
Offscreen.MatchesGoldenSingleBaseline          ui_Offscreen.MatchesGolden
Offscreen.FrameIndexChangesOutput              Recorder.RecordsAllElevenCommandTypes
Command.RecordsAllOps                          L2Golden.MatchesL2Baseline
SyncModel.UiAndSdkChannelsStayIndependent      SteadyState.InstancedDrawDoesNotAllocateAfterWarmup
DescriptorSlots.LegacyPathUnchangedOnDevice    SteadyState.InstanceBufferGrowsOnlyWhenCapacityExceeded
ui_Offscreen.RendersDeterministicFrame         MsaaPixel.DefaultPath_UiOffscreenRealSizeEdgeAntialiases
```

---

## 5. AVD 与真机的差异 —— 未覆盖项（必读）

本批**没有**在任何真机上验证。以下差异导致 AVD 结论**不能**直接外推到真机：

1. **Vulkan 驱动完全不同**。AVD 用 `vulkan.ranchu.so`（Android 模拟器的
   Virtio-GPU 软实现），真机是 Mali/Adreno 厂商驱动。图像分配策略、内存记账、
   `vkQueuePresentKHR` 的同步行为都可能不同。
2. **显存统计口径不同**。真机上泄漏看得见是因为 `dumpsys meminfo` 有
   `GL mtrack` 这一行（dma-buf 计入）；**AVD 上根本没有 EGL/GL mtrack 行**
   （swiftshader 不记账）。所以 AVD 上只能用 `Native Heap` / `TOTAL PSS`，
   与真机的 `GL mtrack` **不是同一个口径，数字不可混比**。
3. **D13 在 AVD 上未复现**。D13 依赖 surface 生命周期时序
   （`surfaceCreated` → `surfaceChanged` 连发且尺寸变化），AVD 上没能复现出
   修复前那种"双链 + 失效 native_window_"的状态，因此也**测不出**崩溃。
   **明确声明：AVD 上没崩 ≠ D13 已修。** D13 的修复依据是结构性证据
   （§2.1 单一入口 + §3.2 R1/R2 静态规则 + §3.3 判别力自检），不是"AVD 没崩"。
4. **AVD 后台会被系统杀进程**。切到后台数秒后 `pidof` 返回空（RAM 4096 MB +
   大面积解包资源），真机（8 GB）不会。所以 AVD 上"切前后台 5 轮"的 PSS 曲线
   里每轮 +4,300 KB 是软件光栅缓存，不是交换链泄漏 —— 交换链存活数在同一段
   日志里始终 `0 → 1 → 0`。
5. **性能不可比**。AVD 是软件光栅，fps/帧耗时与真机无可比性，本批**不**采信
   AVD 的任何性能数字。

### 待补验（真机空闲后）

- [ ] 真机冷启动 60 s 浸泡，`GL mtrack` 不应再出现 8~18 s 上冲段，峰值不应达 GB 级。
- [ ] 真机前后台切换 ≥6 轮，`GL mtrack` 不得单调增长。
- [ ] 真机旋转 4 次，同上。
- [ ] 真机启动后 60 s 无 SIGSEGV、`/data/tombstones` 无 `present_current` 相关条目。
- [ ] 真机上确认 `累计创建` 与 `存活` 的关系与 AVD 一致（`存活` 不得出现 2）。
- [ ] 记录真机 APK 三元组（versionCode / lastUpdateTime / SHA256）。

---

## 6. 遗留项（诚实记录）

1. **D13 缺真机崩溃清零证据**。结构性修复已完成且有判别力用例守着，但
   "真机上不再崩"这件事本轮无法验证（用户占用真机）。见 §5 待补验。
2. **`stopRenderThread()` 的 5 s join 上限未动**。线程停不下来时现在的策略是
   "本次不拆也不建"，下次 surface 事件重试。若某天真出现在持续卡死的情况下
   反复重试仍拿不到线程，画面会停在旧 surface 上（不崩、不泄漏，但不动）。
   这属于"不掩盖故障"的刻意选择，不是遗漏。
3. **`surfaceChanged` 在尺寸变化时的行为未在真机上验过**。修复后它走单一入口
   重建，逻辑上正确，但真机转屏的时序（`surfaceDestroyed` → `surfaceCreated`
   → `surfaceChanged`）与 AVD 可能不同，见待补验第 3 项。
4. **存量 12 条失败**与本批无关，属 P3-c 交付里已登记的既有红项，未动。

---

## 7. 改动清单

| 文件 | 改动 |
|---|---|
| `MagicBlocks/android/app/src/main/java/com/magicblocks/pad/EngineSurfaceView.kt` | 新增 `rebuildSurface()` 单一入口；四个触发点并入；删除"按尺寸跳过重建"与两处"线程未退出即早退"分支；`attach()` 改返回 `Boolean` 并检查 `attachSurface` 返回值 |
| `MagicBlocks/src/backend/vulkan/vulkan_swapchain.h` | 新增 `live_swapchain_count()` / `created_swapchain_count()` 声明 |
| `MagicBlocks/src/backend/vulkan/vulkan_swapchain.cpp` | 新增存活计数（ctor/dtor 各一行日志）与两个访问器；新增 `<atomic>` |
| `MagicBlocks/tests/magicblocks_msaa_test.cpp` | 新增 `MsaaSwapchain.OnlyOneSwapchainAliveAtATime`（含变异验证注释） |
| `tools/check_swapchain_rebuild_single_entry.py` | **新文件**，R1~R4 静态门禁 |
| `tools/verify_swapchain_gate_discriminates.py` | **新文件**，门禁判别力自检 |
| `MagicBlocks/docs/t52-P0p-d1-d13-swapchain-rebuild.md` | **新文件**，本文档 |
| `MagicBlocks/docs/t52-defect-report.md` | 更新 D1/D13 状态 |
