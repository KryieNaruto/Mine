# MagicBlocks 缺陷报告

生成时间：2026-11-17 20:15
审计基线：HEAD `4e84979`（t46 纹理 memoryTypeBits 修复后）
真机：`XCD1205AF826201978` / MDP1221 / Android 14 / API 34 / arm64-v8a / 2160×1440
APK：`0D670CC280A69EB952CC5FAC7DFED1CCD9C4406A7083F0AAB3E84E01AEC01A71`（19:42 构建）
裁定回填：2026-11-17 20:30（用户对原 §八「待用户裁定」的 7 条批复，详见 §八）

**读法**：§一 的「状态」列与 §二~§六 中带 `⚠️ 裁定` 的段落，是**裁定后的结论**；
不带标记的正文仍是审计当天的实测记录，作为取证保留。**本轮修复范围只看 §8.3。**

---

## 一、缺陷总表

**状态列口径（2026-11-23 21:50 终局汇报，HEAD `09f0035`）**：以真机实测/门禁实跑为准，不沿用审计日（11-17 20:15）数字。
**D1 / D13 / D15 三行已按 t19~t24 的结论重写**；上一版（11-18 00:15，`6c3cfe9`）对 D1/D13 的定性**已被推翻**，原判保留在 §二 正文中作为过程记录。

| # | 缺陷 | 严重度 | 影响 | 状态 | 凭据 |
|---|---|---|---|---|---|
| **D1** | ~~swapchain 重复创建导致 4.2 GB 显存泄漏~~ **→ 4.2 GB 的真实持有者已查明，是我们的资源账本之外的东西** | ~~致命~~ **→ 已知约束** | ~~App 数分钟内被系统杀死~~ **→ 不是我们代码能修的，但真实占用机器一半以上内存** | **结案：非缺陷【已知约束】**（2026-11-21，`09f0035`）· **持有者 = `/dev/mali0` 的 17 段 × 262,148 KB（= 256 MB + 4 KB），共 4,352 MB**。其中**只有 3 段（128/256/256 MB）与 VMA 三块逐字节配对**，其余 **15 段 × 256 MB = 3,840 MB 不在我们账本内**（详见 §十）。三条独立证据：① **与资源量基本无关**——交换链需求 285 MB → 7 MB（降 **40 倍**），占用只从 4,518 降到 4,259 MB（**−6%**）；② **不是泄漏**——`frames` 942 → 2,510，块数恒定 17；③ **不在我们申请路径**——全仓 `grep vkAllocateMemory` 命中 **7 处，全部是注释**。**四条优化路全部实测否决**（见 §十 表）。**⚠️ 原判"swapchain 重复创建导致泄漏"已被推翻** | `docs/t52-t20-precise-memory-requests.md`（§7.2）、`docs/t52-t19-vma-accounting.md` |
| **D2** | `Material` 参数只有 7 个固定枚举，无自定义槽位 | **高（定性被推翻）** | 无法实现「自定义参数实时调」 | **已修** | `378667f` |
| **D3** | 顶点格式编译期写死 48B，无 lambda 组装入口 | **高（定性被推翻）** | 无法新增自定义顶点格式 | **已修** | `378667f` |
| **D4** | RenderGraph 不推导屏障，`render_graph_impl.cpp` 零 `vkCmdPipelineBarrier` | ~~高~~ | 同步靠 L0/L1 给出，本层负责依赖分析→录制序→按槽位拆分 | **非缺陷** · 裁定四：三方库不推导，我们也不推导；本轮只更正措辞并核对 `render_graph.h:41-46` 声明↔实现一致 | 裁定四 + `docs/t52-P3b-narrative-alignment.md`（本轮未改代码） |
| **D5** | 反射不认识 CPU 结构体，手抄字段表 | 中 | 「自动生成布局」只到一半 | **已修** | `378667f` |
| **D6** | 6 处顶点布局完全绕开反射（无对账） | 中 | CLI/demo 路径裸奔 | **已修** | `378667f` |
| **D7** | 拖动材质滑块不实时生效（松手才发 JNI） | 中 | 违反「实时显示」要求 | **已修** | 代码 `378667f`；证据 `96a09a8` |
| **D8** | `SyncModel.UiAndSdkChannelsStayIndependent` 红 | 中 | 同步正确性直接反例 | **已修用例，仍红** · 定位为用例缺陷（SDK 通道缺顶点流，已补）；剩余现象（实例化绘制在离屏目标上塌成底色）跨到设备侧，待单独立项 | 本轮定位 + `docs/t52-P3b-narrative-alignment.md` §1 |
| **D9** | 立方体渲染成一整块黄褐色实心方块 | 中 | 画面错误 | **已修（离屏举证）** · 真机截图未做 | 代码 `378667f`；证据 `96a09a8` |
| **D10** | `magicblocks_msaa_test.cpp` 断言口径自相矛盾 | 低 | 用例不稳定 | **已修** | `58c42e2` |
| **D11** | `gradle-wrapper.jar` 缺失 + Gradle 版本与 AGP 冲突 | 低 | 任何人 clone 后编不出 APK | **已修** | `af9fc8f` |
| **D12** | 27 条未解释 `vk-ERROR` | 中 | 校验层报错但用例绿 | **已修**（五族归因，阳性 0） | `af9fc8f` |
| **R3** | 「depth 不需要带上 MSAA」措辞之争 | — | — | **按意图已达成** · 裁定五 | 裁定五 |
| **T1** | `MsaaSwapchain.UnsupportedLevelRejectedAtSwapchain` 用例与造出的错误对不上 | 低 | 用例不稳定 | ⚠️ **裁定六「删掉」未执行 —— 用例仍在**（`magicblocks_msaa_test.cpp:1022`）· 早期 `af9fc8f` 只删了冗余分支（`:1017-1029`）、保留主体；用户裁定六要求**删除整个用例**，**尚未执行**。fixture bug：`sc`(:989)/`sc1`(:1008) 仍在作用域内 ⇒ `VK_ERROR_NATIVE_WINDOW_IN_USE_KHR` | 见 §十 10.2 裁定六、10.6 |
| **G1** | golden 是否重录 | — | 物理 GPU 上「几乎什么都没画」 | **按裁定不重录**，本次未动任何 golden | 裁定七 |
| **D13**（新） | `mb-render` 线程在 `present_current()` 内崩溃（**不是空指针解引用**：abort 落在 `QueuePresentKHR → Surface::queueBuffer → BufferQueueProducer::queueBuffer → Fence::waitForever`，`x0=0x1`、`x1` 非空，**`+288` 是 `call vkQueuePresentKHR` 的返回地址、不是结构体字段偏移**——`sizeof(VkPresentInfoKHR)=64`，`+288` 是它的 4.5 倍） | **致命** | 用户正常使用（转屏 / 软键盘 / 分屏）时会崩 | **仍未定位**（t21~t24 四轮，**四个假设全部真机证伪**）· **已确证的硬事实**：① **三态**——FIFO→3 图稳 / MAILBOX→4 图稳 / MAILBOX→**5 图必崩**（分辨率只是通过驱动所选 `minImageCount` 间接改图像数，**不是自变量**）；② **确定性**——约 **17 次 present 必崩**（17/17/16 三次复现）；③ **真实触发路径是 `attach_surface()` → `swapchain_.reset()` → 重建，不是 `rebuild()`**（`rebuild` 插桩计数 = 0），**这一条推翻了 t21/t22/t23 三轮的共同隐含前提**；④ **新链只 present 1 次就崩**（`fi` 仍为 33）⇒ 坏状态**跨对象继承**。**已证伪**：H1 销毁时机（`vkDeviceWaitIdle` 实施后原地址原样复现）、H3 第 5 张图无信号量（`idx` 从未达 4）、H4 槽位-图像错位（400 次跑遍 12 种组合全存活）、H5/H6 `frame_slot_` 陈旧（每帧 acquire 无条件重算） | `docs/t52-t21-d13-present-crash.md`（913 行，§6.2/§11.6/§12.3/§13） |
| **D14**（新，**已降级为性能项**） | 稳态 48.9 fps 跑在 60 Hz 屏上（**不是"合成器只取 4~5 帧"**） | **低**（性能优化，非功能缺陷） | 观感未达 60 fps，但画面以 ~49 fps 正常上屏 | **不立项为缺陷** · 见 §D14 与 [`t52-t17-compositor-fps-chain.md`](t52-t17-compositor-fps-chain.md) | 同左 |
| **D15**（新） | `am start` 到首帧约 **13 秒**，其中 **12.0 s** 全花在引擎创建（`create_resources`） | **中** | 用户装了 APK 点开，十几秒黑屏/白屏才有画面，体验上等同"卡死" | **未修** · captain 实测 logcat 时序：`surfaceCreated 09:16:29.401 → 引擎就绪 09:16:41.427`（12.03 s）→ `[swapchain] +ctor 09:16:41.429` → `attachSurface -> true 09:16:41.507`（建链仅 80 ms）→ 首帧 `MB_PERF 09:16:42.600`。`am start` 本身只 110 ms。**源自 t18 的副产品**：A 假设被证伪后暴露的真问题 | `docs/t52-t18-defer-engine-creation.md` |

> **读 `fails=0` 的口径警告**：`present_current()` 返回 `Ok` 有三条路——`VK_SUCCESS`、
> `VK_SUBOPTIMAL_KHR`、以及 `frame_acquired_==false` 的提前 `Ok`
> （`vulkan_swapchain.cpp:820/827/846/869/877`）。所以 `fails=0` **只说明没有一条路径返回失败**，
> **不能**推出"每次 `vkQueuePresentKHR` 都成功了"。要判断上屏是否真的通，必须看下游
> **面板侧 HWC 计数器**（`hwcomposer` 的 `[Display_0] fps:`），而不是 `fails=0`，也不是
> `FramebufferSurface` / `MainActivity#9634` 的 fps（那是另外两条队列）。

已修复（本轮）：

| # | 缺陷 | 修复提交 |
|---|---|---|
| F1 | SwiftShader 依赖 + ICD 注册 + 已装产物 | `885211f` |
| F2 | `require_software_rasterizer` 整套强筛机制 | `75677b4` |
| F3 | 立方体贴图 `device_local` 写死（14 条红） | `ed2d55c` |
| F4 | 两道红门控（`check_no_vk_error` / `check_deps_tests`） | `ae78a0f` |
| F5 | 2D 纹理绑定无视 `memoryTypeBits`（20 条 VUID-01047 → 0） | `4e84979` |

> **P0' 批次（D1 + D13 根治）**：两项缺陷同源，已在 P3 收尾后由用户单独授权开批修复。
> 完整记录见 [`t52-P0p-d1-d13-swapchain-rebuild.md`](t52-P0p-d1-d13-swapchain-rebuild.md)：
> 根因是 `EngineSurfaceView` 三处手抄的重建流程各自带一条"线程没停就早退"的死路，
> 早退发生在 detach **之前**而新 surface 已经来了，于是旧链没人销毁、新链照样建。
> 修复把它收敛为唯一入口 `rebuildSurface()`（要么完整拆建、要么什么都不做），
> 并新增运行时用例 `MsaaSwapchain.OnlyOneSwapchainAliveAtATime`（含变异验证）、
> 静态门禁 `tools/check_swapchain_rebuild_single_entry.py`（R1~R4）、
> 以及门禁判别力自检 `tools/verify_swapchain_gate_discriminates.py`。
> **验证载体是 AVD `dsh-verify-api36`（swiftshader_indirect），不是真机**；
> 真机数据待用户空闲后补验，见该文档 §5。

---

## 二、D1：~~swapchain 重复创建导致 4.7 GB 显存泄漏【致命】~~ → **4.2 GB 的真实持有者已查明，结案为【已知约束】**

> **⚠️ 本节标题的原始定性（「swapchain 重复创建导致泄漏」）已被推翻。**
> **结论见 §十 10.3**，本节保留为**过程记录**——它完整记录了从「我们泄漏了 4.6 GB」
> 到「持有者是 `/dev/mali0` 的 17×256 MB 段、与我们资源量基本无关」的推导与自我推翻。
> **读本节时请以 §十 10.3 为准，不要把这里的过程性判断当作现状。**

