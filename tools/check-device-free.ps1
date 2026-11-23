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
#
# 2026-11-20 二次修正（假 FREE 事故）：
#   成员报告 com.dsh.pbrviewer 连续 4 次 top 读到 22.2/25.9/25.9/48.1 %CPU，
#   本脚本却返回 FREE —— 单次采样正好落在两次忙之间。
#   现改为多次采样（默认 6 次 × 4 秒，丢弃首帧预热）取最小值判定。

param(
    [string]$Serial = 'XCD1205AF826201978',
    [int]$IdleSeconds = 6,            # 画面静止观察窗口
    [int]$CpuSamples = 6,             # CPU 采样次数（第 1 次丢弃预热）
    [int]$CpuIntervalSec = 4          # 采样间隔秒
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

# --- 1. 息屏 = 没人，但**不能测** ------------------------------------------
# 【2026-11-23 修正之 5 —— 由 vram-hunter 在 t20 发现】
# 旧代码写 `FREE 屏幕已熄灭; exit 0`，方向错了。熄屏时确实没人在用，
# 但熄屏会**改变图形内存读数**，测出来的数是假的：
#   实测 GL mtrack 1,740,936 KB（熄屏） vs 4,600,332 KB（正常），差 62%；
#   EGL mtrack 直接为空。
# 成因合理：熄屏后合成停止、交换链可被驱动回收，这不是"省了"，是"没在画"。
# v8/v9 两轮真机测量即受此影响。
# 退出码 3 = LOCKED：需要先点亮屏幕再测。
$power = Q 'dumpsys power'
$wake = ''
if ($power -match 'mWakefulness=(\w+)') { $wake = $Matches[1] }
if ($wake -ne 'Awake') {
    Write-Output "LOCKED 屏幕已熄灭（mWakefulness=$wake）：没人占用，但熄屏会让 GL/EGL 读数失真，需先点亮再测"
    exit 3
}

# --- 2. 锁屏 / 通知栏遮罩 = 不能测渲染，但不是"有人在用" --------------------
# 【2026-11-20 修正之 3 —— 由 vram-hunter 在 t20 发现】
# 锁屏时 top 显示 783% idle、所有进程 CPU=0.0，本脚本会判 FREE。
# 但锁屏的机器**测不了渲染**：
#   NotificationShade 遮住 Activity ⇒ surfaceCreated 从不触发
#   ⇒ 渲染线程不启动 ⇒ 要么一条 MB_PERF 都没有，要么 msaa=1（0x0 回落）。
# 实测样本：锁屏那一轮 frames=0 / fails=44 / fps=0.00 / msaa=1；
#          wm dismiss-keyguard 后同一 APK 立刻 fails=0 / fps≈50 / msaa=4。
#
# 注意：isKeyguardShowing 可能是 false 而 mCurrentFocus 仍是 NotificationShade
# （实测就是这种情况），**所以两条都要查**。
# 退出码 3 = 锁屏/遮罩：机器没人在用，但需要先解锁才能测量。
$focus = ''
$win = Q 'dumpsys window'
if ($win -match 'mCurrentFocus=Window\{\S+\s+u0\s+([^\s\}]+)') { $focus = $Matches[1] }

if ($win -match 'isKeyguardShowing=true') {
    Write-Output "LOCKED 锁屏中：没人占用，但需先解锁才能测渲染（focus=$focus）"
    exit 3
}
if ($focus -match 'NotificationShade') {
    Write-Output "LOCKED 通知栏/锁屏遮罩占焦点：surfaceCreated 不会触发，需先解锁（focus=$focus）"
    exit 3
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

# 【2026-11-20 修正之 2】只取一次 top 会被骗（成员实测该 app 22~48% CPU，本脚本却 FREE）。
# 更隐蔽的坑：`grep <pkg>` 在设备上会命中 **三条** ——
#   1) grep 自己的进程（0.0%）
#   2) 目标 app 行
#   3) `/system/bin/sh -c ... grep ...` 行
# 原来用 `-match` 只匹配「第一行」，拿到的正是 grep 自己的 0.0% ⇒ 永远 FREE。
# 现在：把 grep 限定在行尾（pkg 必须位于行末，即 CMDLINE 恰为包名），
# 再对结果逐行取 %CPU 的最大值，杜绝匹配到 shell/grep 自身。
$cpus = @()
for ($i = 0; $i -lt $CpuSamples; $i++) {
    # 行末锚定：CMDLINE 列正好是包名，排除 `grep xxx` 与 `sh -c ... grep xxx`
    $topOut = Q "top -n 1 -b -o PID,USER,%CPU,CMDLINE 2>/dev/null | grep '$pkg$'"
    $vals = @()
    foreach ($line in ($topOut -split "`n")) {
        if ($line -match '^\s*\d+\s+\S+\s+([\d.]+)\s+\S+$') { $vals += [double]$Matches[1] }
    }
    if ($vals.Count -gt 0 -and $i -ge 1) { $cpus += ($vals | Measure-Object -Maximum).Maximum }
    if ($i -lt $CpuSamples - 1) { Start-Sleep -Seconds $CpuIntervalSec }
}
$cpu = -1.0
$cpuNote = 'n/a'
if ($cpus.Count -gt 0) {
    $cpuMax = ($cpus | Measure-Object -Maximum).Maximum
    # 【2026-11-23 修正之 4】原来取 Minimum，是错的：
    # 实测样本 [107, 0, 74, 59.2, 48.1] 里有**一个** 0（应用在两次忙之间打盹），
    # Minimum=0 ⇒ 判 FREE，而该应用实际在持续渲染 48~107% CPU。
    # 反之取 Maximum 也错：一次瞬时尖峰（如切前台那一下 107%）会把一台真空闲的机器判 BUSY。
    # 正解取**中位数**：对偶发打盹和偶发尖峰都稳健。
    $sorted = $cpus | Sort-Object
    $n = $sorted.Count
    if ($n % 2 -eq 1) {
        $cpu = $sorted[[int](($n - 1) / 2)]
    } else {
        $cpu = ($sorted[$n / 2 - 1] + $sorted[$n / 2]) / 2.0
    }
    $cpuNote = "median=${cpu}% max=${cpuMax}% n=$n [$($cpus -join ',')]"
}

# 阈值 5%：完全静止的挂在后台的界面通常 0.0；真在画/在滚会明显高于此。
if ($cpu -ge 5.0) {
    Write-Output "BUSY 前台进程在耗 CPU（${cpuNote}），前台=$top"
    exit 1
}

if ($isOurs) {
    Write-Output "FREE 前台是我们的应用且画面静止（CPU $cpuNote），可直接复测"
    exit 0
}

Write-Output "FREE 画面静止 ${IdleSeconds}s 且前台进程 CPU 低（$cpuNote；前台=$top，像是挂着没收的现场）"
exit 0