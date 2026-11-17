# 运行 MagicBlocks 测试
#
# 只接受硬件 Vulkan 设备。本项目**不做软件光栅回退**：找不到硬件设备时这里
# 直接失败退出，而不是让需要设备能力的用例跑到 CPU 光栅上、把结果伪装成通过。
#
# 本脚本不设置 VK_DRIVER_FILES / VK_ICD_FILENAMES，也不写注册表——用哪块
# GPU 由本机 loader 的正常发现机制决定，测试脚本不替调用方做选择。
#
# 用法:
#   powershell -NoProfile -ExecutionPolicy Bypass -File .\MagicBlocks\tools\run_tests.ps1
#   powershell ... -File .\MagicBlocks\tools\run_tests.ps1 -Filter 'Pool.*'
#   powershell ... -File .\MagicBlocks\tools\run_tests.ps1 -BuildFirst
#   powershell ... -File .\MagicBlocks\tools\run_tests.ps1 -BuildDir build-t21
param(
  [string]$Filter = "",
  [switch]$BuildFirst,
  # 构建目录。相对路径按 **MagicBlocks/** 解析(与 build.ps1 同口径);
  # 旧版本硬编码 build\,导致 teammates 用自己的 build-xxx 目录时永远找不到 exe。
  [string]$BuildDir = "build"
)

$ErrorActionPreference = 'Stop'

$toolsDir = $PSScriptRoot
$mb = Split-Path -Parent $toolsDir
$repo = Split-Path -Parent $mb

if ([System.IO.Path]::IsPathRooted($BuildDir)) {
  $buildDirPath = $BuildDir
} else {
  $buildDirPath = Join-Path $mb $BuildDir
}

if ($BuildFirst) {
  & (Join-Path $toolsDir 'build.ps1') -Target magicblocks_test -BuildDir $BuildDir
  if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
}

# ---- 硬件 Vulkan 设备检查 ----
#
# 注意 `2>&1` 的坑:vulkaninfo 会往 stderr 打 loader 的 WARNING(例如"某个 layer
# 重复")。在 $ErrorActionPreference='Stop' 下,这些改写成 error stream 的行会被
# 当成终止错误,让脚本在设备其实可用时直接挂掉。所以这里先把首选项退成
# 'Continue',读完再恢复 —— 不能靠 `2>$null`,那样会连真正的失败一起吞掉。
$vulkanInfo = Join-Path $env:SystemRoot 'System32\vulkaninfo-1-999-0-0-0.exe'
if (-not (Test-Path $vulkanInfo)) {
  $cmd = Get-Command 'vulkaninfo*' -ErrorAction SilentlyContinue | Select-Object -First 1
  if ($cmd) { $vulkanInfo = $cmd.Source }
}
if (-not (Test-Path $vulkanInfo)) {
  Write-Error "找不到 vulkaninfo;装 Vulkan SDK 后重试"
}

$previousEap = $ErrorActionPreference
$ErrorActionPreference = 'Continue'
try {
  $summary = & $vulkanInfo --summary 2>&1
} finally {
  $ErrorActionPreference = $previousEap
}
$devices = @($summary | Select-String -Pattern 'deviceType\s*=' | ForEach-Object { $_.Line.Trim() })
$hardware = @($devices | Where-Object { $_ -notmatch 'PHYSICAL_DEVICE_TYPE_CPU' })
if ($hardware.Count -eq 0) {
  Write-Error "未找到硬件 Vulkan 设备，本项目不提供软件光栅回退"
}
Write-Host "硬件 Vulkan 设备: $($hardware -join '; ')"

$exe = Join-Path $buildDirPath 'magicblocks_test.exe'
if (-not (Test-Path $exe)) {
  Write-Error "测试可执行文件不存在: $exe (用 -BuildFirst 先构建，或用 -BuildDir 指定自己的构建目录)"
}

$argsList = @()
if ($Filter) { $argsList += "--gtest_filter=$Filter" }
& $exe @argsList
exit $LASTEXITCODE
