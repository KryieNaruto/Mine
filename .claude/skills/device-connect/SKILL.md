---
name: device-connect
description: 往真机装 MagicBlocks APK / 截图 / logcat / 判断设备是否空闲前必读。讲清本机 WSL 与远程跳板两种环境各自怎么访问真机、为什么这台 WSL 上 `win-office-ssh` 不成立、`adb.exe` 不认 WSL 路径这类坑，以及 AVD 兜底与设备归属判据。
---

# 真机通道：先认清你在哪个环境，再动手

**触发**：要装机 / 截图 / 取 logcat；`adb devices` 看不到 `XCD1205AF826201978`；
通道报 `protocol fault`；拿不准该用 `win-office-ssh` 还是 `adb.exe`。

## 0. 三条不可动摇

- **设备归属看序列号**：Mine 的真机 = **`XCD1205AF826201978`**（`MDP1221_CN`）。
  `adb devices` 里列出来的不是它 → **停下如实上报**，不要换端口去凑一个能用的设备。
- **严禁 15037**：那是另一个用户 `liyang` 的转发，后面是**另一台同型号同屏参平板**
  （`SOJBFM4PWSGMIVIF`）。照抄 `-P 15037` 会在别人的设备上装包/截图，**全程不报错**。
- **不往 Windows 搬 apk / 截图 / 测试数据**：截图用
  `exec-out screencap -p > /tmp/x.png` 直接落本机；`D:\workspace` 不留临时件。

## 1. 先判环境（两条命令）

```bash
hostname; wslinfo --networking-mode 2>/dev/null; echo "INTEROP=$WSL_INTEROP"
```

| 看到 | 你在哪 | 用什么 |
|---|---|---|
| `H104003186` + `nat` | Windows 本机的 WSL | **`adb.exe` 直连**，不建任何通道 |
| 其它主机名 / 无 `wslinfo` | 远程 / 跳板机 | `ssh -L 127.0.0.1:15038:127.0.0.1:5038 win-office-ssh` |

`win-office-ssh` 这个别名**只在跳板机上成立**。在这台 WSL 上直接执行会报
`Could not resolve hostname win-office-ssh`（2026-11-30 实测）——不是网络坏了，是别名根本不存在。

WSL 里 `cmd.exe` / `powershell.exe` 若报 `Invalid argument`，先补 interop：

```bash
export WSL_INTEROP=/run/WSL/$(ls /run/WSL | head -1)
```

## 2. 环境 A：WSL（就在 Windows 本机里）

设备由 **Windows 的 adb server** 管，直接从 WSL 执行 `adb.exe` 即可：

```bash
ADB=/mnt/c/Users/Administrator/AppData/Local/Android/Sdk/platform-tools/adb.exe
$ADB devices -l        # 期望：XCD1205AF826201978  device  product:MDP1221_CN
```

常用命令（**一律 `-s` 显式指定**，这台机器上同时挂着别人的 `emulator-5554` 与 `312f0c33`）：

```bash
$ADB -s XCD1205AF826201978 install -r -t 'E:\workspace\myspace\Mine\MagicBlocks\android\app\build\outputs\apk\debug\app-debug.apk'
$ADB -s XCD1205AF826201978 logcat -c
$ADB -s XCD1205AF826201978 shell am start -n com.magicblocks.pad/.MainActivity
$ADB -s XCD1205AF826201978 shell pidof com.magicblocks.pad
$ADB -s XCD1205AF826201978 exec-out screencap -p > /tmp/mb_dev.png
$ADB -s XCD1205AF826201978 logcat -d | grep -E "FATAL|ANR|MB_PERF"
```

**坑（2026-11-30 实测）**：`adb.exe` 是 Windows 进程，**不认 `/mnt/e/...` 这类 WSL 路径**：

```
adb.exe: failed to stat /mnt/e/workspace/.../app-debug.apk: No such file or directory
```

要么传 **Windows 路径**（`E:\...`；APK 本来就在 Windows 侧构建），要么用 UNC：
`\\wsl.localhost\Ubuntu-24.04\home\<you>\...\x.apk`。