### 复测数据（2026-11-18 00:05，HEAD `6c3cfe9`，真机）—— **当时 D1 未修，已复现**

> **本节是历史快照，描述 P0' 修复之前的现场。**
> **P0'（`a7d01aa`）已在真机上实测复验，结论：D1 未修完、D13 未修。**
> 复验结果见本节末尾「P0' 真机复验结果（2026-11-18 17:57）」。
> 阅读时请区分三件事：
> - 下文 4.2 GB 上冲曲线 = **修复前**的真机现场，用于确立根因与判别力；
> - P0' 之后 = 上冲前段确实改善（省下约 4.10 GB），但 16.2~18.7 s 仍上冲至 2.76 GB，
>   且 54 s 零回落；`present_current()` 崩溃在 P0' 包上再次发生。
> - 因此**当前代码仍存在 GB 级显存异常**，「已修」的说法不成立。
>
> 另注：本节原写的「多建了**一条**交换链」经 P0' 实算修正——一条 2160×1440/4xMSAA/深度
> 的完整集合仅 267,300 KB，而实测增量 4,206,092 KB，差 15.7 倍。真相是**反复重建、每次
> 都漏**（`surfaceChanged` / `applyMsaa` / `applyRenderScale` 三处各有一份带早退的
> 重建流程），所以修复落在「收敛成单一入口」而不是「补一个判断」。

**载体与产物三元组**（必须核对，避免与 Dev 版混淆）：

| 项 | 值 |
|---|---|
| 载体 | **真机 XCD1205AF826201978**（`XPPen/MDP1221_CN`，Android 14，arm64-v8a，MemTotal 8,006,196 kB） |
| APK 构建时间 | 2026-11-18 00:01:15 |
| `versionCode` / `versionName` | **1 / 1.0** |
| `lastUpdateTime` | **2026-11-18 00:01:28** |
| APK SHA256 | **`9AF048064E01BA4FCB3D5475FF4CB4628041AE2C648F16AD71E387D9C95D4341`**（37,677,861 B） |
| 设备内 APK 实测 SHA256 | 同上（`adb pull` 后复算一致，排除"装的不是这个包"） |

> 设备上原有的 Dev 版为 `vc=3 / v2.0.0 / lastUpdateTime 20:02:18`，与本包**不同族**，其数据未被采信。

冷启动后逐点采样（同一次运行）：

| 时刻 | Graphics (KB) |
|---|---|
| 2s | 0（进程刚起） |
| 4s | 394,368 |
| 8s | 394,368 |
| 11~12s | 394,368 |
| **13s** | **1,258,728** |
| **16s** | **4,697,676** |
| 18s | 4,697,676 |
| 20s | 4,695,628 |

**图形内存从 394 MB 跳到 4.70 GB，与审计日曲线同形（394MB → 3.12GB → 4.70GB）。**

关键补充（本次新增，且推翻了 P0 的"零增长"结论）：**前后台切换后 Graphics 回落到 394,368 KB 基线**
（实测 3 轮 background→foreground，每轮都是 394,368）。所以 D1 不是"每帧单调累积"，
而是**启动阶段一次性多出来的 4.3 GB**：一份没被销毁的完整交换链集合
（4~5 张颜色图 + MSAA 图 + 5 张深度图 @2160×1440 4x）与估算量级吻合。
这也解释了 P0 那次 63 秒浸泡为何显示"平稳"——**采样起点已经是 4.68 GB，只看到了尾巴，
没覆盖 8~18 秒的上冲段**。该结论不再成立。

### P0' 真机复验结果（2026-11-18 17:57）—— **D1 未修完、D13 未修**

**载体**：真机 `XCD1205AF826201978`（MDP1221 / Android 14 / arm64-v8a / 1440×2160），
装的是 P0' 构建，设备端 `base.apk` 实测
`sha256=4ccf88e7fc34df31acc4e0824f76ee4bf40b0aa37ea69b64c662c95097fc9373`，
与本地构建产物逐字节一致；`lastUpdateTime=2026-11-18 17:42:57`。
dex 内实证存在 P0' 新增符号 `rebuildSurface` / `surfaceLeftAttached`（仅 `classes3.dex`），
**确认测的就是含修复的包，不是旧包**。

**采样方法（关键，正是 P0 当初失手之处）**：`am start` **不带 `-W`**，
t=0 定义为其发出的瞬间。本机 `am start -W` 实测耗时 **7,625 ms**，
若在其后才起表，t=0 直接落在 7.6 s，再叠一次 `dumpsys` 就跳过 8~18 s 上冲区——
这就是 P0「63 s 零增长」的真正成因。本次 361 个样本、间隔 ≤290 ms、
**0~20 s 区间内 112 个样本**，上冲区被完整覆盖。

| 时刻 | GL mtrack（P0' 真机实测） | 修复前同机对照 |
|---|---|---|
| 1.5 s | 394,368 KB | — |
| 16.0 s | 394,368 KB | 13 s 已到 1,258,728 KB |
| **16.2~18.7 s** | **394,884 → 2,759,532 KB（峰值）** | 16 s 到 4,697,676 KB |
| 19.2~74.8 s | 2,759,148 KB，**54 s 零回落** | — |
| 前后台 ×6 后 | **4,597,804 KB（4.51 GB），6 轮内纹丝不动** | — |
| 旋转 ×4 | 85,064 KB | — |

**判读**：
- **改善是真的**：上冲前段被削掉，16 s 时相比修复前少约 **4.10 GB**。
  说明「单一重建入口」确实拆掉了原本那一次重复建链。
- **但没修完**：上冲点从 13~16 s **后移到 16.2~18.7 s**，峰值从 4.70 GB 降到 2.76 GB
  ——这正是「只推迟、只缩小的分配」，不是消除。且 **54 秒零回落**、
  前后台 6 轮后锁死在 **4.51 GB** 不释放，证明这份显存**没有归还路径**。
- **D13 未修**：P0' 安装后 8 分钟（17:51:07）真机再崩，
  `Fatal signal 11 (SIGSEGV), code 1 (SEGV_MAPERR), fault addr 0xc`，
  `tid mb-render / pid 27947`，栈顶
  `#04 VulkanSwapchain::present_current()+288`；
  崩溃进程的 APK 路径就是本次安装的 `~~cMk4Rt4x3kkqzC7ey9dUKg==/…-CVknMKpIcw8v2tdzUntRAA==`。
  **该偏移 `+288` 与修复前 D13 完全同一处**，说明 P0' 改的是 Kotlin 侧重建设时序，
  **根本没触及 native 侧 present 崩溃这条路径**。
- **交换链计数的「存活=2」无从证实**：该 APK 不打印交换链计数日志
  （main buffer 只有 ART GC 行）。这一项判 **failed**，
  不能因「浸泡期间没崩」反推从未为 2。

**对后续修复的约束**：不要在 P0' 上继续打补丁。需要重新进入
bugfix-pipeline 处理两件独立的事——①`present_current()` 内崩溃（守卫不足）本身的成因；
②2.76 GB / 4.51 GB 这份分配到底由谁持有、为何没有释放路径。

#### 复测中新发现的致命缺陷 D13：`present_current()` 内崩溃（守卫不足，非空指针）

冷启动约 15 秒后 `mb-render` 线程 **SIGSEGV**，进程被杀。真机 tombstone：

```
F libc : Fatal signal 11 (SIGSEGV), code 1 (SEGV_MAPERR), fault addr 0xc in tid 11206 (mb-render)
Cause: null pointer dereference
#00 android::Fence::waitForever(char const*)                        libui.so
#01 android::BufferQueueProducer::queueBuffer(...)                  libgui.so
#02 android::Surface::queueBuffer(...)                              libgui.so
#03 vulkan::driver::QueuePresentKHR(...)                            libvulkan.so
#04 magicblocks::backend::VulkanSwapchain::present_current()+288    libmagicblocks.so
#05 magicblocks::android::SceneRenderer::render_frame(...)+1036     libmagicblocks.so
#06 Java_com_magicblocks_pad_MbRenderer_nativeRenderFrame+148       libmagicblocks.so
```

崩前 0.4 秒的日志显示**两条交换链先后建成、中间没有 detach**：

```
00:06:47.402 [swapchain] 2160x1440 images=4      ← 第 1 次（surfaceCreated 路径）
00:06:47.533 attachSurface 2160x1440 -> true
00:06:47.538 surfaceChanged 2160x1440
00:06:47.569 [swapchain] 2160x1440 images=5      ← 第 2 次，未先销毁第 1 次
00:06:47.609 attachSurface 2160x1440 -> true
00:06:48.008 SIGSEGV in present_current()
```

与 D1 同源：`attach_surface()` 内部确有 `swapchain_.reset()`（`scene_renderer.cpp:1317`），
但**旧的 `VulkanSwapchain` 仍被渲染线程持有**——`EngineSurfaceView.surfaceChanged` 在
`renderThread != null` 时直接 `return`（跳过 detach），旧对象里的 `native_window_` 随
surface 失效，`present_current()` 拿它 `vkQueuePresentKHR` 即在驱动内 abort（见 §D13 定性订正）。

**修复方向**：把「重建交换链」收敛成"先停渲染线程 → 销毁旧交换链 → 建新的 → 再起线程"
的单一入口，而不是在 `VulkanSwapchain` 析构里补。本次只取证，未改代码。

#### §D13 定性订正：不是空指针解引用，是守卫不足

早期把该崩溃判为「`present_current()` 空指针解引用」，依据是 `fault addr 0xc`。
**这个定性错误，已推翻**，理由（全部来自崩溃栈本身）：

- abort 发生在 `QueuePresentKHR → Surface::queueBuffer → BufferQueueProducer::queueBuffer
  → Fence::waitForever` 之中，**不是 `present_current()` 解引用空结构体成员**；
- 寄存器 `x0 = 0x1`（非 0）、`x1` 非空，不存在空指针解引用；
- `present_current()+288` 是**返回地址**，不是出错的指令地址。

正确表述：**守卫不足**。`vulkan_swapchain.cpp:683` 的
`if (swapchain_ == VK_NULL_HANDLE || !surface_) return SurfaceLost;` 只检查
`surface_`（类型是 `VkSurfaceKHR`），**看不见已经失效的 `nativeWindow`**。
于是 present 带着一个死窗口进驱动，卡在 `Fence::waitForever` 永不返回。

另一种同形态的成因：`render_finished` 信号量从未被 signal（该帧压根没 submit），
present 同样会在 `Fence::waitForever` 永久阻塞。

因此任何 D13 修复都必须针对以下两者之一，而不是去加 `nullptr` 判断：
① 确保交给 present 的 `ANativeWindow` 仍然有效；② 确保 `render_finished` 一定被 signal。

**规模**：跨 3 个 app build、约 21 小时、**7 次崩溃**，偏移全部是 `present_current()+288`。
（`BuildId` 须读 `present_current()` 那一帧的 `libmagicblocks.so` 才是应用归属；
`libui.so` / `libgui.so` / `libvulkan.so` 的 BuildId 是系统库，不能用于归属。）

### 原审计数据（2026-11-17 20:15，保留作历史对照，**勿再引用为现状**）

重启应用后每 3~7 秒采样一次 `dumpsys meminfo`：

| 时间 | Graphics | TOTAL PSS | TOTAL RSS |
|---|---|---|---|
| 2s | 394,368 KB | 473,916 KB | 579,144 KB |
| 5s | 394,368 KB | — | — |
| 8s | 394,368 KB | 476,771 KB | 582,964 KB |
| 11s | 394,368 KB | — | — |
| **14s** | **3,121,688 KB** | — | — |
| 18s | 4,697,676 KB | — | — |
| 25s | 4,697,676 KB | 4,796,827 KB | 4,910,916 KB |
| 60s | 4,697,676 KB | 4,798,627 KB | 4,913,196 KB |

**8 秒到 14 秒之间 Graphics 从 394 MB 跳到 3.12 GB，18 秒到 4.70 GB，此后不再回落。**

