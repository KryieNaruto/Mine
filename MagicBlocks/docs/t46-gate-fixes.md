# t46 — 修 `check_no_vk_error.py` 与 `check_deps_tests.py` 两道红门控

> 任务：t45 `[③] 修复 check_no_vk_error.py 与 check_deps_tests.py 两道红门控`
> 基线：`ed2d55c`（`fix(vulkan): 立方体贴图改 DEVICE_LOCAL 图像页 + Staging 上传（t44）`）
> 范围：只动 `tools/`（`tools/check_no_vk_error.py`、`tools/check_deps_tests.py`、
> `tools/tests/test_check_scripts.py`、`tools/tests/test_mirror.py`）。
> **没有碰 t43/t44 的实现文件**（`vulkan_cubemap.cpp/.h` 在 `ed2d55c` 里已被 t44 提交，
> 我全程只读）。暂存只走显式路径，**未使用 `git add -A`**。

---

## 0. 先说结论（诚实版）

| 项 | 结果 |
|---|---|
| 门控 1 `check_no_vk_error.py` 修好了吗 | **判据修好了，门控仍然红**。rc=1，`35 条(负面对照豁免 4，未豁免 31)`。31 条是真实缺陷，不是脚本缺陷，不许为了变绿去豁免。 |
| 门控 2 `check_deps_tests.py` 修好了吗 | **绿了**。rc=0，`发现 14 个用例文件，与 EXPECTED_FILES 逐名一致` / `OK ran=266 failed=0 skipped=0`。 |
| 15 个 check 脚本 | **14 绿 1 红**。红的就是 `check_no_vk_error.py`（真实缺陷）。`check_evidence_area.py` 是 **skip（不适用），不是 pass**。 |
| 用例回归 | 无回归。`tools/tests` 从 253 条增到 **266 条**（+13 条全是我新加的自测），全绿。 |
| 采集方式可靠吗 | 可靠。合并捕获路径（`subprocess.run(..., stdout=PIPE, stderr=STDOUT)`）不受控制台折行影响；最长一条 vk-ERROR 实测 **511 字符**，属长行而非被截断。 |
| `check_evidence_area.py` 真的在跑吗 | 脚本跑起来了，但**判定分支一次都没进入**：`MagicBlocks/.probe-tmp` 在 HEAD 里 0 个跟踪文件（`87f7572` 整体删除 497 个），门禁输出「不适用」。这是 **skip**。 |

---

## 1. 门控 1：`check_no_vk_error.py`

### 1.1 修之前的形态

```
python tools/check_no_vk_error.py --input <全量日志>
结果: 失败 —— 35 次 [vk-ERROR]          rc=1
```

整份日志 920 条用例 / 116 个套件、gtest `PASSED 890`，`vk-ERROR` 35 条、
`vk-WARN` 239 条。

### 1.2 根因：**判据形态错了**，不是"有多少条"错了

旧判据只有一句话：「`[vk-ERROR]` 总数 == 0」。这句话在一份**含负面对照**的日志上
永远不可能成立，于是这条门控只有两种结局：

1. 永远是红的 → 团队学会加 `--report-only` 绕过它，门控形同不存在；
2. 为了让它是红的"有事可做"，把没归属的错误都算进去，于是**真缺陷和故意造的违规
   混在同一个数字里**，谁也不知道 35 里哪几条要修。

35 条里确实有 4 条是**负面对照的产物**（故意制造非法调用，用来证明阴性断言不是恒真
断言）。把它们算作红项，会让"修完真缺陷"之后门控依旧红 —— 那这门控就没有终点。

### 1.3 正确的形态：**分流**，不是"总数 == 0"

改成三条规则（写进了脚本 docstring「判据的正确形态」一节）：

1. **阳性路径必须为 0。** 除登记过的负面对照以外，任何用例产出 1 条 `[vk-ERROR]`
   就是缺陷。这一条与旧口径**一个字都没放松**。
