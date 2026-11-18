# t52 · t13 真机测量：单链实际占 —— 15.7 倍劈开了

> 任务：t13（soak-runner，attempt 2，attempt_id `6351ec70-0f15-4a4e-88a2-720ac586eedc`）
> 纪律：只测不改源码。未改阈值/断言/参数。
> 载体：**真机** XCD1205AF826201978（非 AVD；同链路上另有 emulator-5560，全程未使用）

---

## 0. 一句话结论

**15.7 倍里，我们自己分配器只占 1.51×；剩下 14.26× / 4,061 MB 落在分配器之外。**
分配器实付 **439,374 KB（429 MB）**，而 GL mtrack 报 **4,598,284 KB（4,490 MB）** ——
**90.4% 的显存不是我们 create_image 循环分配的**。
⇒ 方向是**驱动侧 / 统计口径**，不是我们自己的分配代码。

---

## 1. 一行实测数据（本次测量的全部价值）

```
11-19 06:01:17.616  27071 27071 I MagicBlocks: [swapchain] 占用 2160x1440 images=4 samples=4
    形状下限=291600 KB (MS 194400 KB 深度 97200 KB)
    | 分配器 活页=19 页字节=439374 KB 累计申请=21 累计归还=2 存活=1 倍数=150/100
```

同刻（06:01:32，`dumpsys meminfo com.magicblocks.pad`）：

```
   EGL mtrack    85064    85064        0        0    85064
    GL mtrack  4598284  4598284        0        0  4598284
        Graphics:  4683348                        4683348
       TOTAL PSS:  4771980
```

---

## 2. 劈开算术

| 项 | KB | MB | 占 GL |
|---|---|---|---|
| 形状下限（算术：MS 194,400 + 深度 97,200） | 291,600 | 284.8 | 6.3% |
| **分配器实付 `total_page_bytes()`** | **439,374** | **429.1** | **9.56%** |
| GL mtrack 总量 | 4,598,284 | 4,490.5 | 100% |
| **分配器之外**（GL − 页字节） | **4,158,910** | **4,061.4** | **90.4%** |
| 分配器多付于形状下限 | 147,774 | 144.3 | 3.2% |

倍数：
- `GL / 形状下限 = 15.77×`（与 captain 的 15.7 一致，形状下限 291,600 KB 精确复现）
- `分配器页字节 / 形状下限 = **1.51×**` ← **我们自己的账，几乎对得上**
- `(GL − 页字节) / 形状下限 = **14.26×**` ← **落在分配器之外**

### 判读（按派单第 6 条）

派单给的三条分支：
- 报 ≈285~332 MB ⇒ 4,208 MB 在分配器之外，**方向是驱动侧/统计口径**
- 报 GB 级 ⇒ 分配层已定位，方向是我们自己的 create_image 循环
- 没打出来 ⇒ 报量具未生效

**实测 439,374 KB = 429 MB，落在第一分支（≈285~332 MB 的量级带）**。
差额 4,061 MB 在分配器之外 ⇒ **方向是驱动侧 / 统计口径，不是我们的分配代码。**

补充明细：
- 活页 **19**，其中交换链应占 8 张（4 MS + 4 深度），**其余 11 张是非交换链页**（纹理/UBO/其它）。
  所以 429 MB 里还混着 11 张非交换链页，**交换链本身的份额比 429 MB 更小**。
- 平均页 23,125 KB；单张 MS 图理论 48,600 KB、单张深度 24,300 KB —— 量级自洽，**没有重复分配的迹象**。
- `累计申请=21 / 累计归还=2 / 活页=19`：齐平（21−2=19），**无泄漏迹象**，说明本分配器的申请-归还账是平的。

---

## 3. 存活链数（派单第 7 条）

```
[swapchain] +ctor 存活=1 累计创建=1
[swapchain] 占用 ... 存活=1
```

**仍是 1，且全日志无 `-dtor`、无第二次 `+ctor`**（`累计创建=1`）。t12 的修复没有破坏单链不变量。

---

## 4. 量具确实生效（排除"没打出来"的可能）

- 三重校验：① 头文件/源文件在 HEAD `e83e162` 中存在（`total_page_bytes` @ `vulkan_allocator.cpp:1436`，`log_chain_footprint` @ `vulkan_swapchain.cpp:497`）；② 冷构建产物 `lib/arm64-v8a/libmagicblocks.so` 内含字符串 `[swapchain] 占用`、`形状下限`、`页字节`、`累计申请`、`累计归还`、`倍数`（逐条 `Contains` = True）；③ 真机 logcat 实打出来。
- 日志级别：`__android_log_print(ANDROID_LOG_INFO, "MagicBlocks", ...)`，INFO 不会被默认级别挡住。