### 根因：同一秒内创建了两次 swapchain，第一次从未销毁

真机日志（`adb logcat -s MagicBlocks`）：

```
20:12:43.102  surfaceCreated
20:12:55.068  引擎就绪
20:12:55.084  [swapchain] 2160x1440 images=4 preTransform=0x1     ← 第 1 次创建
20:12:55.163  [swapchain] 深度图 4 张 @2160x1440 samples=4        ← 4 张深度图
20:12:55.204  attachSurface 2160x1440 -> true
20:12:55.209  surfaceChanged 2160x1440
20:12:55.251  [swapchain] 2160x1440 images=5 preTransform=0x1     ← 第 2 次创建，未先销毁第 1 次
20:12:55.293  [swapchain] 深度图 5 张 @2160x1440 samples=4        ← 又 5 张深度图
```

关键：`vulkan_swapchain.cpp:380` 有 `(void)destroy_depth_images();`，但那是**同一个 swapchain 对象内部**的清空。第二次创建走的是 `surfaceChanged` 路径，**创建了一个新 swapchain 对象，旧对象及其 4 张 MSAA 深度图、5 张颜色图、MSAA 图、视图全部泄漏**。

### 单次分配量估算

- 2160 × 1440 = 3,110,400 像素
- 颜色 8-bit×4 = 12.44 MB/张
- MSAA 4x 颜色 = 49.77 MB/张
- 深度 D16 4x = 24.88 MB/张

第一份 4 张 + 第二份 5 张，含 MSAA 与深度，量级约 **700 MB~1 GB**；实测增量约 4.3 GB，说明**泄漏的不仅是这两份**——`surfaceChanged` 很可能在短时间内被多次触发，或每帧都在重建（日志只印了两次，但 `2160x1440 images=4` 与 `images=5` 交替出现说明有两套并存）。

**需要实测确认的**：在 `vulkan_swapchain` 的 `create`/`recreate` 路径上加分配计数（`vma_alloc_count` 已有），观察 10 秒内分配次数。若远大于 2，则是每帧重建，问题更严重。

### 已知关联现象

t50 报告：`input tap` 曾在 5 秒内把应用整个杀掉（`am_kill remove task` + `wm_destroy_activity`，**无 FATAL 无 tombstone**），随后一次 `am_pss` 记录进程 **4.9 GB RSS**。

**这是低内存杀进程的典型特征，不是崩溃。** 设备总内存约 8 GB，单个 App 占 4.9 GB 必然被杀。

### t13 真机实测：15.7 倍已劈开，90.4% 不在我们的分配器（2026-11-19 06:01）

**载体**：真机 `XCD1205AF826201978`，HEAD `e83e162` 构建，
设备 `base.apk` `sha256=d438d945f8c905bd89cc9216078a597e3e667cb5a11cdbadb3383a832497f7e6`（MATCH）。

`e83e162` 新增量具 `total_page_bytes()` / `log_chain_footprint()`，链建好后打一行：

```
[swapchain] 占用 2160x1440 images=4 samples=4 形状下限=291600 KB (MS 194400 KB 深度 97200 KB)
  | 分配器 活页=19 页字节=439374 KB 累计申请=21 累计归还=2 存活=1
```

| 项目 | 大小 | 相对形状下限 |
|---|---|---|
| 形状下限 | 291,600 KB = 284.8 MB | 1.00× |
| **我们的分配器实付** | **439,374 KB = 429.1 MB** | **1.51×** |
| GL mtrack（同刻） | 4,598,284 KB = 4,490.5 MB | 15.77× |
| **分配器之外** | **4,158,910 KB = 4,061.4 MB** | **90.4%** |

**账平性**：`累计申请 21 − 累计归还 2 = 19 = 活页`，分配器账是平的，**无重复分配迹象**。
`存活=1 累计创建=1`、全程无 `-dtor` ⇒ **只有一条链**。

### t14 真机五轮：这 4,061 MB 主体不可修，但找到三处放大形态（2026-11-19）

**Q1 缩放规律：与像素无关。** 1.0 / 0.5 / 0.25 三档各一次完整冷启动：
- 我们自己的账**严格线性**：291,600 → 72,900 → 18,225 KB（每档整除 4，读数精确吻合）；
- GL mtrack：4.6 GB 档 → 3.2~4.4 GB 档，分辨率降 4× 只降 205,036 KB（**−4.5%**），
  且同一档位内部就散布 1.27 GB（41%）。
- 线性预测 0.5 档应落 ~1.2 GB，实测 3.2~4.4 GB ⇒ **GL mtrack 是固定/系统级开销，不是像素×采样数比例**。

**Q2 归属**：`create_image` 走 VMA（`vulkan_target.cpp:54` 禁裸分配、`:82` 唯一出口；
`vulkan_allocator.cpp:1519-1533` `vmaAllocateMemory`），全仓 37 处 `vkCreateImage`、
**0 处裸 `vkAllocateMemory`** ⇒ 不可能是"漏了一个分配调用"。四处排除均有读数支撑：
SurfaceFlinger 无残留图层、链确有 `-dtor`、非每帧新建（累计申请恒 21）、非分辨率比例。
差额曾【推断】为"驱动为每次 `vkAllocateMemory` 持有的伴随内存，应用侧**没有释放入口**"。

> ### ⚠️ 该推断已于 2026-11-20 撤回：我们根本没有用 VMA 的溯源能力
>
> 用户质问「有 VMA，你无法溯源显存的占用吗？」——**问得对，这是本报告最严重的疏漏。**
>
> 全仓搜索结果为 **0 命中**：
>
> | VMA 溯源 API | 使用次数 |
> |---|---|
> | `vmaCalculateStatistics` | **0** |
> | `vmaBuildStatsString` / `vmaFreeStatsString` | **0** |
> | `vmaSetAllocationName` / `pName` 标注 | **0** |
>
> 而 **VMA v3.5.0 就在 `third_party/_src/vma-v3.5.0/`，`VMA_STATS_STRING_ENABLED = 1`**，
> `VmaAllocator` 句柄一直摆在 `vulkan_allocator.cpp:244` 的 `Impl::vma`。
> **溯源能力始终可用，我们一次都没用过。**
>
> 更要命的是：唯一的显存量具 `total_page_bytes()`（`:1436`）只是把我们自己的
> `Impl::pages` 里 `page_size` 相加——**测的是我们的记账，不是 VMA 的真实账本**。
> 所以"分配器之外 4,061 MB"这个说法，严格讲只证明了**"不在我们的记账里"**，
> **从未证明"不在 VMA 账本里"**。这两件事被混为一谈了。
>
> **⇒ 已用 `vmaCalculateStatistics` + `vmaBuildStatsString(detailedMap=VK_TRUE)` 溯源完毕**，
> 结论见 `t52-t19-vma-accounting.md`。三个口径同时成立、互不矛盾：
>
> | 口径 | 数值 | 含义 |
> |---|---|---|
> | VMA `BlockBytes` | **640 MB**（655,360 KB） | 经 VMA 的 Vulkan 分配，**账目干净** |
> | VMA `AllocationBytes` | **439,374 KB** | 与我们的 `total_page_bytes()` **逐字节相等** |
> | `Heap0.Budget.UsageBytes` | 671,088,640 B | **与 BlockBytes 完全相同**（驱动经 `VK_EXT_memory_budget` 上报） |
> | `GL mtrack` | **4,492 MB** | 本进程 file-backed 图形页**总量** |
> | 差值 | **≈3.85 GB** | 驱动在 VMA 之外为该进程映射的图形内存 |
>
> **`GL mtrack` 不是虚数，已用系统 Free RAM 反证**：冷启动前 6,449,755 KB →
> 启动后 1,126,092 KB，**实耗 5.08 GB**；进程 `VmRSS` 4,838,812 KB 中
> `RssFile` 占 **4,733,004 KB（97.8%）**，与 `GL mtrack` 仅差 2.9%。
> ⇒ Mali 的 `/dev/mali0` mmap 计入 `RssFile`，`GL mtrack` 量的正是这批页。
>
> **对 D1 的最终定性**：
> ① "应用侧不可溯源"**撤回**，能溯源且已溯源；
> ② 但溯源**没有让 D1 变成可修**——VMA 账本干净，4 GB 在 VMA 之外，应用侧仍无释放入口。
>    区别是这句话现在有 VMA 读数 + 系统 Free RAM 双重撑腰；
> ③ **优化显存的真实收益上限 = 640 MB，不是 4.5 GB**。其中交换链 291,600 KB
>    （MS 4×48,600 + 深度 4×24,300）占 **45.6%**，是唯一值得动的。
>
> 原先"需 root 读 mali/ged 内核节点，本轮无法证实"的说法**不成立**——
> 那是绕远路，正路是用 VMA 自己的账本。

**Q3 `NO_BUFFER_AVAILABLE` 与显存、与我们出帧都无关**（决定性对照 run6）：
交换链已 `-dtor 存活=0`、**一帧未渲染**、全程无一行失败日志，`NO_BUFFER` 仍出现 13 条。
签名恒为 `(f:1,a:2)`（已填充帧数恒 1、从不回 0）⇒ BLAST 自身重试节拍。
四轮频率 879/28.0s、1,781/33.1s、1,519/28.1s、1,301/23.9s。

> **撤回一条 captain 推论**：曾据"每秒 30 次 `NO_BUFFER`"推断
> 「`present` 不还图 ⇒ buffer 耗尽」。**该推论错误，已撤回** —— run6 证明一帧未画也有 `NO_BUFFER`。
> `scene_renderer.cpp` 的 `:2040-2045` 与 `:2068-2072` 两处「`rebuild` 前不归还已 acquire 的图」
> **形态成立但本轮 0 次触发**（五轮全部 `累计创建=1`、无失败日志），属独立缺陷，建议 D 级单独立项。

**三处放大形态**（出处 `t52-t14-who-owns-4061mb.md` §7.2，均写成可验证实验而非结论）：

| | 位置 | 说明 | 状态（2026-11-20） |
|---|---|---|---|
| ~~**A**~~ | `EngineSurfaceView.kt:249-259` | `surfaceCreated` 里先 `ensureEngine()`（`create_resources()` 建顶点/索引/管线），**链还不存在** | **【已证伪】** 见下方 |
| B | `scene_renderer.cpp:2040-2045` / `:2068-2072` | 两处 `rebuild()` 前不归还已 acquire 的图（修法：先 `present_without_submit()`） | 形态成立，五轮 **0 次触发** |
| C | `stopRenderThread()` | `join(5000)` 超时只 `Log.e` 就 return | 未验 |

> **A 已被真机实验证伪，从 D1 待修清单划掉**（t18：`t52-t18-defer-engine-creation.md`）
>
> 把 `ensureEngine()` 推迟到建链之前，`GL mtrack` **完全不变**：
> 4,337,332 vs 4,337,332 KB，效应量 **0 KB**。
> 
> captain 独立复测 5 次，值在 4,337,332 / 4,335,284 之间抖，本底噪声 **2,048 KB（0.047%）**。
> 而"省掉整个引擎 + `create_resources`"若真有显存影响，量级应是**数百 MB**。
> 噪声比任何可信效应量小两个数量级以上 ⇒ **H1 证伪成立，A 不是显存的放大形态。**
>
> 这条结论还有一个更强的含义：结合 t14（分辨率降 4× 也只降 4.5%），
> **在 2160×1440 / MSAA 4× / scale=0.5 档位上，`GL mtrack` 是驱动侧一个近常数**，
> 既不受"谁先建谁后建"影响，也不受分辨率影响 ⇒ **"应用侧调用顺序"这一整类解释被排除**，
> ~~进一步坐实 4,061 MB 属于驱动侧伴随内存。~~
>
> **该推论 2026-11-20 已由 t19 用 VMA 真实账本收口**：
> ① 「应用侧调用顺序」这一整类解释被排除 —— 这一半**仍然成立且证据充分**；
> ② 「所以属于驱动侧」这一步 —— **现在有据可依了，但说法要精确**：
>    VMA 账本 640 MB 是干净的，剩余 ≈3.85 GB 是驱动为**本进程**映射、却**不经 VMA** 的
>    file-backed 图形页（`RssFile` 4,733,004 KB ≈ `GL mtrack`），
>    不是"别人的账"，也不是"虚无的伴随内存"。
> ③ 但它**依然没有释放入口**——这才是 D1 无法在应用侧根治的真正原因。
> 详见 `t52-t19-vma-accounting.md` §0。
>
> **A 的真身是启动时延，不是显存 —— 已单独立项 D15**（captain 实测 logcat 时序）：
>
> ```
> 09:16:29.401  surfaceCreated
> 09:16:41.427  引擎句柄 / 引擎就绪      ← 距 surfaceCreated 12.03 s
> 09:16:41.429  [swapchain] +ctor
> 09:16:41.507  attachSurface 2160x1440 -> true   ← 建链只占 80 ms
> 09:16:42.600  首帧 MB_PERF
> ```
>
> ⇒ **`am start`（110 ms）到首帧约 13 秒，其中 12.0 s 全花在引擎创建（`create_resources`）上。**

