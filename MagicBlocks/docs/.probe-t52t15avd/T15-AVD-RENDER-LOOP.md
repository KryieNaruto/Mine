# T15 — AVD 上渲染循环走到哪一步 / NO_BUFFER_AVAILABLE / 画面是否有内容

**任务**：t15（soak-runner，attempt 2，`attempt_id=3da2901b-3685-4a60-a286-ba2f00e2eb16`）
**日期**：2026-11-19
**结论状态**：**部分完成**。Q1 有硬证据、Q2 有硬证据、Q3 **未取得画面证据**（原因见 §6）。
**载体**：AVD `dsh-e-verify`（**不是真机**），`emulator-5560`。真机 `XCD1205AF826201978` 全程未使用。

---

## 0. 能力边界（必读，先于任何结论）

| 项 | 值 | 说明 |
|---|---|---|
| 载体类型 | **AVD 虚拟设备** | 非真机 |
| AVD 名 | `dsh-e-verify` | 复用已有 AVD |
| system image | `system-images;android-36;google_apis;x86_64` | |
| Android API / ABI | **API 36 / x86_64** | 真机是 Android 14 / arm64-v8a |
| GPU 模式 | **`swiftshader_indirect`**（启动参数强制） | 软件光栅化 |
| AVD 自身 config | `hw.gpu.enabled=no`、`hw.gpu.mode=auto` | 与启动参数冲突，见 §6.3 |
| 屏幕 | `1080x2400` | 真机 `1440x2160` → 渲染 `2160x1440`；**数字不可混用** |
| 宿主 GPU | NVIDIA RTX 5060（`10de 2d05`），但被 emulator 强制覆盖为 SwiftShader | |

### 0.1 AVD **不能**测什么（硬性限制）

- **没有 `GL mtrack` / 没有真实 GPU 显存记账**。SwiftShader 是宿主 CPU 上跑的软件光栅化，不存在"显存"这一资源；`dumpsys meminfo` 不会出现 `GL mtrack` 行。
- **不可能**复现真机 4.49 GB 的 GL 数字，**不可能**验证或反驳 D1 的显存结论。
- 本次**未采集任何 meminfo 内存数字**，因此不存在"用 AVD 数字支持/反驳显存结论"的风险。
- 凡涉"显存涨了多少"的结论一律标注：**AVD 不能测，待真机空闲后补验**。

---

## 1. 构建产物与安装核对

| 项 | 值 |
|---|---|
| 构建命令 | `gradle.bat clean assembleDebug --no-daemon --offline`（Gradle 9.5.0 已解压发行版，**未用** `gradlew.bat`） |
| 结果 | `BUILD SUCCESSFUL in 57s`，44 tasks executed |
| APK 路径 | `MagicBlocks\android\app\build\outputs\apk\debug\app-debug.apk` |
| APK 大小 | 28,847,537 B |
| APK sha256 | `d438d945f8c905bd89cc9216078a597e3e667cb5a11cdbadb3383a832497f7e6` |
| ABI 覆盖 | `lib/arm64-v8a/libmagicblocks.so` 4,596,768 B **+** `lib/x86_64/libmagicblocks.so` 4,583,536 B ✅ |
| 设备侧 base.apk sha256 | `d438d945f8c905bd89cc9216078a597e3e667cb5a11cdbadb3383a832497f7e6` |
| **哈希比对** | **MATCH = True** ✅ |
| 设备包信息 | `versionCode=1 minSdk=24 targetSdk=34 versionName=1.0 lastUpdateTime=2026-11-19 09:12:18` |

> 该 sha256 与 t13 真机测的包**完全相同**（同 HEAD `e83e162`、源码未改）。这不是巧合，而是"只测不改源码"下的必然结果，也可以看作构建可重现性的一个旁证。
> **本报告全部结论只对该 sha256 成立。**

---

## 2. Q1 — 渲染循环走到哪一步？

### 2.1 结论（分【已证实】/【推断】）

**【已证实】在 AVD 上，`render_frame` 根本没有被调用过。程序在 `surfaceCreated` 之后、进入渲染循环之前就停住了。**

