# 判断真机 XCD1205AF826201978 是否正被人使用。
# 输出一行判定：FREE / BUSY <原因>。退出码 0=FREE，1=BUSY，2=设备不在线。
#
# 只读：全部是 dumpsys / getprop / top 查询，不安装、不启动、不改设置、不抓日志。
#
# 判据设计说明（踩过的坑，别改回去）：
#   这块设备的开发者选项开了 stay_on_while_plugged_in=15 且常年插电，
#   所以**屏幕亮着 12 小时不灭是常态**，"Awake" 不能当作"有人在用"。
#   同理，前台挂着别的应用也不等于在用——可能是昨夜没收的现场。
#   真正的判据是「有没有人在动它」：画面是否在刷新、前台进程是否在耗 CPU。
#   只有「画面静止 且 前台进程 CPU≈0」才判 FREE。

param(
    [string]$Serial = 'XCD1205AF826201978',
    [int]$IdleSeconds = 6             # 画面静止观察窗口
)

$ErrorActionPreference = 'SilentlyContinue'

function Q([string]$cmd) {
    return (& adb -s $Serial shell $cmd 2>$null) -join "`n"
}

# --- 0. 设备在线？ ---------------------------------------------------------
$dev = (& adb devices 2>$null) | Select-String "^\s*$([regex]::Escape($Serial))\s+device"
if (-not $dev) {
    Write-Output "OFFLINE 设备不在 adb devices 里（或被占用 offline/unauthorized）"
    exit 2
}

# --- 1. 息屏 = 一定没人 ----------------------------------------------------
$power = Q 'dumpsys power'
if ($power -notmatch 'mWakefulness=Awake') {
    Write-Output "FREE 屏幕已熄灭"
    exit 0
}

# --- 2. 锁屏 = 没人 --------------------------------------------------------
$win = Q 'dumpsys window'
if ($win -match 'isKeyguardShowing=true') {
    Write-Output "FREE 亮屏但锁屏中"
    exit 0
}

# --- 3. 前台是谁 -----------------------------------------------------------
$act = Q 'dumpsys activity activities'
$top = ''
if ($act -match 'topResumedActivity=ActivityRecord\{\S+\s+u0\s+([^\s\}]+)') { $top = $Matches[1] }
$pkg = ($top -split '/')[0]
$isOurs = $pkg -eq 'com.magicblocks.pad'

# --- 4. 有没有人在动：画面刷新 ---------------------------------------------
$l1 = Q 'dumpsys SurfaceFlinger --latency'
Start-Sleep -Seconds $IdleSeconds
$l2 = Q 'dumpsys SurfaceFlinger --latency'
$moving = ($l1 -ne $l2)
if ($moving) {
    Write-Output "BUSY 画面正在刷新（有人在操作），前台=$top"
    exit 1
}

# --- 5. 有没有人在动：前台进程的 CPU ---------------------------------------
# top 的 %CPU 列取前台包那条；行内匹配包名，避免解析错列。
$cpu = -1.0
$topOut = Q "top -n 1 -b -o PID,USER,%CPU,CMDLINE 2>/dev/null | grep $pkg"
if ($topOut -match '^\s*\d+\s+\S+\s+([\d.]+)\s') { $cpu = [double]$Matches[1] }

# 阈值 5%：完全静止的挂在后台的界面通常 0.0；真在画/在滚会明显高于此。
if ($cpu -ge 5.0) {
    Write-Output "BUSY 前台进程在耗 CPU（${cpu}%），前台=$top"
    exit 1
}

if ($isOurs) {
    Write-Output "FREE 前台是我们的应用且画面静止（CPU=${cpu}%），可直接复测"
    exit 0
}

Write-Output "FREE 画面静止 ${IdleSeconds}s 且前台进程 CPU=${cpu}%（前台=$top，像是挂着没收的现场）"
exit 0