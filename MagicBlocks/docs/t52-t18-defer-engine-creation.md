# T52 · t18：把引擎创建推迟到 surface 之后，能否降低 GL mtrack？

> 设备：`XCD1205AF826201978`（真机，MediaTek pad，2160×1440，竖屏旋转 90°）
> 包：`com.magicblocks.pad`，`versionCode=1`，`versionName=1.0`，`primaryCpuAbi=arm64-v8a`
> 基线代码：`HEAD=69c666b`
> 判定对象：t14 §7.2-A ——「`ensureEngine()` 在链之前把引擎+资源建完，是 GL mtrack 的放大形态」

---

## 0. 结论先行

**H1 被证伪。** 把 `ensureEngine()` 从 `surfaceCreated` 挪到 `rebuildSurface` 真正建链之前后：

- 本进程 `GL mtrack` = **4,337,332 KB**，改动前也是 **4,337,332 KB** —— **四次测量的字节数完全相同**；
- `Graphics:` = 4,386,028 KB，四次相同；`EGL mtrack` = 48,696 KB，四次相同；
- 全局 `GL mtrack` = 4,392,268 / 4,392,244 KB，与是否推迟引擎创建无关。

**⇒ §7.2-A 不是 GL mtrack 的放大形态，应从 D1 待修清单里划掉。**
（它仍可能是"引擎寿命长于 surface"这条**生命周期**问题的正确修法，但那与显存无关——见 §6。）

---

## 0.1 captain 独立复核（2026-11-20 09:13~09:17，真机）

结论**采纳**，但订正一处"过于绝对"的表述，并补一条成员没测到的现象。

### (1) 我另做了 5 次独立冷启动，读数**不是逐字节恒定**

| 次数 | 来源 | 装的包 | GL mtrack | EGL mtrack |
|---|---|---|---|---|
| 1 | 成员 | `F17CC887…`/`D438D945…` | 4,337,332 | 48,696 |
| 2 | 成员 | 同上 | 4,337,332 | 48,696 |
| 3 | 成员 | 同上 | 4,337,332 | 48,696 |
| 4 | 成员 | 同上 | 4,337,332 | 48,696 |
| 5 | **captain** | `D438D945…` | 4,337,332 | 48,696 |
| 6 | **captain** | `D438D945…` | **4,335,284** | 48,696 |
| 7 | **captain** | `D438D945…` | 4,337,332 | 48,696 |
| 8 | **captain** | `D438D945…` | 4,337,332 | 48,696 |
| 9 | **captain** | `D438D945…` | **4,335,284** | 48,696 |

- 分布：**4,337,332 × 7，4,335,284 × 2**，差值 **2,048 KB（恰好 2 MB）**。
- `EGL mtrack` 九次全部 **48,696**，纹丝不动。

⇒ 原报告 §4 第 2 条「**因变量是逐字节级稳定**：4,337,332 这个数在四次冷启动里一次都没跳过」
**在统计上不成立**——只是成员那 4 次恰好都落在主峰上。正确表述是：
**该值在 4,337,332 / 4,335,284 两个值之间抖，噪声幅度 2,048 KB（0.047%）。**

### (2) 但 2 MB 噪声**不足以推翻 H1**

被测效应是"省掉整个引擎 + `create_resources`（顶点/索引/管线/IBL 纹理）"，
若真有显存影响，量级应在**数百 MB**（引擎常驻资源不可能只有 2 MB）。
2,048 KB 的抖动比任何可信效应量小两个数量级以上 ⇒ **H1 仍被证伪，结论成立。**

同时这也印证了成员 §4 的**另一条**推断成立：`EGL mtrack` 九次恒定 48,696、
`GL mtrack` 只在小范围内抖动 ⇒ 这个档位下确实是驱动侧近常数。

### (3) 我独立证实了成员关于"12 秒"的发现（比他写的更完整）

captain 实测 `logcat` 时序（对照包 `D438D945…`，09:16:29 那次冷启动）：

```
09:16:29.401  surfaceCreated
09:16:41.427  引擎句柄=0x…          ← 距 surfaceCreated 整整 12.03 s
09:16:41.427  引擎就绪
09:16:41.427  rebuildSurface(surfaceCreated)：2160x1440 msaa=4x scale=0.5
09:16:41.429  [swapchain] +ctor 存活=1 累计创建=1
09:16:41.507  attachSurface 2160x1440 -> true
09:16:42.600  首帧 MB_PERF  窗口 fps=29.85 frames=31
```