依据：`render_frame` 每一次返回 false 都会经 `jni_bridge.cpp:126-128` → `log_native` → `MbRenderer.logNative` 打出 `E/MagicBlocks: [native] render_frame 失败: <原因>`。这条路径**必然留痕**，不可能静默。而本次捕获到的完整日志里 **`[native]` 行数 = 0**，`render_frame` 内部的 5 个 `fail()` 出口（设备未初始化 / 没有 Surface / 交换链重建失败 / acquire 失败 / present 失败）**一个都没有触发**。

**【已证实】三个候选答案中，"record_into 失败"与"present 静默返回非 Ok"都被排除。**

因为这两条都必须先经过 `render_frame` 的入口，而入口日志为空。**真正的答案是第四个选项：现成的三个候选没覆盖的那一个——循环体压根没跑到。**

### 2.2 渲染循环的实际断点（时间线，AVD 实测）

```
10:21:53.545  3375 I MagicBlocks: MainActivity.onCreate
10:21:53.612  3375 I MagicBlocks: display rotation=0 (ROTATE_90=false)
10:21:53.612  3375 W MagicBlocks: rebuildSurface(applyRenderScale)：尺寸非法 0x0，跳过
10:21:53.700  3375 I MagicBlocks: 屏幕朝向 rotation=1
10:21:53.700  3375 I MagicBlocks: display rotation=1 (ROTATE_90=true)
10:21:54.232  3375 I MagicBlocks: surfaceCreated          ← 最后一个应用侧里程碑
10:21:54.236  3375 D nativeloader: Load .../lib/x86_64/libmagicblocks.so ... ok
10:21:54.248  3375 W libc   : Access denied finding property "vendor.mesa.log"
10:21:54.249  3375 W libc   : Access denied finding property "vendor.mesa.log.file"
10:21:54.249  3375 E MESA   : Failed to open rendernode: No such file or directory   ← ★ 断点
10:21:54.255  3375 D vulkan : searching for layers in '.../lib/x86_64'
10:21:54.255  3375 D vulkan : searching for layers in '.../base.apk!/lib/x86_64'
10:21:54.257  3375 W libc   : Access denied finding property "vendor.mesa.vk.trace.per.submit"
10:21:54.258  3375 W libc   : Access denied finding property "vendor.mesa.gallium.print.optio"
10:21:54.258  3375 W libc   : Access denied finding property "vendor.mesa.vk.trace.frame"
10:21:54.260  3375 W libc   : Access denied finding property "vendor.mesa.vk.wsi.headless.swa"
—— 此后整台客户机冻结，最后一条应用日志到冻结点相距 26 ms ——
```

**【已证实】** 断点位置：`libmagicblocks.so` 加载成功（10:21:54.236）→ 进程内 Vulkan 初始化开始 → **`E MESA: Failed to open rendernode: No such file or directory`（10:21:54.249）** → 客户机在 26 ms 内整机停止响应（qemu 进程 CPU 占用降到 0%，见 §6.2），此后 `adb shell` / `logcat` / `screencap` 全部超时。

**与真机的对照（t13 硬数据）**：真机在同一步骤之后是继续往下走的——
```
使用内置中性默认 IBL（无天空盒） → 引擎句柄=... → 引擎就绪 → 四行 [swapchain] 量具 → attachSurface 2160x1440 -> true → MSAA 请求 4x
```
AVD 上这些行**一行都没有**。也就是说：**AVD 卡在真机能顺利通过的那一步。**

### 2.3 对真机 54 条日志"无 rebuild / 无 present 失败 / 无 acquire 失败"的解释

**【推断，且有源码支撑】** 真机上那三个"没有记录"和每秒 30 次 `NO_BUFFER_AVAILABLE` 可以同时成立，因为**失败可能不经过 `render_frame` 的 `fail()`**：

1. `render_frame` 在 `acquire_next_image()` 正常返回 `Ok` 后，`record_into` 成功、`present_current()` 返回 `Ok` —— 全程无日志，正常；
2. `NO_BUFFER_AVAILABLE` 是 **BufferQueue 消费端**（`BLASTBufferQueue` 的 `acquireNextBufferLocked`）打的，属于 **SurfaceFlinger / BufferQueue 侧**，**不是** Vulkan present 的返回值。present 把 buffer 交出去算成功，下游合成器拿不到 buffer 是另一回事——**这两件事在日志上的归属不同**。