2. **未登记的用例不得"贡献"豁免。** 归属不明的错误一律计入未豁免。
3. **负面对照允许非零，但必须"证据成立"。** 只豁免**事先登记好的签名**，条数还要
   落在登记区间内：
   - 少一条 → 防线失效（阴性断言变成了恒真断言）→ **红**；
   - 多一条 → 混进了计划外的错误 → **红**；
   - "这条对照跑了但一条都没触发" → **红**（这条最容易漏，旧写法用 `if not hits: continue`
     直接跳过了，我改成要拿 `[ RUN      ]` 名单判定"到底跑没跑"）。

实现要点：

- 新增 `NEGATIVE_CONTROLS` 登记表，每条 = `{test, patterns, expected:(lo,hi), why}`。
  `test` 名前缀/通配一律不做，**精确匹配**，防止"整族"被放过。
- `split_controls(errors, tests_seen)` 返回 `(exempted, remaining, silent)`。
  `tests_seen` 来自 `scan_text()` 新增的第 4 个返回值（`[ RUN      ]` 名字集合）——
  这是区分"没触发"与"没跑"的唯一依据。
- 豁免不成立时，该用例的**全部**错误一律按未豁免计（连"看起来对得上"的几条也不放过：
  用例形态已经变了，不能再拿旧理由背书）。

### 1.4 登记的三条负面对照（逐条有理由，不许再加）

| 用例 | 允许签名 | 期望条数 | 为什么这是故意制造的违规 |
|---|---|---|---|
| `DescriptorSlots.UnflushedTextureDrawRaisesLayoutError` | `expects VkImage .* to be in layout VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL` | **1..1** | 故意走 `submit_flush=false` 的绘制，证明上一条 `FlushedTextureDrawsWithoutLayoutError` 的「0 条」不是恒真的（`magicblocks_l1_descriptor_test.cpp:1098`）。 |
| `DescriptorSlots.WrongDescriptorTypeIsObservable` | `vkUpdateDescriptorSets(): pDescriptorWrites[0].descriptorType (VK_DESCRIPTOR_TYPE_STORAGE_BUFFER) is different from pBindings[0]` / `descriptorType is VK_DESCRIPTOR_TYPE_STORAGE_BUFFER` | **2..2** | `write_storage_type_instead=true` 故意把 UBO 当 SSBO 写，证明「descriptorType 必须匹配」这道约束真的在起作用（同文件 `:1519`）。 |
| `L1ShaderProgramDevice.ExpandedArrayShapeReproducesLayout07991` | `uses descriptor \[Set 0, Binding 0, variable "pbrSceneFSuIrradiance"\]` | **2..2** | 手工造出「数组被展开成 5 条标量 binding」的旧形状，证明同组另一条用例的「计数没涨」是真的 0 而不是探针坏了（`magicblocks_l1_shader_program_test.cpp:1317`）。⚠️ 见 §1.7 的债。 |

**只有这三条。** 我没有为了让门控变绿而增加第四条。

### 1.5 35 条逐条归类（**单独跑每条用例**测得，不是从全量日志里猜的归属）

方法：把 25 个产出错误的用例各自 `--gtest_filter` 单独跑一遍，逐份日志喂门控。
25 份求和 = **35**，与全量日志的 35 完全相等 ⇒ 全量日志的归属没有串场（因为每个
错误都紧跟在它自己的 `[ RUN ]` 后面，不存在两条用例交错输出的情况）。

| 家族 | 条数 | 归属 | 谁该消掉 |
|---|---|---|---|
| `vkBindImageMemory()` 的 `memoryTypeBits` 不兼容 | **9** | **2D 纹理/离屏目标**的图像页缺陷（**不是**立方体贴图） | **无人认领 → 本轮新发现**（见 §1.6） |
| `pbrSceneFSuIrradiance` descriptorType 不匹配（原 07991 家族） | **11** | L1 着色器反射/描述符布局 | **t44**（shader-reflect） |
| `l3SceneVSpc` binding 未声明 | **7** | 同上 | **t44** |
| 负面对照产物（真实、合法） | **4** | 3 条对照用例 | 不是缺陷，已登记豁免 |
| `Command.RejectsInvalidRecordingOrder`：`vkQueueSubmit ... unrecorded` + `vkEndCommandBuffer ... invalid state` | **2** | 用例自己的清理没收干净 | **无人认领 → 未豁免**（见 §1.7） |
| `MsaaSwapchain.UnsupportedLevelRejectedAtSwapchain`：`Couldn't find VkSwapchainKHR` / `Invalid VkSwapchainKHR` ×3 | **2** | 负面对照**但不在豁免表内**（见下） | 未豁免，需要单独裁定 |