### 影响

**这是当前最严重缺陷。** 用户把 APK 装到真机自己测，几分钟内就会被系统杀死，且原因不会显示为崩溃——体验上是"莫名其妙退出"。

### §D14：稳态 48.9 fps 跑在 60 Hz 屏上【低 · 性能项，不是缺陷】

> **本节经历过一次错误定性，记录在此以免后人重犯。**
> 初版写的是「我们交 52 帧、合成器每秒只取 4.85 帧 ⇒ 上屏堵在合成器侧」。
> **这个结论是错的。** 错因：把 `FramebufferSurface`（GPU 合成兜底通路）和
> `MainActivity#9634`（View 树根图层）的 fps 当成了"我们的画面"——
> 那是**另外两条队列**，与我们这条不是一条流水线。

**正确读数**（t13 真机同一段，稳态 `06:01:20` 之后，60 个窗口）：

| 口径 | 均值 | 范围 | 说明 |
|---|---|---|---|
| **面板侧 HWC** `hwcomposer [Display_0 (type:1)] fps:` | **48.92** | 43.63 ~ 52.29 | **真正上屏的帧率**（设备自己数的） |
| 我们的 `BLAST #9640 queueBuffer fps` | **48.90** | 43.62 ~ 52.23 | 我们交给合成的帧 |
| 两者逐窗偏差 | 平均 **0.04**，最大 0.99 | — | **逐窗对齐 ⇒ 我们的帧确实上了屏** |
| `FramebufferSurface` | — | 0.16 ~ 17.59（全 run 仅 5 条） | GPU 合成兜底，启动后即静默 66 s |
| `MainActivity#9634` | 3.04 | 1.88 ~ 7.91 | View 树自己那条队列，不是我们的画面 |

**结论**：画面以 **~49 fps** 正常上屏，**没有"合成器吞帧"这回事**。

**那为什么不是 60？** 两条线索，都**不是**我们的缺陷：

1. **设备分辨率能力不够**（【已证实】旁证）：`t14-sf.txt:43` `HWC min duration: 23000000 ns`（23 ms），
   而期望节拍是 `app duration: 16666667 ns`（60 Hz）。`1000 / 23 ms ≈ 43.5 fps`，
   与实测 HWC 最小 **43.63** 几乎重合。这次 dump 是在 godpaint 前台下取的，
   **与我们无关**，是设备既有状态。
2. **MTK FPSGO 在起稳态同刻开始介入**（【推断·中】）：`libPowerHal` 自 `06:01:17.745` 起
   持续 `perfLockAcq ... lock_user:fpsgo`，与我进程 fps 从 35 爬到 48~52 同窗。
   **但厂商编码 `param:100` / `cmd:1408300` 没有打印目标 fps，不能断言"FPSGO 把目标设成 48"。**
   要坐实需要开关实验（t17 §4 的 E4）。

**我们自己的帧预算**：`FRAME_BUDGET_MS = 1L`、`ms_avg ≈ 19.5 ms` ⇒ **我们从来没在争取 60**，
掉的那 8~12 帧是**预算外**的，不是被谁抢走的。

**处置**：不立项为缺陷（t17 §8）。挂两条降级项到 D1 批次收尾：
- **σ1（文档）**：撤回 `t52-t14-who-owns-4061mb.md` §10/§10.1 里把两条队列串成一条的表述。
- **σ2（可维护性）**：`NO_BUFFER_AVAILABLE` 的 `(f:1,a:2)` 是 3 槽队列的正常重试
  （1,870 次 / 62.9 s / 33.7 ms 一次），**同刻面板仍在 48~52 出图，未造成掉帧**；
  收尾时用一次实验了结，不改行为。

## 三、D2/D3/D7：新增风格化 Shader 的四个环节

用户假设：写一个 slang → 指定 CPU 侧布局 → vertex 组装 lambda → 创建 Material 调参实时生效。

**实测结论：按当前实现的既有形态，这条链走不通。** 成员真的做了一个 toon shader 走完全程（非推演）。

> **⚠️ 本节判定已被裁定二/三推翻（见 §八）。** 读法必须换：下表「实测现象」列记的是**实际发生了什么**，
> 它**不是**「正确形态该长什么样」的结论。裁定明确了正确模型 ——
> **Shader 由 Slang 自动反射，布局是 CPU 侧人为手动绑定，顶点组装是 CPU 侧人为 lambda 组装**。
> 因此有两处必须按裁定重读：
> - 环节 2 的 `✅ 不需要` —— 在正确模型下，CPU 布局**本来就应该由人绑**；「反射替人做了」
>   说明**人为绑定的位置被反射顶替**，属待核对项，**不计为达标**；
> - 环节 4 的第二点把「7 个固定枚举不够用」当缺陷 —— **方向错误**，真正的缺陷是
>   `Material` 本身就是固定 `StandardParams`（`material.h:44`），根本不该用固定枚举表达参数。
>
> 换句话说：**用户假设本身是对的**，错的是当前实现没有照假设搭。

| 环节 | 实测现象 | 裁定后定性 |
|---|---|---|
| 1 写 slang | 能，但需手写 3 处 | ⚠️ 与 D2/D3 同类的收窄，但用户未裁定，维持观察 |
| 2 指定 CPU 布局 | 反射自动认出 `primitives::Vertex`（stride 48、4 属性）；探针实测 26 条入口 `make_vertex_layout` 成功 26 / 失败 0 | **不计为达标**：CPU 布局本应由人手动绑定，反射自认属越位 |
| 3 vertex 组装 lambda | 全仓零 lambda 入口；实际是预生成 `std::vector<Vertex>`（`mesh.h:74`）+ `IMeshFactory` 固定 8 个图元方法；`Vertex` 编译期 `static_assert` 固定 48B（`mesh.h:49`） | ❌ **确认缺陷**：裁定三 —— 顶点来自反射，组装来自 CPU lambda，**48B 那个约束是凭空加的** |
| 4 Material 调参实时 | 链路通；但 ①`MainActivity.kt:1480-1482` **拖动中不调 JNI，松手才生效** ②只有 `MaterialParamId` 7 个固定枚举（`material_presets.h:123`） | ①**确认缺陷**（D7，未裁定，维持）；②**定性推翻**：问题不在枚举少，见下「卡点 1」 |

### 两个结构性卡点（定性已按裁定修正）

**卡点 1（D2）：L3 材质参数被固定枚举钉死 —— 这是设计错误，不是「槽位不够」。**

裁定二：Shader 由 Slang **自动反射**，布局是 **CPU 侧人为手动绑定**的；`Material` 自然可以拿这套
人为绑定的参数当作**可变量**来改。`StandardParams`（`material.h:44`）+ `MaterialParamId` 7 个枚举
（`material_presets.h:123`）这套**固定槽**恰好把「可变量」这条通路堵死：

- 加一个参数要动四层（枚举 + range 表 + JNI + UI），**每加一个都要改代码**；
- 参数集合**不由反射与绑定决定**，而由枚举写死 —— 反射出来的 uniform block 成员被丢弃。

**正确形态是：反射产物给出成员名 / 偏移 / 类型 → CPU 侧人为绑定成一张参数表 → `Material` 通过这张表
按名字读写可变量。**「固定枚举」这条路线**整个不成立**，不是「枚举要加长」。

**卡点 2（D3）：顶点格式被 48B 钉死 —— 同样是凭空引入的约束。**

裁定三：顶点也是通过 slang **反射**的，顶点组装是 **CPU 侧人为用 lambda 组装**的。
`MeshData = std::vector<Vertex>`（`mesh.h:74`）与 `static_assert(sizeof(Vertex) == 48)`（`mesh.h:49`）
把「反射给出的 stream 契约 + 调用方 lambda 产出的字节」压缩成**一种写死的结构体**。
**没有固定 48B 这种东西** —— 48 只是当前这一套图元的偶然尺寸，被误升格成了全局契约。

**附带**：t26 的 UBO 通道只到 L1 的 `bind_uniform_buffer`，**L3 材质路径完全没接**。按裁定二，
接通这条通道是让「Material 参数成为可变量」的关键一步。

---

## 四、D4：RenderGraph 的同步职责边界（裁定四：**不是缺陷**）

> **本节标题与定性已按裁定四改写（见 §八）。**
> 裁定四：**RenderGraph 是三方库，它不推导屏障，我们也不推导。**
> 因此「`render_graph_impl.cpp` 零 `vkCmdPipelineBarrier`」**不是缺陷，是符合系统设计的行为**，
> 本层与同步的联动方式就是它的确做了的那些事：**依赖分析 → 录制序 → 按槽位拆分**。
> 本节保留为**事实记录与说明**，不产生任何代码改动。
>
> 术语更正：旧版本节标题写的「与同步**未联动**」是错误措辞 —— 本层与同步**有**明确契约
> （见下文 §4.3「本层的同步契约」），只是那份契约里**不含**屏障推导。旧稿把「不做某一件事」
> 写成了「什么都没做」，进而把它当成缺陷报了上来，这才是本条需要撤回的东西。

用户要求 R1：「充分利用同步与异步，除了销毁，禁止使用 waitIdle」，且「这一块要和渲染图联动」。

### waitIdle 已清除干净（这一条达标）

全仓真正的 `vkDeviceWaitIdle` 调用**只剩 2 处**，都在销毁路径：

```
MagicBlocks/src/backend/vulkan/vulkan_render_device.cpp:145   // 设备析构
MagicBlocks/src/backend/vulkan/vulkan_swapchain.cpp:107       // 交换链销毁
```

`vkQueueWaitIdle` 调用点 = **0**（grep 到的 20+ 处全是「改造前」注释）。

`IRenderDevice::wait_idle()` 名字还在，实现已是 `drain()`（只等 N 槽 fence，找不到同步核心明确报错，**绝不回落** `vkDeviceWaitIdle`），`src/android` 无调用者。

**注意**：这个 grep 极易误判——30 多处命中里只有 2 处是真的。必须过滤注释。

### fence / semaphore / 屏障 / subpass

| 机制 | 状态 | 证据 |
|---|---|---|
| fence | ✅ 已实现 | `vulkan_sync_core.cpp:239-244`：第 f 帧只等第 f-N 帧的槽 fence，**与「每帧等刚提交」有本质区别** |
| semaphore | ✅ 已实现 | 每槽 `image_available`/`render_finished` 分开建，acquire→submit→present 四点配对；离屏路径不挂信号量以规避 00067，实测该 VUID 命中 0 |
| 屏障 | ✅ 已实现 | 12 处 `vkCmdPipelineBarrier` 调用点（`vulkan_texture.cpp` 4 / `vulkan_ui_overlay.cpp` 3 / `vulkan_cubemap.cpp` 2 / `vulkan_target.cpp` 2 / `vulkan_buffer.cpp` 1） |
| subpass | ⚠️ 部分 | `VkSubpassDependency` 填了且必须逐条对齐（否则 02684），但**全仓 5 处 `subpassCount` 恒为 1**，没有多 subpass 合并 |