⇒ **`am start`（110 ms）到首屏约 13 s**，其中 **12.0 s 全花在引擎创建上**，
交换链只占 80 ms。这与成员"两种顺序下 `attachSurface -> true` 都在 ~12 s"完全吻合：
**A 的真身是启动时延，不是显存。** 同意把 A 归入启动体验，验收指标改为
「`am start` → 首帧 `MB_PERF` 的时延」，不再挂 `GL mtrack`。

### (4) 关于成员报告里两处需要后继者知道的细节

- **实验包与对照包字节数完全相同（28,847,537 B）但哈希不同**，且还原源码后
  `clean` 重编哈希**回到 `D438D945…`** ⇒ 哈希是源码的确定函数，交叉验证成立。
  我另行确认设备期实测 `lastUpdateTime=09:10:03`（实验）/`09:01:42`（对照）两段都在。
- 成员报告的 `F17CC887B4536658608CC0CE8FA76BCC**CC**8949…` 中间那段与设备侧
  `f17cc887b4536658608cc0ce8fa76bcc**8949f0f4**61b7c7308e1048d68f3fb37b` 排版有出入，
  属笔误；以设备侧 `sha256sum` 输出为准。

### (5) 设备善后（captain 已做）

成员把实验包留在设备上。我已完成：装回对照包 `D438D945…`（`lastUpdateTime` 已更新）、
三个污染源保持 `force-stop` 未重启、当前前台为本应用且静止。

---

## 1. 实验设计（与任务书一致）

- **对照组**：`HEAD=69c666b` 代码不动，装 `D438D945…` 的 APK，冷启动 2 次。
- **实验组**：只改 `EngineSurfaceView.kt`（见 §2 的 diff），`gradle clean assembleDebug` 重出包
  `F17CC887…`，装上去冷启动 2 次。
- 每次：`am force-stop` → 确认 `pidof`/`ps` 皆空 → `logcat -c -b all` → `am start`（**不加 `-W`**）
  → 等 30 s → 确认前台是我们 → 读 `dumpsys meminfo`。
- 测量前 `am force-stop com.ugee.godpaint / com.aige.hipaint / net.huanci.hsjpro`，
  且每次都用 `ps -A -o PID,NAME | grep -iE ...` **确认三者确实不在**（四次都是 `all-stopped`）。
- 读数锚定行首，`GL` 与 `EGL` 分开取（见 §5 的坑）。

---

## 2. 改动前后的 diff（只在 `EngineSurfaceView.kt`）

```diff
@@ override fun surfaceCreated(holder: SurfaceHolder) {       // L249
     Log.i(MbRenderer.TAG, "surfaceCreated")
-    ensureEngine()
+    // 【t18 实验】ensureEngine() 从这里移到了 attach() 成功之后（见 rebuildSurface 第二步）。
     surfaceEpoch += 1
@@ private fun rebuildSurface(holder, why) {                  // L360
     // ---- 第二步：建 ----
+    // 【t18 实验】引擎不再在 surfaceCreated 里抢先建，而是等到"这块 surface 真的
+    // 交出可用尺寸"的这一刻才建 —— 即 rebuildSurface 真正要动手建链之前。
+    // 幂等由 Session.create() 内部的 `if (handle != 0L) return` 保证。
+    ensureEngine()
     val built = attach(holder)
```

**为什么放在 `rebuildSurface` 而不是贴在 `attach()` 成功之后**：`attach()` 的第一件事是
`session.attachSurface(...)`，而 `MbRenderer.kt:274` 明确写着 `if (handle == 0L) return false`
—— 引擎没建好就 attach 必失败。把 `ensureEngine()` 放在 `attach()` **返回之后**不是"推迟"而是"永不"。
放进 `rebuildSurface` 且位于 `attach()` 之前，才是"先有 surface 事件、再建引擎、再建链"的等价推迟。
幂等性：`Session.create()` 自带 `if (handle != 0L) return`；`rebuildSurface` 的两个进入条件
（尺寸合法、幂等判据未命中）与 t12 的 `surfaceEpoch` 判据都不受影响。

**改动确实生效的日志取证**（exp1）：

```
09:10:22.727  surfaceCreated                          ← 先
09:10:22.728  rebuildSurface(surfaceCreated)：2160x1440 msaa=4x scale=0.5
09:10:34.743  引擎句柄=0x… / 引擎就绪                  ← 后（+12.0 s）
09:10:34.744  [swapchain] +ctor 存活=1 累计创建=1
09:10:34.821  attachSurface 2160x1440 -> true
```
对照组的顺序相反（`引擎句柄`/`引擎就绪` 在 `surfaceCreated` **之前**）。
所以"引擎创建"这个自变量**确实被移动了**，而因变量**一点没动**。

