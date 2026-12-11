# Mine 工作区全局规则

本文件是 Mine 工作区的项目级全局规则，作用于 `/home/qiansenwei/workspace/Mine` 及其所有子目录（HelloAndroid、MagicBlocks、EasyPainter、StickyNotes、chandao 等）。当前环境为 **Ubuntu 24.04.2 LTS（x86_64）**。
具体目录下若有自己的 `AGENTS.md`，更具体的规则优先；这些规则不覆盖系统、开发者或用户当次直接下达的指令。

---

## 规则 4：真实设备被占用时，改用 Android Studio 虚拟设备（AVD）验证

**触发条件**：需要做 Android 真机侧验证（安装 APK、`adb` 操作、跑 UI 用例、截图/录屏确认结果），而真实设备当前被占用、不可用。

**判定「被占用」的证据（满足任一即可，需在汇报中写明）**：
- `adb devices` 中该设备显示为 `offline` / `unauthorized` / 不出现；
- 设备 `ro.serialno` 与目标的期望序列号不一致，说明换了一台机器；
- `adb shell` 命令超时、`adb install` 报 `INSTALL_FAILED_USER_RESTRICTED` / `device offline` / `closed`；
- 设备被另一个进程或会话持有（同一条 USB/adb 通道上已有 `adb shell dumpsys` 卡住、`scrcpy` 占用等）；
- 同一时刻已有其他任务在跑同一台真机（AgentTeams 成员/子任务正在占用）。

**判定「空闲」的证据——`tools/check-device-free.ps1`（当前不可运行，迁移阻塞）**：

该脚本是历史 Windows/PowerShell 实现。当前 Ubuntu 环境**未安装 PowerShell（迁移待补齐）**，
因此 `tools/check-device-free.ps1` 暂不能执行。脚本固化的判定契约不变：

```text
exit 0 = FREE 可用；exit 1 = BUSY 有人在用；exit 2 = 设备不在线；exit 3 = LOCKED 锁屏/遮罩
```

在补齐 PowerShell 或把该脚本移植为原生 shell 之前，**设备空闲判定按阻塞上报**；
不得用单次 `adb` 读数自行放行（规则 7：单点证据不得下结论）。

**`exit 3` 同样必须停手**：锁屏/通知栏遮罩时机器没人在用，但**测不了渲染**——
`NotificationShade` 遮住 Activity ⇒ `surfaceCreated` 从不触发 ⇒ 渲染线程不启动，
表现为「一条 `MB_PERF` 都没有」或「`msaa=1`」（`rebuildSurface` 拿到 0×0 尺寸后回落 1x）。
解锁后再测。

> **这个脚本本身踩过四个坑，都已修，别改回去**（每个都曾产出过假数据）：
> 1. **`grep <pkg>` 会命中自己**：设备上返回三行——`grep` 自身（0.0%）、目标 app 行、
>    `sh -c ... grep` 行。用 `-match` 只匹配第一行 ⇒ 拿到 grep 的 0.0% ⇒
>    **只要包名存在就永远判 FREE**（必然误判，非偶发）。现已行末锚定 `grep '$pkg$'` 并逐行解析。
> 2. **单次采样**：会被采样间隙骗过。现已多次采样。
> 3. **锁屏判 FREE**：旧代码写 `FREE 亮屏但锁屏中; exit 0`，方向就是错的。现已 `exit 3`。
> 4. **用 `Minimum` 判 CPU**：样本 `[107, 0, 74, 59.2, 48.1]` 里那个孤立的 0 只是两次忙之间打盹，
>    `Minimum=0` ⇒ 判 FREE，而该应用实际持续 48~107%。**`Maximum` 同样错**（切前台一瞬的尖峰
>    会把真空闲机器判 BUSY）。**正解取中位数**，对偶发打盹和偶发尖峰都稳健。
>    看输出时认 `median=`；若看到 `min=` 说明跑的是旧脚本。
>
> 共同教训：**判据要能在真实噪声分布下成立，不能只看一个点。**

只读脚本，不安装不启动不改设置。**只有它 exit 0 才允许动真机；一旦 exit 1 立刻停手并保留已采集数据。**

