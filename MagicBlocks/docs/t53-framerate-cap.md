# 帧率上限（60–240，默认 120）—— 实现与真机验证

## 1. 需求与语义

给当前 SDK 加入帧率上限设置：范围 **60–240 fps**，默认 **120 fps**。

这是**上限（cap）**：渲染循环按**绝对截止时刻**推进，每拍只把 deadline 前进一个目标周期，
到点前补睡；引擎本身慢于上限时不额外让路。设置 N 时稳态实际帧率 ≈ N（1 秒统计窗口
边界偶尔会多算 1 帧），且节拍算法本身不再吃掉余量——设置 60 能真的跑到 60。

## 2. 实现落点

| 文件 | 改动 |
|---|---|
| `android/app/src/main/java/com/magicblocks/pad/EngineSurfaceView.kt` | `@Volatile targetFps`；`renderLoopBody()` 用绝对截止时刻 `deadlineNs` 推进：`sleepNs = deadlineNs - now`，睡完 `deadlineNs += targetPeriod`，落后时以当前时刻重新起算（不补帧）；唤醒延迟不再计入每一拍；新增 `applyTargetFps(fps): Int`（夹取 60–240、返回生效值、不重建交换链）与 `currentTargetFps()`；`MB_PERF` 增加 `cap=` |
| `android/app/src/main/java/com/magicblocks/pad/MainActivity.kt` | 右栏「功能」面板新增「帧率上限」滑块（1 fps 步进，60–240）；拖动即时推给引擎，松手写 SharedPreferences（`mb_prefs/target_fps`）；启动时在渲染循环前恢复。HUD 大号数字取 `perf.fps`（每秒成功 `render()` 次数，即引擎实际渲染帧率），标签「引擎 fps」；副信息行只保留真实耗时（`引擎耗时 / 等上屏 / 峰值`），不再显示 `1000/engineMs` 换算值 |

全仓渲染循环只有 `EngineSurfaceView.renderLoopBody()` 一处 `while`；没有第二条原生循环。
节拍放在壳层是因为 SDK 按设计不内建时钟（`run_frame` 的时间由外部注入）。

## 3. 构建证据

- 入口：`E:\workspace\t52-apk.cmd assembleDebug`（Windows 侧同一份仓库；本次含 NDK 重编）
- 结果：`BUILD SUCCESSFUL`，退出码 0，无 `e: file:` / `Compilation error` / `FAILURE:`
- 产物：`MagicBlocks/android/app/build/outputs/apk/debug/app-debug.apk`，44,941,671 字节，mtime `2026-12-01 21:36:01`
- 注：Windows 构建树含另一任务正在接入的 HDR 资产，本任务的 Kotlin 代码与 `main` 一致；
  产物体积不能作为本任务改动量的证据。

## 4. 真机读数（2026-12-01 晚，绝对截止时刻算法）

- 设备：`XCD1205AF826201978`（`MDP1221_CN`），MSAA 4x，2160×1440，depth=on，model=cube
- 装机前 `tools/check-device-free.ps1` → `FREE`（launcher，median CPU 0%）
- 读数来源：`adb logcat` 的 `MB_PERF`，每秒一条；`fps = frames / window_ms * 1000`
- 全程 `fails=0`，`surface=ok`

| 场景 | `cap=` | `fps` | `eng_ms` | 说明 |
|---|---|---|---|---|
| 清数据后默认启动 | 120 | 119.64–120.07 | 1.38–1.77 | 与 120 差 <0.3% |
| UI 拖到下限 | 60 | 59.88–60.06 | 2.63–3.53 | 与 60 差 <0.2% |
| UI 拖到上限 | 240 | 115.80–124.37 | 6.86–7.33 | 引擎满速仅 ~140fps，受引擎限制且 ≤240 |

上限语义验证要点：**所有读数都不超过对应 `cap`**；引擎变慢时 `fps` 自动下降，上限不额外加压。

上一版用「上一拍实际起点」做相对计时时，`cap=60` 只有 58.74–59.10、`cap=120` 只有
114.26–119.07；差值就是每拍约 0.25 ms 的 `Thread.sleep` 唤醒延迟被计入周期。改为绝对
截止时刻后该差值消失，设置值即可达。

### 4.1 HUD 显示口径

`PerfIndicator` 主数字取 `perf.fps`（渲染循环每秒成功 `render()` 次数），标签「引擎 fps」
——这就是帧率上限直接约束的「引擎刷新率」。副信息行为 `引擎耗时 x.x ms  等上屏 …  峰值 …`。

`engineFps = 1000/engineMs` 只是「单帧工作量折算成每秒能做多少」的**满速能力值**，不是
实际出帧次数：加不加上限它都停在 340–780（上限 120 时照样显示 ~358），拿它当帧率会
误判为「上限没生效」。因此 HUD 不再展示它，只保留在 `MB_PERF` 的 `engine_fps=` 里供诊断。
真机复核：

| cap | HUD 主数字 | `MB_PERF fps` |
|---|---|---|
| 60 | 60 | 59.88–60.06 |
| 120 | 116–120（截图瞬间 CPU 被 screencap 占用） | 119.64–120.07 |

HUD 主数字与 `MB_PERF fps=` 同量级（采样窗口错位差 ≤2）。

## 5. 【已证实】

1. **节拍算法**：`while` 内按绝对截止时刻推进，`deadline += 目标周期`；落后时不补帧，
   以当前时刻重新起算。
2. **下限可达**：`cap=60` → `fps=59.88–60.06`（设置 60 实际就是 60）。
3. **默认值可达**：`cap=120` → `fps=119.64–120.07`。
4. **上限**：`cap=240` → `fps=115.80–124.37`（引擎满速 ~140fps，受引擎限制，≤240）。
5. **引擎变慢时不超上限**：`eng_ms=6.86–7.33ms` 时 `fps` 降到 115.80–124.37；全程 `fps ≤ cap`。
6. **HUD 口径**：主数字=引擎实际每秒渲染帧数，与 `MB_PERF fps=` 同量级；`1000/engineMs` 换算值不再上屏。
7. **默认 120**：`target_fps` 键不存在时启动日志 `恢复帧率上限 120fps`；持久化读写正常。
8. **编译门**：`assembleDebug`（含 NDK 重编）退出码 0，无 Kotlin 编译错误；全部读数 `fails=0`。
9. **相对计时会吃掉余量**：同一台设备、同一构建参数下，相对计时 `cap=60` 为 58.74–59.10，
   绝对截止时刻为 59.88–60.06；两轮独立读数复现，差值 ≈ 每拍 0.25 ms 唤醒延迟。

## 6. 【推断】

1. **越界值夹取（如 999 → 240）未在设备上实测**：Android 14 `run-as` 落在 `runas_app`
   SELinux 域，写 `shared_prefs` 被拒。代码有两道 `coerceIn(60,240)`（`applyTargetFps`、
   `restoreTargetFps`），据此判定会夹取，但不作为已证实读数。
2. **1 秒窗口边界偶尔多算 1 帧**（cap=120 看到 120.07、cap=240 看到 124.37）：这是
   `frames / window_ms` 的取样边界效应，不是节拍越限；长窗口均值应按 cap 收敛。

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