---

## 3. 四组原始读数

单位 KB。`Graphics:` 是 `dumpsys meminfo` 给该进程打的总图形账。

| # | 组 | 时刻 | 包哈希 | GL mtrack | EGL mtrack | Graphics: | TOTAL PSS | 全局 GL mtrack | 污染源 |
|---|---|---|---|---|---|---|---|---|---|
| 1 | 对照 | 09:06:47 | `D438D945…` | **4,337,332** | 48,696 | 4,386,028 | 4,470,527 | 4,392,268 | all-stopped |
| 2 | 对照 | 09:07:35 | `D438D945…` | **4,337,332** | 48,696 | 4,386,028 | 4,470,552 | 4,392,268 | all-stopped |
| 3 | 实验 | 09:10:03 | `F17CC887…` | **4,337,332** | 48,696 | 4,386,028 | 4,470,867 | 4,392,244 | all-stopped |
| 4 | 实验 | 09:10:54 | `F17CC887…` | **4,337,332** | 48,696 | 4,386,028 | 4,470,643 | 4,392,244 | all-stopped |

- `Graphics:` 合计 = GL 4,337,332 + EGL 48,696 = **4,386,028** —— 三项自洽。
- 中位数：对照组 GL **4,337,332**；实验组 GL **4,337,332**。**差值 = 0 KB（0.0%）**。
- 跨度（对照 2 次之间）也是 0。TOTAL PSS 有 ±340 KB 的抖动，但 GL/EGL 连 1 KB 都没变。
- APK 哈希：对照组 `D438D945F8C905BD89CC9216078A597E3E667CB5A11CDBADB3383A832497F7E6`（28,847,537 B），
  实验组 `F17CC887B4536658608CC0CE8FA76BCCCC8949F0F461B7C7308E1048D68F3FB37B`（28,847,537 B）——
  **两者大小完全相同、哈希不同**，证明实验组确实是"只改了那一行 Kotlin"的另一个包，不是装错。
  **可复现性已核**：把 `EngineSurfaceView.kt` 还原后 `gradle clean assembleDebug` 重编，
  产物哈希**回到了 `D438D945…`**（字节数 28,847,537 一致）⇒ 这个哈希是源码的确定函数，
  两次装的是不同源码，不是构建环境漂移。
  （注意：`clean` 之后**增量** `assembleDebug` 出的包是 `30F42365…`/28,985,842 B，多出来的不是源码差异；
  所以任何"换包对比"都必须 `clean`，这点与任务书要求一致。）
- 设备侧取证：对照期 `lastUpdateTime=2026-11-20 09:01:42`，实验期 `09:10:03`，两次安装都被确认。
- 每轮 `am start` 耗时 107~119 ms（未加 `-W`），读数时刻在启动后 30 s，app 在前台（`inForeground=True` 四轮全部成立）。

---

## 4. 为什么"零差值"是可信的，不是测糊了

1. **自变量真的动过**（§2 的时序日志），不是"改了没装上"。
2. **因变量是逐字节级稳定**：4,337,332 这个数在四次冷启动里一次都没跳过，连 `EGL mtrack` 都恒为 48,696。
   同一个数在不同进程（pid 10154 / 10351 / 10803 / 11017）、不同 APK 下重复出现，
   说明它**不是统计量，而是某个固定结构的确定性结果**。
3. **t14 的 41% 散布这次没有复现**：三次对照/实验都在 `all-stopped` 的干净机器上，
   全局 GL 稳定在 4,392,244~4,392,268。也就是说本轮条件下测量噪声 ≈ 0，
   **0 KB 的差值不是被噪声淹没，而是真的没有效果**。
4. **量级与 t14 一致**：4.34 GB 落在 t14 0.5 档的 3.2~4.4 GB 区间内，说明设备状态可比（不是"污染源没停干净"造成的假低值）。

---

## 5. 本轮额外发现：GL mtrack 这个数在这个档位上**不随任何我们控制的东西变**

四次测量里，被改变的东西有：引擎创建时机（本次实验）、进程 pid、APK、启动时刻、TOTAL PSS（±340 KB）。
被改变的**结果**：0。

结合 t14 的结论（分辨率降到 1/4 也不降），可以给出一句更强的判断：
**在 2160×1440、MSAA 4×、scale=0.5 这个档位上，本进程的 GL mtrack 是驱动侧一个近常数**，
它既不受"谁先建谁后建"影响，也不受分辨率影响。这与 t14 §3.2 的推断（驱动/graphics 分配器持有的伴随内存）一致，
并且**进一步排除了"应用侧调用顺序"这一类解释**。

