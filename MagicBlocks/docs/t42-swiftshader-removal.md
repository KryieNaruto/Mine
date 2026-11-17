# t42：彻底移除 SwiftShader

**触发**：用户裁定「我不是说删除swiftshader吗？？？为什么这个东西还在？继续完成未完成的最后一点收尾工作！」
**提交**：`885211f`（65 files changed, 301 insertions(+), 348 deletions(-)）
**分支**：`refactor/baseline-20261114-201737`

上一轮（t40）只清掉了部分代码路径。依赖清单、Khronos 注册表登记、约 10 GB 已装/已构建产物都还在，
所以用户看到「这个东西还在」是准确的。本轮把三类残留一起清掉。

---

## 直接回答：这台机器上还能不能跑出 SwiftShader 设备？

**不能。**

证明用的命令与原始输出：

```powershell
C:\Windows\System32\vulkaninfo-1-999-0-0-0.exe --summary
```

去掉 loader 噪声后，设备部分只有一台：

```
GPU0:
apiVersion         = 1.4.341
vendorID           = 0x10de
deviceType         = PHYSICAL_DEVICE_TYPE_DISCRETE_GPU
deviceName         = NVIDIA GeForce RTX 5060
driverID           = DRIVER_ID_NVIDIA_PROPRIETARY
driverInfo         = 610.60
```

对整个输出 grep `SwiftShader|PHYSICAL_DEVICE_TYPE_CPU` → **NONE**。

### 三重确认（不是只看一遍）

| 检查 | 命令 | 结果 |
|---|---|---|
| 注册表不再登记 | 读 `HKLM:\SOFTWARE\Khronos\Vulkan\Drivers` 的值个数 | 键存在，**值 0 个** |
| 当前用户键同样干净 | 读 `HKCU:\SOFTWARE\Khronos\Vulkan\Drivers` | 键存在，**值 0 个** |
| WOW6432Node 无残留 | `Test-Path HKLM:\SOFTWARE\WOW6432Node\Khronos\Vulkan\Drivers` | ABSENT |
| ICD 清单文件已不存在 | `Test-Path` 两个旧路径 | 均为 gone |
| DLL 已不存在 | 在 `third_party` 下递归找 `vk_swiftshader*` | 命中 **0** 个 |
| **强制指向旧路径也拉不起来** | 设 `VK_ICD_FILENAMES` + `VK_DRIVER_FILES` 指向旧 json 后 `vulkaninfo --summary` | 仍只有 `NVIDIA GeForce RTX 5060` |

最后一条是关键的反证：**即使有人把环境变量硬指过去，也枚举不到 SwiftShader**，
因为清单和 DLL 都已经从磁盘上删掉了。

> 附注（排查过程中确认的机制，已写进 ARCHITECTURE §11）：本会话进程是提权的，
> Vulkan loader 在提权时会打印 `Loader is running with elevated permissions` 并**忽略**
> `VK_DRIVER_FILES`/`VK_ICD_FILENAMES`，只认注册表 + DriverStore 的 PnP 清单。
> 也就是说在这个 shell 里强制 ICD 路径本来就不起作用。所以上表同时给了「文件是否存在」
> 和「递归搜索 DLL」两类不依赖 loader 行为的证据，结论不建立在提权与否上。

---

## A. 依赖移除（不留死分支、不留注释块、不留「以后可能要用」的开关）

| 文件 | 处理 |
|---|---|
| `MagicBlocks/tools/register_swiftshader_icd.ps1` | **整文件删除**（11 处提及随之消失） |
| `MagicBlocks/tools/vulkan_env.ps1` | 重写为「只校验硬件 GPU」，18→0 处提及 |
| `MagicBlocks/tools/run_tests.ps1` | 同上，18→0 处提及 |
| `MagicBlocks/tools/vulkan_env.sh` | 同上（Linux），1→0 处提及 |
| `third_party/deps.yaml` | 删除 `swiftshader:` 条目，5→0 |
| `EasyPainter/deps.yaml` | `use:` 列表移除 swiftshader，1→0 |
| `MagicBlocks/tools/README.md` | 删掉 register 脚本那一行，说明改为「校验硬件设备（无软件光栅回退）」 |

三个脚本现在的行为一致：**只读地**调 `vulkaninfo --summary`，筛掉
`PHYSICAL_DEVICE_TYPE_CPU`，没有可选设备就明确失败：

```
未找到硬件 Vulkan 设备，本项目不提供软件光栅回退
```

