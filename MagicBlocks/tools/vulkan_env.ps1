# 校验本机的 Vulkan 环境，只接受硬件 GPU。
# 用法:  . .\tools\vulkan_env.ps1     (注意前面的点,要在当前 shell 生效)
#
# 本项目不做软件光栅回退：没有可用的硬件 Vulkan 设备就直接失败，
# 而不是把测试悄悄跑到 CPU 上、让「跑绿了」变成假象。
#
# 本脚本不设置、不覆盖任何 ICD 选择变量，只读检验并报告结果。

$repo = Split-Path -Parent (Split-Path -Parent $PSScriptRoot)  # MagicBlocks\tools -> 仓库根

$vulkanInfo = Join-Path $env:SystemRoot 'System32\vulkaninfo-1-999-0-0-0.exe'
if (-not (Test-Path $vulkanInfo)) {
    $cmd = Get-Command 'vulkaninfo*' -ErrorAction SilentlyContinue | Select-Object -First 1
    if ($cmd) { $vulkanInfo = $cmd.Source }
}
if (-not (Test-Path $vulkanInfo)) {
    Write-Error "找不到 vulkaninfo;装 Vulkan SDK 后重试"
}

# 注意 `2>&1` 的坑:vulkaninfo 会往 stderr 打 loader 的 WARNING(例如"某个 layer
# 重复")。调用方若是 $ErrorActionPreference='Stop',这些行会被当成终止错误。
# 这里把首选项临时退成 'Continue',读完再恢复 —— 不用 `2>$null`,那样会连真正的
# 失败一起吞掉。
$previousEap = $ErrorActionPreference
$ErrorActionPreference = 'Continue'
try {
    $summary = & $vulkanInfo --summary 2>&1
} finally {
    $ErrorActionPreference = $previousEap
}
$devices = @($summary | Select-String -Pattern 'deviceType\s*=' | ForEach-Object { $_.Line.Trim() })

Write-Host "Vulkan 物理设备:"
$devices | ForEach-Object { Write-Host "  $_" }

$hardware = @($devices | Where-Object { $_ -notmatch 'PHYSICAL_DEVICE_TYPE_CPU' })
if ($hardware.Count -eq 0) {
    Write-Error "未找到硬件 Vulkan 设备，本项目不提供软件光栅回退"
}

Write-Host "验证: MagicBlocks\build\magicblocks-l0-cli.exe device"