各家族的 11/7/9 条按用例拆开：

- `vkBindImageMemory` ×9：`Texture.CreateUploadAndReadbackRoundTrip`、`Texture.RejectsInvalidDescAndDepthReadback`、
  `Upload.StagingGoesThroughAllocator`、`PipelineSampledTexture.RejectsOutOfRangeSlot`、
  `PipelineSampledTexture.RecordsIntoCommandStream`、`DescriptorRing.OutOfRangeSlotFailsLoudWithoutClampingToZero`、
  `DescriptorRing.WriteIntoInFlightSlotIsRejected`、`DescriptorSlots.UnflushedTextureDrawRaisesLayoutError`（2 条里的第 2 条）、
  `DescriptorSlots.FlushedTextureDrawsWithoutLayoutError`。
- `pbrSceneFSuIrradiance` ×11：`L1ShaderProgramDevice.PbrProgramBuildsDescriptorRingMatchingInFlight`、
  `RingSlotsTrackDeviceInFlightTwo`、`StaticDescriptorRingIsNeverWritable`、
  `CreationDoesNotAdvanceFrameRingOrWaitSlots`(1)、`RepeatedCreationKeepsShapeStable`(2)、
  `PbrProgramRaisesZeroLayout07991_FIXME_ORDINAL_PREEXISTING`、
  `PbrProgramWithCountOneRaisesLayout07991`(2)、`ExpandedArrayShapeReproducesLayout07991`(2)。
- `l3SceneVSpc` ×7：`QueryReportsShapeTruthfully`、`MsaaProgramFollowsRealSampleCount`(2)、
  `CheckTargetRejectsDepthMismatch`、`CheckTargetRejectsFormatAndSampleMismatch`、
  `CreationDoesNotAdvanceFrameRingOrWaitSlots`(1)、`NoDescriptorProgramReportsZeroSets`。

用例自身的 gtest 状态：25 条里 22 条 gtest 通过、3 条红 ——
`DescriptorSlots.FlushedTextureDrawsWithoutLayoutError`（它断言 `validation_errors == 0`，
被 `vkBindImageMemory` 那条打破）、`L1ShaderProgramDevice.PbrProgramRaisesZeroLayout07991_FIXME_ORDINAL_PREEXISTING`、
`MsaaSwapchain.UnsupportedLevelRejectedAtSwapchain`。**这正是本门控存在的意义**：
前两条/三条里有的是 gtest 绿但校验层报错（`Texture.*`、`Upload.*`、`DescriptorRing.*`
等 9 条用例 gtest 全绿，校验层却在报 `memoryTypeBits`）。

### 1.6 **关键发现：那 9 条 `vkBindImageMemory` 不是 t43 的立方体贴图缺陷**

t43 文档 §4.2/§4.3 记录的立方体贴图缺陷是 `vulkan_cubemap.cpp` 没申请
`device_local` 图像页；t44 在 `ed2d55c` 已把它改成 `DEVICE_LOCAL + Staging`。
但那 9 条不在立方体贴图上：

- `VulkanTexture::create_image_object()` 走的是 `allocator_->allocate(MemoryKind::Texture, ...)`
  —— 即 **HostVisible 的 Texture 桶页**；
- `bind_image_memory()` 直接拿这页去 `vkBindImageMemory`，**从没按图像的
  `VkMemoryRequirements::memoryTypeBits` 要过页**；
- 校验层因此报 `memoryTypeBits` 不兼容。

这是**同一个病的另一条路**（立方体贴图那条已被 t44 堵上，2D 纹理这条还在），
**t43/t44 都没覆盖，本轮也无人认领**。修它要改 `vulkan_texture.cpp` +
`vulkan_allocator.cpp` 的取页策略，超出本任务（只动 `tools/`）范围，**如实挂账**。

