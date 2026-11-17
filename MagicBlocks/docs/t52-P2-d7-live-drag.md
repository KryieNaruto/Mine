# T52 / D7 —— 拖动滑条时画面不实时变化

> 缺陷报告条目：D7（交互类，P2）
> 修复落点：`android/app/src/main/java/com/magicblocks/pad/MainActivity.kt`
> 防御门控：`tools/check_ui_drag_realtime.py`（`ctest` 名 `magicblocks_gate_d7_drag_realtime`）

---

## 一、缺陷形态

用户在 pad 上拖材质参数 / 环境光强度 / 曝光三个滑条时：**控件在动、画面不动**；
手指一松，画面"啪"地跳到终点值。观感上像"卡了"，实际是"整段拖动过程对引擎完全不可见"。

---

## 二、根因：一行 Kotlin

```kotlin
private fun onMaterialParamChange(param: String, value: Float, commit: Boolean) {
    ...
    if (!commit) return                       // ← 拖动中直接 return
    surfaceView.applyMaterialParam(param, value)
}
```

`ParamSlider` 的两个回调语义是：

| 回调 | `commit` | 含义 |
|---|---|---|
| `onValueChange` | `false` | 拖动中，**每帧都会来** |
| `onValueChangeFinished` | `true` | 松手，只来一次 |

于是 `if (!commit) return` 等于"**把高频那一路整个丢掉，只跑低频那一路**"。
引擎收到的只有终点值 ⇒ 画面只跳一次。

`onEnvIntensityChange` / `onExposureChange` 是同一个形状，三处一起中招。

---

## 三、修复：`commit` 只许用来"追加松手动作"，不许决定"发不发引擎调用"

```kotlin
// 修后（onMaterialParamChange）
val applied = surfaceView.applyMaterialParam(param, value)   // 无条件进引擎

if (commit) {
    materialError = if (applied) null else "..."              // 松手才报错
    materialParams = surfaceView.materialParams()             // 松手才回读真值
}
viewRevision++                                                // 拖动中也要重绘
```

`onEnvIntensityChange` / `onExposureChange` 同构：无条件 `applyEnvIntensity` / `applyExposure`，
`commit` 分支里只做 `currentEnvIntensity()` / `currentExposure()` 回读。

三条设计约束：

1. **`commit` 的语义收窄到"收尾"**。它原本被当成"要不要干活"的开关，这是误用 ——
   拖动中和松手时都要干活，区别只在**干完之后要不要做账**（清错误、回读）。
2. **失败时回读**。拖动中引擎可能拒绝某个中间值（越界/无此参数），此时回读一遍把滑条
   拽回引擎的真实状态，而不是让 UI 显示一个引擎并不认的值。
3. **`viewRevision++` 无条件执行**。它是重绘的触发条件；如果只在松手时自增，
   等于又绕回"画面不动"。

---

## 四、为什么用静态门控而不是 Kotlin 单测

`android/app` 没有 `src/test` / `src/androidTest`，也没有 `testImplementation` 依赖。
为一个 `boolean` 判断新建一整条 JVM 测试脚手架（连带它在 CI 里的 NDK/AGP 依赖）不划算。
而这条不变量恰好是**纯语法层**的：`commit` 能干什么、不能干什么，看函数体形状就够了。
静态门控成本≈0，判别力却满。

### 4.1 门控规则

扫 `MagicBlocks/android/app/src/main/java/**/*.kt`，凡形参表里出现 `commit` 的**具名 `fun`**：

| 规则 | 禁的形状 | 为什么 |
|---|---|---|
| R1 | `if (!commit) return` / `if (!commit) { return }` / `if (commit) return` | D7 原形：把高频那一路丢掉 |
| R2 | `if (commit) <引擎调用>` | D7 的另一种写法：只有松手才生效 |

**允许**的反例（门控不能判红）：

```kotlin
if (commit) materialError = null                            // 只做 UI 收尾
if (commit) materialParams = surfaceView.materialParams()   // 只做回读
val applied = surfaceView.applyMaterialParam(param, value)   // 无条件调引擎
```

### 4.2 唯一豁免：渲染分辨率

`onRenderScaleChange` **合法地**只认松手值：改它会 detach→set→attach 重建整条交换链
（MSAA 图、深度图、管线全重建），拖动中每帧重建会把设备拖死。