> **踩过的坑，别改回去**：这台设备（`XCD1205AF826201978`）开发者选项开了
> `stay_on_while_plugged_in=15` 且常年插电，**屏幕可以连续亮 12 小时不熄**（实测 `mLastWakeTime`
> 距当时 43,281,716 ms）。所以：
> - **`mWakefulness=Awake` 不等于有人在用**；`isKeyguardShowing=false` 也不等于。
> - **前台挂着别人的应用也不等于在用**——可能是昨晚没关的现场。实测前台停在绘画 App 时
>   其 `%CPU = 0.0`、画面 6 秒零刷新、系统 781% 空闲，是彻底静止的机器。
> - 真正的判据只有两条：**画面是否在刷新** + **前台进程是否在耗 CPU**（阈值 5%）。
> - 反向同样要小心：**画面短暂静止也不等于没人用**，对方可能在阅读或等待。所以脚本要求
>   静止观察窗口内无刷新 + CPU 低，两者同时满足才判 FREE。

**满足触发条件时执行以下动作**：
1. **不要等真机、不要跳过验证**——改用 Android Studio 的 AVD 虚拟设备继续验证；
2. 选择 AVD：
   - 优先复用已有 AVD；当前环境**未安装 `emulator` 与任何 system image（迁移待补齐）**，
     补齐前无法创建/启动 AVD。补齐后按以下方式创建并启动：
     ```bash
     # 列出可用的系统镜像（按本机 SDK 实际版本选择）
     sdkmanager --list_installed | grep system-images
     # 创建 AVD（<api> 与 <arch> 以本机已安装的 system image 为准，例如 35;google_apis;x86_64）
     avdmanager create avd -n dsh-verify-api<api> -k "system-images;android-<api>;google_apis;<arch>" -d pixel_6 --force
     # 启动（无需窗口时可加 -no-window；有窗口更便于截图确认）
     emulator -avd dsh-verify-api<api> -no-snapshot-save -no-boot-anim -gpu swiftshader_indirect &
     adb wait-for-device
     adb shell 'while [ "$(getprop sys.boot_completed)" != "1" ]; do sleep 1; done'
     ```
   - 虚拟设备一律**不复用真机序列号**，用 `adb -s emulator-5xxx` 显式指定，避免误操作真机；
   - **AVD 的镜像与数据目录默认在 `$HOME/.android/avd`**（用户主目录分区）。如需放到大容量分区，创建前先设
     `ANDROID_AVD_HOME` 与 `ANDROID_EMULATOR_HOME`：
     ```bash
     export ANDROID_AVD_HOME="$HOME/.android/avd"
     export ANDROID_EMULATOR_HOME="$HOME/.android/emulator"
     mkdir -p "$ANDROID_AVD_HOME" "$ANDROID_EMULATOR_HOME"
     ```
     已存在的 AVD 若需迁移，用 `avdmanager` 重建，**不要**用符号链接蒙混（emulator 对 AVD 目录做真实路径校验，链接会导致启动失败）；
3. 在 AVD 上完成与真机等价的验证步骤：`adb install -r` → 启动 Activity → 用例/CLI 断言 → `adb exec-out screencap -p > shot.png` 截图留证；
4. 汇报中**明确标注验证载体是虚拟设备（AVD）而非真机**，并给出：AVD 名称、system image、Android API/ABI、GPU 模式（`swiftshader_indirect` 等）；
5. 如有已知的真机与虚拟设备差异（Vulkan 驱动、GPU 能力、权限弹窗、性能），**单独列出未覆盖项**，真机空闲后单独补验；
6. 虚拟设备完成验证后关闭并清理（`adb -s emulator-5xxx emu kill`；临时创建的 AVD 视情况 `avdmanager delete avd -n <name>`）。

**不予放行的情况**：设备被占用且本机无法启动任何 AVD（无 system image / 硬件虚拟化不可用 / emulator 启动失败）时，**不得以“验证通过”汇报**——如实报告阻塞原因、已尝试的 AVD 配置与失败日志，交由用户决定是等真机还是先补齐 AVD 环境（按「不回退原则」，应补齐环境走主路径，而不是跳过验证）。

---

## 规则 5：UI 实现不使用说明性灰色小字或注释

**适用范围**：所有 UI 实现工作（Android 原生 View/Compose、Web 前端、桌面端界面、原型图与截图稿）。

**硬性要求**：
- **不新增**说明性、辅助性的灰色小字（caption/hint/帮助文案、占位提示、灰色副标题、`#999`/`secondary` 色阶的补充说明、Toast 式提示等）；
- **不新增**界面内注释性的文字气泡、说明性标语、分隔线旁的注释文字；
- 说明性功能**必须靠 UI 与布局本身表达**——通过控件形态、层级、分组、间距、对齐、图标、状态、留白、视觉重心让用户"看得出"含义，而不是"读得到"解释。

**判断标准**：如果一段文字是在"解释界面在做什么/怎么用"，就该用布局与控件替掉它；如果它是内容本身（用户数据、标签名、必填标记），不算说明性小字。