### 1.7 两条**故意不豁免**的错误（写清楚理由，防止后人图省事补进豁免表）

1. **`Command.RejectsInvalidRecordingOrder` 的 2 条。** 这条用例确实是负面对照（故意制造
   非法录制顺序），按 §1.4 的形式本可以登记。但它自己的注释
   （`magicblocks_l1_test.cpp:855-863`）说它会用 `end_pass` 清理干净，**实际上没干净**：
   一条来自空列表 `vkQueueSubmit`（`unrecorded`），一条是 `vkEndCommandBuffer` 打在一张
   已被销毁的 `VkImage` 上（`invalid state`）。**豁免它 = 把真实清理缺陷藏起来**，
   所以不登记，按未豁免计。
2. **`MsaaSwapchain.UnsupportedLevelRejectedAtSwapchain` 的 2 条。** 它同样是负面对照
   （故意请求非法 `kBadSamples = 3`），但产出的错误是 `Couldn't find VkSwapchainKHR` /
   `Invalid VkSwapchainKHR` —— 内容是"swapchain 没建成"，而不是它想验的
   "非法 sample 数被拒"。**签名对不上它要验的东西**，登记进去等于给一条没达到
   目的的用例背书。不登记。

### 1.8 `pbrSceneFSuIrradiance` 那条对照的债

`L1ShaderProgramDevice.ExpandedArrayShapeReproducesLayout07991` 的名字说的是复现
`07991`，但参数类常数迁到 UBO 之后，**07991 已经不复现**，它退化成了 binding-0 的
`descriptorType` 不匹配。防线还在（计数确实涨了，2 条，签名对得上），但**验的不再是
它名字里那个 07991**。这条债在 `why` 字段里写明了，**没有动这个用例**（不在 `tools/` 范围）。

### 1.9 采集方式可靠性（用户要求第 (a) 条）

| 探针 | 结果 |
|---|---|
| A：`Command.RejectsInvalidRecordingOrder` 子进程 → 门控 `--run` | child_rc=0、gate_rc=1、抓到 2 条 |
| B：`DescriptorSlots.UnflushedTextureDrawRaisesLayoutError` | child_rc=0、gate_rc=1、抓到 2 条 |
| C：`Command.RecordsAllOps`（干净用例） | child_rc=1、gate_rc=0、0 条 |
| D：全量日志里最长一条 vk-ERROR | **511 字符**，尾部不完整的行只有 **1** 条 |

结论：`run_command()` 用的是 `subprocess.run(..., stdout=PIPE, stderr=STDOUT)`，
**stdout 与 stderr 合并捕获、无控制台折行**，长行不会被截断。控制台折行只影响
「PowerShell 里 `cmd /c ... > file`」这条路（那里确实有 1 条尾部不完整的行），
**本门控不走那条路**。所以采集方式不是这 35 条的成因，**不需要修脚本的采集逻辑**。

> 另一条独立的采集陷阱（t21 已修、本轮复现确认）：`python script.py > file` 在本机
> 产出 **UTF-16LE 无 BOM**，`[vk-ERROR]` 每字符后跟 NUL，正则永不命中 → 假绿。
> 本轮我自己的中间产物又踩了一次，说明这个通道还活着。门控的 BOM 探测 + "含 NUL 即硬失败"
> 是唯一拦截点，**不能动**。

### 1.10 正负对照（证明判据不是恒真/恒假）

在仓库内新增 `TestNoVkErrorExemption`（6 条，`tools/tests/test_check_scripts.py`），
锁住分流的每一种情形：

| 用例 | 期望 | 实测 |
|---|---|---|
| 阳性路径 0 条 | rc=0 | ✓ |
| 阳性路径 1 条 | rc=1 | ✓ |
| 负面对照命中登记签名、条数在区间内 | rc=0，输出 `其中负面对照豁免 1` | ✓ |
| **★ 负面对照混进 1 条计划外错误** | rc=1，输出 `豁免**未成立**` | ✓ |
| 负面对照跑了却一条都没触发 | rc=1，输出 `没有触发任何错误` | ✓ |
| 用例不在豁免表内 | rc=1，输出 `不在负面对照豁免表内` | ✓ |

