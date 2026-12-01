# MagicBlocks asset fetch: copy from RayTracing res and verify against assets/assets.lock.json
#
# Design (see docs/superpowers/specs/2026-11-11-magicblocks-ui-assets-inventory.md section 2.3):
#   - no large binaries in git (res is ~205 MB total);
#   - only assets.lock.json (path + bytes + sha256) is versioned;
#   - runtime locates assets via --asset-root or MB_ASSET_ROOT, and fails loudly when absent.
#
# Usage:
#   powershell -NoProfile -ExecutionPolicy Bypass -File MagicBlocks/tools/fetch-assets.ps1
#   powershell ... -Source D:\some\res -Dest MagicBlocks\assets\res
#
# Exit: 0 all present and verified, 1 a file is missing or mismatched, 2 usage/environment error.
param(
  [string]$Source = "",
  [string]$Dest = ""
)

$ErrorActionPreference = 'Stop'

$mb = Split-Path -Parent $PSScriptRoot
$lockPath = Join-Path $mb 'assets\assets.lock.json'
if (-not (Test-Path $lockPath)) {
  Write-Host "ERROR: missing manifest: $lockPath"
  exit 2
}

$lock = Get-Content -LiteralPath $lockPath -Raw -Encoding UTF8 | ConvertFrom-Json

if (-not $Source) {
  if ($env:MB_ASSET_SRC) { $Source = $env:MB_ASSET_SRC } else { $Source = $lock.source_root }
}
if (-not $Dest) { $Dest = Join-Path $mb 'assets\res' }

if (-not (Test-Path $Source)) {
  Write-Host "ERROR: source directory not found: $Source"
  Write-Host "       pass -Source, or set MB_ASSET_SRC."
  exit 2
}

Write-Host "fetch source: $Source"
Write-Host "fetch dest  : $Dest"

# cubeMap 降采样：把 1024px 的 PNG 缩到 512px（LANCZOS 不够用，用 HighQualityBicubic）。
#
# 为什么不用 Python/Pillow：构建机上不一定装了；System.Drawing 是 Windows 自带，
# PowerShell 里直接 Add-Type 就能用，没有额外依赖。
# 为什么降采样：见下面循环里的注释（24MB/场景 → ~1.4MB/场景）。
$script:gdiLoaded = $false
function Invoke-CubeMapDownsample {
  param([string]$Path, [int]$Size = 512)
  if (-not $script:gdiLoaded) {
    try {
      Add-Type -AssemblyName System.Drawing
      $script:gdiLoaded = $true
    } catch {
      Write-Host "ERROR: 无法加载 System.Drawing（$($_.Exception.Message)）"
      return $false
    }
  }
  $tmp = "$Path.resized.tmp"
  try {
    $srcImg = [System.Drawing.Image]::FromFile($Path)
    try {
      if ($srcImg.Width -le $Size -and $srcImg.Height -le $Size) { return $true }  # 已经够小
      $bmp = New-Object System.Drawing.Bitmap $Size, $Size
      try {
        $g = [System.Drawing.Graphics]::FromImage($bmp)
        try {
          $g.InterpolationMode = [System.Drawing.Drawing2D.InterpolationMode]::HighQualityBicubic
          $g.PixelOffsetMode = [System.Drawing.Drawing2D.PixelOffsetMode]::HighQuality
          $g.SmoothingMode = [System.Drawing.Drawing2D.SmoothingMode]::HighQuality
          $g.DrawImage($srcImg, 0, 0, $Size, $Size)
        } finally { $g.Dispose() }
        $bmp.Save($tmp, [System.Drawing.Imaging.ImageFormat]::Png)
      } finally { $bmp.Dispose() }
    } finally { $srcImg.Dispose() }
    Move-Item -LiteralPath $tmp -Destination $Path -Force
    return $true
  } catch {
    Write-Host "ERROR: 降采样 $Path 失败: $($_.Exception.Message)"
    if (Test-Path $tmp) { Remove-Item -LiteralPath $tmp -Force -ErrorAction SilentlyContinue }
    return $false
  }
}

$failed = 0
foreach ($f in $lock.files) {
  $rel = $f.path -replace '/', '\'
  # 有些资产不在 $Source 树下（例如 .hdr 母版在 PbrViewer 子项目里），
  # 条目可用 source 覆盖成绝对路径；其余仍按 source_root + path 拼。
  if ($f.PSObject.Properties.Name -contains 'source') { $src = $f.source } else { $src = Join-Path $Source $rel }
  $dst = Join-Path $Dest $rel
  $dstDir = Split-Path -Parent $dst

  if (-not (Test-Path $src)) {
    Write-Host "MISSING  $($f.path)"
    $failed++
    continue
  }

  if (-not (Test-Path $dstDir)) {
    New-Item -ItemType Directory -Force -Path $dstDir | Out-Null
  }

  # Idempotent: skip the copy when the destination already verifies.
  $needCopy = $true
  if (Test-Path $dst) {
    $item = Get-Item -LiteralPath $dst
    if ($item.Length -eq $f.bytes) {
      $h = (Get-FileHash -LiteralPath $dst -Algorithm SHA256).Hash.ToLower()
      if ($h -eq $f.sha256) { $needCopy = $false }
    }
  }

  if ($needCopy) {
    # Copy, never move: the source belongs to another project's install tree.
    Copy-Item -LiteralPath $src -Destination $dst -Force
  }

  # cubeMap 的清单记录的是**512px 降采样版**的字节数与哈希，
  # 而源目录里是 1024px 原图 —— 直接复制必然校验失败。
  # 所以这里对 cubeMap/* 先复制再降采样到 512，然后再校验。
  # 为什么要降采样：1024px 每场景约 24MB，四个场景就 96MB，
  # 打进 APK 太重（pad 上还要解包到 cache，启动会明显变慢）。
  if ($rel -like 'cubeMap\*' -and (Test-Path $dst)) {
    $needResize = $true
    $item = Get-Item -LiteralPath $dst
    if ($item.Length -eq $f.bytes) {
      $h = (Get-FileHash -LiteralPath $dst -Algorithm SHA256).Hash.ToLower()
      if ($h -eq $f.sha256) { $needResize = $false }
    }
    if ($needResize) {
      $ok = Invoke-CubeMapDownsample -Path $dst
      if (-not $ok) {
        Write-Host "RESIZE-FAILED $($f.path)"
        $failed++
        continue
      }
    }
  }

  $len = (Get-Item -LiteralPath $dst).Length
  $hash = (Get-FileHash -LiteralPath $dst -Algorithm SHA256).Hash.ToLower()
  if ($len -ne $f.bytes -or $hash -ne $f.sha256) {
    Write-Host "MISMATCH $($f.path)"
    Write-Host "         expected $($f.bytes) bytes / $($f.sha256.Substring(0,16))"
    Write-Host "         actual   $len bytes / $($hash.Substring(0,16))"
    $failed++
  } else {
    Write-Host "OK       $($f.path)"
  }
}

if ($failed -ne 0) {
  Write-Host "FAILED: $failed file(s) did not verify"
  exit 1
}

Write-Host "All assets in place. Set MB_ASSET_ROOT=$Dest or pass --asset-root to the CLI."
exit 0