**存量清理**：改动涉及到的界面，顺手移除其中已有的说明性灰色小字与注释；未涉及的界面不主动扩散改动范围。

---

## 规则 6：桌面构建绿 ≠ 可上真机；改到 Android 专属分支必须跑 NDK 构建

**适用范围**：`MagicBlocks` 等同时有「桌面（GCC/g++ + CMake）」与「Android（NDK/Gradle）」两条构建链的目录。

**硬性要求**：
- 任何改动涉及 `#if defined(__ANDROID__)` / `__ANDROID__` 块、`<android/log.h>`、
  `android/` 下的 Kotlin/Java、或 JNI 边界，**必须**额外执行：

  ```bash
  cd MagicBlocks/android
  bash gradlew clean assembleDebug
  ```

- **桌面 `EXITCODE=0` 不得作为"可上真机"的证据**，汇报里也不能这么写。

**为什么**：桌面 GCC/g++ 编译时 `#if defined(__ANDROID__)` 整块被预处理掉，
**里面写错的代码桌面根本编译不到**。实测事故：

```
vulkan_target.cpp:90: error: use of undeclared identifier 'ANDROID_LOG_WARN'
```

漏了 `#include <android/log.h>`。桌面两个目标 `EXITCODE=0` 全绿，NDK 直接编译失败。
成员据此曾声称"可上真机验证"，后自行撤回。

**顺带**：本项目只支持 `assembleDebug`，`assembleRelease` 必然失败——AGP 传
`CMAKE_BUILD_TYPE=RelWithDebInfo`，`MagicBlocks/CMakeLists.txt:21` 转小写得到
`relwithdebinfo`，而 `:59`/`:573` 在 `third_party/_install/{vma-v3.5.0,libtess2-v1.0.2}/`
下找不到该变体目录（只有 `release` 和 `debug`）⇒ `FATAL_ERROR`。

---

## 规则 7：单点证据不得下结论

**适用范围**：一切实测/取证工作（真机读数、性能数据、内存占用、崩溃归因、A/B 对比）。

**硬性要求**：
- **一次读数不能下结论**；结论必须来自至少两次独立、条件受控的测量，且差异能归因；
- 对比实验必须**同一构建、同一条件**，且先证明「控制组可复现」再谈「实验组变化」；
- 数据不自洽时（如分项之和与总量不符、某轮样本量与另一轮不同），**整组作废**，不得挑用；
- 汇报中必须区分**【已证实】**（有读数、可复现）与**【推断】**（未测、不得当结论用），
  已证实表里**不许残留已被推翻的条目**。

**为什么**：这个项目上一周出现过至少五例"单点证据导致错误结论"，全部被后续测量推翻：

| 错误结论 | 真相 |
|---|---|
| "4,061 MB 显存在驱动侧、应用侧无法溯源" | 只是我们自己的账本没算 VMA；VMA `BlockBytes` 恰好 640 MB |
| "改 googolplex 后渲染回归，`fails=44`" | 那次是锁屏，`surfaceCreated` 根本没触发；解锁后同一 APK `fails=0` |
| "`MB_PERF` 埋点不存在，全仓零命中" | 存在于 `EngineSurfaceView.kt:730`，grep 只扫了 C++ 目录 |
| "门禁脚本判 FREE，设备空闲" | `grep` 命中自己，**只要包名存在就永远 FREE** |
| "CPU 低 ⇒ 空闲" | `Minimum` 被偶发打盹骗过（样本 `[107,0,74,59.2,48.1]`） |

**共同模式：一个只能返回单一答案的探针。** 疑似"测量工具本身坏了"时，
**先用已知答案的样本回放一遍**，能区分「现场如此」与「工具如此」。

---

## 规则索引

| 编号 | 规则 |
|---|---|
| 1 | （待补充） |
| 2 | （待补充） |
| 3 | （待补充） |
| 4 | 真实设备被占用时，考虑启动 Android Studio 的虚拟设备（AVD）验证结果 |
| 5 | UI 实现不使用说明性灰色小字或注释，改用 UI 与布局表达说明性功能 |
| 6 | 桌面构建绿 ≠ 可上真机；改到 Android 专属分支必须跑 NDK 构建 |
| 7 | 单点证据不得下结论；区分【已证实】/【推断】，已证实表不许残留被推翻条目 |
| 8 | （待补充） |

> 说明：本工作区此前没有 `AGENTS.md`，规则位置按用户编号直接对应，未使用的编号保留占位，新增规则时按编号插入即可；每次改动会由 DSH 在下一次请求时自动发现并注入。