另有一个 5 情形端到端对照（合成日志喂真实脚本）：

```
P1 纯阳性零错误                  want=0 got=0  OK
P2 仅负面对照(签名与条数都对)      want=0 got=0  OK
N1 阳性用例出现 vk-ERROR         want=1 got=1  OK
N2 负面对照零触发(防线可能失效)    want=1 got=1  OK
N3 负面对照混进计划外错误         want=1 got=1  OK
```

### 1.11 重构后门控的实测形态

```
python tools/check_no_vk_error.py --input <全量日志>
vk-ERROR 次数 : 35  (其中负面对照豁免 4,未豁免 31)
负面对照豁免(逐条核对签名与条数):
  ✓ DescriptorSlots.WrongDescriptorTypeIsObservable 命中 2 条(期望 2..2)
  ✓ L1ShaderProgramDevice.ExpandedArrayShapeReproducesLayout07991 命中 2 条(期望 2..2)
  ✗ DescriptorSlots.UnflushedTextureDrawRaisesLayoutError 豁免**未成立**,按未豁免计
...
结果: 失败 —— 31 次未豁免的 [vk-ERROR](共 35 次,其中负面对照 4)
rc=1
```

第 3 条对照显示 `✗` 是**正确的、故意的**：它名下 2 条里 1 条是它要造的
（`SHADER_READ_ONLY_OPTIMAL`），另 1 条是 §1.6 的 2D 纹理 `vkBindImageMemory` 缺陷
**寄居**在它这里。我登记的上限是 `(1,1)`，多出来的那条立刻把它踢出豁免 ——
这正是"允许非零"和"随便放过"的分界线。所以它的 2 条都计入 31 条未豁免。

**数字账**：35 = 4 豁免（对照 2 + 对照 3）+ 31 未豁免。31 = 9（2D 纹理图像页）
+ 11（t44 家族：`pbrSceneFSuIrradiance`）+ 7（t44 家族：`l3SceneVSpc`）
+ 2（对照 1 的 2 条）+ 2（`Command.RejectsInvalidRecordingOrder`）。

---

## 2. 门控 2：`check_deps_tests.py`

### 2.1 两个独立根因

**(1) 计数陈旧。** `--expect-files` 的默认值在 `6d36be2` 从 12 改成 13，而**同一个提交**
又新增了 `tools/tests/test_evidence_area_gate.py`（给证据区门控做自测）——
于是"改常量的人"和"加文件的人"是同一个，常量当场就差 1。之后 `124e63c` 又加了
`test_test_registry_gate.py`，差到 2。HEAD 上是 **14 个文件 vs 期望 13**。

逐个文件查过引入提交，**14 个全是有意的**，没有孤儿文件：

```
1601b51 (2026-08-28) test_mirror.py            ← 镜像测速层
2c67cd6 (2026-08-23) test_fetch.py             ← 第三方源码拉取
8984813 (2026-08-23) test_pool.py              ← pool 路径/状态
...
20dd05e (2026-11-03) test_check_scripts.py 等   ← 各 gate 的自测
6d36be2 (2026-11-16) test_evidence_area_gate.py ← 证据区 gate 的自测
124e63c (2026-11-17) test_test_registry_gate.py ← 删测试登记 gate 的自测
```

**(2) `test_mirror` 的时钟断言不稳定。** `test_mirror.py:46` 断言
`mirror._probe()` 的返回值 `> 0`，而 `_probe()` 内部是
`start = time.monotonic()` … `return time.monotonic() - start`。本地 mock 掉
`urlopen` 之后两次读取之间没有系统调用，**差值可能正好 0.0**，报
`AssertionError: 0.0 not greater than 0`。

### 2.2 修法

**(1) 从"记得改常量"改成"清单自我说明"。**

- 新增 `EXPECTED_FILES`，把 14 个文件名逐条登记；`--expect-files` 默认值改为
  `len(EXPECTED_FILES)`——**只改一处**。
- 除了判数目，还做**集合比对**：缺文件 → `缺失(被删或被改名)`；多文件 →
  `多出(新加的请登记进 EXPECTED_FILES 并列明它给哪个脚本做自测)`。
  这样"删一个、加一个"这种**等价替换**（计数仍是 14）也拦得住。