> WSL 里**不要**再建 15038 转发：`adb.exe` 走的就是 Windows 本机 5038，多一层转发只会与
> WSL 本地 adb server 抢端口（表现为 `protocol fault (couldn't read status)`）。

## 3. 环境 B：远程 / 跳板机

```bash
fuser -k 15038/tcp 2>/dev/null        # ⚠ 别用 pkill -f：命令行里就含端口串，会连自己这条 shell 一起杀
ssh -o BatchMode=yes -o ExitOnForwardFailure=yes -fNT \
    -L 127.0.0.1:15038:127.0.0.1:5038 win-office-ssh
adb -P 15038 devices -l               # 期望 XCD1205AF826201978（MDP1221_CN）
adb -P 15038 install app-debug.apk    # apk 需先已在跳板机本机
```

通道断了（15038 消失 / `protocol fault`）→ 重跑上面两条即可；**如实上报**，不要退回
"把文件搬到 Windows"的老路。

## 4. 装机前：设备是否空闲（AGENTS 规则 4）

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File .\tools\check-device-free.ps1
# exit 0 FREE / 1 BUSY / 2 不在线 / 3 LOCKED（锁屏或通知栏遮罩，测不了渲染）
```

- 用户**明确要求"装到真机"** → 按用户指令执行，装机本身无副作用。
- 只是"顺手验证一下" → 先跑这条；`1`/`3` 停手并保留已采集数据。
- 真机被占用时走 AVD：`E:\workspace\t52-mkavd.cmd` 建、`E:\workspace\t52-avd.cmd` 起
  （端口 5556）；AVD 上 **不复用真机序列号**，一律 `-s emulator-5556` 显式指定。

## 5. 构建 → 装机 → 核验

```bash
# 1) 桌面构建 / 测试（Windows 侧仓库 E:\workspace\myspace\Mine\MagicBlocks）
cmd.exe /c "E:\workspace\t52-build.cmd"                 # 增量
cmd.exe /c "E:\workspace\t52-build-full.cmd"            # clean-first：改头文件 / shader 后必须
cmd.exe /c "cd /d E:\workspace\myspace\Mine\MagicBlocks && build-main\magicblocks_test.exe --gtest_filter=ui_Offscreen.*"

# 2) APK（只支持 assembleDebug；assembleRelease 必失败，见 AGENTS 规则 6）
cmd.exe /c "E:\workspace\t52-apk.cmd assembleDebug"
#    产物：android/app/build/outputs/apk/debug/app-debug.apk

# 3) 装机 → 启动 → 截图
```

- 桌面 `EXITCODE=0` **不能**当作"可上真机"的证据：`__ANDROID__` 块在 MSVC 下整块被预处理掉。
  改到 `__ANDROID__` / `<android/log.h>` / Kotlin / JNI 必须跑 `assembleDebug`。
- Windows 增量构建**不跟踪头依赖**（`.ninja_deps` 基本为空）：改了
  `shaders/generated/*.h` 之类的头必须 `--clean-first`，否则约 40 个 TU 仍是旧 ABI，
  表现为 200+ 失败与大量 `SEH 0xc0000005`——**不是源码 bug**。
- 装机后至少核对：`pidof` 有值、截图不是黑屏/白屏、logcat 无 `FATAL EXCEPTION`。
- `INSTALL_FAILED_UPDATE_INCOMPATIBLE` = 新旧包签名不一致（`~/.android/debug.keystore` 被重建），
  只能卸载重装 —— **先问用户**，卸载会清掉设备上的工程数据。

## 6. 两份仓库的文件流

Linux 工作区 `/home/qiansenwei/workspace/Mine/Mine` 与 Windows `E:\workspace\myspace\Mine`
是**同一份内容的两份 git 仓库**（Windows 多 `third_party/_install`，`git status` 里的海量改动
多为 CRLF 噪声；HEAD 可能落后 Linux）。

- **编译一律走 Windows 侧**：改完 Linux 文件 → `cp` 到 Windows 对应路径 → 构建。
- 只用 `diff --strip-trailing-cr` 比较两边，避免 CRLF 假差异。
- 测试数据 / golden / 截图都留在 Linux 侧，别在 Windows 仓库里生成新文件。