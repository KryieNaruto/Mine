---
name: device-connect
description: 往真机装 MagicBlocks APK / 截图 / logcat / 判断设备是否空闲前必读。当前环境为 Ubuntu 24.04 原生，adb 在 Android SDK 内；讲清设备归属判据、显式 -s、AVD 兜底，以及 Windows/WSL/跳板旧通道只作历史参考。
---

# 真机通道：Ubuntu 原生 adb

**触发**：要装机 / 截图 / 取 logcat；`adb devices` 看不到 `XCD1205AF826201978`；
通道报 `protocol fault`；拿不准该走哪条通道。

## 0. 三条不可动摇

- **设备归属看序列号**：Mine 的真机 = **`XCD1205AF826201978`**（`MDP1221_CN`）。
  `adb devices` 里列出来的不是它 → **停下如实上报**，不要换端口去凑一个能用的设备。
- **严禁 15037**：那是另一个用户 `liyang` 的转发，后面是**另一台同型号同屏参平板**
  （`SOJBFM4PWSGMIVIF`）。当前 Ubuntu 原生环境不使用这条转发；照抄 `-P 15037`
  会在别人的设备上装包/截图，**全程不报错**。
- **截图/测试数据留在本机**：截图用
  `exec-out screencap -p > /tmp/x.png` 直接落本机，不往其他机器搬。

## 1. 当前环境与 adb

- 系统：**Ubuntu 24.04.2 LTS（x86_64）**。
- Android SDK：`ANDROID_HOME=/home/qiansenwei/Android/Sdk`，`adb` 已在 `PATH`
  （完整路径 `$ANDROID_HOME/platform-tools/adb`）。
- 已装：`adb` + Android SDK/NDK、`java`、`gradle`。
- `cmake` 4.5.1 / `ninja` 1.13.2 已由 pipx 提供（`~/.local/bin`），版本兼容性以实测为准。
- **当前未安装（迁移待补齐）**：`emulator`、system image、SDK 内的 CMake 3.31.12，
  以及桌面构建用的 Vulkan SDK、`pwsh`。

```bash
ADB="${ANDROID_HOME:-$HOME/Android/Sdk}/platform-tools/adb"
$ADB devices -l        # 期望：XCD1205AF826201978  device  product:MDP1221_CN
```

常用命令（**一律 `-s` 显式指定**，避免误操作其他已连接设备）：

```bash
$ADB -s XCD1205AF826201978 install -r -t \
  /home/qiansenwei/workspace/Mine/MagicBlocks/android/app/build/outputs/apk/debug/app-debug.apk
$ADB -s XCD1205AF826201978 logcat -c
$ADB -s XCD1205AF826201978 shell am start -n com.magicblocks.pad/.MainActivity
$ADB -s XCD1205AF826201978 shell pidof com.magicblocks.pad
$ADB -s XCD1205AF826201978 exec-out screencap -p > /tmp/mb_dev.png
$ADB -s XCD1205AF826201978 logcat -d | grep -E "FATAL|ANR|MB_PERF"
```

## 2. 装机前：设备是否空闲（当前阻塞）

`tools/check-device-free.ps1` 是历史 Windows/PowerShell 实现。当前环境**未安装 PowerShell
（迁移待补齐）**，脚本暂不可运行。其判定契约不变：

```text
exit 0 = FREE 可用；exit 1 = BUSY 有人在用；exit 2 = 设备不在线；exit 3 = LOCKED 锁屏/遮罩
```

- 用户**明确要求"装到真机"** → 按用户指令执行，装机本身无副作用。
- 只是"顺手验证一下" → 需要先有可运行的空闲判定；**当前按阻塞上报**，
  不得用单次 `adb` 读数自行放行（AGENTS 规则 7：单点证据不得下结论）。
- 真机被占用时走 AVD；AVD 当前也不可用，见下一节。

## 3. AVD 兜底（当前阻塞）

当前环境**未安装 `emulator` 与任何 system image（迁移待补齐）**，无法创建/启动 AVD。
补齐后按以下方式执行：

```bash
# 列出可用系统镜像（按本机 SDK 实际版本选择）
sdkmanager --list_installed | grep system-images

# 创建 AVD（<api>/<arch> 以本机已装 system image 为准）
avdmanager create avd -n dsh-verify-api<api> \
  -k "system-images;android-<api>;google_apis;<arch>" -d pixel_6 --force

# 启动；AVD 数据默认在 $HOME/.android/avd，可显式指定到大容量分区
export ANDROID_AVD_HOME="$HOME/.android/avd"
export ANDROID_EMULATOR_HOME="$HOME/.android/emulator"
emulator -avd dsh-verify-api<api> -no-snapshot-save -no-boot-anim -gpu swiftshader_indirect &
adb wait-for-device
adb shell 'while [ "$(getprop sys.boot_completed)" != "1" ]; do sleep 1; done'
```

- 虚拟设备一律**不复用真机序列号**，用 `adb -s emulator-5xxx` 显式指定。
- 汇报中标注验证载体是 AVD，并给出 AVD 名称、system image、API/ABI、GPU 模式。

## 4. 构建 → 装机 → 核验

**当前构建仍被工具链阻塞**：桌面构建缺 Vulkan SDK；Android 构建的 AGP 在
`build.gradle` 中指定 `version '3.31.12'`，SDK 内该版本当前未安装。补齐前只能做
adb 侧检查，不能产出新 APK。

补齐后：

```bash
# 1) 桌面构建 / 测试
source .user-deps/env.sh    # 先补齐工具链并 source
cmake -S MagicBlocks -B MagicBlocks/build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build MagicBlocks/build
ctest --test-dir MagicBlocks/build --output-on-failure

# 2) APK（只支持 assembleDebug；assembleRelease 必失败，见 AGENTS 规则 6）
cd MagicBlocks/android
bash gradlew assembleDebug
#    产物：android/app/build/outputs/apk/debug/app-debug.apk

# 3) 装机 → 启动 → 截图（见 §1 常用命令）
```

- 桌面 `EXITCODE=0` **不能**当作"可上真机"的证据：`#if defined(__ANDROID__)` 块在桌面
  GCC/g++ 下整块被预处理掉。改到 `__ANDROID__` / `<android/log.h>` / Kotlin / JNI
  必须跑 `assembleDebug`。
- 改头文件后建议 clean rebuild，避免增量构建沿用旧对象。
- 装机后至少核对：`pidof` 有值、截图不是黑屏/白屏、logcat 无 `FATAL EXCEPTION`。
- `INSTALL_FAILED_UPDATE_INCOMPATIBLE` = 新旧包签名不一致（`~/.android/debug.keystore` 被重建），
  只能卸载重装 —— **先问用户**，卸载会清掉设备上的工程数据。

## 5. 历史通道（已不适用于当前环境）

以下内容是迁移前 Windows/WSL 环境的记录，**不要照抄**：

- WSL 里用 `adb.exe` 直连 Windows 的 adb server，APK 传 Windows 路径（`E:\...`）或 UNC；
  `adb.exe` 不认 `/mnt/e/...`。当前 Ubuntu 原生 `adb` 直接使用 Linux 路径。
- 远程/跳板机通过 `ssh -L 127.0.0.1:15038:127.0.0.1:5038 win-office-ssh` 访问真机；
  当前环境不依赖该别名。
- 迁移前存在 Linux 工作区与 Windows `E:\workspace\myspace\Mine` 两份仓库，编译在 Windows 侧做；
  当前只有 Ubuntu 工作区，编译与测试都在本机。