- docstring 里写明「期望值 14 的来历」和逐文件引入提交，并明确点出
  "每次加文件就把常量 +1"是脆弱的。

**(2) 把不稳定断言换成有判别力的不等式。**
`self.assertGreater(t, 0)` → `self.assertGreaterEqual(t, 0.0)`，并**补上反向对照**，
不让它退化成恒真：

- `test_probe_zero_elapsed_is_accepted`：冻结时钟（`monotonic` 注入 `[5.0, 5.0]`）时
  必须**判过** —— 这是原来 `> 0` 会红的那种情形；
- `test_probe_equal_clock_is_not_none`：`0.0` 不能被当成"不可达"（`None`），
  并顺带验证 `pick_mirror_prefix()` 在 `_probe` 返回 0.0 时把它当**最快**镜像选中；
- `test_zero_and_none_are_not_conflated`：同一条断言下 `-0.5`（AssertionError）
  与 `None`（TypeError）都必须红；
- `test_probe_negative_elapsed_is_contract_violation`：端到端——`monotonic` 回拨时
  `_probe` 返回 `-0.5`，断言必须拦住。

**为什么不等式仍然有判别力**：被测契约是「成功时返回**非负**的耗时秒数」。
真值取反、取错对象、或取到别的时钟，都会给出负数 → 断言红。
唯一被放过的情形是"两次读数落在同一刻度"——那是**合法的 0 秒**，不是缺陷。

补一条本机测量，解释这个 flaky 到底有多真：`time.monotonic()` 在本机
（`QueryPerformanceCounter`，标称分辨率 1e-7 s）**连续两次调用**有约 21% 的概率
返回同一个值（19999 次里 4211 次差值为 0.0）。也就是说 `> 0` 这个断言在
"两次读数之间没有系统调用"时**天然是不稳定断言**，不是"环境碰巧"。

### 2.3 正负对照（用户要求）

用注入时钟把"不稳定的那一半"变成确定的，四情形两两成对：

```
NEG  > 0     + 冻结时钟(5.0,5.0)   → rc=1  AssertionError: 0.0 not greater than 0   ← 事故症状复现
POS  >= 0.0  + 冻结时钟(5.0,5.0)   → rc=0  OK                                        ← 修好
NEG  >= 0.0  + 时钟回拨(7.5,7.0)   → rc=1  AssertionError: -0.5 not greater than or equal to 0.0  ← 仍能抓真缺陷
POS  > -1.0  + 时钟回拨(7.5,7.0)   → rc=0  OK                                        ← 恒真对照,证明上面的 NEG 不是环境噪声
```

另外用真实时钟跑 `mirror._probe` 2000 次：中位耗时 0.35 ms，**最短 0.27 ms，
一次 0.0 都没有**。所以 `> 0` 在本机当前硬件上**碰巧一直过**——
这就是为什么 t43/t34 报"偶发红"、而我一上手跑 15+ 次全绿；它**不是已经不红了**，
只是"碰巧没红"。这条断言必须按契约修，不能因为"现在跑是绿的"就不动。

### 2.4 门控 2 的正负对照（用注入的假树，不污染真仓库）

| 情形 | rc | 输出 |
|---|---|---|
| P0 原样 | 0 | `发现 14 个用例文件，与 EXPECTED_FILES 逐名一致` / `OK ran=266 failed=0 skipped=0` |
| N1 删掉 `test_mirror.py` | 1 | `FAIL 用例文件数 13 != 预期 14` |
| N2 删一个 + 加一个 `test_zz_imposter.py`（计数仍是 14） | 1 | `FAIL 用例文件集合与 EXPECTED_FILES 不符` / `缺失(被删或被改名): ['test_mirror.py']` / `多出: ['test_zz_imposter.py']` |
| N3 注入一条必失败用例 | 1 | `FAIL rc=1 ran=258 failed=2` |