---

## 6. §7.2-A 的判定与处置

### 判定：**证伪（针对"是 GL mtrack 放大形态"这个命题）**

- 直接证据：推迟引擎创建后 GL mtrack 完全相同（4 组读数，差值 0）。
- 因此 **A 不能作为"能省多少 MB"的修复项**，"能省多少占 4,061 MB 的百分之几"这个问题**没有答案——省 0 MB，占 0.0%**。

### 但它作为"生命周期顺序"问题仍未解决

A 原本描述的现象（`surfaceCreated` 里先建引擎 → 引擎寿命长于 surface）**依然存在**，
只是它与显存无关。它能解释的是**启动延迟**而不是显存：

```
对照组：引擎句柄/引擎就绪 → (12.0 s) → [swapchain] +ctor
实验组：surfaceCreated → (12.0 s) → 引擎句柄/引擎就绪 → [swapchain] +ctor
```

两种顺序下 `attachSurface … -> true` 都发生在启动后 **~12 s**，而 `am start` 本身只要 110 ms。
**首帧要等约 12 秒**（`create_resources` 的顶点/索引/管线/IBL 全在这条路上），
这才是 A 真正指向的问题——它是**启动体验缺陷**，不是显存缺陷。

**建议**：把 A 从 t14 的"D1 放大形态"清单里去掉；
若要保留，重新归类为**启动时延**问题（与 t15 / D9 家族更接近），并换一个验收指标（`am start` → 首帧 `MB_PERF` 的时间差），
而不是 GL mtrack。

### 本轮仍未回答的（证据不足，不猜）

- 4,337,332 KB 这 4.34 GB 到底是**哪一次**分配带来的：本轮没有做"跳过资源创建的二分实验"，
  只能确定它**不是**由"引擎先建还是后建"决定的。
- 驱动侧伴随内存的倍数：仍需 root 读 GPU 内核节点（本机 production build 不可 root），见 t14 §3.2。

---

## 7. 纪律与还原状态

- **改动未提交**：`EngineSurfaceView.kt` 已 `git checkout --` 还原；
  `git status --short MagicBlocks/src MagicBlocks/include MagicBlocks/android/app/src` 输出为**空**。
- 实验 diff 全文见 `MagicBlocks/.probe-tmp/t18-experiment-diff.txt`。
- 未改阈值、未改测试、未为让假设成立而调参数。四次测量的脚本参数完全相同（`-WaitSec 30`）。
- 设备侧遗留：当前安装的是**实验组 APK**（`F17CC887…`，`lastUpdateTime 09:10:03`），
  **源码已还原、但设备上留的是实验包** —— 若后续要基于 HEAD 复测，需重新装回 `D438D945…` 的包
  （该包可以确定性重建：还原源码 + `clean assembleDebug` 即得同一哈希）。
  三个污染源 app 只做 `force-stop`，**没有重启**（那是用户的事）。
- 环境修复（与结果无关，但影响能否构建）：`gradle-wrapper` 的发行版缓存里
  `…\dists\gradle-9.5.0-bin\estug5qhtw5xqrldjyqnn9yr5\` 是一个 988 字节的坏 zip，
  导致 `gradlew.bat` 每次都想重下并失败。已删掉这个坏目录（坏目录会自动重建，**不需要它**），
  wrapper 现在能命中 `…\2galkx1zri6lsojovcdg9wmmktbxcru2laewu2tvz408xohk66\` 里的正常发行版。
  修复前后的路径与文件清单见 `.probe-tmp/t18-baddist-path.txt` / `t18-gradle-home.txt`。

---

## 8. 原始数据文件

`MagicBlocks/.probe-tmp/` 下，每轮一份：

| 文件 | 内容 |
|---|---|
| `t18-{ctl1,ctl2,exp1,exp2}-summary.txt` | 该轮的 18 项汇总（含 gate/pollution/前台/GL/EGL/Graphics/PSS/MB_PERF） |
| `t18-{ctl1,ctl2,exp1,exp2}-meminfo.txt` | `dumpsys meminfo com.magicblocks.pad` 全文 |
| `t18-{ctl1,ctl2,exp1,exp2}-timeline.txt` | 该轮 surface/swapchain 时间线 |
| `t18-apk-hashes.txt` | 对照包与实验包的 SHA256 + 字节数 |
| `t18-experiment-diff.txt` | 实验改动 diff 全文 |

测量脚本：`tools/t18-one-run.ps1`（可复现；含空闲闸门、污染源处置、行首锚定解析）。