因此"present 静默返回非 Ok 但没打日志"这个候选**不成立**：`present_current()` 非 Ok 必然走 `render_frame` 的 `fail()`（`scene_renderer.cpp:2073-2075`）→ 必然有 `[native] render_frame 失败: present 失败(status=...)`。真机没有这条，说明 **present 在 Vulkan 层确实返回了 Ok**。

> **这一条是本次最可迁移回真机的发现**：`NO_BUFFER_AVAILABLE` 不能用来推断 present 失败，它在另一层。真机上每帧一次 `NO_BUFFER_AVAILABLE` + present 返回 Ok，说明 **buffer 被"用掉"但没被合成器取走**，问题在上屏消费侧，不在 `render_frame` 的录制/提交/呈现三步。

### 2.4 但是——必须诚实标注的前提

真机的最新包（t13）**在 54 条日志里同样没有 `MB_PERF` 行**（`EngineSurfaceView.kt:729` 每秒一条）。若渲染循环真在跑满，`MB_PERF` 应当每秒一条。真机 54 条日志不含 `MB_PERF`，**说明真机侧渲染循环是否真在每秒出帧，本身也没有被日志证实**。

【推断】真机的 `MB_PERF` 缺失可能有两种解释，本次 AVD 无法裁决：(a) 循环没跑满/被节流；(b) 日志采集窗口没覆盖到。**建议用 `MB_PERF` 作为下一步真机取证的首要抓手**——它是现成的、每秒一条、带 `frames= fails= fps=` 的权威判据，比数 `NO_BUFFER_AVAILABLE` 直接得多。

---

## 3. Q2 — AVD 上是否同样出现 `NO_BUFFER_AVAILABLE`？

### 3.1 结论

**【已证实】没有出现。计数 = 0。**

捕获样本：`t15-logcat-stream.txt`，643 行，从冷启动前开始持续流式抓取直到客户机冻结。

| 标记 | 命中数 |
|---|---|
| `NO_BUFFER_AVAILABLE` | **0** |
| `BLASTBufferQueue` | **0** |
| `MB_PERF` | **0** |
| `[native]`（引擎错误回调） | **0** |
| ` MagicBlocks: `（I/W/E 全部） | **6** |

### 3.2 为什么"频率是否也每帧一次"**无法回答**

不能答。因为**客户机在第一次渲染尝试之前就整机冻结了**（§2.2），一帧都没有出。不存在"每帧一次"的采样基础。

- **不是**"频率更低"，**也不是**"没有这个问题"——是**没有产生可观测的帧**。
- 因此 **Q2 的判定（"不出现则说明与真机 GPU/驱动有关"）在本次不能成立**。AVD 的 0 次命中**不足以**证明 `NO_BUFFER_AVAILABLE` 与真机 GPU/驱动相关。这是一次**证据不足**，不是一次**反证**。

> ⚠️ 这一条如果被误读成"AVD 上没复现 → 真机是 GPU 特有问题"，就是假证据。**必须按"未覆盖项"处理。**
> 要回答 Q2，需要一台 **能真正出帧** 的 AVD 或另一台 Android 设备。

---

## 4. Q3 — 画面是否真有内容？

### 4.1 结论

**【未取得证据】拿不到应用画面截图。**

原因链（全部为实测，非推测）：
1. 应用启动 8 s 后尝试 `exec-out screencap -p`；
2. 客户机已冻结（`adb shell` 全部超时）；
3. `screencap` 进程 60 s 内退出，**输出 0 字节**；
4. 同一次会话中，**应用启动之前**的对照截图成功（见 §4.2）。

### 4.2 对照：冻结前截图是好的

| 文件 | 时机 | 结果 |
|---|---|---|
| `shot-control.png` | **应用从未启动** | **有效 PNG，1080x2400，1,376,959 B** ✅ |
| `shot.png` | 应用启动后 8 s | **0 B**（客户机冻结）❌ |

`shot-control.png` 证明：AVD 的截图通道本身是好的、SwiftShader 能把桌面合成出来。**是"启动我们的应用"这一步把整机弄挂了**，不是截图工具的问题。

### 4.3 AVD 上画面颜色的判读

