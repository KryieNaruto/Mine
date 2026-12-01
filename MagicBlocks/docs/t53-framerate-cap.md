# 帧率上限（60–240，默认 120）—— 实现与真机验证

## 1. 需求与语义

给当前 SDK 加入帧率上限设置：范围 **60–240 fps**，默认 **120 fps**。

这是**上限（cap）**，不是固定帧率：渲染耗时低于目标周期时才补睡差额；渲染本身慢于上限时
不额外让路。因此它只保证「不超过 N fps」，不承诺「稳定在 N fps」。

## 2. 实现落点

| 文件 | 改动 |
|---|---|
| `android/app/src/main/java/com/magicblocks/pad/EngineSurfaceView.kt` | `@Volatile targetFps`；`renderLoopBody()` 按 `1_000_000_000L / targetFps` 计算目标周期并以纳秒补睡；新增 `applyTargetFps(fps): Int`（夹取 60–240、返回生效值、不重建交换链）与 `currentTargetFps()`；`renderOnce()` 返回值单位由 ms 改为 ns；`MB_PERF` 增加 `cap=` 字段 |
| `android/app/src/main/java/com/magicblocks/pad/MainActivity.kt` | 右栏「功能」面板新增「帧率上限」滑块（1 fps 步进，60–240）；拖动即时推给引擎，松手写 SharedPreferences（`mb_prefs/target_fps`）；启动时在渲染循环前恢复记忆值。HUD 大号数字改为渲染循环**实际出帧率**，引擎换算帧率（`1000/engineMs`）降为副信息行 |

默认值 120 由 `EngineSurfaceView.DEFAULT_TARGET_FPS` 与 `MainActivity.DEFAULT_TARGET_FPS` 共同保证。

> 节拍放在 Android 壳层的渲染线程，而不是 C++ `UiApp`：SDK 按设计不内建时钟，
> `run_frame` 的时间由外部注入（便于命令复现与确定性测试）。上限属于「壳层何时调帧」，
> 因此落在壳层。

## 3. 构建证据

- 入口：`E:\workspace\t52-apk.cmd clean assembleDebug`（Windows 侧同一份仓库）
- 结果：`BUILD SUCCESSFUL in 1m 8s`，退出码 0
- 产物：`MagicBlocks/android/app/build/outputs/apk/debug/app-debug.apk`，28,979,889 字节，mtime `2026-12-01 20:09:56`
- Kotlin：`:app:compileDebugKotlin` 通过；无 `e: file:` / `Compilation error` / `FAILURE:`

## 4. 真机读数（2026-12-01）

- 设备：`XCD1205AF826201978`（`MDP1221_CN`），MSAA 4x，2160×1440，depth=on，model=cube
- 空闲判据：`tools/check-device-free.ps1` → `exit 0 / FREE`（画面静止 6 s，前台进程 median CPU 0%）
- 读数来源：`adb logcat` 的 `MB_PERF`，每秒一条；`fps = frames / window_ms * 1000`
- 全程 `fails=0`，`surface=ok`

| # | 场景 | 时间（logcat） | `cap=` | `fps` | `ms_avg` | 落盘 `target_fps` |
|---|---|---|---|---|---|---|
| 1 | 首次启动（`target_fps` 键不存在） | 20:10:38–45 | 120 | 111.15–111.72 | 2.92–3.08 | 未写（默认 120） |
| 2 | UI 拖到下限 | 20:11:44–45 | 60 | 55.78–56.41 | 6.02–6.39 | 60 |
| 3 | 强停重启 | 20:12:00–03 | 60 | 57.69–58.18 | 2.87–3.74 | 60 |
| 4 | UI 拖到上限 | 20:12:13–14 | 240 | 215.03–217.31 | 2.87–2.96 | 240 |
| 5 | UI 拖回 120 | 20:13:36–37 | 120 | 106.55–111.89 | 3.35–4.76 | 120 |
| 6 | 强停重启 | 20:13:50 / 20:13:59 | 120 | 110.92 | 3.03 | 120 |

启动恢复日志：`MagicBlocks: 恢复帧率上限 60fps` / `恢复帧率上限 120fps`，与 `MB_PERF cap=` 一致。

截图证据（二进制不入库）：`/tmp/mb_cap60.png`（滑条 60）、`/tmp/mb_cap120_final.png`（滑条 120）。

### 4.1 HUD 显示口径（2026-12-01 修正）

现象：`PerfIndicator` 原先把 `engineFps = 1000/engineMs` 当主数字（上限 120 时显示约 340–543），
看起来像上限没生效。实际 `MB_PERF fps=`（渲染循环每秒成功 render 次数）在同一时刻是 104–114。

修正：主数字改用 `perf.fps`，标签 `fps`；`engineFps/engineMs` 放到副信息行
（`引擎 N fps · x.x ms ...`）。真机复核：

| cap | HUD 主数字 | `MB_PERF fps` | HUD 副行引擎 fps | `MB_PERF engine_fps` |
|---|---|---|---|---|
| 60 | 57 | 56.47 | 302 | 285.4 |
| 120 | 105–113 | 104.12–114.05 | 355–543 | 346.6–780.6 |

HUD 主数字与 `MB_PERF fps=` 在采样窗口错位下相差 ≤2；引擎 fps 是工作量换算值，可远高于 cap。
渲染循环在全仓只有 `EngineSurfaceView.renderLoopBody()` 一处 `while`，没有第二条原生循环。

## 5. 【已证实】

1. **默认 120**：`target_fps` 键不存在时，启动日志为 `恢复帧率上限 120fps`，`MB_PERF cap=120`。
2. **下限生效**：UI 拖到最左后 `cap=60`，`fps` 55.78–56.41（≤60）。
3. **上限生效**：UI 拖到最右后 `cap=240`，`fps` 215–228（≤240）。
4. **跨启动记忆**：`target_fps` 落盘为 60/240/120；`am force-stop` 后重启，恢复值与 `MB_PERF cap=` 一致。
5. **编译门**：`clean assembleDebug` 退出码 0，无 Kotlin 编译错误。
6. **无失败帧**：全部读数 `fails=0`。
7. **HUD 口径**：主数字=渲染循环实际出帧率，与 `MB_PERF fps=` 同量级且 ≤ cap；
   引擎换算 fps 在副行，实测 285–780（cap 120 时），不再冒充应用帧率。

## 6. 【推断】

1. **越界值夹取（如 999 → 240）未在设备上实测**：Android 14 的 `run-as` 落在 `runas_app`
   SELinux 域，写 `/data/data/<pkg>/shared_prefs/` 被拒（`Permission denied`）。
   代码层有两道 `coerceIn(60, 240)`（`applyTargetFps` 与 `restoreTargetFps`），据此判定会夹取，
   但**不作为已证实读数**。
2. **`fps` 略低于 `cap`**：差值约 2–25 fps（120→8–13，60→2–4，240→12–25），归因于
   `Thread.sleep` 唤醒/调度开销与 1 s 统计窗口边界；上限语义下这是可接受的。
   未做逐帧节拍分解，因此只记为推断。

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