> N3 注释：`failed=2` 而不是 1，因为注入的失败用例本身又让
> `test_project_gen` 里的真实项目存在性断言连带红了一条（假树在临时目录，找不到
> `EasyPainter/deps.yaml`）。**这两条都是"树被改坏了"的下游，不影响结论**：
> 门控确实因为用例失败而变红。

仓库内也新增了 `TestDepsTestsManifest`（3 条）锁住清单：
`EXPECTED_FILES` 与磁盘逐名一致、长度是 14、以及"删一个加一个"的集合比对确实报出
`缺失/多出`。

---

## 3. 15 个 check 脚本的退出码表（`ed2d55c` + 本轮 `tools/` 改动）

| # | 脚本 | rc | 关键输出 |
|---|---|---|---|
| 1 | `check_deps_tests.py` | **0** | `发现 14 个用例文件，与 EXPECTED_FILES 逐名一致` / `OK ran=266 failed=0 skipped=0` |
| 2 | `check_evidence_area.py` | **0（skip，不是 pass）** | `不适用: HEAD 里没有 MagicBlocks/.probe-tmp 的跟踪文件` |
| 3 | `check_l3_command_parity.py` | 0 | `G8 通过: L3 与 backend 完全解耦(扫描 42 个文件)` |
| 4 | `check_l3_no_alloc_in_hotpath.py` | 0 | `G6 通过: L3 热路径零堆分配(扫描 42 个文件)` |
| 5 | `check_l3_no_gameplay_names.py` | 0 | `G7 通过: L3 primitives 层零玩法名(扫描 42 个文件)` |
| 6 | `check_layer_purity.py` | 0 | `[G3] OK backend 外扫描 210 个文件、backend 内 49 个文件` |
| 7 | `check_no_geometry_shader.py` | 0 | `[G1] OK 扫描 287 个文件,无几何着色器` |
| 8 | `check_no_raw_alloc.py` | 0 | `[G4] OK 扫描 257 个文件,全仓零裸内存分配` |
| 9 | `check_no_vk_error.py` | **1** | `结果: 失败 —— 31 次未豁免的 [vk-ERROR](共 35 次,其中负面对照 4)` |
| 10 | `check_offscreen_first.py` | 0 | `R1 门控通过: 离屏出口无窗口依赖、无 swapchain 依赖` |
| 11 | `check_png_deterministic.py` | **0** | `通过: 'render' 确定性(sha256=bd67c9f7012e4014...)` |
| 12 | `check_scene_no_clock.py` | 0 | `L2 时钟门控通过: 14 个文件 / 4924 行,未发现时钟 API` |
| 13 | `check_test_registry.py` | 0 | `[G-TESTREG] OK 测试登记表与基线一致: 45 条` |
| 14 | `check_ui_no_readback.py` | 0 | `[UIG1] OK 扫描 12 个 UI 文件,零回读` |
| 15 | `check_ui_single_submit.py` | 0 | `[UIG2] OK 扫描 61 个 UI 文件` |

**14 绿 / 15，唯一红的是 `check_no_vk_error.py`，红的原因是 31 条真实缺陷。**

两条带参数的脚本按正确参数跑：

- `check_no_vk_error.py` 必须带 `--input` 或 `--run`，无参时 argparse 直接 rc=2
  （`error: one of the arguments --input/-i --run/-r is required`）——
  这是**用法错误**，不是绿灯，也不能算"跳过"。
- `check_png_deterministic.py` 必须带 `--cli/--sub/--outdir`。
  本轮用 `MagicBlocks/build-t45/magicblocks-l0-cli.exe render` 跑通，rc=0。
  （t43 §6.1 记的是"阻塞已解除但结果未知"，本轮**补上了这个未知**：通过。）

### 3.1 `check_evidence_area.py` 到底是"跑"还是"跳过"

**是跳过（skip），不是通过（pass）。** 证据：

- 脚本正常起来、正常退出 0，输出里**自己写着**「这条是『跳过』不是『通过』」；
- `git ls-files MagicBlocks/.probe-tmp` → **0 个文件**；`git ls-tree -r HEAD` → 0 个；
  `87f7572^` → **497** 个（提交说明：`chore: 移除 .probe-tmp 历史排查快照…`）；