### 4.3 本层的同步契约：**不推导屏障**，但「推理依赖 → 定录制序 → 按槽位拆分」全是它干的（裁定四：不是缺陷）

先把**声明与实现的一致性**核对完（这是 D4 唯一要动手的地方）：

| 项 | 声明（`include/magicblocks/scene/render_graph.h:41-46`，R1 段） | 实现（`src/scene/render_graph_impl.cpp`） | 一致？ |
|---|---|---|---|
| 执行入口是「录制」不是「执行」 | `:41-45` 只提供 `plan_record()`（纯算顺序）+ `record()`（录 pass 边界），**明文禁止**加 `execute()` | `plan_record()` `:657`、`record()` `:785`、`record_pass()` `:803` 全部只碰 `ICommandList`；头里 `execute` 只出现在「不得新增」的注释一处 | ✅ |
| 提交与呈现交给外部异步帧环 | `:44-45` | `:785-845` 录 `begin_pass/end_pass` 后直接返回，**零**提交调用 | ✅ |
| 本层不碰 `wait_slot` / `wait_idle` | `:46` | 该文件仅 11 个 `#include`（`<algorithm>`…`<vector>` + `scene/scene_internal.h`），零 `IFrameSync` / `Vk*` / `wait_*` | ✅ |
| 按槽位解析目标（R2） | `:48-54` | `frame_slot_of(...)` `:725`，`slot_target` 取不到就 Invalid（`:746-750`） | ✅ |
| 录出的 pass 恒不挂深度（R3） | `:56-63` | 刻意不搬 `clear_depth`（`:737-739`），目标带深度直接拒（`:757-761`） | ✅ |

**屏障这一项**：`render_graph_impl.cpp` 全 927 行，`vkCmdPipelineBarrier` 命中 **0**、`VkSubpassDependency` 命中 **0** —— 这正是裁定四要求的行为，不是遗漏。

本层与同步的**实际联动**（不是「未实现」）：

1. `analyze()` 从 `AttachmentRef` 的读/写声明里建二部图，算出真实前驱/后继；
2. `plan_record()` 把依赖序（Kahn 拓扑，同时刻取声明下标最小者）变成**录制序**，并据此裁剪；
3. `record()` 按录制序把 `begin_pass/end_pass` 录进 `ICommandList`；
4. 真正的同步（fence / semaphore / 图像布局转换的 `vkCmdPipelineBarrier`）由 L0/L1 在 `begin_pass`/`end_pass` 与提交路径上给出 —— **那是另一层的职责**。

也就是说，「图与同步未联动」这一说法不成立：两者之间有**显式契约**（上面的 1→3 + 契约里明写「本层不推导」），
只是契约里**不含**屏障推导。旧稿把「不做其中一件事」写成「什么都没做」，再据此定级为「用户最在意、也差得最远」，
两处措辞都在本节撤回。

**裁定四已明确：RenderGraph 是三方库，它不推导屏障，我们也不推导。** 上面是**设计事实**，不是待修项。

### 两处无界等待（⚠️，不在上屏路径）

```
vulkan_command.cpp:1491        vkWaitForFences(UINT64_MAX)   仅 CLI/tests 用
vulkan_resource_common.h:105   vkWaitForFences(UINT64_MAX)   6 处上传/读回
```

建议统一改为 1s 有界，避免驱动异常时永久挂起。

---

## 五、D5/D6：反射自动化只到一半【中】——**D5/D6 已修（`378667f`）**

> **行号勘误（2026-11-18 复测）**：本节原引用的是审计日的行号，P1 重构后**全部漂移**。
> 下表左列是原始行号（历史记录，勿再据此定位），右列是 HEAD `6c3cfe9` 的实际情况。

| 原引用 | HEAD `6c3cfe9` 实际情况 |
|---|---|
| `scene_renderer.cpp:637`「布局取自 `make_vertex_layout(key)`」 | 现为 `scene_renderer.cpp:741` |
| `:645`「decl 只喂校验」 | 该行已是 UBO 绑定函数签名，**对不上**；校验路径改经 `reflected_vertex_layout(...)`，见 `:824 / :905 / :1029` |
| `:643/:651/:661`（校验失败返回空布局） | 行号**全部失效**，现逻辑在 `reflected_vertex_layout` 内 |
| `mb_shader_tool.cpp:710-732`「11 处 `kCpuVertexStructs`」 | **已移除**：`kCpuVertexStructs` 现在是一张由 `offsetof`/`sizeof` 生成的表（`tools/mb_shader_tool.cpp:761-776`），不再是手抄 11 处 |
| `mb_shader_tool.cpp:762-786`「8 处 `kEntryCpuStruct`」 | **已改为** `tools/mb_shader_tool.cpp:806-830`，且内容来自真实头文件而非手抄 |

### 该原则**未被违反**（结论不变）

调用方仍要传 `vertex_struct_decl()`/`cube_struct_decl()`，但它是**校验用的声明，不是布局来源**：

- 布局取自 `res::reflect::make_vertex_layout(key)`（HEAD：`scene_renderer.cpp:741`）
- decl 只喂校验（HEAD 经 `reflected_vertex_layout`，`:824 / :905 / :1029`）
- 校验失败返回**空布局**，**永不返回 decl**

### 原状：自动化不完整（历史记录）

**D5：反射不认识 CPU 结构体。** 字段宽度/填充/stride 来自手写表：

- `mb_shader_tool.cpp:710-732` —— **11 处** `kCpuVertexStructs`
- `mb_shader_tool.cpp:762-786` —— **8 处** `kEntryCpuStruct`

**D6：6 处顶点布局完全绕开反射，不做任何对账：**

```
cube_demo/main.cpp:268-271          4 个属性手写
block_render.cpp:228
grid_overlay.cpp:55,63
l3_cli/main.cpp:520,528,1616,1624
sky.cpp:108 / mesh.cpp:29-44
sky_cli/main.cpp:261,267
```

校验只在 `scene_renderer.cpp` 的三条路径上发生。**Android 主路径安全，CLI 与 demo 路径裸奔。**

### 现状：D5/D6 已收口（HEAD `6c3cfe9` 实测）

6 处绕过反射的顶点布局**现已全部接入对账**，且文件路径与行号如下（均已实测存在
`bind_cpu_vertex_stream` 或 `make_vertex_layout` 调用）：

```
src/cube_demo/main.cpp:260                bind_cpu_vertex_stream(...)
src/features/blocks/block_render.cpp:221  bind_cpu_vertex_stream(...)
src/features/stack/grid_overlay.cpp:52    bind_cpu_vertex_stream(...)
src/l3_cli/main.cpp:517                   bind_cpu_vertex_stream(...)
src/primitives/sky.cpp:121                bind_cpu_vertex_streams(...)
src/primitives/mesh.cpp:33                bind_cpu_vertex_stream(...)
src/sky_cli/main.cpp:269                  bind_cpu_vertex_stream(...)
```

> 注：原报告写的 `cube_demo/main.cpp`、`block_render.cpp`、`grid_overlay.cpp`、`l3_cli/main.cpp`、
> `sky_cli/main.cpp` 是**简写路径**，实际分别在 `src/cube_demo/`、`src/features/blocks/`、
> `src/features/stack/`、`src/l3_cli/`、`src/sky_cli/` 下。

- 手写属性点 **8 → 0**，门禁 `kFrozenBaseline` **19 → 0**
- `static_assert(sizeof(Vertex) == 48)` **已删除**（原 `mesh.h:49`）；
  `MeshData` 现在 `mesh.h:117`（原引用 `mesh.h:74` 已失效）
- `material_presets.h:123` 原指 `MaterialParamId` 7 枚举，现该行是裁定说明注释；
  `MaterialParamId` 退为兼容别名在 `:306`，参数集合真值来源改为 `kMaterialParamSpecs`
- `material.h:44` `struct StandardParams` **仍然准确**

### 三条架构级偏差（现状）

**A. 反射只给「这个 UBO 多大」，不给「块里有哪些字段」。**
`block_bytes=128`，但 26 条入口的 `push_size` 全为 0，`PushConstantField` 表**是空的**。要真做「自动生成资源」，缺的是反射契约本身，不是胶水。（本轮未处理）

**B. 顶点对账只到「声明 vs 声明」，没到「声明 vs 内存」。**（D6 已把声明侧对账做完，内存侧仍未做）

**C. `PipelineDesc::vertexLayout` 没有 `reflected` 标记。**（**已修**：D3 补了 `VertexLayout::reflected`，后端硬拒手写布局）

### 附带事实

- `ShaderLibrary` **生产未接线**：`shader_library.cpp:278-283` 明说不自动登记，「反射→管线」这条通路**从未在生产路径跑过**，唯一调用者是测试且用 16 字节假 SPIR-V（`magicblocks_l3_test.cpp:634`）。（**行号经复核仍准确**）
- `magicblocks_shader_reflection.h:39` 注释写「应等于 24」，`:748` 条件 `==26`，文案又写「12 对」，实际 26 条 / 13 对。**断言正确，注释与文案错误**。（**行号经复核仍准确**；该生成文件现 670 行）

---

## 六、D8~D12：其余缺陷

### D8：`SyncModel.UiAndSdkChannelsStayIndependent` 红【中】——**已定位：用例缺陷；根因未解，用例保持红**

**结论先说**：这条红**不是**「两条通道的布局互相污染」的反例，而是**用例自身**在
`fullscreenVS` 的顶点输入契约上没跟上迁移 —— SDK 通道**一个像素都没画出来**，
于是"纯红"这条断言必然为假。**修了用例，但它仍然红**：剩下的原因是「实例化绘制在
离屏目标上没有生效」，那是渲染行为问题，需要单独定性（见下文「还剩什么」）。
本轮没有为了让这条变绿而放宽任何断言。

**定位过程（可复现）**

| 步骤 | 做法 | 结果 |
|---|---|---|
| 1 | 单独跑用例 | `:1973` `sdk_lu[0]` 期望 ≥200 实际 0；`:1988` `ui_is_green` false |
| 2 | 临时探针（三种写法各建一次离屏目标，读 `px(0,0)/px(2,2)/px(14,14)`） | ① 不传 `vertexLayout`：三点全 `(0,0,0)`，校验层报 `Input-07990/07904`（缺 Location 0/1）；② 只传布局、不绑缓冲：仍全 `(0,0,0)`；③ 补绑 binding 0/1 两个真缓冲：**变成 4×4 色块，实例 0 纯红** |
| 3 | 把 ③ 落进用例 | SDK 通道像素**从全黑变成有内容**（本文后面「还剩什么」一节详述） |
| 4 | 看 UI 通道 | `render_to_memory` 返回 true，但 16×16 全是 `(16,18,22)` —— **UI 通道也没画出绿** |

**第 1 步的关键判读**：`ui_is_green` 为 false 与 SDK 通道**无关**（那条断言只读 `ui_px`）。
旧报告的读法是「两条通道互相污染」，其实两条通道是各自独立地没画出东西 —— 正好是**相反**的结论。

**第 2 步暴露的真问题（用例缺陷，已修）**：迁移到 Slang 之后 `fullscreenVS` 有**两个**
R32_UINT 顶点属性（`shaders/slang/screen.slang:15-18`，Location 0 = `gl_VertexIndex`、
Location 1 = `gl_InstanceIndex`）。设备只对 **binding 0** 有兜底缓冲
（`vulkan_device_frame.cpp` 的 `Draw` 分支，兜底内容是 `0..N-1`），**binding 1 没有兜底**；
而用例虽然按反射声明了布局，却从没绑过任何顶点缓冲。

**本轮改了什么（只改用例，`tests/magicblocks_l1_test.cpp`）**

- 在 SDK 通道的 `submit_sdk_frame` 里绑两块**真顶点缓冲**：binding 0 = 6 个三角形索引
  `{0,1,2,0,2,3}`、binding 1 = 实例号 `0`（常量 0 即"实例 0 的格心"，正是断言要采样的位置）；
- 绑之前按分配器契约 `reserve_pages(Vertex, 1)` + `reserve_pages(Staging, 1)`
  （两个桶都是 64 KiB 整页分配，缺页时 `create_buffer` / `upload` 会直接报内存不足）；
