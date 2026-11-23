# t20-③ 实验设计：GPU_ONLY 资源该点哪一类内存

> 状态：**设计定稿，待真机**。真机被 `com.dsh.pbrviewer` 占用（BUSY，48~63% CPU）。
> 本文只写"怎么测"和"预期什么"，读数一律留空 —— **空着比编强**。

## 0. 背景：为什么这一项最难归因

本机（Mali-G57 MC2 / MT8781）只有 3 个 memoryType，且**没有**"纯 DEVICE_LOCAL、
CPU 不可见"的类型：

| Type | propertyFlags | 用途 |
|---|---|---|
| 0 | `0x7` DEVICE_LOCAL \| HOST_VISIBLE \| HOST_COHERENT | 现状全部 640 MB 落这里 |
| 1 | `0xb` DEVICE_LOCAL \| HOST_VISIBLE \| HOST_CACHED | 当前 0 |
| 2 | `0x11` DEVICE_LOCAL \| LAZILY_ALLOCATED | 当前 0（②要用） |

所以"让 GPU_ONLY 资源不要 HOST_VISIBLE"在本机**物理上办不到** —— 只能在
Type 0 与 Type 1 之间选。两者**容量可能完全相同**，这就使"只看显存大小"的判据失效：
选错类型不会省字节，只会变慢。**因此判定指标必须是三维的**（见 §2）。

## 1. 三组对照

| 组 | flag 文件内容 | VMA 侧行为 | 含义 |
|---|---|---|---|
| 对照 | 无（或 `gpufix=0`） | VMA 自选（现状实际落 Type 0） | 基线 |
| 实验 1 | `gpufix=1` | `apply_gpu_only_type` 把 `memoryTypeBits` 钉成 `1<<1`，清空 required/preferredFlags | 点名 Type 1 HOST_CACHED |
| 实验 2 | `gpufix=2` | 同上，钉成 `1<<0` | 点名 Type 0 HOST_COHERENT |

每组**两轮冷启**（`am force-stop` → `am start`），共 6 轮。
`gpufix` 只作用于 `allocate_image_page` 的 DEVICE_LOCAL 分支，不动 buffer 页、
不动 staging、不动 ② 的 memoryless 通路 —— 归因边界干净。

## 2. 判定指标（三维，缺一不可）

### 指标 A：每类资源的 memoryTypeIndex 实际落点
来源：`[ALLOC]` 审计行里的 `type=` 与 `actual=0x..[FLAGS]`。
**这是唯一能证明"flag 真生效了"的证据** —— 不看到 `type=1` 就不能说实验 1 跑起来了。
同时看 `[MEMLESS]` 行确认 ② 没有把图像抢走。

### 指标 B：显存
来源：`[VMA] swapchain total ... blockBytes=..KB allocationBytes=..KB` + `dumpsys meminfo`
的 `GL mtrack`。
**前置预期：A、B、C 三组的 blockBytes/AllocationBytes 应当基本相同。**
如果 Type 1 让 blockBytes 变小，那是因为 VMA 的块策略变了（偶然），不是类型本身省了内存 ——
报告里必须把这个区别写清楚。

### 指标 C：帧时间 / 读写带宽 —— **不能用不存在的埋点**
captain 提到用「现成的 `MB_PERF ms_avg`」。**我已核实：全仓 grep `MB_PERF` / `ms_avg`
零命中，这个埋点不存在。** 唯一存在的计时是 `scene_renderer.cpp:2763-2784` 的
IBL CPU 预计算（`IBL 预计算: 辐照度 x.xms | 预滤波 x.xms`），那是启动一次的 CPU 耗时，
与"GPU 读这块内存快不快"无关，**不能拿它当带宽指标**。

因此改用**可复现的帧节奏测量**（与前序 t14 同源手段）：

```powershell
# 采样窗口 20 秒，取帧数差算 fps
$t0 = adb shell dumpsys gfxinfo com.magicblocks.pad | Select-String 'Total frames rendered'
Start-Sleep -Seconds 20
$t1 = adb shell dumpsys gfxinfo com.magicblocks.pad | Select-String 'Total frames rendered'
fps = ($t1 - $t0) / 20
```

