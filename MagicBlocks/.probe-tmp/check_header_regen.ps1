# =============================================================================
# check_header_regen.ps1 —— shader 字节回归哨兵（SENTINEL）
#
# 【名字保留下来的原因】历史名字叫"重生成检查组"，因为一度以为生成头陈旧。
# 该判断已被证伪：slang-toolchain 用完整命令重编 7 个入口，得到与出厂头
# **逐字节相同**的 SPIR-V（sha256 一致、汇编 0 行差异）。见 CONVENTIONS.md §2.1：
#   `-matrix-layout-column-major` 标志名与 SPIR-V 装饰**方向相反** ——
#   加 col 标志产出 RowMajor，加 row 标志产出 ColMajor。
# 所以本脚本现在的身份变了：不再"等重生成验变化"，而是
#   **"shader 字节没有被意外改动"的回归哨兵**。
#
# 判据（全部为**等值断言**，不是"好看就行"的合理性判断）：
#   [1] 每个入口的 OpCapability DrawParameters == 0
#       红线：SwiftShader 丢弃带 capability 4427 的模块，整帧不渲染，而管线创建不报错。
#   [2] 每个入口的 RowMajor / ColMajor / 矩阵指令计数 == 基线值（逐入口等值）
#       期望值取自当前出厂头的实测值（含矩阵的 7 个入口 RowMajor 合计 10、ColMajor 合计 0）。
#       **口径说明（captain 裁定）**：不加「含矩阵就必须 ColMajor>0」那条 ——
#       按 §2.1 的实测，正确的口径就是 RowMajor。
#   [3] 每个入口的 SPIR-V **sha256 必须与基线逐字节相同**
#       这条比 [2] 强得多：矩阵装饰、指令计数都可能"恰好不变"而其它语义已漂移，
#       只有字节身份能保证"什么都没动"。漂移即 FAIL，必须人工解释后才能重写基线。
#   [4] kL3SceneVSStream{0,1}Attributes 的 location/format/offset/stride 不得漂移
#   [5] ★入口符号名集合必须与基线一致 —— 这条是**实测教训**：
#       HEAD 版 tests/magicblocks_msaa_pixel_test.cpp 里引用了 16 个出厂头**根本不存在**
#       的符号（kPixel_regressionVert 等），说明曾有一轮改名（入口名换了、SPIR-V 字节
#       没变）。所以「字节一致」**不推出**「符号名一致」，必须单独断言。
#       少了这条，改名会被"字节一致"的假绿掩盖，编译期才炸。
#
# 用法（本机执行策略禁止直接跑 .ps1，必须走 powershell -File）：
#   powershell -NoProfile -ExecutionPolicy Bypass -File check_header_regen.ps1 -WriteBaseline
#   powershell -NoProfile -ExecutionPolicy Bypass -File check_header_regen.ps1 -Compare
#
# 注意：本文件必须存为 **UTF-8 带 BOM**。PowerShell 5.1 会把无 BOM 的 UTF-8 当 ANSI
# 读，中文注释被打散后触发 ParserError（Unexpected token）。
# =============================================================================
[CmdletBinding()]
param(
    [string]$RepoRoot    = 'E:\workspace\myspace\Mine\MagicBlocks',
    [string]$ShaderHeader = '',
    [string]$ReflectHeader = '',
    [string]$BaselinePath = '',
    [switch]$WriteBaseline,
    [switch]$Compare
)

$ErrorActionPreference = 'Stop'

if (-not $ShaderHeader)  { $ShaderHeader  = Join-Path $RepoRoot 'shaders\generated\magicblocks_shaders.h' }
if (-not $ReflectHeader) { $ReflectHeader = Join-Path $RepoRoot 'shaders\generated\magicblocks_shader_reflection.h' }
if (-not $BaselinePath)  { $BaselinePath  = Join-Path $RepoRoot '.probe-tmp\header_regen_baseline.json' }

# ---- 定位 spirv-dis（不在 PATH 时按已知 SDK 位置兜底）----
$SpirvDis = $null
$cmd = Get-Command spirv-dis -ErrorAction SilentlyContinue
if ($cmd) {
    $SpirvDis = $cmd.Source
} else {
    $cands = Get-ChildItem 'E:\env\VulkanSDK\*\Bin\spirv-dis.exe' -ErrorAction SilentlyContinue |
             Sort-Object FullName -Descending
    if ($cands) { $SpirvDis = $cands[0].FullName }
}