**注意标签差异**：Android 分支打印的行首是 `[swapchain] 占用 ...`（不是 `[swapchain] footprint ...`）。`footprint` 只出现在非 Android 的 `std::fprintf` 分支和源码注释里，所以 `Select-String 'footprint'` 在真机上**故意匹配不到**——这不是量具失效。

---

## 5. 载体与构建核对

| 项 | 值 |
|---|---|
| 设备 | XCD1205AF826201978（MDP1221，Android 14，arm64-v8a，2160x1440@横屏） |
| 源码 | HEAD = `e83e162`（含 t12 量具） |
| 构建 | `gradle clean assembleDebug --no-daemon --offline`，BUILD SUCCESSFUL in 1m 18s |
| **APK sha256（构建产物）** | **d438d945f8c905bd89cc9216078a597e3e667cb5a11cdbadb3383a832497f7e6** |
| **设备 base.apk sha256** | **d438d945f8c905bd89cc9216078a597e3e667cb5a11cdbadb3383a832497f7e6** ✅ 一致 |
| versionCode / versionName | 1 / 1.0 |
| lastUpdateTime | 2026-11-19 06:00:13 |
| install | 先 `adb uninstall` 再 `install`（全新装，非替换） |

**构建坑记录（给后续批次）**：`gradlew.bat` 报 `zip END header not found` —— 缓存里 `gradle-9.5.0-bin\estug5qhtw5xqrldjyqnn9yr5\gradle-9.5.0-bin.zip` 损坏，wrapper 转而去下载 `.sha256` 又失败。**绕过方法**：直接调用已解压的发行动版
`%USERPROFILE%\.gradle\wrapper\dists\gradle-9.5.0-bin\2galkx1zri6lsojovcdg9wmmktbxcru2laewu2tvz408xohk66\gradle-9.5.0\bin\gradle.bat`
（同版本 9.5.0，非降级；`--offline` 不触发下载）。无需删缓存、无需改 wrapper 配置。

**冷启动**：`am start` **不带 `-W`**，返回耗时 **112 ms**（对比 `-W` 的 7,625 ms），t=0 未被推迟。

---

## 6. 顺带观测到的两件事（不计入本次结论，但请后续注意）

1. **`dumpsys meminfo` 解析陷阱（重申，已再踩一次）**：用 `Select-String 'GL mtrack'` 会**误匹配 `EGL mtrack` 行**（因为 EGL 行里也含 "GL mtrack" 子串），读出 85,064 的假低值。必须用 `'^\s+GL mtrack'` 或 `'EGL mtrack'` 分开。本次一度据此误判"GL 从 4.6GB 掉到 85MB"，核对后是解析错误，真实值一直在 4,598,284 ↔ 4,600,332 KB。
2. **`BLASTBufferQueue` 刷屏**：冷启动后 `27125` 线程持续报
   `acquireNextBufferLocked: Failed to acquire a buffer, err=NO_BUFFER_AVAILABLE`（数十行/秒），
   与 `GPU 指标本机不可得: Can't find service: gfxinfo` 一并出现。
   本次不影响 footprint 读数，但**它意味着上屏侧在丢帧**，建议 D13 相关批次关注。

---

## 7. 局限 / 未覆盖

- **本行只量到本分配器**。分配器之外那 4,061 MB 的构成（驱动 resolve/tiling/mip/双列口径）
  本机无法再分，需要厂商 profiler 或 Graphics 列拆分，超出我的可测范围。
- 单次冷启动单次读数；未做重复冷启动复测（时间预算）。存活链数与页数在单次内自洽。
- 未测前后台/旋转（不在本任务范围）。

---

## 8. 原始数据

| 文件 | 内容 |
|---|---|
| `t13-swapchain-lines.txt` | 全部 `MagicBlocks` 标签日志（54 行），含目标行 |
| `t13-logcat-all.txt` | 冷启动全过程 `logcat -b all` 全量（3,769 行） |
| `t13-meminfo.txt` / `t13-meminfo-final.txt` | `dumpsys meminfo` 原始输出（测量时刻 / 复测时刻） |