补充 `dumpsys gfxinfo ... framestats` 的 `ms_avg` / `ms_max`（每个帧段的 Draw/Prepare/
Process/Execute 耗时），它比单一 fps 更能反映"慢在哪一段"。

**判定逻辑：**
- 三组 fps 差异 **< 5%** → 称"无收益"，**不采用**新类型（不为了零收益改代码）。
- Type 1 明显更慢 → 如实写 **"Type 1 更慢，不采用"**，并给出量化（fps 从 X 掉到 Y）。
- Type 1 明显更快 → 也需要第二轮复现才认，且要说明机理。

## 3. 前置预期（写在这里，测完对照）

**captain 预判：Type 1（HOST_CACHED）对 GPU_ONLY 资源可能更慢，因为 CPU 缓存维护对
GPU 写入无益。**

我同意这个方向，并补充两条机理理由：
1. HOST_CACHED 的内存需要 CPU 侧 cache 一致性维护；GPU 只写不读、CPU 完全不碰时，
   这份维护是纯开销。
2. 顶点/索引（各 64 MB）是 GPU 每帧大量读取的热数据，普通 write-combined/coherent
   映射在顺序读上通常不劣于 cached 路径，反而可能因 snoop 变慢。

**若实测无收益甚至更慢，报告结论就写"不采用"，并把这一项从"可优化"列表里划掉** ——
这本身就是一个有价值的结论：它证明"按需求精准请求"在**本机硬件**上对类型选择无解，
真正的收益只能来自 ①②。

## 4. 命令模板（真机 FREE 后直接跑）

```powershell
# 对照
powershell -NoProfile -ExecutionPolicy Bypass -File 'MagicBlocks\.probe-tmp\t20-one-run.ps1' -Tag 'g0-r1' -WaitSec 30
powershell -NoProfile -ExecutionPolicy Bypass -File 'MagicBlocks\.probe-tmp\t20-one-run.ps1' -Tag 'g0-r2' -WaitSec 30
# 实验 1：Type1
powershell -NoProfile -ExecutionPolicy Bypass -File 'MagicBlocks\.probe-tmp\t20-one-run.ps1' -Tag 'g1-r1' -WaitSec 30 -EnvFlags 'gpufix=1'
powershell -NoProfile -ExecutionPolicy Bypass -File 'MagicBlocks\.probe-tmp\t20-one-run.ps1' -Tag 'g1-r2' -WaitSec 30 -EnvFlags 'gpufix=1'
# 实验 2：Type0
powershell -NoProfile -ExecutionPolicy Bypass -File 'MagicBlocks\.probe-tmp\t20-one-run.ps1' -Tag 'g2-r1' -WaitSec 30 -EnvFlags 'gpufix=2'
powershell -NoProfile -ExecutionPolicy Bypass -File 'MagicBlocks\.probe-tmp\t20-one-run.ps1' -Tag 'g2-r2' -WaitSec 30 -EnvFlags 'gpufix=2'
```

每轮后 `am force-stop com.magicblocks.pad`（脚本已内置）。

## 5. 失败模式（预设，遇到就如实报）

| 症状 | 含义 | 处理 |
|---|---|---|
| `[ALLOC]` 里 `type=` 仍是 0（`gpufix=1` 时） | `apply_gpu_only_type` 没生效，或 VMA 拒绝了单 bit | 报"flag 未生效"，查 `memoryTypeBits` 是否真被钉住 |
| `vmaAllocateMemory(图像页)` 报 OOM / `FEATURE_NOT_PRESENT` | 驱动的 `memoryTypeBits` 本就不含该类型 | 报"该类型对这类资源不可用"，这是诚实失败 |
| fps 三组无差异 | 类型选择对本机性能无影响 | 报"无收益，不采用" |
| 帧时间抖动大到超过组间差异 | 采样噪声盖过信号 | 加到 4 轮，报中位数与离散度，不硬下结论 |