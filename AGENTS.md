# Mine 工作区全局规则

本文件是 Mine 工作区的项目级全局规则，作用于 `E:\workspace\myspace\Mine` 及其所有子目录（HelloAndroid、MagicBlocks、EasyPainter、StickyNotes、chandao 等）。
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

**判定「空闲」的证据——必须用 `tools/check-device-free.ps1`，不要自己拼判据**：

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File .\tools\check-device-free.ps1
# exit 0 = FREE 可用；exit 1 = BUSY 有人在用；exit 2 = 设备不在线
```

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
   - 优先复用已有 AVD；没有可用 AVD 时，用命令行创建临时 AVD 并启动：
     ```
     # 列出可用的系统镜像（按本机 SDK 实际版本选择）
     sdkmanager --list_installed | findstr system-images
     # 创建 AVD（<api> 与 <arch> 以本机已安装的 system image 为准，例如 35;google_apis;x86_64）
     avdmanager create avd -n dsh-verify-api<api> -k "system-images;android-<api>;google_apis;<arch>" -d pixel_6 --force
     # 启动（无需窗口时可加 -no-window；有窗口更便于截图确认）
     emulator -avd dsh-verify-api<api> -no-snapshot-save -no-boot-anim -gpu swiftshader_indirect &
     adb wait-for-device
     adb shell 'while [ "$(getprop sys.boot_completed)" != "1" ]; do sleep 1; done'
     ```
   - 虚拟设备一律**不复用真机序列号**，用 `adb -s emulator-5xxx` 显式指定，避免误操作真机；
   - **AVD 的镜像与数据目录必须放在非 C 盘**（默认在 `%USERPROFILE%\.android\avd`，即 C 盘，会持续吞掉系统盘空间）。创建前先设 `ANDROID_AVD_HOME` 与 `ANDROID_EMULATOR_HOME` 到非系统盘，例如：
     ```powershell
     $env:ANDROID_AVD_HOME="E:\Android\avd"
     $env:ANDROID_EMULATOR_HOME="E:\Android\emulator"
     New-Item -ItemType Directory -Force -Path $env:ANDROID_AVD_HOME,$env:ANDROID_EMULATOR_HOME | Out-Null
     ```
     已存在的 C 盘 AVD 若需继续使用，用 `avdmanager` 迁移或重建，**不要**用符号链接蒙混（emulator 对 AVD 目录做真实路径校验，链接会导致启动失败）；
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

## 规则索引

| 编号 | 规则 |
|---|---|
| 1 | （待补充） |
| 2 | （待补充） |
| 3 | （待补充） |
| 4 | 真实设备被占用时，考虑启动 Android Studio 的虚拟设备（AVD）验证结果 |
| 5 | UI 实现不使用说明性灰色小字或注释，改用 UI 与布局表达说明性功能 |
| 6 | （待补充） |
| 7 | （待补充） |
| 8 | （待补充） |

> 说明：本工作区此前没有 `AGENTS.md`，规则位置按用户编号直接对应，未使用的编号保留占位，新增规则时按编号插入即可；每次改动会由 DSH 在下一次请求时自动发现并注入。