**不设置、不覆盖任何 ICD 变量，也不写注册表。**

### 反证：这个「拒绝」分支真的会被走到

删掉回退逻辑最怕的是「删完之后那条错误分支其实走不到，等于没删」。
用一个 CPU-only 的 `vulkaninfo` 桩喂同一套判据验证（`.probe-t40/negctl2.ps1`）：

```
NEGCTL OK(CPU-only -> 拒绝): Write-Error "未找到硬件 Vulkan 设备，本项目不提供软件光栅回退"
NEGCTL OK(离散 GPU -> 放行)
NEGCTL OK(vulkan_env.sh 契约一致、无残留)
NEGCTL OK(run_tests.ps1 契约一致、无残留)
```

同时 `vulkan_env.ps1` 在本机实跑（正路）：

```
Vulkan 物理设备:
  deviceType         = PHYSICAL_DEVICE_TYPE_DISCRETE_GPU
验证: MagicBlocks\build\magicblocks-l0-cli.exe device
exit=0
```

> 桩的第一次尝试是失败的，记在这里以免后人重踩：把 `vulkaninfo-1-999-0-0-0.cmd`
> 放进 PATH 前面**不会**生效，因为两个脚本用的是 `%SystemRoot%\System32` 下的绝对路径，
> 而 System32 在 PowerShell 的 `PATH` 搜索里优先级更高。所以改为直接对「判据」做正反两向验证。

---

## B. 环境注销

1. `HKLM:\SOFTWARE\Khronos\Vulkan\Drivers` 删除值
   `E:\workspace\myspace\Mine\third_party\_install\swiftshader\vk_swiftshader_icd.json`
   —— **只删这一个值，NVIDIA 的注册项未触碰**（该键现在值数为 0，说明原本就只有 SwiftShader 一条）。
2. `HKCU:\SOFTWARE\Khronos\Vulkan\Drivers` 同步删除构建产物路径那条。
3. 磁盘产物删除，合计约 10 GB：

| 路径 | 大小 |
|---|---|
| `third_party/_install/swiftshader` | 22.9 MB |
| `third_party/_install/swiftshader-master` | 216.5 MB |
| `third_party/_src/swiftshader-master` | 1,343.2 MB |
| `third_party/_build/swiftshader-master` | 8,405.4 MB |

删完后在 `third_party` 下递归搜 `swiftshader` → **0 命中**。

### 为什么删注册表值是安全的

NVIDIA 的 ICD 不靠 Khronos 注册表发现，而是由显卡驱动安装程序维护在
`C:\Windows\System32\DriverStore\FileRepository\nvle.inf_amd64_e558d6817454b223\nv-vk64.json`。
删 SwiftShader 的值不会影响它 —— 上面 `vulkaninfo` 仍枚举到 RTX 5060 就是实证。

---

## C. 残留提及分类（三个计数）

在**被改动的 65 个文件**上，按 HEAD 版本 vs 当前版本逐文件统计
（`.probe-t40/t41_count2.py`）：

| 分类 | 数量 | 说明 |
|---|---|---|
| **删除**（从有到无） | **157 处** | 分布见下表 |
| **改写**（保留事实、换措辞） | 见下方说明 | 主要是文档，不改变技术结论 |
| **保留**（有意不动） | **27 处 / 14 文件** | 分两类，见下 |

> 「删除」与「改写」在逐文件计数里合并成了 `HEAD=N now=M` 的差值，157 是净减少的
> 出现次数；改写过的位置（如 `SwiftShader` → `部分驱动`/`有的驱动`）算在保留侧之外。

### 保留的 27 处为什么不能删

**第一类：19 处是逻辑字面量，删了功能就坏。**

| 位置 | 作用 |
|---|---|
| `src/backend/vulkan/vulkan_device.cpp:55` | `is_software_rasterizer_name()` 按名字识别软件光栅 |
| `src/backend/vulkan/vk_common.h:27` | 同上函数的注释 |
| `tests/magicblocks_test.cpp:38, 214` | 测试侧同一判据 + 用设备名断言 |
| `tests/magicblocks_l1_test.cpp:49`、`magicblocks_l1_descriptor_test.cpp:405`、`magicblocks_l1_descriptor_ring_test.cpp:46`、`magicblocks_l1_shader_program_test.cpp:86`、`magicblocks_android_scene_renderer_test.cpp:84`、`ui_test.cpp:1492` | 同上 |