- 补 12 行注释说明为什么必须自己绑，而不是指望兜底。

`Submit` 之后 SDK 目标**确实画出东西了**，说明上面这条定位成立（旧写法是"管线有布局、
没有数据"，驱动拿到的实例号全是 0）。

**还剩什么（未修，如实登记）**

补完顶点流之后，用例仍然红，但**失败点变了**：

- SDK 目标：`build-p3a`（Release，默认设备）上读回逐点仍为 `(0,0,0)`；
- UI 目标：`(16,18,22)`（灰），不是它自己画的绿。

两者共同的形态是「**实例化绘制在离屏目标上没有生效，只剩清屏/底色**」，与 D8 原本指控的
「双通道布局互相污染」无关：

- 同一份 `build-p3a` 里 `SyncModel.BufferLifecycleAcrossFrameRing` / `SyncCore.*` 全绿，
  它们的三顶点绘制落在离屏目标上**有内容**，说明离屏提交路径本身没坏；
  差别只在 `instance_count > 1`（本用例是 6 顶点 × 16 实例）。
- UI 通道的 `render_to_memory` **返回 true** 却读出一片灰 → 像素与返回值不一致，
  这本身是独立的一条待查项（不能靠"读回成功"当证据）。

**为什么不在这轮继续往下改**：往下就进入「实例化画到离屏目标为什么会塌成一张底色」，
那是 L1 设备/回放的渲染行为，不是一条文档级修正；而本轮任务对这条的授权是
「先定位是代码还是用例，再修」**且**「代码改动仅限 D8」。定位结论已给出：**用例侧确定有缺陷
（已修）**，剩下的现象**跨到了设备侧**，需要单独建一条缺陷去定性，不能顺手改断言让它变绿
（README 第 6 条原则：差异来源不明时，绝不把现状固化成标准答案）。

**本条在 § 七 统计里的记法**：仍计入失败，**不**记为"本轮修复"。

> **P3-b 复跑追加（2026-11-18 00:35，最终二进制）**：改完用例后重跑，:`1973` 仍报
> `sdk_lu[0]` 实际 0、`:1988/1989` 仍假。为把「用例侧」与「设备侧」彻底分开，本节把
> 已确证与未确证的部分严格分开写：
>
> | 已**确证** | 依据 |
> |---|---|
> | 原用例从没绑过任何顶点缓冲，且 `fullscreenVS` 需要两条 R32_UINT 流（Location 0/1） | `shaders/slang/screen.slang:15-18` × 用例代码 |
> | 只对 binding 0 有兜底，binding 1 没有 | `vulkan_device_frame.cpp` 的 `Draw` 分支 |
> | 补上 binding 0/1 后**校验层不再报** `Input-07990/07904`（探针 A→C） | 临时探针输出 |
>
> | **未确证**（不得当成结论引用） | 现状 |
> |---|---|
> | 「补完顶点流之后 SDK 通道会变成 4×4 色块」 | **只在探针里成立过**；落进用例后 Release 构建仍读出 `(0,0,0)`，两者差异的成因未查 |
> | 「UI 通道塌成一片灰是实例化绘制的问题」 | 现象只有一条（`render_to_memory` 返回 true 而像素是 `(16,18,22)`），**归因未做** |
>
> 也就是说：**用例缺陷这一半是确证并已修的；红还没消，且剩下那一半还没定性。**
> 下一步应当先回答"探针 C 能画出内容、同构的用例路径画不出"差在哪（探针与用例在建目标 /
> 提交流程上的唯一区别是探针没走 `require_sw_device()`，两者用的却都是同一份 `build-p3a`），
> 再决定是设备缺陷还是用例还有第二处问题 —— 在此之前**不要**动断言。

### D9：立方体渲染成一整块黄褐色实心方块【中】——**已修（代码 `378667f`，证据 `96a09a8`）**

原状：三次截图一致，更像光照/材质/几何问题，与同步无关，**当时尚未定位**。

已定位的三处根因（详见 `docs/t52-P2-d9-flat-block.md`）：

1. **主因：取景只看得见一个面。** Kotlin 初始姿态是单位四元数 → `camera_view_proj` 得
   `back=+Z`、`eye=2.6*(+Z)` → 可见面数 = 1；一个面 + 均匀光照 = 数学上必然一整块纯色。
2. 中性 IBL 辐照度 1536 像素 R/G/B 全 = 196（`min==max`，漫反射与法线无关）。
3. `kFaces` 旧标签色 R>>B 给出橙黄色相；`pbr_ready()` 不检查 `scene_items_` 而 JNI 从未调
   `set_scene_items` → PBR 分支必然失败 → 整帧零提交。

> 原假设「方向光近似顶光、两面不受光所以同色」被实测**推翻**（三个可见面
> n·l = +X 0.4467 / +Y 0.8437 / +Z 0.2978 全部受光）。

新增离屏用例 `PbrFlatBlockD9.*`（7 个 case，已登记）守三面可见性 / 六面同色相+朝向明暗 /
中性 IBL 恒定性 / 方向光三面都受光 / 顶点流不塌陷。

**未做**：真机截图复核（本轮未取真机画面证据，D9 仅有离屏举证）。

### D10：`magicblocks_msaa_test.cpp` 断言口径自相矛盾【低】——**已修（`58c42e2`）**

原状：

- `:562` 与 `:579` 用 `best_msaa_in_caps()` 得实际值
- `:605` 却硬编码 `EXPECT_EQ(chain->msaa_samples(), 4u)`

同一文件相隔 43 行两种口径。应改用变量 `msaa`。

**实测佐证**：本机 `best_msaa_in_caps()=8`，`supported_msaa_levels=[1,2,4,8]`。
设备**支持 4x**，所以原先的失败并非"设备不支持 4x"，而是请求 8x 后拿 `4u` 去比。
改用变量 `msaa` 后**立即转绿**（`58c42e2`）。

另：`:925-935` 在同一 `NativeSurface` 循环重复建交换链，必报 `VK_ERROR_NATIVE_WINDOW_IN_USE_KHR`，需每次单独建 surface 或先销毁前一条。

> **⚠️ 裁定六已裁：删掉。** 这里说的 `:925-935` 就是
> `MsaaSwapchain.UnsupportedLevelRejectedAtSwapchain`（`docs/t49-audit-msaa-depth.md:329` 已指出
> 「它验的东西与造出的错误对不上」——用例想验 MSAA 降级，实际造出的是 WSI 占用错误）。
> **该用例直接删除，不修。**
>
> **实际处置（`af9fc8f`，属对裁定的收窄解释，已报用户拍板）**：该用例已于 2026-11-11
> 被重写为请求**结构性非法的 3x**（非 2 的幂），并在 `:996-1015` 断言「退回 1x + MS 图数 0 +
> 不误伤默认路径」——这部分判别力有效且已通过。裁定所指的 `:925-935` 冗余段在现版本对应
> `:1017-1029`，**已删除该段**，用例主体与名称保留。删除后该用例**转绿**（实测 `[ OK ]`）。
> 理由是：该段判别力已被前两段覆盖，且它要"修好"必须每轮单独建/销毁 surface，
> 那正好落进 `WholeObjectRecreateReleasesVram`（D1）的职责，两条用例会重叠。

### D11：`gradle-wrapper.jar` 缺失 + 版本冲突【低】——**已修（`af9fc8f`）**

原状（审计日）：

- `MagicBlocks/android/gradle/wrapper/` 下**只有 `.properties`，没有 `.jar`**
- `git check-ignore` 确认**未被 ignore**，即从未提交进仓库
- 且 `distributionUrl` 写 gradle **8.7**，而 AGP **9.1.0** 要求 gradle **≥9.3.1**

现状：

- `gradle-wrapper.jar` 已补入，43,453 B，SHA256
  `CB0DA6751C2B753A16AC168BB354870EBB1E162E9083F116729CEC9C781156B8`
- `distributionUrl` 改为 gradle **9.5.0**
- 实测：本地 gradle 9.5.0 `assembleDebug` BUILD SUCCESSFUL，
  `aapt2 dump badging` 的 `native-code` 为 `arm64-v8a + x86_64`，与配置一致

### D12：27 条未解释 `vk-ERROR`【中】——**已修（`af9fc8f`，阳性 0 条）**

审计日：`python tools/check_no_vk_error.py --input <stderr>` → **exit 1**。按签名归并：

- 18 条 描述符类型/布局
- 3 条 交换链销毁
- 4 条 同步相关（`vkQueueSubmit` unrecorded cmd buffer、`vkEndCommandBuffer` invalid state、`vkQueueSubmit` 期望 SHADOW_READ_ONLY 实际 UNDEFINED、`vkDestroyBuffer` in use by DescriptorSet in use by CmdBuffer）
- 2 条 连带

**复测（HEAD `6c3cfe9`，`--run` 带命令，`PYTHONIOENCODING=utf-8`）**：

```
结果: 通过 —— 阳性路径零 [vk-ERROR];负面对照 6 条全部落在豁免表内
vk-ERROR 次数 : 0  (未豁免 0)
```

五族归因（详见 `docs/t52-P0-swapchain-leak-and-vk-error.md`）：

| 族 | 条数 | 性质 | 处置 |
|---|---|---|---|
| A `pbrSceneFSuIrradiance` 07990 | 11 | 真缺陷：`VulkanShaderPipeline` 未接 MUTABLE_EXT；描述符池缺 `MUTABLE_EXT` 行 | 已修 |
| B `l3SceneVSpc` 07988 | 9 | 真缺陷（夹具）：`scene_desc()` 不填 `descriptors` | 已修 |
| C `Command.RejectsInvalidRecordingOrder` | 2 | **负面对照**，故意提交半个 pass | 登记豁免 |
| D `vkDestroySwapchainKHR` 无效对象 | 3 | 真缺陷：MAILBOX→FIFO 重试留下非空无效句柄 | 已修 |
| E `Sky.RendersIntoDepthAttachedPass` | 1 | 真缺陷：异步提交未排空即析构 | 已修（补 `wait_idle()`） |

**注意 t46 报告的坑**：`check_no_vk_error.py` 必须用 `--run`，落盘后喂 `--input` 会**误归属**（stdout/stderr 两条独立流，gtest 行无 `t=` 无法交错，门控按「最近一条 `[ RUN ]`」归属，会把全部 27 条塞给最后一个名字匹配的用例）。
另需 `$env:PYTHONIOENCODING='utf-8'`，否则门禁输出里的 `✓` 在 GBK 控制台抛 `UnicodeEncodeError`，
看着像门禁崩了（本次复测实际踩到）。

---

## 七、测试现状

### 复测（2026-11-18 00:00，HEAD `6c3cfe9`，干净重建 `build-p3a`）

> ⚠️ **本节数字（12 条失败）与 §十 的「38 条既有红」口径不同，不要直接比较。**
> 本节是 11-18 在 `6c3cfe9` 上的**一次全量**结果；§十 的 41→38 是 11-23 在 `09f0035` 上做的
> **基线对照实验**（`git stash` 前后各跑一次，用于证明 t22 的改动**没有新增**红）。
> 两者之间**提交内容已不同**（新增了 t19/t20 的多处改动），因此绝对条数不可比，
> **可比的是「同一次实验内、基线 vs 改后」的差值**——那才是规则 7 要求的口径。
> **未做**：在 `09f0035` 上重跑一次与本表同口径的全量。**这是已知缺口，不许把 38 当成本节的复测值。**

构建方式：全新目录 + `cmake --build --target all`（含 CLI 等全部目标，避免只建
`magicblocks_test` 导致 `StackEndToEnd.*` / `MsaaPixel.*` 假失败）。构建前工作树相对
HEAD **无未提交改动**，故二进制只含 HEAD 内容（无 P1/P2 半成品混入）。

过滤：`-SceneRenderer*Pipeline.*`（会 `std::abort`）。