**无法判读。** 本报告**不给出**"只有清屏色"或"有内容"的任何结论。凡需要画面证据的部分标为**未覆盖**，待真机空闲后补验。

---

## 5. 对照实验：冻结到底是 AVD 的问题还是我们应用的问题？

这是本次最关键的一节。做了 4 组对照，全部在同一个 AVD、同一 GPU 模式下：

| # | 条件 | 持续时间 | 结果 |
|---|---|---|---|
| A | 冷启动后**不启动应用** | 2 min+ | **完全响应**：398 进程、`logcat` 正常、`screencap` 出 1.8 MB、30 s 后仍 `alive` |
| B | **强制 SystemUI 走原生 Vulkan**（`setprop debug.hwui.renderer skiavk` + 重启 SystemUI） | 30 s+ | **完全响应**，SystemUI 存活（pid 955） |
| C | **启动我们的应用**（boot 完成后立即） | 10–50 s | **t+5s 起 HUNG，全程 10 次采样全部 HUNG**，qemu CPU=0%，进程随后死亡 |
| D | **启动我们的应用**（系统静置 60 s 后） | 一次存活 40 s 后仍死；一次 t+5s 即 HUNG | 不稳定，但**最终都死** |

### 5.1 结论

**【已证实】冻结是"启动 MagicBlocks"触发的，不是 AVD 自身不稳定，也不是"AVD 上 Vulkan 一律不行"。**

- 对照 A 排除了"A VD 本身跑一会儿就挂"；
- 对照 B 排除了"AVD 在 Vulkan 上完全不能工作"——**SystemUI 在 `skiavk` 下正常运行**；
- 对照 C/D 证明**只有我们的应用会触发冻结**，且触发点固定在 `surfaceCreated` 之后 26 ms 的 Vulkan 初始化。

### 5.2 但**不能**因此判"我们的代码有 bug"

必须并列写下反证：**同一份 APK（同一 sha256）在真机上跑通了完整 Vulkan 初始化**，产出了引擎就绪、四行 `[swapchain]` 量具、`attachSurface 2160x1440 -> true`、`MSAA 4x`、`材质预设 16 个` 等全部日志。

所以准确表述是：
> **本 APK 的 Vulkan 初始化在 AVD 的 SwiftShader/Mesa 栈上触发了整机冻结，而在真机厂商栈上可以走完。** 这是一个**环境相关的差异**，其根因（是 SwiftShader 驱动缺陷、是 AVD GPU 配置冲突、还是我们用了某个 SwiftShader 不支持的特性组合）**本次未能定位**。

【推断】`E MESA: Failed to open rendernode: No such file or directory` 指向 AVD 的 guest 侧 Vulkan 走的是 **Mesa/venus** 路径而拿不到 DRM render node（`/dev/dri/renderD*`），这属于 AVD 图形栈配置，不是应用能修复的。

---

## 6. 阻塞项与未覆盖项（按工作区规则 4 第 5 条）

### 6.1 【未覆盖】清单

| 项 | 状态 | 原因 |
|---|---|---|
| Q2 `NO_BUFFER_AVAILABLE` 在 AVD 的出现与否 | **证据不足** | 未出帧，无采样基础 |
| Q3 画面是否有内容 | **未取得** | 截图时客户机已冻结，输出 0 B |
| `[swapchain] 占用` 量具行在 AVD 的表现 | **未取得** | 未走到链构建 |
| AVD 上 MSAA 实际采样数 | **未取得** | 未走到 `attachSurface` |
| 显存 / `GL mtrack` / `Graphics` 任何数字 | **AVD 不能测** | 软件渲染无显存；**待真机空闲后补验** |
| bgfg / rotate 浸泡 | **未做** | AVD 上应用活不过 50 s，无法浸泡 |

### 6.2 实测到的环境异常（如实记录）