这些是「识别软件光栅设备**名**」用的字符串，正是 `require_software_rasterizer`
强筛机制的一部分。删掉它们不会移除 SwiftShader，只会让强筛认不出它。
**移除 SwiftShader 不等于移除「识别软件光栅设备」的能力** —— 后者是本项目的设备选择契约。

**第二类：8 处是历史记录与现状说明，改原文就等于篡改历史。**

| 文件 | 处数 | 内容 |
|---|---|---|
| `MagicBlocks/tests/data/README.md` | 6 | golden 基线**当年**录于软件光栅。事实保留，仅加注「（历史环境，本机已不再提供软件光栅）」 |
| `MagicBlocks/docs/evidence/t37-golden-regen.md` | 2 | 交付报告原文 + 一条历史环境标注 |
| `MagicBlocks/docs/t1-handwritten-table-removal.md` | 2 | 当轮用过的 PATH 环境，已注明「此环境已废弃」 |
| `MagicBlocks/README.md` | 1 | 已标注「（SwiftShader 产出）」的历史基线行 |
| `MagicBlocks/docs/ARCHITECTURE.md` | 1 | `Golden.RequiresSwiftShaderDevice` —— 这是**测试用例的类名**，改名属于改代码 |

> `README.md`/`ARCHITECTURE.md` 各另有 2 处是「本项目**不提供**软件光栅后端：
> `swiftshader` 依赖已从 `third_party/deps.yaml` 移除」这类**现状声明**，应当保留。

---

## 验证

### 构建

清空全部 `.obj` 后全量重建（`ninja` 的 `#deps 0` 现象使 `ninja -t clean` 不足以证明真重建，
必须物理删除目标文件）：

```
[20/20] Linking CXX executable magicblocks-l3-cli.exe
BUILD_EXIT=0
```

**踩过的坑，记下来**：第一次「全量重建」我只构建了 `magicblocks_test` 这一个目标，
10 个 CLI 的 `.obj` 没恢复，导致 41 条用例因为「CLI 可执行文件不存在」转红。
补齐 `ninja -C build-t1merge`（默认目标 `all`）后，11 个 exe 全部就位，那 41 条里的 5 条转绿。

### 全量测试

```
[==========] 921 tests from 116 test suites ran. (17633 ms total)
[  PASSED  ] 718 tests.
[  FAILED  ] 192 tests, listed below:
[  SKIPPED ] 11 tests, listed below:
```

`[vk-ERROR]`：stdout **0**、stderr **0**（两路分开捕获后合并再查）。

### 与基线对比（按唯一用例名 `Suite.Test` 比对）

| 指标 | 基线（t40，SwiftShader 尚在） | 本轮 |
|---|---|---|
| 用例总数 | 921 / 116 suites | 921 / 116 suites |
| passed | 893 | 718 |
| failed | 27 | 192 |
| skipped | 1 | 11 |
| `[vk-ERROR]` | 24 | **0** |

**新增红 170 条，转绿 5 条。**

### 新增的 170 条全部是同一个原因 —— 这是本轮的必然结果，不是回归

用 `.probe-t40/t41_other_b.py` 按失败消息归类，170 条里没有一条是别的原因：

- **167 条**的失败消息就是那句拒绝：
  `require_software_rasterizer=true 但没有软件光栅设备;已枚举:NVIDIA GeForce RTX 5060(不会回退到物理 GPU)`
- **3 条**（`GridOverlay`）在 `dev_r.ok()` 处失败，追到 `magicblocks_l4_stack_test.cpp:928 software_desc()`，
  同一个 `require_software_rasterizer = true`。

所有需要设备的用例都经由少数几个 helper 取设备，全部写死 `require_software_rasterizer = true`
（34 处：21 处 `tests/`、13 处 CLI/其它）。软件光栅不存在了，这个强筛就没有设备可选。

**这里有一个必须说清楚的地方**：这个强筛**不是**「回退」逻辑，而是它的反面 ——
`ARCHITECTURE.md §4.5` 明写「绝不静默回退物理 GPU」，用户的裁定是移除回退，不是改设备选择。
所以本轮**没有**去改 `require_software_rasterizer` 的语义。代价就是这 170 条在本机变成红项，
它们如实反映了「本机没有软件光栅设备」这一事实。

### `[vk-ERROR]` 从 24 降到 0 —— 这不是改进

**必须按反面读。** 本轮 170 条设备用例在**建出设备之前**就失败了，根本没有向 Vulkan 发出调用，
所以既不会产生 `[vk-ERROR]` 也不会产生任何新的驱动行为。这个 0 是「没跑」而不是「跑干净了」。