- 反证：把 `MIN_TRACKED` 改成 10000 强制抬高基线，**输出一字不变、仍 rc=0** ——
  说明"低于基线"那条判定分支**一次都没进入**。

所以这道门控在当前 HEAD 上**没有任何可判定对象**，它给出的 0 不代表"证据区完好"。
要让它是真的 pass，只能把 `.probe-tmp` 的跟踪文件加回来（把目录恢复），
本轮**不做**（不是用户裁定的修复范围，且属于"恢复被有意删除的证据"这种需要单独决定的事）。

---

## 4. 用例回归

| 时点 | `tools/tests` |
|---|---|
| 改动前（HEAD `ed2d55c`） | 253 条，1 条红（`test_mirror.TestProbe.test_probe_returns_elapsed_on_success`） |
| 改动后 | **266 条，0 红 0 跳过**（+13 条全为新加自测：`TestNoVkErrorExemption` 6 条、`TestDepsTestsManifest` 3 条、`TestProbe` 新增 4 条） |

命令与结果：

```
python -m unittest discover -s tools/tests -t .
Ran 266 tests in ~15s
OK

python tools/check_deps_tests.py
[deps-tests] 发现 14 个用例文件,与 EXPECTED_FILES 逐名一致
[deps-tests] OK ran=266 failed=0 skipped=0
rc=0
```

**既有用例一条都没改判**：`TestNoVkErrorGate`（8 条）与 `TestNoVkErrorEncoding`
（9 条）原样全绿 —— `scan_text()` 从 3 元组变 4 元组，`report()` 多一个
可选参数 `tests_seen=None`，旧调用点不受影响。

---

## 5. 改动清单（只动 `tools/`）

| 文件 | 改动 | 行数 |
|---|---|---|
| `tools/check_no_vk_error.py` | 新增判据形态说明、`NEGATIVE_CONTROLS`、`_match_control()`、`split_controls()`、`scan_text()` 返回 `tests_seen`、`report()` 打印逐条对照结论 | +228 / − |
| `tools/check_deps_tests.py` | 新增 `EXPECTED_FILES`、默认值改为 `len(EXPECTED_FILES)`、集合比对、docstring 逐文件来历 | +62 / − |
| `tools/tests/test_check_scripts.py` | 新增 `TestNoVkErrorExemption`(6) + `TestDepsTestsManifest`(3) | +166 |
| `tools/tests/test_mirror.py` | `assertGreater` → `assertGreaterEqual` + 4 条对照用例 | +46 / −1 |

未触碰：`MagicBlocks/src/**`、`MagicBlocks/tests/**`、`vulkan_cubemap.cpp/.h`（t44 已提交）、
仓库根下 157+ 个 untracked 文件（`.probe-*`、`PbrViewer/`、`MainActivity.kt` 等）。

---

## 6. 挂账（本轮没修、也不该在本任务里修）

1. **2D 纹理/离屏目标的图像页没按 `memoryTypeBits` 取页** → 9 条
   `vkBindImageMemory`。这是 §1.6 那条，**不是 t43 的立方体贴图问题**，
   t43/t44 都不会消掉它。要改 `vulkan_texture.cpp` 的取页策略
   （或让 `bind_image_memory` 能按需换页），属 L0 device / L1 resources 的实现改动。
2. **`pbrSceneFSuIrradiance` 与 `l3SceneVSpc` 两个家族（18 条）** 归 t44 的
   着色器反射/描述符布局工作。t44 合入后这 18 条应消失，届时本门控应变成
   `35-18 = 17 条`（4 豁免 + 13 未豁免）；若只降一部分，差额会逐条列出来。
3. **`Command.RejectsInvalidRecordingOrder` 的 2 条清理缺陷**（§1.7-1）。
4. **`MsaaSwapchain.UnsupportedLevelRejectedAtSwapchain` 的 2 条**
   （§1.7-2）——它验的东西和它造出来的错误对不上，需要单独裁定这条用例还要不要。
5. **`ExpandedArrayShapeReproducesLayout07991` 已不复现 07991**（§1.8）。
6. **`check_evidence_area.py` 在 HEAD 上恒为 skip**（§3.1）。
