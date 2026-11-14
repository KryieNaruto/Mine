# 运行 MagicBlocks 测试（自动配置 SwiftShader ICD）
#
# 为什么需要这个脚本:
#   以管理员身份运行时,Vulkan loader **忽略** VK_DRIVER_FILES / VK_ICD_FILENAMES,
#   只认注册表 HKLM\SOFTWARE\Khronos\Vulkan\Drivers。若 SwiftShader 的注册项
#   丢失(换盘符、重装依赖、从别的机器 clone),所有需要设备能力的测试会一起
#   失败并报「require_software_rasterizer=true 但没有软件光栅设备」——
#   这看起来像代码 bug,其实是环境问题,极易误判。
#
# 本脚本在**子进程环境**里设置 VK_DRIVER_FILES 后跑 ctest,不写注册表、
# 不需要管理员权限,也不污染当前 shell。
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

# ---- 定位 SwiftShader ICD JSON ----
#
# 候选顺序（2026-11-14 t21）：**稳定路径优先**。
#   captain 本轮已把 SwiftShader 落到 third_party\_install\swiftshader\ 并修好注册表，
#   旧脚本只认 swiftshader-master-*\ 下的两个路径（本机只有 .disabled），因此永远走
#   到最后的递归兜底 —— 而兜底可能捡到 .disabled 目录，那个 ICD 指向的 .dll 并不存在。
$icd = $null
$candidates = @(
  (Join-Path $repo 'third_party\_install\swiftshader\vk_swiftshader_icd.json'),
  (Join-Path $repo 'third_party\_install\swiftshader\release\vk_swiftshader_icd.json'),
  (Join-Path $repo 'third_party\_install\swiftshader-master\release\vk_swiftshader_icd.json'),
  (Join-Path $repo 'third_party\_install\swiftshader-master-windows-release\vk_swiftshader_icd.json')
)
foreach ($c in $candidates) {
  if (Test-Path $c) { $icd = (Resolve-Path $c).Path; break }
}
if (-not $icd) {
  # 兜底：递归找，但**排除 .disabled** —— 那样命中的是"曾经禁用过"的残留，
  # ICD 里写的 library_path 指向的 dll 往往已不在，设了反而让 loader 起不来。
  $found = Get-ChildItem -Path (Join-Path $repo 'third_party\_install') -Recurse `
             -Filter 'vk_swiftshader_icd.json' -ErrorAction SilentlyContinue |
           Where-Object { $_.FullName -notmatch '\.disabled' } |
           Select-Object -First 1
  if ($found) { $icd = $found.FullName }
}
if (-not $icd) {
  Write-Error "找不到 vk_swiftshader_icd.json;请先跑 tools\build-deps.py 拉取 swiftshader"
}

# ★ 不要强制覆盖用户/注册表已经安排好的 ICD：
#   本机 HKLM\SOFTWARE\Khronos\Vulkan\Drivers 已指向稳定路径，正常情况下**不需要**
#   设 VK_ICD_FILENAMES。只有在调用方**没有**显式指定时才补上，否则会把别人特意
#   选定的驱动悄悄换掉（尤其是有真机 GPU 时，那会让测试跑在软件光栅上还以为正常）。
if ($env:VK_DRIVER_FILES -or $env:VK_ICD_FILENAMES) {
  Write-Host "沿用调用方已设置的 Vulkan ICD: $(if ($env:VK_DRIVER_FILES) { $env:VK_DRIVER_FILES } else { $env:VK_ICD_FILENAMES })"
} else {
  $env:VK_DRIVER_FILES = $icd
  $env:VK_ICD_FILENAMES = $icd
  Write-Host "SwiftShader ICD: $icd"
}

$exe = Join-Path $buildDirPath 'magicblocks_test.exe'
if (-not (Test-Path $exe)) {
  Write-Error "测试可执行文件不存在: $exe (用 -BuildFirst 先构建，或用 -BuildDir 指定自己的构建目录)"
}

$argsList = @()
if ($Filter) { $argsList += "--gtest_filter=$Filter" }
& $exe @argsList
exit $LASTEXITCODE