反过来看，本轮也确有真实 GPU 工作发生：167 条用例真的调了 `vkEnumeratePhysicalDevices`
并拿到了 `NVIDIA GeForce RTX 5060` 的设备名，说明 loader 与 NVIDIA 驱动链路是通的。

### 12 项门禁

| 门禁 | 退出码 | 结果 |
|---|---|---|
| G-LAYER `check_layer_purity.py` | 0 | 210+49 文件，分层纯净 |
| G-L3-GAME `check_l3_no_gameplay_names.py` | 0 | 42 文件零玩法名 |
| G-L3-ALLOC `check_l3_no_alloc_in_hotpath.py` | 0 | 42 文件热路径零堆分配 |
| G-L3-PARITY `check_l3_command_parity.py` | 0 | 42 文件与 backend 解耦 |
| G-NO-VKERR `check_no_vk_error.py` | 0 | `--input` 合并两路日志 → `vk-ERROR 次数 : 0` |
| G-NO-GEOM `check_no_geometry_shader.py` | 0 | 287 文件无几何着色器 |
| G-NO-RAW `check_no_raw_alloc.py` | 0 | 257 文件零裸分配 |
| G-OFFSC `check_offscreen_first.py` | 0 | 离屏出口无窗口依赖 |
| G-SCENE-CK `check_scene_no_clock.py` | 0 | 14 文件 / 4924 行无时钟 |
| G-UI-RDBK `check_ui_no_readback.py` | 0 | 12 UI 文件零回读 |
| G-UI-SUB `check_ui_single_submit.py` | 0 | 61 文件零提交 |
| G-TESTREG `check_test_registry.py` | 0 | **45 条，与基线一致** |

`G-EVID check_evidence_area.py` → exit 0，但输出是「**不适用**：HEAD 里没有
`MagicBlocks/.probe-tmp` 的跟踪文件，本门禁无基准可比对（该路径被 `87f7572` 整体删除）」。
**这是跳过不是通过**，如实记录。

### 两项本轮无法通过的门禁（均因同一个原因）

| 门禁 | 退出码 | 原因 |
|---|---|---|
| `check_deps_tests.py` | 1 | `用例文件数 14 != 预期 13` —— 脚本里写死的期望值过期，**既有问题，与本轮无关**（基线同样红） |
| `check_png_deterministic.py` | 1 | 它跑 `magicblocks-l0-cli render`，而该 CLI 写死 `require_software_rasterizer=true`，直接报同一句拒绝 |

`GATE_FAILURES=3` 的原始统计里还有一项是我**参数用错**（`check_no_vk_error.py` 必须传
`--input`/`--run`，`check_deps_tests.py` 不接受 `--root`），修正参数后如上。

---

## 本报告的要求：原始输出佐证

任何「通过」都附了原始输出。要点原样贴在这里：

```
[==========] 921 tests from 116 test suites ran. (17633 ms total)
[  PASSED  ] 718 tests.
[  FAILED  ] 192 tests, listed below:
```

```
vk-ERROR 次数 : 0
vk-WARN  次数 : 0   (只统计,不判失败)
结果: 通过 —— 零 [vk-ERROR]
```

```
[G-TESTREG] OK 测试登记表与基线一致: 45 条(基线 45 条),无消失、无幽灵、无注水、无过期、无缩水
```

---

## 遗留与建议（需要 captain 裁定，本轮未擅自处理）

1. **170 条设备用例在本机长期为红**。根因是 `require_software_rasterizer=true` 与
   「本机无软件光栅」的必然冲突。可选方向：(a) 保持现状，把它登记为已知红；
   (b) 把用例改成「有硬件 GPU 就跑」；(c) 改强筛语义。**(c) 属于改设备选择契约，不建议在本轮做。**
2. **golden 基线无法在本机重新生成**。`tests/data/golden_*.png` 是软件光栅产出的，
   像素比对类用例（`Offscreen.MatchesGolden`、`L2Golden.MatchesL2Baseline`、`MsaaPixel.*`、
   `StackGolden.*`）因此长期红。要转绿需要在硬件 GPU 上重录基线 —— 这会改变基线内容，
   需要用户确认是否接受。
3. `check_deps_tests.py` 的期望值 13 与实际 14 不符，应单独修正（既有问题）。
4. `ARCHITECTURE.md §4.5` 的强筛契约与新环境的关系，建议在下一轮文档整理时统一表述。