1. **qemu 进程 CPU 占用 = 0%**（两次分别测 10 s 窗口，delta 均为 0.00 s），同时 `adb` 呈现 `device` 状态但对 `shell`/`logcat`/`screencap` 全部超时 → **客户机是死锁/挂起，不是高负载忙碌**。
2. **模拟器进程每次都在应用启动后自行退出**（`exit code: 1`），`%TEMP%\AndroidEmulator\emu-crash-37.1.11.db` 时间戳仍是 2026-11-15，**未产生新崩溃转储**。
3. **AVD `config.ini` 与启动参数冲突**：config 里 `hw.gpu.enabled=no` / `hw.gpu.mode=auto`，而启动时用 `-gpu swiftshader_indirect` 强制。emulator 日志确认最终生效的是 SwiftShader（`ForceSwiftshader is changed to enabled`、`vulkan_mode_selected:swiftshader`），但该 AVD 的 GPU 配置本身不自洽，**可能是冻结的诱因之一**，本次未逐一排查。

### 6.3 未尝试的排查方向（留给后续）

- 换一个 `-gpu host`（用宿主 RTX 5060）而非 SwiftShader；
- 用 `-gpu guest`（guest 侧 Mesa）；
- 新建干净 AVD（`dsh-verify-api36`）而非复用 `dsh-e-verify`；
- 在 AVD 上跑一个最小 Vulkan 探针（如 `vulkaninfo` / 简单 clear-screen app）来确定 SwiftShader 的 Vulkan 支持边界。

> 这些**都属于改测试环境**，不改源码，与"只测不改源码"不冲突；但本次时间已用于把"冻结是应用触发"这一因果关系坐实（4 组对照），未继续展开。

---

## 7. 对 D1 / T52 的直接意义

| 结论 | 影响 |
|---|---|
| AVD **不能**为 D1 显存结论提供任何支持或反驳 | D1 仍以 t13 真机实测（GL 4,598,284 KB 等）为准 |
| **`NO_BUFFER_AVAILABLE` 不等于 present 失败** | 修正了报告里的一个候选假设：它在 BufferQueue 消费侧，不在 `render_frame`。真机上 present 确实返回了 Ok |
| **`MB_PERF` 是更权威的抓手** | 建议真机取证改为看每秒一条的 `frames=/fails=/fps=`，而不是数 30 次/秒的 `NO_BUFFER_AVAILABLE` |
| AVD 环境下本 APK 触发整机冻结 | **不是真机结论**，仅记录为环境差异；真机同 sha256 可正常走完 Vulkan 初始化 |

---

## 8. 原始数据文件清单

| 文件 | 大小 | 说明 |
|---|---|---|
| `t15-logcat-stream.txt` | 107,761 B / 643 行 | **核心证据**：冷启动前开始流式抓取，完整覆盖到冻结瞬间 |
| `shot-control.png` | **1,376,959 B** | **有效 PNG，1080x2400**。应用**从未启动**时抓的对照截图，证明 AVD 截图通道与 SwiftShader 桌面合成正常 |
| `shot.png` | **0 B** | 应用启动后 8 s 截图，客户机已冻结，无输出 → **Q3 未取得** |
| `T15-AVD-RENDER-LOOP.md` | 17,659 B | 本报告 |

### 8.1 采集方法的一处自我更正（值得记录）

第一次用 `adb exec-out screencap -p > shot.png` 在 PowerShell 5.1 下保存，**PowerShell 的 `>` 重定向按 UTF-16LE 写入**，导致文件头变成 `FF FE 52 58 4E 00 47 00 ...`（`RXN\0G\0`），PNG 签名 `89 50 4E 47` 被彻底破坏。正确做法是 **`ProcessStartInfo` + `StandardOutput.BaseStream` 直接取二进制**，或 `cmd /c ... > file`。**后续任何二进制产物（截图/录屏/dump）都不得用 PowerShell `>` 重定向。**

---

## 9. 一句话总结

> 在 AVD `dsh-e-verify`（API 36 / x86_64 / SwiftShader）上，**本 APK 在 `surfaceCreated` 之后 26 ms 的 Vulkan 初始化阶段触发整机冻结**，从未进入渲染循环（`[native]` 错误回调 0 次 = `render_frame` 三个候选失败出口全部未触发；真答案是"循环没跑到"）。因此 **Q2 的 `NO_BUFFER_AVAILABLE` 计数=0 属证据不足（未出帧），Q3 画面截图未取得**，**显存相关问题 AVD 完全不能测，待真机空闲后补验**。对照实验（不启动应用 / SystemUI 走 skiavk）证明冻结由本应用触发，但同一 sha256 在真机上能走完 Vulkan 初始化，故这是**环境差异**而非应用缺陷结论。