它当前写成内联 lambda `{ next, commit -> ... }`，不是具名 `fun`，本来就在扫描范围外。
门控脚本里把这条写进 docstring 而不是写成白名单条目 —— 让"为什么不用管它"可查，
同时 `WHITELIST` 保持**空**（新增豁免必须加一行并写理由，这就是"不许随手放宽"的机制）。

### 4.3 已知盲区（明写，不假装没有）

- 只扫具名 `fun`，lambda 抓不到（当前唯一的 commit lambda 就是上面那条合理豁免；
  将来有人把危险逻辑写进 lambda 就能绕 —— 那时应当提成具名函数，而不是让门控去追）；
- 只认 `commit` 这个形参名，改名 `isFinal` / `end` 就能绕（但那是主动绕，不是顺手写错）；
- 只做静态形状匹配，**不验证运行时真的每帧都调了 JNI**。手感验收仍需真机/AVD 拖一次。

---

## 五、先红后绿

把 `if (!commit) return` 重新插回 `onMaterialParamChange`（RED-CHECK）：

```
$ python tools/check_ui_drag_realtime.py --root MagicBlocks
[D7] 违规 2 处:
  android/app/src/main/java/com/magicblocks/pad/MainActivity.kt:527
    R1 `if (!commit) return` —— 拖动中被跳过
    R2 ...
exit=1
```

恢复修复后：

```
$ python tools/check_ui_drag_realtime.py --root MagicBlocks
[D7] OK 扫描 4 个 Kotlin 文件,3 个带 commit 形参的函数全部无条件调用引擎(白名单豁免 0 个)
exit=0
```

同时 `ctest` 里有对应条目 `magicblocks_gate_d7_drag_realtime`（`CMakeLists.txt` 里
`add_test` 注册，注释记录了"`if (!commit) return` 会让它 exit 1"）。

---

## 六、范围边界

- **不改渲染分辨率滑条**。理由见 4.2，它是唯一"拖完再改"合理的参数。
- **不改 `EngineSurfaceView`**。`applyMaterialParam` / `applyEnvIntensity` / `applyExposure`
  是转发层，本身不带 `commit`，没有缺陷。
- **不动 JNI 侧节流策略**。本批只修"高频那一路被整段丢弃"；至于拖动中以什么频率真正下到
  GPU，是另一个话题（若将来观察到掉帧，应在引擎侧合并参数，而不是回到"只在松手时生效"）。

---

## 七、真机复核要点

1. 核对 APK `versionCode` / `lastUpdateTime` / 构建产物哈希后再装（报告里那份 APK
   与设备上 Dev 版不同族，不得互相冒充结论）。
2. 拖材质滑条：**画面应随手指连续变化**，不是松手才跳。
3. 环境光 / 曝光同理。
4. 拖到越界：滑条应被拽回引擎的真实值（回读生效），且不崩。
5. 渲染分辨率滑条**仍应只在松手时生效**（这是设计，不是回归）。

> 设备被占用时按工作区规则 4 改用 AVD 验证，并在汇报里标注载体是虚拟设备。

---

## 八、提交边界说明（可追溯性）

**D7 的实际代码改动（`MainActivity.kt`）位于提交 `378667f`**，该提交名义上属于 **P1**
（"refactor(reflect): D2 可变参数 + D3 顶点反射/lambda + D5 反射认 CPU 结构体 + D6 布局对账"）。

原因：P1 与 P2 共用同一个工作区，P1 提交时把整个工作区一起 `git add`，当时仍在工作区里的
D7 改动被并入了它的提交。P2 本批提交 `96a09a8` **只含测试、门控与文档**
（`tools/check_ui_drag_realtime.py`、`CMakeLists.txt` 的 `add_test` 注册、三份 `t52-P2-*.md`、
D9 的取证用例与裁定六的删用例），不含 `MainActivity.kt`。

**不 revert / 不 rewrite `378667f`** —— 它是 P1 的主体提交，改写风险远大于收益；
代码行为正确（全量 923/910/12 证明没坏），追溯性由本节补记。

查 D7 的**代码**去 `378667f`；查 D7 的**门控与判据**来本批 `96a09a8` 及本文档。
D9 的同类说明见 `docs/t52-P2-d9-flat-block.md` §九。