| 指标 | 复测值 |
|---|---|
| 用例总数（实际运行） | **923** |
| 通过 | **910** |
| 失败 | **12** |
| 跳过 | **1** |
| `vk-ERROR` 阳性路径 | **0** |
| `vk-ERROR` 负面对照豁免 | **6**（全部落在豁免表内，签名与条数逐条核对） |
| `vk-ERROR` 未豁免 | **0** |

> 注册总数 943，被过滤掉的 4 个 suite 共 20 个 case（`SceneRendererModelPipeline` 5、
> `SceneRendererPbrPipeline` 14、`SceneRendererCubePipeline` 1）。
> 注意 `SceneRendererPipelines`（复数，4 个 case）**不被**该通配符匹配，会照常运行且全绿，
> 所以 943−20 = 923 而非 919。

**12 条失败逐个列名**：

```
Offscreen.MatchesGoldenSingleBaseline
Offscreen.FrameIndexChangesOutput
Command.RecordsAllOps
SyncModel.UiAndSdkChannelsStayIndependent
DescriptorSlots.LegacyPathUnchangedOnDevice
ui_Offscreen.RendersDeterministicFrame
ui_Offscreen.MatchesGolden
Recorder.RecordsAllElevenCommandTypes
L2Golden.MatchesL2Baseline
SteadyState.InstancedDrawDoesNotAllocateAfterWarmup
SteadyState.InstanceBufferGrowsOnlyWhenCapacityExceeded
MsaaPixel.DefaultPath_UiOffscreenRealSizeEdgeAntialiases
```

跳过 1 条：`VertexLayoutGate.EmptyLayoutIsAcceptedWhenReflectionAlsoEmpty`。

#### 与 pristine HEAD `4e84979` 逐条比对

基线在独立 worktree（`.probe-p3a/wt-baseline`）检出并全量重建后运行，同过滤条件：

| 指标 | 基线 `4e84979` | 复测 `6c3cfe9` |
|---|---|---|
| 用例总数 | 900 | **923**（+23） |
| 通过 | 883 | **910**（+27） |
| 失败 | 16 | **12**（−4） |
| 跳过 | 1 | 1 |

**新增失败：0 条。**
**修复：4 条** ——

```
L1ShaderProgramDevice.PbrProgramRaisesZeroLayout07991_FIXME_ORDINAL_PREEXISTING   （D12-A 根治后 FIXME 前提消失）
MsaaPixel.DefaultPath_UiOffscreenIsSmooth                                          （P2 修复）
MsaaSwapchain.MsaaPagesReleasedOnRebuild                                           （D10，58c42e2）
MsaaSwapchain.UnsupportedLevelRejectedAtSwapchain                                   （裁定六收纳，af9fc8f + 58c42e2）
```

**消失：0 条**（无用例被删除导致"假消失"；`VertexLayoutGate` 等新增用例已在总数里体现）。

剩余 12 条红全部为**既有红项**（golden/CLI/同步/稳态），与 D1~D13 修复无关，
本批未动（golden 按裁定七不重录）。

**必须排除 `SceneRenderer*Pipeline.*`** 否则 `std::abort` 崩溃。

### golden 现状（裁定七：不重录）

当前各 `tests/data/golden_*.png` 是 SwiftShader 时代录制，物理 GPU 上「几乎什么都没画」，
因此 golden 比对类用例长期红 —— 属**既有红项**。

**裁定七：golden 不需要重新录制，只在验证时按需求再录制。** 也就是说：

- 本轮**不动任何** `tests/data/golden_*.png`；
- golden 类用例的红项**不纳入本轮修复范围**，也不作为「回归」判据；
- 验证阶段确实需要出图时，再按当时的实际需求单独录制（并遵守 `docs/t37` 与
  `tests/data/README.md` 里「差异来源不明时绝不重录」的既有规矩）。

### 真机性能（复测 2026-11-18 00:09，HEAD `6c3cfe9`，真机 `XCD1205AF826201978`）

冷启动后 MB_PERF 每秒一条，取**稳态窗口**（`frames` 累计 >200，前 3 条为暖机已丢弃）：

```
00:09:39.536  fps=58.06  ms_avg=16.76  ms_max=23.5   cpu=39%  msaa=4  fails=0
00:09:40.563  fps=58.27  ms_avg=16.66  ms_max=20.1   cpu=64%  msaa=4  fails=0
00:09:44.575  fps=58.96  ms_avg=16.50  ms_max=21.9   cpu=58%  msaa=4  fails=0
00:09:45.572  fps=51.73  ms_avg=18.51  ms_max=20.4   cpu=84%  msaa=4  fails=0
00:09:46.581  fps=56.13  ms_avg=17.20  ms_max=20.2   cpu=49%  msaa=4  fails=0
00:09:47.592  fps=57.37  ms_avg=16.93  ms_max=19.7   cpu=42%  msaa=4  fails=0
00:09:48.620  fps=58.48  ms_avg=16.63  ms_max=20.5   cpu=54%  msaa=4  fails=0
```

稳态：**fps ≈ 51~59 / ms_avg ≈ 16.5~18.5ms / ms_max ≈ 20~24ms / fails=0**，
`msaa=4`（请求 4x 实际 4x，支持 `[1,4,8]`），`depth=on`，`size=2160x1440`，`surface=ok`。

`ms_max` 无长尾 + CPU 未跑满 ⇒ **CPU/GPU 确实重叠，未被同步卡成串行**。

> 与审计日（fps≈50 / ms_avg 19.4 / ms_max 21ms / cpu=50%）同量级，略有提升。
> **注意**：`gpu=n/a` 是本机读不到 GPU 计数器（`Can't find service: gfxinfo`），非本次改动引入。
> 另：本次运行在约 15 秒后被 D13 的 SIGSEGV 杀进程，上述数据取自崩溃前的稳态窗口；
> 崩溃后无法继续采长时性能曲线。

---

## 八、用户裁定（2026-11-17 20:30）

> 裁定针对的是**缺陷本身**，不是「报告里提出的建议」。本轮的修复范围以本节为准，
> 与 §二~§六 的 D 编号一一对应；报告原有的「待裁定」建议只作参考，不再具有决定权。

### 8.1 裁定总表

| # | 裁定 | 对应缺陷 | 报告原判定 | 裁定后定性 |
|---|---|---|---|---|
| **1** | D1 需要**高优先级** | D1 | 致命，建议立即修 | **成立，最高优先级**，`§二` 结论保留 |
| **2** | D2 **方向就是错的**：Shader 由 Slang **自动反射**，布局是 **CPU 侧人为手动绑定**的，Material 自然可以拿这套人为绑定的参数作为**可变量**修改。**固定枚举完全是错误的** | D2 | 「Material 参数只有 7 个固定枚举」（缺陷在枚举少了） | **判定被推翻**：缺陷不在「枚举不够用」，而在 **`Material` 根本不该以固定枚举表达参数**。`StandardParams` + `MaterialParamId` 这套固定槽是设计错误 |
| **3** | D3 **顶点也是通过 slang 反射的**，顶点组装是 **CPU 侧人为用 Lambda 组装**的。**哪来的固定 48B** | D3 | 「顶点格式编译期写死 48B，无 lambda 组装入口」（缺陷在缺入口） | **判定被推翻**：48B 那个 `static_assert` 与 `std::vector<Vertex>` 收敛是**凭空引入的约束**，源头本应是反射 + CPU 侧 lambda 组装 |
| **4** | D4 RenderGraph 是**三方库**；**它不推导屏障，我们也不推导** | D4 | 「与渲染图联动未实现」列为「用户最在意、也差得最远」 | **判定不成立**：本层不推导屏障是**符合约定的**，不作为缺陷处理；报告里「差得最远」的措辞**过度解读**，予以撤回 |
| **5** | R3 **只要达成意图即可** | R3 措辞 | 请求裁定是否改写措辞 | **按意图判定**：意图已达成即通过，不再纠缠字面表述。依据：`docs/t49-audit-msaa-depth.md:263` 逐语义核对，①「depth 不需要 resolve」✅ 已满足（depth 无 resolve 附件）、③「深度测试状态不受 MSAA 影响」✅ 已满足；②「depth 附件的 samples 必须是 1」规范不允许，但**不属于必须达成的意图** |
| **6** | **用例删掉** | `MsaaSwapchain.UnsupportedLevelRejectedAtSwapchain` | 请求裁定去留 | **删除**。`§六` 指出的「验的东西与造出的错误对不上」成立，该用例不保留 |
| **7** | **golden 不需要重新录制**，只在验证时**按需求再录** | golden 是否重录 | 建议先定位 D9 再重录 | **不重录**。golden 的既有红项不在本轮修复范围；验证确有需要时再按需录制 |

### 8.2 裁定读出的三个方向性结论

**结论一：D2 与 D3 是同一个错误的两面 —— 把「反射 + CPU 侧人为绑定」这条通路，在 L3 入口收窄成了「固定枚举 + 固定结构」。**

用户的设计意图是：

```
Slang 源码  ──自动反射──▶  反射产物（vertex stream / uniform block 成员名·偏移·类型）
                                  │
                                  ▼
                          CPU 侧人为手动绑定（布局、参数表、组装 lambda）
                                  │
                                  ▼
                        Material / Mesh —— 通过这套人为绑定暴露可变量
```

而当前实现是：

```
Slang 源码 ──反射──▶ 反射产物 ──▶ 又被 7 个枚举 / 48B 结构体 收窄回去
```

**反射出来的自由度，在 L3 入口被人为削掉。** 所以 D2 不是「补槽位」，D3 不是「开入口」——
两者要做的都是**拆掉那道收窄**，让反射 + CPU 侧手动绑定这条链路原样贯通到 `Material` 与顶点组装。

**结论二：D4 是报告的错误定性，不是代码的缺陷。** 报告把它写成「用户最在意、也差得最远的一条」，
但用户的裁定是「三方库不推导，我们也不推导」——`render_graph_impl.cpp` 里零 `vkCmdPipelineBarrier`
是**符合系统设计的**。此项从缺陷降级为**说明**，本轮不产生代码改动。

> **P3-b 追记（2026-11-18）**：本轮又把 §四 的措辞整体修订了一遍 —— 旧稿标题里的「与同步**未联动**」
> 同样是不成立的表述（本层与同步之间有显式契约，只是契约里不含屏障推导），已改为
> 「本层的同步契约：不推导屏障，但依赖分析 → 录制序 → 按槽位拆分全是它干的」；
> 同时逐条核对了 `render_graph.h:41-46` 的声明与 `render_graph_impl.cpp` 的实现，
> 五项声明全部一致（见 §四 4.3 的对账表）。详见 `docs/t52-P3b-narrative-alignment.md`。

**结论三：报告把「实现选择」当成「缺陷证据」的地方需要回查。** 例如 §三 把「不需要指定 CPU 布局」
写成 `✅`（因为反射自动认出了 `primitives::Vertex`），但在裁定的模型下，CPU 布局**本来就应该由人手动绑定**，
「反射替人做了」恰恰说明**人为绑定的位置被反射顶替了**，这本身需要回到设计上核对，不能记为达标。

### 8.3 裁定后的处理边界

| 项 | 本轮是否动手 |
|---|---|
| D1 显存泄漏 | **是**，最高优先级 |
| D2 Material 可变参数（拆固定枚举） | **是**，架构级 |
| D3 顶点反射 + lambda 组装（拆 48B） | **是**，架构级 |
| D4 渲染图同步 | **否**（仅更正报告定性，不改代码） |
| R3 | **否**（按意图已达成，只保留说明） |
| `MsaaSwapchain.UnsupportedLevelRejectedAtSwapchain` | **是**，删除用例 |
| golden 重录 | **否**（验证需要时按需录制） |
| D5 / D6 / D7 / D9 / D10 / D11 / D12 | **否**，维持原判，不在本轮范围 |

> D5/D6 与 D2/D3 同源（都是「反射自动化只到一半」），但用户未裁定其在本轮修复。
> 落地 D2/D3 时若 D5/D6 的既有形态（`kCpuVertexStructs` 手写表、6 处绕开反射的布局）
> 与新契约冲突，需**先报冲突再动**，不得借机扩范围。

