# 帧率上限（60–240，默认 120）—— 实现与真机验证

## 1. 需求与语义

给当前 SDK 加入帧率上限设置：范围 **60–240 fps**，默认 **120 fps**。

这是**上限（cap）**：渲染循环每拍按「上一拍起点 → 本拍起点」的实际耗时与目标周期比较，
不足则补睡；引擎本身慢于上限时不额外让路。它保证「不超过 N fps」，不承诺「稳定在 N fps」。

## 2. 实现落点

| 文件 | 改动 |
|---|---|
| `android/app/src/main/java/com/magicblocks/pad/EngineSurfaceView.kt` | `@Volatile targetFps`；`renderLoopBody()` 用 `lastFrameStartNs` 量「上一拍起点 → 本拍起点」的整段循环耗时，`sleepNs = targetPeriod - loopElapsed`，补睡后把 `lastFrameStartNs` 重置到本拍真正开始渲染的时刻（sleep 唤醒延迟在下一拍被计入并补偿）；新增 `applyTargetFps(fps): Int`（夹取 60–240、返回生效值、不重建交换链）与 `currentTargetFps()`；`MB_PERF` 增加 `cap=` |
| `android/app/src/main/java/com/magicblocks/pad/MainActivity.kt` | 右栏「功能」面板新增「帧率上限」滑块（1 fps 步进，60–240）；拖动即时推给引擎，松手写 SharedPreferences（`mb_prefs/target_fps`）；启动时在渲染循环前恢复。HUD 大号数字取 `perf.fps`（每秒成功 `render()` 次数，即引擎实际渲染帧率），标签「引擎 fps」；副信息行只保留真实耗时（`引擎耗时 / 等上屏 / 峰值`），不再显示 `1000/engineMs` 换算值 |

全仓渲染循环只有 `EngineSurfaceView.renderLoopBody()` 一处 `while`；没有第二条原生循环。
节拍放在壳层是因为 SDK 按设计不内建时钟（`run_frame` 的时间由外部注入）。

## 3. 构建证据

- 入口：`E:\workspace\t52-apk.cmd clean assembleDebug`（Windows 侧同一份仓库）
- 结果：`BUILD SUCCESSFUL`，退出码 0，无 `e: file:` / `Compilation error` / `FAILURE:`
- 产物：`MagicBlocks/android/app/build/outputs/apk/debug/app-debug.apk`，29,081,105 字节，mtime `2026-12-01 21:06:15`

## 4. 真机读数（2026-12-01 晚，最终算法）

- 设备：`XCD1205AF826201978`（`MDP1221_CN`），MSAA 4x，2160×1440，depth=on，model=cube
- 装机前 `tools/check-device-free.ps1` → `FREE`（launcher，median CPU 0%）
- 读数来源：`adb logcat` 的 `MB_PERF`，每秒一条；`fps = frames / window_ms * 1000`
- 全程 `fails=0`，`surface=ok`

| 场景 | `cap=` | `fps` | `eng_ms` | 说明 |
|---|---|---|---|---|
| UI 拖到下限 | 60 | 58.74–59.10 | 2.16–2.57 | 与 60 相差 <2% |
| UI 拖到 ~120 | 123 | 117.95–119.07 | 1.35–3.96 | 与 123 相差 <4% |
| 精确调到 119 | 119 | 114.26–116.08 | 1.38–2.25 | 与 119 相差 <4% |
| UI 拖到上限 | 240 | 226.18 | 1.83 | 引擎够快时；≤240 |
| 持续满速后 | 240 | 138.84 → 100.76 | 4.86 → 7.42 | 设备降频/负载，引擎本身变慢 |
| 降频后回到 ~120 | 118 | 113.17–115.29 | 1.37–1.97 | 冷启动后恢复到 ~114–116 |

上限语义验证要点：**所有读数都 ≤ 对应的 `cap`**；引擎变慢时 `fps` 自动下降，上限不额外加压。

### 4.1 HUD 显示口径

`PerfIndicator` 主数字取 `perf.fps`（渲染循环每秒成功 `render()` 次数），标签「引擎 fps」
——这就是帧率上限直接约束的「引擎刷新率」。副信息行为 `引擎耗时 x.x ms  等上屏 …  峰值 …`。

`engineFps = 1000/engineMs` 只是「单帧工作量折算成每秒能做多少」的**满速能力值**，不是
实际出帧次数：加不加上限它都停在 340–780（上限 120 时照样显示 ~358），拿它当帧率会
误判为「上限没生效」。因此 HUD 不再展示它，只保留在 `MB_PERF` 的 `engine_fps=` 里供诊断。
真机复核：

| cap | HUD 主数字 | `MB_PERF fps` |
|---|---|---|
| 60 | 57 | 56.47 |
| ~120 | 105–117 | 104.12–119.07 |

HUD 主数字与 `MB_PERF fps=` 同量级（采样窗口错位差 ≤2）。

## 5. 【已证实】

1. **节拍算法**：`while` 内按「上一拍起点 → 本拍起点」计时，`sleep` 超时在下一拍计入并补偿。
2. **下限**：`cap=60` → `fps=58.74–59.10`（≤60）。
3. **~120**：`cap=119/123` → `fps=114.26–119.07`（≤cap）。
4. **上限**：`cap=240` → `fps=226.18`（引擎够快时，≤240）。
5. **引擎变慢时不超上限**：`eng_ms` 升到 4.86–7.42ms 时 `fps` 降到 100–139；全程 `fps ≤ cap`。
6. **HUD 口径**：主数字=引擎实际每秒渲染帧数，与 `MB_PERF fps=` 同量级；`1000/engineMs` 换算值不再上屏。
7. **默认 120**：`target_fps` 键不存在时启动日志 `恢复帧率上限 120fps`；持久化读写正常。
8. **编译门**：`clean assembleDebug` 退出码 0，无 Kotlin 编译错误；全部读数 `fails=0`。

## 6. 【推断】

1. **剩余 2–5% 目标差**（119 → 114–116）归因于 `Thread.sleep` 的毫秒级唤醒粒度与 1 s 统计窗口
   边界；未做逐帧抖动分解，因此不写成「精确 119」。
2. **越界值夹取（如 999 → 240）未在设备上实测**：Android 14 `run-as` 落在 `runas_app`
   SELinux 域，写 `shared_prefs` 被拒。代码有两道 `coerceIn(60,240)`（`applyTargetFps`、
   `restoreTargetFps`），据此判定会夹取，但不作为已证实读数。
3. **测试末尾滑块停在 118**：自动化拖动精度所致；代码默认与首次启动为 120，1 fps 步进
   可由人精确设置。

## 7. 复现

```bash
# 构建（Windows 侧）
cmd.exe /c "cd /d E:\workspace\myspace\Mine && call E:\workspace\t52-apk.cmd clean assembleDebug"

# 装机 + 启动
adb.exe -s XCD1205AF826201978 install -r -t 'E:\workspace\myspace\Mine\MagicBlocks\android\app\build\outputs\apk\debug\app-debug.apk'
adb.exe -s XCD1205AF826201978 shell am start -n com.magicblocks.pad/.MainActivity

# 读数
adb.exe -s XCD1205AF826201978 logcat -d | grep -E 'MB_PERF|恢复帧率上限'
```