$failures = New-Object System.Collections.ArrayList
$rows     = New-Object System.Collections.ArrayList

function Add-Fail([string]$criterion, [string]$detail) {
    [void]$failures.Add([pscustomobject]@{ Criterion = $criterion; Detail = $detail })
}

Write-Host ''
Write-Host '=============================================================' -ForegroundColor Cyan
Write-Host ' shader 字节回归哨兵' -ForegroundColor Cyan
Write-Host '=============================================================' -ForegroundColor Cyan
Write-Host (" shader 头 : {0}" -f $ShaderHeader)
Write-Host (" reflect 头: {0}" -f $ReflectHeader)
Write-Host (" spirv-dis : {0}" -f $(if ($SpirvDis) { $SpirvDis } else { '*** 未找到 ***' }))
Write-Host ''

if (-not (Test-Path $ShaderHeader))  { throw "找不到 shader 头: $ShaderHeader" }
if (-not (Test-Path $ReflectHeader)) { throw "找不到 reflect 头: $ReflectHeader" }
if (-not $SpirvDis) { throw '找不到 spirv-dis：无法建立独立真值源，拒绝给出结论（不许假绿）' }

# =============================================================================
# 解析：把每个 `alignas(4) inline const std::uint32_t kXxx[] = { ... };` 抽成字数组
# =============================================================================
$lines = [System.IO.File]::ReadAllLines($ShaderHeader, [System.Text.Encoding]::UTF8)

$blobs = New-Object System.Collections.ArrayList
$symNames = New-Object System.Collections.Generic.List[string]
for ($i = 0; $i -lt $lines.Count; $i++) {
    if ($lines[$i] -match 'alignas\(4\)\s+inline\s+const\s+std::uint32_t\s+(k\w+)\[\]') {
        $name = $matches[1]
        $symNames.Add($name)
        # 向上找归属注释（源文件 + stage）
        $src = ''; $stage = ''
        $lo = [Math]::Max(0, $i - 4)
        for ($j = $i - 1; $j -ge $lo; $j--) {
            if ($lines[$j] -match '^//\s*(.+\.slang)[^(]*\((\d+)\s*bytes,\s*(vertex|fragment)\)') {
                $src = $matches[1].Trim(); $stage = $matches[3]; break
            }
        }
        # 收集字数组，直到 '};'
        $words = New-Object System.Collections.Generic.List[uint32]
        for ($k = $i; $k -lt $lines.Count; $k++) {
            foreach ($m in [regex]::Matches($lines[$k], '0x([0-9a-fA-F]{8})u')) {
                $words.Add([Convert]::ToUInt32($m.Groups[1].Value, 16))
            }
            if ($lines[$k] -match '^\};') { break }
        }
        [void]$blobs.Add([pscustomobject]@{
            Name = $name; Src = $src; Stage = $stage; Words = $words
        })
    }
}

Write-Host (" 发现 {0} 个 shader 阵列" -f $blobs.Count)
if ($blobs.Count -eq 0) { throw '没有解析到任何 shader 阵列 —— 生成头格式可能变了，哨兵失效' }

# =============================================================================
# 对每个阵列：写临时 .spv → spirv-dis → 统计矩阵指令 / capability / sha256
# =============================================================================
$tmp = Join-Path $env:TEMP ("mb_hdr_sentinel_" + [guid]::NewGuid().ToString('N'))
New-Item -ItemType Directory -Path $tmp -Force | Out-Null

$sha = [System.Security.Cryptography.SHA256]::Create()