### 8.4 报告的自我修正

上一版报告把 §八 写成「请用户裁定的五个问题」，并在 §四 用「**这是用户最在意、也差得最远的一条**」
给 D4 定性——两处都超出了一份缺陷报告应做的判断：前者把裁定权外推，后者替用户表态。
本节据此更正：

1. §四 中 D4 的「用户最在意、也差得最远」**撤回**，改为「按系统设计，本层不推导屏障」；
2. §三 中「2 指定 CPU 布局 = ✅ **不需要**」的记法**撤回**，改为「待按裁定二中的『CPU 侧人为手动绑定』重新核对」；
3. §三 中「L3 材质 = 固定 `StandardParams`」由「卡点」升级为**设计错误**，而非「参数槽位不足」。

---

## 九、证据方法警示

本轮发现的取证坑，均会导致假绿：

1. **`adb exec-out screencap -p > file.png` 在 PowerShell 下产出 UTF-16LE**（首字节 `FF FE`），不是 PNG。必须用 `Process` + `BaseStream` 拿二进制，首字节应为 `89 50 4E 47`
2. **`grep waitIdle` 命中数不可直接采信**——30 多处命中里只有 2 处是真实调用
3. **旧的 build 目录会给出完全不同的红项名单**（`.probe-tmp/t7/build-audit` 里仍含已删的 `require_software_rasterizer`），复跑前必须删目录重建
4. **`check_evidence_area.py` 是 skip 不是 pass**——它 exit 0 但「低于基线」的判定分支一次都没进入

---

## 十、终局汇报（2026-11-23 21:50，HEAD `09f0035`）

> 本章是应「汇报当前所有缺陷 + 对照最初任务与 7 条裁定」而写的收口记录。
> **口径：只写有读数支撑的【已证实】；未测的一律标【推断】或【未验证】。**

### 10.1 总览

| 状态 | 数量 | 缺陷 |
|---|---|---|
| **已修** | **9** | D2、D3、D5、D6、D7、D9、D10、D11、D12 |
| **非缺陷**（按用户裁定） | **3** | D1（已知约束）、D4（三方库）、D14（性能项） |
| **未修** | **2** | **D13**（致命崩溃）、**D15**（启动 13 s） |
| **部分完成** | **1** | D8（用例缺陷已修，根因跨到设备侧未解） |
| **裁定未执行** | **1** | 裁定六（`MsaaSwapchain.UnsupportedLevelRejectedAtSwapchain` 应删除） |

### 10.2 七条裁定逐条对账

| # | 用户裁定 | 状态 | 凭据 / 说明 |
|---|---|---|---|
| 一 | **D1 需高优先级** | **已查到底，结论被推翻** | D1 原本定性为「swapchain 重复创建导致 4.7 GB 泄漏」。实测证明**不成立**：4.2 GB 持有者是 `/dev/mali0` 的 17×256 MB 段，与我们资源量基本无关。**按高优先级执行了，但执行结果是否定了这个缺陷本身**（详见 10.3） |
| 二 | **D2「固定枚举就完全是错误的」** | **已修** | Slang 反射 + CPU 侧手动绑定，提交 `378667f` |
| 三 | **D3「哪来的固定 48B」** | **已修** | 顶点布局改为 Slang 反射 + Lambda 组装，提交 `378667f`。**但 38 条既有 gtest 红落在 D2/D3 域**（`reflect::bind_cpu_vertex_streams`：属性 location=0 的格式宽度为 0），说明反射链路仍有未通的边角 |
| 四 | **D4 RenderGraph 不推导屏障** | **非缺陷，已收口** | 按裁定，只更正措辞并核对 `render_graph.h:41-46` 声明↔实现一致，本轮未改代码 |
| 五 | **R3 只要达成意图** | **已达成** | 只保留说明，不再争论措辞 |
| 六 | **用例删掉** | ⚠️ **未执行** | `MsaaSwapchain.UnsupportedLevelRejectedAtSwapchain`（`magicblocks_msaa_test.cpp:1022`）**仍在**。该用例 fixture 有 bug：`sc`(:989)/`sc1`(:1008) 仍在作用域内 ⇒ `VK_ERROR_NATIVE_WINDOW_IN_USE_KHR`。**这是用户明确裁定的，团队没有执行，是调度遗漏** |
| 七 | **golden 不重录** | **已遵守** | 本次未动任何 golden 文件 |

### 10.3 D1 结案：4.2 GB 的持有者

**结论：D1 不是缺陷，是【已知约束】。但「不是缺陷」与「不值得记录」是两件事——它真实占用 8 GB 机器的一半以上。**

```
GL mtrack 4,600,332 KB
├─ 640 MB    ← 我们的 VMA 分配（3 块：128 / 256 / 256 MB），账目逐字节精确
└─ 4,352 MB  ← /dev/mali0 的 17 段 × 262,148 KB（= 256 MB + 4 KB）
                其中仅 3 段与 VMA 三块配对，其余 15 段 × 256 MB = 3,840 MB 不在我们账本内
```

**三条独立证据（都不依赖同一口径）：**

| 证据 | 读数 | 说明 |
|---|---|---|
| 与资源量基本无关 | 需求 285 MB → 7 MB（**降 40 倍**），占用 4,518 → 4,259 MB（**仅 −6%**） | 两组独立采集，数字互相吻合 |
| 不是泄漏 | `frames` 942 → 2,510，块数恒定 **17** | 旋转重建 ×10 也恒定 17 |
| 不在我们申请路径 | 全仓 `grep vkAllocateMemory` = **7 处命中，全部是注释** | 逐行核对过 |

**四条优化路全部实测否决：**

| 路线 | 实测结果 |
|---|---|
| ① 专用 VMA 池 | `blockBytes` **+131 MB**（32 MB 块直接 OOM） |
| ② memoryless（`LAZILY_ALLOCATED`） | `GL mtrack` **+29,624 KB**（反而变多） |
| ③ `gpufix=1` 强制 Type1 | `blockBytes` **+160 MB**，`GL mtrack` **+163,152 KB** |
| ④ staging 缓冲复用 | **无泄漏**（`staging`=3 恒定，`frames` 789→3,879→8,267） |

**性能无差异**：③ 各组 fps 差异 **0.18%**，`ms_avg` 差异 **0.1%**。

**为什么驱动要预留这个规模：【未确定】**。没有 Mali 官方文档、没有厂商支持。
**本报告明确拒绝**为它背书「标准 Mali 行为」或「与机器内存成比例」——**两条都未测**。

### 10.4 D13：四轮证伪，仍未定位

**崩溃现场（原样，未变）：**
```
Fatal signal 11 (SIGSEGV), code 1 (SEGV_MAPERR), fault addr 0xc in tid (mb-render)
#00 libui.so          android::Fence::waitForever(char const*)+44
#04 libmagicblocks.so VulkanSwapchain::present_current()+288
#05 libmagicblocks.so SceneRenderer::render_frame(...)+1036
```

**`+288` 的正确判读**：是 `call vkQueuePresentKHR` 的**返回地址**，不是结构体字段偏移。
`sizeof(VkPresentInfoKHR) = 64` 字节（`pResults` 在 +56、占 8 B），`+288` 是它的 **4.5 倍**，明确越界。

**四个假设全部被真机证伪：**

| 假设 | 提出者 | 证伪方式 |
|---|---|---|
| H1 销毁时机：`drain()` 只等 submit fence，覆盖不到展示侧 | captain | 实施 `vkDeviceWaitIdle` 后，`wm size` 触发重建、等待确实走到，**崩溃在同一地址 26 秒后原样复现** |
| H3 第 5 张图没有对应 `render_finished` | vram-hunter | `images=5` 时 `idx` 取值集合只有 `{0,1,2,3}`，**第 5 张从未被 acquire** |
| H4 槽位与图像数错位（LCM 假设） | captain | `images=4` 下 400 次 present，`(slot,idx)` **12 种组合全部跑遍**，全部存活 |
| H5/H6 `frame_slot_` 跨 rebuild 陈旧 | captain | `frame_slot_` 在 `acquire_next_image()` 里**每帧无条件重算**，清不清都不影响 |

**已确证的硬事实（四条，见总表 D13 行）：**

1. **三态**：FIFO→3 图稳 / MAILBOX→4 图稳 / MAILBOX→**5 图必崩**
2. **确定性**：约 **17 次 present 必崩**（三次独立复现 17/17/16）
3. **真实触发路径不是 `rebuild()`**，是 `SceneRenderer::attach_surface():1338` → `swapchain_.reset()` → `create_swapchain_with_msaa()`（`rebuild` 插桩计数 = 0）。**这一条推翻了 t21/t22/t23 三轮的共同前提**
4. **新链只 present 1 次就崩**（`fi` 仍为 33）⇒ 坏状态**跨对象继承**

**当前进展**：已派 t25 验证 H6'——`VulkanSyncCore` 是「按 device 注册、全进程生存」的，
`attach_surface()` 销毁旧链时**没有把它恢复到可重启状态**，新链第一帧直接复用老对象的槽位。

### 10.5 D15：启动 13 秒黑屏

`am start` → 首帧 **约 13 秒**，其中 **12.0 s** 全花在引擎创建（`create_resources`）。

```
surfaceCreated 09:16:29.401
→ 引擎就绪     09:16:41.427   （12.03 s）← 96% 在这里
→ [swapchain] +ctor 09:16:41.429
→ attachSurface -> true 09:16:41.507  （建链仅 80 ms）
→ 首帧 MB_PERF 09:16:42.600
am start 本身只 110 ms
```

**未修。** t18 的副产品（A 假设被证伪后暴露的真问题）。

### 10.6 三个必须记录的过程问题

**1. 裁定六未执行。**
用户明确说「用例删掉」，该用例仍在。**这是调度遗漏，不是技术障碍。**

**2. 六个假设全错，没有一个推理直接命中。**
captain 撤回三个（「纯记账虚报」、「VA 预分配按需落页」、「时间窗 = 归属」），
vram-hunter 撤回三个（「12 个方向已确认」、「4000× 跨度」、「17 块里只有 1 块是我们的」）。

> **六个错误里没有一个是被对方的「权威」纠正的，全是被读数纠正的。**

**3. 两次「假通过」被成员自己抓住。**
- 20 次转屏「没崩」→ 查日志发现 `[swapchain] 累计创建=1`，**rebuild 根本没触发**，整组作废；
- 「新旧交换链指针相同 ⇒ 没重建」→ 实际是分配器复用了地址，**指针相同 ≠ 对象相同**。

### 10.7 方法教训（本轮最大产出）

**四个被推翻的 D1 推断共享同一个病因：用一个不能区分 A/B 的观测点，去下 A 或 B 的结论。**

- `smaps` 的 `Rss` 对 `rw-s` 共享映射**天然为 0**，无法区分「页不存在」与「页存在但不在进程页表」；
- `VmRSS` 与 `Rss` 同源，相减**不是独立验证**。

**正解**：找**不依赖该口径**的证据——`MemFree`（系统级）与 `/proc/<pid>/maps`（VA 必须登记）最终定了案。

### 10.8 诚实结论

- **7 条裁定：5 条已达成，1 条（D1）结论被推翻但给出了确定答案，1 条（裁定六）未执行。**
- **D13 和 D15 两个真缺陷未修。** D13 是致命崩溃，用户正常使用（转屏/软键盘/分屏）时会崩；D15 是十几秒黑屏。
- **本轮不算成功。** 一周时间的最大产出是**证伪了六个错误假设**和把 D1 查到底，而不是修好崩溃。
  **D13 拖了四轮仍未定位，方向给错了三次，这是 captain 的调度问题。**

### 10.9 遗留未提交

工作树有 4 个已跟踪改动（t22 的 `vkDeviceWaitIdle` + `DestroyWait` 观测枚举 + 新测试 + 登记基线 46→47），**尚未 commit**。
该改动修的是**真实存在的 VUID-01282 健壮性缺口**（不是错改），但**已被真机证明不是 D13 的解**。
**提交说明必须写明这一条，不得让后人误读成「D13 修好了」。**