try {
    foreach ($b in $blobs) {
        if ($b.Words.Count -lt 6 -or $b.Words[0] -ne 0x07230203) {
            Add-Fail '格式' ("{0}: 不是合法 SPIR-V（magic=0x{1:X8}）" -f $b.Name, $b.Words[0])
            continue
        }
        $spv = Join-Path $tmp ($b.Name + '.spv')
        $bytes = New-Object byte[] ($b.Words.Count * 4)
        for ($w = 0; $w -lt $b.Words.Count; $w++) {
            [Array]::Copy([BitConverter]::GetBytes($b.Words[$w]), 0, $bytes, $w * 4, 4)
        }
        [System.IO.File]::WriteAllBytes($spv, $bytes)

        # ---- 判据 3 的真值：SPIR-V 字节身份 ----
        $spirvSha = ([BitConverter]::ToString($sha.ComputeHash($bytes))).Replace('-', '')

        $disPath = Join-Path $tmp ($b.Name + '.dis')
        & $SpirvDis $spv -o $disPath 2>&1 | Out-Null
        if (-not (Test-Path $disPath)) {
            Add-Fail '格式' ("{0}: spirv-dis 反汇编失败" -f $b.Name)
            continue
        }
        $dis = [System.IO.File]::ReadAllText($disPath)

        # ---- 判据 1：DrawParameters 红线 ----
        $drawParams = ([regex]::Matches($dis, 'OpCapability\s+DrawParameters')).Count
        # ---- 判据 2：矩阵布局 ----
        $rowMajor = ([regex]::Matches($dis, '\bRowMajor\b')).Count
        $colMajor = ([regex]::Matches($dis, '\bColMajor\b')).Count
        # ---- 矩阵指令计数 ----
        $mtv   = ([regex]::Matches($dis, 'OpMatrixTimesVector')).Count
        $vtm   = ([regex]::Matches($dis, 'OpVectorTimesMatrix')).Count
        $mtm   = ([regex]::Matches($dis, 'OpMatrixTimesMatrix')).Count
        $tr    = ([regex]::Matches($dis, 'OpTranspose')).Count

        [void]$rows.Add([pscustomobject]@{
            Symbol = $b.Name; Src = $b.Src; Stage = $b.Stage
            Words = $b.Words.Count
            Sha256 = $spirvSha
            RowMajor = $rowMajor; ColMajor = $colMajor
            MatTimesVec = $mtv; VecTimesMat = $vtm; MatTimesMat = $mtm; Transpose = $tr
            DrawParams = $drawParams
        })

        if ($drawParams -gt 0) {
            Add-Fail '判据1-DrawParameters' ("{0}: 出现 OpCapability DrawParameters ×{1} —— SwiftShader 会整帧不渲染" -f $b.Name, $drawParams)
        }
    }

    # =========================================================================
    # 判据 4：kL3SceneVSStream{0,1}Attributes 的布局表是否漂移
    # =========================================================================
    $layoutNow = [ordered]@{}
    $rl = [System.IO.File]::ReadAllLines($ReflectHeader, [System.Text.Encoding]::UTF8)
    for ($i = 0; $i -lt $rl.Count; $i++) {
        if ($rl[$i] -match 'inline constexpr VertexAttribute\s+(kL3SceneVSStream[01]Attributes)\[\]') {
            $tbl = $matches[1]
            $entries = New-Object System.Collections.ArrayList
            for ($k = $i + 1; $k -lt $rl.Count; $k++) {
                if ($rl[$k] -match '^\};') { break }
                # {"inPosition", 0, 106, 0, 12}
                if ($rl[$k] -match '\{"([^"]+)"\s*,\s*(\d+)\s*,\s*(\d+)\s*,\s*(\d+)\s*,\s*(\d+)\s*\}') {
                    [void]$entries.Add(('{0}|loc={1}|fmt={2}|off={3}|size={4}' -f `
                        $matches[1], $matches[2], $matches[3], $matches[4], $matches[5]))
                }
            }
            $layoutNow[$tbl] = ($entries -join '; ')
        }
    }
    # VertexStream 表是 {binding, stride, instanced, attrs, count} 形式，单独抓 stride
    $sw = $rl | Select-String -Pattern '\{0,\s*(\d+),\s*(true|false),\s*kL3SceneVSStream0Attributes' -AllMatches
    if ($sw) { $layoutNow['stream0_stride'] = $sw.Matches[0].Groups[1].Value }
    $sw = $rl | Select-String -Pattern '\{1,\s*(\d+),\s*(true|false),\s*kL3SceneVSStream1Attributes' -AllMatches
    if ($sw) { $layoutNow['stream1_stride'] = $sw.Matches[0].Groups[1].Value }

    # =========================================================================
    # 输出表格
    # =========================================================================
    Write-Host ''
    Write-Host ' ---- 逐入口矩阵指令统计 ----' -ForegroundColor Yellow
    $fmt = '{0,-24} {1,-9} {2,6} {3,8} {4,8} {5,10} {6,9} {7,9} {8,9} {9,7}'
    Write-Host ($fmt -f 'SYMBOL','STAGE','WORDS','RowMaj','ColMaj','Mat*Vec','Vec*Mat','Mat*Mat','Transpose','DrawP')
    Write-Host ($fmt -f ('-'*24),('-'*9),('-'*6),('-'*8),('-'*8),('-'*10),('-'*9),('-'*9),('-'*9),('-'*7))
    foreach ($r in $rows) {
        $bad = ($r.DrawParams -gt 0)
        $line = $fmt -f $r.Symbol, $r.Stage, $r.Words, $r.RowMajor, $r.ColMajor, $r.MatTimesVec, $r.VecTimesMat, $r.MatTimesMat, $r.Transpose, $r.DrawParams
        if ($bad) { Write-Host $line -ForegroundColor Red } else { Write-Host $line }
    }

    $totRow = ($rows | Measure-Object -Property RowMajor -Sum).Sum
    $totCol = ($rows | Measure-Object -Property ColMajor -Sum).Sum
    $totDp  = ($rows | Measure-Object -Property DrawParams -Sum).Sum
    Write-Host ''
    Write-Host (" 合计: RowMajor={0}  ColMajor={1}  DrawParameters={2}（口径见文件头 [2]）" -f $totRow, $totCol, $totDp)

    Write-Host ''
    Write-Host ' ---- 判据4: kL3SceneVS 布局表 ----' -ForegroundColor Yellow
    foreach ($k in $layoutNow.Keys) { Write-Host (" {0}: {1}" -f $k, $layoutNow[$k]) }

    # =========================================================================
    # 基线写入 / 比对
    # =========================================================================
    $snapshot = [pscustomobject]@{
        GeneratedAt = (Get-Date).ToString('s')
        ShaderHeaderSha = (Get-FileHash $ShaderHeader -Algorithm SHA256).Hash
        Entries = @($rows)
        Symbols = @($symNames | Sort-Object)
        Layout  = $layoutNow
    }

    if ($WriteBaseline) {
        $dir = Split-Path $BaselinePath -Parent
        if (-not (Test-Path $dir)) { New-Item -ItemType Directory -Path $dir -Force | Out-Null }
        $snapshot | ConvertTo-Json -Depth 6 | Set-Content -Path $BaselinePath -Encoding UTF8
        Write-Host ''
        Write-Host (" 已写入基线: {0}" -f $BaselinePath) -ForegroundColor Cyan
    }

    if ($Compare) {
        if (-not (Test-Path $BaselinePath)) {
            Add-Fail '基线' "找不到基线文件 $BaselinePath，无法比对（先跑 -WriteBaseline）"
        } else {
            $base = Get-Content $BaselinePath -Raw -Encoding UTF8 | ConvertFrom-Json

            Write-Host ''
            Write-Host ' ---- 判据2/3: 逐入口字节与矩阵布局比对 ----' -ForegroundColor Yellow
            $baseMap = @{}
            foreach ($e in $base.Entries) { $baseMap[$e.Symbol] = $e }
            foreach ($r in $rows) {
                $old = $baseMap[$r.Symbol]
                if ($null -eq $old) {
                    Write-Host (" [NEW] {0} 基线里没有这个符号" -f $r.Symbol) -ForegroundColor Red
                    Add-Fail '判据2-入口集合' ("{0} 是新增入口，基线无对应值，必须人工核对后重写基线" -f $r.Symbol)
                    continue
                }
                if ($old.Sha256 -ne $r.Sha256) {
                    Write-Host (" [BYTES] {0} SPIR-V 字节变了" -f $r.Symbol) -ForegroundColor Red
                    Write-Host ("   旧 sha256: {0}  ({1} words)" -f $old.Sha256, $old.Words)
                    Write-Host ("   新 sha256: {0}  ({1} words)" -f $r.Sha256, $r.Words)
                    Add-Fail '判据3-字节漂移' ("{0} 的 SPIR-V 与基线不逐字节相同 —— 必须解释清楚才能重写基线" -f $r.Symbol)
                }
                foreach ($f in @('RowMajor','ColMajor','MatTimesVec','VecTimesMat','MatTimesMat','Transpose','DrawParams')) {
                    if ($old.$f -ne $r.$f) {
                        Add-Fail '判据2-矩阵布局' ("{0}.{1}: 基线 {2} → 现在 {3}" -f $r.Symbol, $f, $old.$f, $r.$f)
                    }
                }
            }
            foreach ($s in $baseMap.Keys) {
                if (-not ($rows | Where-Object { $_.Symbol -eq $s })) {
                    Add-Fail '判据2-入口集合' ("{0} 基线里有、现在没了（入口被删或被改名）" -f $s)
                }
            }

            Write-Host ''
            Write-Host ' ---- 判据5: 入口符号名集合 ----' -ForegroundColor Yellow
            $baseSyms = @($base.Symbols | Sort-Object)
            $nowSyms  = @($symNames | Sort-Object)
            $onlyBase = @($baseSyms | Where-Object { $nowSyms -notcontains $_ })
            $onlyNow  = @($nowSyms  | Where-Object { $baseSyms -notcontains $_ })
            if ($onlyBase.Count -eq 0 -and $onlyNow.Count -eq 0) {
                Write-Host (" [same] {0} 个符号名与基线完全一致" -f $nowSyms.Count)
            } else {
                if ($onlyBase.Count -gt 0) {
                    Write-Host (" [GONE] 基线有而现在没有: {0}" -f ($onlyBase -join ', ')) -ForegroundColor Red
                    Add-Fail '判据5-符号名' ("以下符号消失: {0}（引用它们的 C++ 会编译失败）" -f ($onlyBase -join ', '))
                }
                if ($onlyNow.Count -gt 0) {
                    Write-Host (" [NEW ] 现在有而基线没有: {0}" -f ($onlyNow -join ', ')) -ForegroundColor Red
                    Add-Fail '判据5-符号名' ("以下新符号不在基线里: {0}" -f ($onlyNow -join ', '))
                }
            }

            Write-Host ''
            Write-Host ' ---- 判据4: 布局表与基线比对 ----' -ForegroundColor Yellow
            foreach ($key in @('stream0_stride','stream1_stride',
                               'kL3SceneVSStream0Attributes','kL3SceneVSStream1Attributes')) {
                $oldV = $base.Layout.$key
                $newV = $layoutNow[$key]
                if ($oldV -ne $newV) {
                    Write-Host (" [CHANGED] {0}" -f $key) -ForegroundColor Red
                    Write-Host ("   旧: {0}" -f $oldV)
                    Write-Host ("   新: {0}" -f $newV)
                    Add-Fail '判据4-布局漂移' ("{0} 发生变化（布局表漂移 = 真 bug，不是预期差异）" -f $key)
                } else {
                    Write-Host (" [same] {0}" -f $key)
                }
            }
        }
    }

    # =========================================================================
    # 结论
    # =========================================================================
    Write-Host ''
    Write-Host '=============================================================' -ForegroundColor Cyan
    if ($failures.Count -eq 0) {
        if ($Compare) {
            Write-Host ' 结论: PASS —— shader 字节与基线逐字节相同，布局与符号名未漂移' -ForegroundColor Green
        } else {
            Write-Host ' 结论: PASS —— DrawParameters 判据全过' -ForegroundColor Green
        }
    } else {
        Write-Host (" 结论: FAIL —— {0} 条未通过" -f $failures.Count) -ForegroundColor Red
        foreach ($f in $failures) {
            Write-Host ("   [{0}] {1}" -f $f.Criterion, $f.Detail) -ForegroundColor Red
        }
    }
    Write-Host '=============================================================' -ForegroundColor Cyan
    Write-Host ''
}
finally {
    $sha.Dispose()
    Remove-Item $tmp -Recurse -Force -ErrorAction SilentlyContinue
}

if ($failures.Count -gt 0) { exit 1 } else { exit 0 }
