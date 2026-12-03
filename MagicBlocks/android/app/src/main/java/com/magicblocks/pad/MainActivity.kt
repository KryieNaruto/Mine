package com.magicblocks.pad

import android.os.Bundle
import android.util.Log
import android.view.Surface
import android.view.View
import android.view.ViewGroup
import android.widget.FrameLayout
import androidx.activity.ComponentActivity
import androidx.activity.compose.setContent
import androidx.core.view.WindowCompat
import androidx.core.view.WindowInsetsCompat
import androidx.core.view.WindowInsetsControllerCompat
import androidx.compose.foundation.background
import androidx.compose.foundation.border
import androidx.compose.foundation.clickable
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.ColumnScope
import androidx.compose.foundation.layout.PaddingValues
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxHeight
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.layout.width
import androidx.compose.foundation.lazy.LazyColumn
import androidx.compose.foundation.lazy.items
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.foundation.verticalScroll
import androidx.compose.material3.Button
import androidx.compose.material3.ButtonDefaults
import androidx.compose.material3.Slider
import androidx.compose.material3.SliderDefaults
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.alpha
import androidx.compose.ui.draw.clip
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.layout.onSizeChanged
import androidx.compose.ui.platform.ComposeView
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.sp
import java.io.File
import kotlin.math.roundToInt

/**
 * 宿主 Activity。
 *
 * 布局是**两层兄弟节点**：
 *   FrameLayout
 *     ├─ EngineSurfaceView   ← 引擎的 Vulkan 输出（下层，独立合成层）
 *     └─ ComposeView         ← UI 覆盖层（上层，Compose 自绘）
 *
 * 刻意**不**把 SurfaceView 放进 Compose 的 AndroidView 里：嵌套会导致
 * SurfaceView 的独立合成层和 Compose 的绘制顺序打架（黑闪、裁剪错位）。
 * 兄弟叠放后两边彻底解耦：引擎只管写自己的 buffer，Compose 只管画控件，
 * 且引擎那条路径上没有一次 CPU 回读。
 *
 * UI 覆盖层按 **UI 布局 v2** 排布：
 *   左 = 预设模型列表（点一条 → 引擎加载并绘制该模型）
 *   右 = 功能列表（复位 / MSAA 档位 / 复位视角…）
 *   中间留空 = 3D 画面 + 拖拽区（不铺任何满屏容器，否则会吞掉手势）
 */
class MainActivity : ComponentActivity() {

    private lateinit var surfaceView: EngineSurfaceView

    private var statusText by mutableStateOf("引擎启动中…")
    private var showHud by mutableStateOf(true)

    // 性能 HUD 数据。由 EngineSurfaceView 在渲染线程按 1 秒窗口算出，
    // 这里只在 UI 线程读快照。用 mutableStateOf 是为了值变化能触发重组 —— 
    // 若用普通字段，Compose 不会知道 fps 变了，HUD 会一直停在上一次的数字。
    private var perf by mutableStateOf(
        EngineSurfaceView.PerfSnapshot(0f, 0f, 0f, 0f, 1)
    )

    // MSAA 状态。msaaLevels 在引擎 attach 后才拿得到（设备真实支持的档位），
    // 所以初值只有 1x；msaaCurrent 存的是**实际生效**的采样数，不是请求值。
    private var msaaLevels by mutableStateOf(listOf(1))
    private var msaaCurrent by mutableStateOf(1)

    /** 旋转方式：0 = 环绕，1 = 旋转模型。 */
    private var rotationMode by mutableStateOf(0)

    // 上屏分辨率缩放（0.25~1.0）。**带记忆**：上次运行用的比例存进
    // SharedPreferences，下次启动直接沿用 —— 用户调好一次不该每次重调。
    //
    // ⚠️ 初值只能是常量，**不能**在这里读 SharedPreferences。
    //    Activity 的成员初始化器跑在 attachBaseContext **之前**（系统先
    //    newInstance、再 attachContext），那时还拿不到 Context，也就没有
    //    getSharedPreferences。真实值在 onCreate 里读回来覆盖（见
    //    restoreRenderScale）。踩过一次：直接写 PREFS.getFloat(...) 会在
    //    初始化器里走进兜底实现，于是"存了但下次读不到"。
    private var renderScale by mutableStateOf(1.0f)
    private var renderSize by mutableStateOf("--")
    // 已经真正提交给引擎的缩放比。滑块拖动时 renderScale 会变，但引擎那边
    // 直到松手才变 —— 用它避免"松手时值没变也重建一次交换链"。
    private var appliedRenderScale by mutableStateOf(-1f)

    // 帧率上限（60–240fps），默认 120。与上屏分辨率一样带记忆：
    // 初值只能是常量（原因同 renderScale），真实值在 onCreate 里 restoreTargetFps() 读回。
    private var targetFps by mutableStateOf(120)

    // ---------------------------------------------------------------- 玩法
    //
    // 四个玩法按钮对应 `src/features/` 里的四套实现，id 原样传给引擎。
    // 这里的 label 是 UI 文案，与引擎无关（引擎只认 id）。
    private var playMode by mutableStateOf(PlayMode.None)

    // ---------------------------------------------------------------- 2D 画布
    //
    // 涂鸦有两个阶段，用 sketch3D 区分：
    //   * 2D 绘制（sketch3D = false）：显示 Ink 画布，笔/橡皮可用，引擎那边**没有**笔迹；
    //   * 3D 检视（sketch3D = true） ：画布变灰、笔失效，引擎拿到归一化折线做挤出。
    //
    // 为什么不在落笔时就直接挤出：用户要的是"先画完、看清楚了，再变成 3D"。
    // 边画边挤出会让每一笔都在动，2D 的构图完全没法控制。
    private lateinit var sketchCanvas: SketchCanvasView
    private var sketch3D by mutableStateOf(false)
    private var sketchTool by mutableStateOf(SketchCanvasView.SketchTool.Brush)
    private var sketchStrokeCount by mutableStateOf(0)

    /** 画布上的笔迹是否已经提交给引擎。撤销/清空/二次挤出都靠它判断要不要重传。 */
    private var sketchPushed = false

    // ---------------------------------------------------------------- 预设模型列表
    //
    // 列表数据来自引擎扫描（经 ModelCatalog 把 assets 解到缓存目录）。
    // 三种状态分开存，UI 才能说清"是空的"还是"读不到目录"：
    //   modelScan == null && modelError == null → 还在扫
    //   modelScan 是 Ok（可能 0 条）           → 正常
    //   modelError 非空                         → 目录不可用，必须显示原因
    private var modelScan by mutableStateOf<ModelScan?>(null)
    private var modelError by mutableStateOf<String?>(null)
    // 选中的模型；null = 内置立方体（列表顶上单独一条）
    private var selectedModel by mutableStateOf<ModelItem?>(null)
    // 视图状态的版本号：引擎是命令式的，Compose 拿不到它的状态，用版本号驱动重绘
    private var viewRevision by mutableStateOf(0)

    // ---------------------------------------------------------------- 材质面板
    //
    // 材质状态**不像** MSAA/分辨率那样要重建交换链：参数是每帧刷新的实例数据，
    // 切预设也只是换了一组数值。所以这一组全是"直接转发 + 下一帧生效"。
    //
    // 预设表是静态数据（不需要 attach），在 onCreate 里同步取一次即可；
    // 但**当前材质参数**必须等引擎建好（attach 之后）才能读到真值，
    // 所以 materialParams 初值是全 0，attach 之后再 refreshMaterialFromEngine()。
    private var materialPresets by mutableStateOf<List<MaterialPresetInfo>>(emptyList())
    private var materialPresetId by mutableStateOf(-1)
    // 7 个参数，顺序同 MaterialParam（0..3=RGBA, 4=粗糙度, 5=金属度, 6=自发光）
    private var materialParams by mutableStateOf(FloatArray(MaterialParam.COUNT))
    private var materialTransparent by mutableStateOf(false)
    // 材质面板上"这个值被引擎拒绝"的提示。非空时在面板底部红字显示。
    private var materialError by mutableStateOf<String?>(null)

    // ---------------------------------------------------------------- 天空盒
    //
    // 候选列表来自 assets 里的 cubeMap 目录（经 SkyBoxCatalog 解到缓存）。
    // skyBoxScan 的三种状态与 modelScan 同构，UI 才能说清"空的"还是"读不到"。
    private var skyBoxScan by mutableStateOf<List<String>?>(null)
    private var skyBoxError by mutableStateOf<String?>(null)
    private var selectedSkyBox by mutableStateOf<String?>(null)
    private var envIntensity by mutableStateOf(1.0f)
    private var exposure by mutableStateOf(1.0f)

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        Log.i(MbRenderer.TAG, "MainActivity.onCreate")

        // 先把上次运行的上屏分辨率读回来 —— 必须赶在 EngineSurfaceView.attach()
        // 之前，否则第一帧会按 100% 建交换链，然后立刻被重建一次（白掉一次链）。
        restoreRenderScale()
        // 帧率上限同理，也必须赶在引擎 attach 之前读回来。
        restoreTargetFps()

        // 全屏沉浸 + edge-to-edge。
        //
        // 这里**必须**同时做三件事，否则底部会留一条 96px 的黑色导航栏：
        //   1. setDecorFitsSystemWindows(false)：让内容铺到系统栏底下；
        //   2. WindowCompat.setDecorFitsSystemWindows + enableEdgeToEdge 等价；
        //   3. 隐藏系统栏并允许它们被手势临时唤出（BEHAVIOR_SHOW_TRANSIENT_BARS）。
        // 早先用旧的 systemUiVisibility 位掩码，Android 14 上不生效，
        // 结果 SurfaceView 只拿到 2160x1344（屏幕 1440 − 导航栏 96），
        // 屏幕底部就空出黑边。现在 SurfaceView 拿满 2160x1440。
        WindowCompat.setDecorFitsSystemWindows(window, false)
        window.statusBarColor = android.graphics.Color.TRANSPARENT
        window.navigationBarColor = android.graphics.Color.TRANSPARENT
        WindowInsetsControllerCompat(window, window.decorView).apply {
            hide(WindowInsetsCompat.Type.systemBars())
            systemBarsBehavior =
                WindowInsetsControllerCompat.BEHAVIOR_SHOW_TRANSIENT_BARS_BY_SWIPE
        }

        surfaceView = EngineSurfaceView(this).apply {
            layoutParams = FrameLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.MATCH_PARENT
            )
            onStatus = { s ->
                statusText = s
                // 引擎 attach 完成后才会有真实的设备档位，所以在这里同步一次。
                // 注意要 runOnUiThread：onStatus 是从渲染路径回调进来的。
                runOnUiThread {
                    val lv = try { supportedMsaaLevels() } catch (e: Throwable) { listOf(1) }
                    if (lv != msaaLevels) msaaLevels = lv
                    msaaCurrent = try { effectiveMsaaSamples() } catch (e: Throwable) { 1 }
                    renderSize = try { renderSizeText() } catch (e: Throwable) { "--" }
                    // fps 每秒更新一次，这里 500ms 采一次快照就够了：
                    // 读取一个 data class 是原子的，不会读到半更新的状态。
                    perf = currentPerf()
                }
            }
            // 屏幕朝向（Display.getRotation()）：决定手势在逻辑坐标下的换算方式，
            // 详见 EngineSurfaceView.applyRotationDelta。
            setRotationListener { rotation ->
                Log.i(MbRenderer.TAG, "display rotation=$rotation (ROTATE_90=${rotation == 1})")
                viewRevision++
            }
            // 把上次运行保存的上屏分辨率推进引擎 *再* attach。
            // 必须在 setContentView 之前（此时还没 surfaceCreated），否则首帧会用 100%
            // 建一次 swapchain，紧接着又被重建，白白闪一下。
            setRenderScaleBeforeAttach(renderScale)

            // 引擎一 attach 完就把材质真值读回来：面板上的滑条位置必须来自引擎，
            // 不能是 UI 自己猜的（attach 之前读到的只是兜底值）。
            onEngineAttached = {
                runOnUiThread {
                    try {
                        refreshMaterialFromEngine(this)
                    } catch (e: Throwable) {
                        Log.e(MbRenderer.TAG, "回读材质状态失败", e)
                    }
                }
            }

            // 帧率上限同样必须在渲染循环启动前推进引擎：否则首帧会按默认
            // 120fps 跑一拍，之后才被 UI 侧纠正 —— 与分辨率同理。
            applyTargetFps(this@MainActivity.targetFps)
        }

        // 2D 画布：**必须在 composeView 之后 addView**（也就是压在最上层）。
        //
        // 踩过一次：先前是 `addView(surfaceView); addView(sketchCanvas)` 再
        // `addView(composeView)`，于是全屏 MATCH_PARENT 的 ComposeView 盖在画布
        // 上面，把画布区域内的一切触摸都吃掉了 —— 表现是"画笔一笔都画不出来、
        // 日志里连 DOWN 都没有"，而画布自己又是 VISIBLE 的，很容易误判成 Ink 的问题。
        //
        // 压在 Compose 之上会挡住工具面板吗？不会：画布只在涂鸦玩法的 2D 阶段
        // 才 VISIBLE（见 applyPlayModeVisibility），而它的 dispatchTouchEvent 只
        // 认领**画布矩形内**的按下，其余一律 return false 交给下层 —— 右侧面板
        // 和左侧模型列表照常可点。
        sketchCanvas = SketchCanvasView(this).apply {
            visibility = View.GONE
            layoutParams = FrameLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.MATCH_PARENT
            )
            onStrokeCountChanged = { n ->
                sketchStrokeCount = n
                // 【这里绝对不能 viewRevision++】
                //
                // viewRevision 是 Compose 的 mutableStateOf，OverlayUi 在根部读它，
                // 一自增就**整棵 UI 树重组**（左侧模型列表 + 右侧几十个材质滑条）。
                // 而 onStrokeCountChanged 是"每收下一笔"都触发 —— 画一笔就重组
                // 一次整个界面，实测 UI 线程 50 百分位 73ms、90 百分位 300ms，
                // 这就是"画笔奇卡无比"的主因（另一处是 harvest 里的 sync 阻塞）。
                //
                // 笔数只在进/出 3D、撤销、清空时影响按钮可用性，那些地方已经
                // 各自 viewRevision++ 了，不需要在这里跟着刷。
            }
        }

        val root = FrameLayout(this).apply {
            addView(surfaceView)   // 先加 = 在下层
        }

        val composeView = ComposeView(this).apply {
            setContent {
                // 版本号读一次，保证引擎内的视角/模型变化能触发一次重组
                viewRevision
                OverlayUi(
                    status = statusText,
                    perf = perf,
                    hudVisible = showHud,
                    onToggleHud = { showHud = !showHud },
                    onResetView = {
                        surfaceView.resetView()
                        viewRevision++
                    },
                    rotationMode = rotationMode,
                    onSelectRotationMode = { next ->
                        if (surfaceView.setRotationMode(next)) {
                            rotationMode = next
                            // 切模式先复位姿态：避免把上一模式的四元数带过去，
                            // 出现“一进旋转模型模型就是歪的”或相机突然跳到某个角度。
                            surfaceView.resetView()
                            viewRevision++
                        }
                    },
                    onZoomIn = {
                        surfaceView.zoomBy(1.25f)
                        viewRevision++
                    },
                    onZoomOut = {
                        surfaceView.zoomBy(0.8f)
                        viewRevision++
                    },
                    msaaLevels = msaaLevels,
                    msaaCurrent = msaaCurrent,
                    onSelectMsaa = { next ->
                        // 档位来自设备上报；切完一定要把**实际生效值**读回来（可能被静默降级）。
                        Log.i(MbRenderer.TAG, "切换 MSAA -> 请求 $next x（支持: $msaaLevels）")
                        msaaCurrent = surfaceView.applyMsaa(next)
                        Log.i(MbRenderer.TAG, "MSAA 实际生效: ${msaaCurrent}x")
                        viewRevision++
                    },
                    renderScale = renderScale,
                    renderSize = renderSize,
                    onRenderScaleChange = { next, commit ->
                        // 拖动中（commit=false）只更新数值让滑块跟手；
                        // 松手（commit=true）才真正重建交换链 —— 每动一格就
                        // detach/attach 会让画面疯狂闪，而且重建本身要几十毫秒。
                        val prev = renderScale
                        renderScale = next.coerceIn(0.25f, 1f)
                        if (commit && renderScale != appliedRenderScale) {
                            appliedRenderScale = surfaceView.applyRenderScale(renderScale)
                            renderScale = appliedRenderScale
                            renderSize = surfaceView.renderSizeText()
                            // 记忆上次运行的比例：下次启动直接沿用。
                            saveRenderScale(renderScale)
                            Log.i(
                                MbRenderer.TAG,
                                "上屏分辨率 -> ${(renderScale * 100).roundToInt()}% ($renderSize)"
                            )
                        }
                        if (prev != renderScale) viewRevision++
                    },
                    targetFps = targetFps,
                    onTargetFpsChange = { next, commit ->
                        val applied = surfaceView.applyTargetFps(next)
                        if (applied != targetFps) targetFps = applied
                        // 松手才落盘：拖动过程中每格都写 SharedPreferences 没有意义。
                        if (commit) saveTargetFps(targetFps)
                        viewRevision++
                    },
                    modelScan = modelScan,
                    modelError = modelError,
                    selectedModel = selectedModel,
                    onToggleHudVisible = {
                        showHud = !showHud
                        viewRevision++
                    },
                    onSelectModel = { item ->
                        if (surfaceView.selectModel(item)) {
                            selectedModel = item
                        } else {
                            // 加载失败：画面保持原状，状态栏里会出现引擎给的原因。
                            // 列表不切换到这一条 —— 不能让 UI 显示一个没画出来的模型。
                            statusText = surfaceView.viewState()
                        }
                        viewRevision++
                    },
                    onRefreshModels = { loadModelList() },
                    playMode = playMode,
                    onSelectPlayMode = { mode ->
                        // 再点一次已选中的玩法 = 退出该玩法，回到"无玩法"。
                        // 这是唯一不用额外的"关闭"按钮就能回到旋转相机的方式。
                        val target = if (mode == playMode) PlayMode.None else mode
                        if (surfaceView.setPlayMode(target.id)) {
                            playMode = target
                            applyPlayModeVisibility(target)
                            Log.i(MbRenderer.TAG, "玩法 -> ${target.id}")
                        } else {
                            // 引擎拒绝（id 还没接）：高亮保持不动，错误已进 logcat。
                            // 绝不能在这里把 playMode 改掉 —— UI 会显示一个引擎里并不存在的状态。
                            Log.w(MbRenderer.TAG, "玩法切换被拒绝: ${target.id}")
                        }
                        statusText = surfaceView.viewState()
                        viewRevision++
                    },
                    sketch3D = sketch3D,
                    sketchTool = sketchTool,
                    sketchStrokeCount = sketchStrokeCount,
                    onSelectSketchTool = { t -> sketchTool = t },
                    onToggleSketch3D = { to3D -> enterSketchMode(to3D) },
                    onSketchUndo = {
                        if (sketch3D) {
                            // 3D 阶段撤销 = 退回 2D 继续改。笔迹本身不能在这里删，
                            // 否则用户会以为"撤销一笔"把刚画的东西弄丢了。
                            enterSketchMode(false)
                        } else if (sketchCanvas.undo()) {
                            pushSketchIfNeeded()
                        }
                        statusText = surfaceView.viewState()
                        viewRevision++
                    },
                    onSketchClear = {
                        if (sketchCanvas.clear()) {
                            if (sketch3D) surfaceView.sketchClear()
                            sketchPushed = false
                            // 清空后还留在 3D 就没意义了（也没东西可看），自动回 2D。
                            if (sketch3D) enterSketchMode(false)
                        }
                        statusText = surfaceView.viewState()
                        viewRevision++
                    },
                    materialPresets = materialPresets,
                    materialPresetId = materialPresetId,
                    materialParams = materialParams,
                    materialTransparent = materialTransparent,
                    materialError = materialError,
                    onSelectMaterialPreset = { id -> selectMaterialPreset(id, surfaceView) },
                    onMaterialParamChange = { param, v, commit ->
                        onMaterialParamChange(surfaceView, param, v, commit)
                    },
                    skyBoxNames = skyBoxScan ?: emptyList(),
                    skyBoxError = skyBoxError,
                    selectedSkyBox = selectedSkyBox,
                    onSelectSkyBox = { name -> selectSkyBox(surfaceView, name) },
                    envIntensity = envIntensity,
                    exposure = exposure,
                    onEnvIntensityChange = { v, commit -> onEnvIntensityChange(surfaceView, v, commit) },
                    onExposureChange = { v, commit -> onExposureChange(surfaceView, v, commit) },
                    onPanelWidthMeasured = { leftPx, rightPx -> reportPanelWidth(leftPx, rightPx) }
                )
            }
        }
        // 后加 = 在上层
        root.addView(
            composeView,
            FrameLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.MATCH_PARENT
            )
        )

        // 画布压在最上层（理由见上面 sketchCanvas 创建的注释）。
        root.addView(sketchCanvas)

        setContentView(root)

        // 资源解包 + 目录扫描放在首帧之后：它会读 assets 字节，别拖慢第一屏。
        root.post {
            // 材质预设表是**静态数据**（不需要 attach），同步取一次即可 ——
            // 它决定了右侧面板有多少个按钮，晚拿会让面板先空一下再长出来。
            materialPresets = try {
                MbRenderer.nativeListMaterialPresets()
                    .lineSequence()
                    .dropWhile { it.startsWith("ok") || it.startsWith("err") }
                    .mapNotNull { line ->
                        val f = line.split('\t')
                        if (f.size < 7) return@mapNotNull null
                        val id = f[0].trim().toIntOrNull() ?: return@mapNotNull null
                        MaterialPresetInfo(
                            id = id,
                            nameZh = f[1],
                            nameEn = f[2],
                            roughness = f[3].trim().toFloatOrNull() ?: 0f,
                            metallic = f[4].trim().toFloatOrNull() ?: 0f,
                            transparent = f[5].trim() == "1",
                            recipe = f[6]
                        )
                    }
                    .toList()
            } catch (e: Throwable) {
                Log.e(MbRenderer.TAG, "材质预设表读取失败", e)
                emptyList()
            }
            Log.i(MbRenderer.TAG, "材质预设 ${materialPresets.size} 个")

            loadModelList()
            loadSkyBoxList()
        }
    }

    // ---------------------------------------------------------------- 材质 / 天空盒

    /** 从引擎读回当前材质的全部状态（切换、attach 之后调用）。 */
    private fun refreshMaterialFromEngine(surfaceView: EngineSurfaceView) {
        materialParams = surfaceView.materialParams()
        materialPresetId = surfaceView.currentMaterialPresetId()
        materialTransparent = surfaceView.currentMaterialTransparent()
        envIntensity = surfaceView.currentEnvIntensity()
        exposure = surfaceView.currentExposure()
        val sky = surfaceView.currentSkyBoxName()
        selectedSkyBox = if (sky.isEmpty()) null else sky
    }

    /**
     * 切预设。与 MSAA 一样：**以引擎回读为准**。
     *
     * 拒绝时不改 materialPresetId —— UI 不能显示一个引擎里并不存在的材质，
     * 否则用户会看到"高亮了但画面没变"，然后怀疑是渲染坏了。
     */
    private fun selectMaterialPreset(id: Int, surfaceView: EngineSurfaceView) {
        if (surfaceView.applyMaterialPreset(id)) {
            materialError = null
            materialPresetId = surfaceView.currentMaterialPresetId()
            materialParams = surfaceView.materialParams()
            materialTransparent = surfaceView.currentMaterialTransparent()
            Log.i(MbRenderer.TAG, "材质 -> 预设 $id")
        } else {
            materialError = "预设 $id 不可用"
            Log.w(MbRenderer.TAG, "材质切换被拒绝: $id")
        }
        viewRevision++
    }

    /**
     * 改材质参数。
     *
     * 【t52-D7：拖动过程中就必须实时生效】
     *
     * 改之前这里是 `if (!commit) return` —— 拖动中只更新本地状态，一次 JNI 都不调，
     * 只有松手那一帧画面才变。用户的原话是"拖动的时候没有实时变化"：
     * 滑条在动、三维画面纹丝不动，松手才"啪"地跳到位。这不是省性能，是坏手感。
     *
     * 现在的分工：
     *   · 拖动中（commit=false）：**照样调进引擎**，让画面随手跟；
     *   · 松手（commit=true）：再调一次同一个值，并把引擎回读值写回来。
     *
     * 为什么松手还要再调一次（值明明一样）：`set_material_param` 是**校验闸门**，
     * 越界会被拒绝。拖动中我们不希望越界中断手势，所以拖动中传的是
     * `coerceIn` 之后的值；松手那次要把"引擎真正接受的值"读回来。
     * 这一步同时兜住"拖动过程中某次被拒"的情况 —— 松手后 UI 一定显示真值。
     *
     * 为什么不是"拖动中节流到 N 毫秒一次"：
     *   引擎侧这条路径是 `set_material_param` → 置脏 → 下一帧整块重传实例缓冲，
     *   本身就是"下一帧生效"，天然不会比帧率更密。Compose 的 onValueChange
     *   也是按帧派发的。再加一层节流只会让画面比手指晚一帧以上，而那正是
     *   "拖了没反应"的主观来源。真出现性能问题再按实测加，不凭想象加。
     */
    private fun onMaterialParamChange(
        surfaceView: EngineSurfaceView,
        param: Int,
        value: Float,
        commit: Boolean
    ) {
        val next = materialParams.copyOf()
        if (param in next.indices) next[param] = value
        materialParams = next

        // ★ 拖动中也进引擎（D7 的修复点）。
        val applied = surfaceView.applyMaterialParam(param, value)
        if (!applied) {
            materialError = "参数 $param = $value 被拒绝（超出 [0,1]）"
            // 回读真值：滑条要弹回引擎里的实际值，而不是停在非法位置。
            materialParams = surfaceView.materialParams()
        } else if (commit) {
            // 只在本手势结束时清错误，免得拖动中一次越界把提示闪一下又消失。
            materialError = null
            // 松手时以引擎回读为准（引擎可能钳过值）。
            materialParams = surfaceView.materialParams()
        }
        // 拖动中也要刷新 UI：数值标签与滑条位置必须跟着手指动，
        // 否则滑条自己都不动，"拖了没反应"会从画面转移到控件上。
        viewRevision++
    }

    /**
     * 环境光强度 / 曝光：与材质参数同一条 D7 修复。
     *
     * 改之前是 `if (commit) apply...` —— 拖动中不调引擎，松手才生效，
     * 于是"拖环境光看不到亮度变化"。这两个参数本来就是"看着调"的，
     * 拖动中不跟手等于没有。
     *
     * 保留 commit 参数的唯一用途是：松手时顺手做一次回读对齐（引擎可能钳过值）。
     */
    private fun onEnvIntensityChange(surfaceView: EngineSurfaceView, v: Float, commit: Boolean) {
        envIntensity = v.coerceIn(0f, 4f)
        surfaceView.applyEnvIntensity(envIntensity)
        if (commit) envIntensity = surfaceView.currentEnvIntensity()
        viewRevision++
    }

    private fun onExposureChange(surfaceView: EngineSurfaceView, v: Float, commit: Boolean) {
        exposure = v.coerceIn(0.1f, 8f)
        surfaceView.applyExposure(exposure)
        if (commit) exposure = surfaceView.currentExposure()
        viewRevision++
    }

    /**
     * 切天空盒。null = 关掉。
     *
     * set_sky_box 是**同步**且可能很慢的操作（要读六张 PNG + 积分 IBL 三张表），
     * 所以放在后台线程做、主线程只接收结果。这里用 Thread 而不是协程：
     * Activity 已经有一堆 Thread 先例，引协程作用域还要处理生命周期取消。
     */
    private fun selectSkyBox(surfaceView: EngineSurfaceView, name: String?) {
        if (name == null) {
            surfaceView.clearSkyBox()
            selectedSkyBox = null
            Log.i(MbRenderer.TAG, "天空盒 -> 无")
            viewRevision++
            return
        }
        val dir = skyBoxCacheDir?.absolutePath
        if (dir == null) {
            skyBoxError = "背景资源还没准备好"
            return
        }
        skyBoxError = null
        Thread({
            val ok = surfaceView.applySkyBox(dir, name)
            runOnUiThread {
                if (ok) {
                    selectedSkyBox = name
                    // 天空盒变了 → IBL 变了 → 材质观感会变，把参数读回来保持一致。
                    refreshMaterialFromEngine(surfaceView)
                    Log.i(MbRenderer.TAG, "天空盒 -> $name")
                } else {
                    // 失败时**保留原天空盒**（引擎契约），UI 也不能把选中态改掉。
                    skyBoxError = "加载 $name 失败（详情见 logcat）"
                    Log.e(MbRenderer.TAG, "天空盒加载失败: $name")
                }
                viewRevision++
            }
        }, "skybox-load").start()
    }

    /**
     * assets 里的 cubeMap 目录解到缓存后的路径。
     *
     * 与模型列表同一条思路：引擎只认**真实文件系统路径**（它用 std::filesystem
     * 扫目录、用 PNG 解码器读文件），而 assets 里的东西不在文件系统上。
     */
    private var skyBoxCacheDir: File? = null

    /** 把 assets/cubeMap 解出来并列出候选。后台线程，读完回主线程写状态。 */
    private fun loadSkyBoxList() {
        val app = applicationContext
        Thread({
            val dir = try {
                SkyBoxCatalog.materialize(app)
            } catch (e: Throwable) {
                runOnUiThread {
                    skyBoxError = "背景资源解包失败: ${e.message}"
                    Log.e(MbRenderer.TAG, "cubeMap 解包失败", e)
                }
                return@Thread
            }
            val names = try {
                MbRenderer.nativeListSkyBoxes(dir.absolutePath)
                    .lineSequence()
                    .dropWhile { it.startsWith("ok") || it.startsWith("err") }
                    .map { it.trim() }
                    .filter { it.isNotEmpty() }
                    .toList()
            } catch (e: Throwable) {
                runOnUiThread {
                    skyBoxError = "横扫背景目录失败: ${e.message}"
                    Log.e(MbRenderer.TAG, "cubeMap 扫描失败", e)
                }
                return@Thread
            }
            runOnUiThread {
                skyBoxCacheDir = dir
                skyBoxScan = names
                skyBoxError = null
                Log.i(MbRenderer.TAG, "背景 ${names.size} 个: $names")
                // 默认必须带天空盒：冷启动没有任何选择时自动加载一个，
                // 避免首屏落到黑 IBL（那样模型只剩方向光，不是产品形态）。
                if (selectedSkyBox == null && surfaceView.currentSkyBoxName().isEmpty() && names.isNotEmpty()) {
                    val defaultName = names.firstOrNull { it.startsWith("qwantani") } ?: names.first()
                    selectSkyBox(surfaceView, defaultName)
                }
            }
        }, "skybox-scan").start()
    }

    // ---------------------------------------------------------------- 涂鸦 2D/3D

    /** 左右面板实测宽度（像素）。Compose 量一次就够，之后只在变化时更新。 */
    private var panelLeftPx = -1f
    private var panelRightPx = -1f

    /**
     * 收到一侧面板宽度就记下来，并把"两边各占多少"告诉 2D 画布。
     *
     * 画布是全屏叠在 Compose 之上的（它必须在上层才能收到笔迹触摸），
     * 所以纸面必须主动避开面板，否则面板按钮上的按下会被画布吃掉。
     * 这里用的是 Compose 实测值而不是猜的比例：字体缩放、旋转、改样式都会自动跟上。
     *
     * 加上 Row 的 10dp 外边距和面板之间的 12dp 间隔，才是画布真正要让开的宽度。
     */
    private fun reportPanelWidth(leftPx: Int, rightPx: Int) {
        val density = resources.displayMetrics.density
        val rowPadding = 10f * density
        val gap = 12f * density
        if (leftPx > 0) panelLeftPx = leftPx.toFloat()
        if (rightPx > 0) panelRightPx = rightPx.toFloat()
        val left = if (panelLeftPx > 0f) panelLeftPx + rowPadding + gap else -1f
        val right = if (panelRightPx > 0f) panelRightPx + rowPadding + gap else -1f
        sketchCanvas.setSideInsets(left, right)
    }

    /** 切玩法时同步画布的可见性。 */
    private fun applyPlayModeVisibility(mode: PlayMode) {
        if (mode == PlayMode.Sketch) {
            sketch3D = false
            sketchCanvas.visibility = View.VISIBLE
            sketchCanvas.tool = sketchTool
        } else {
            // 离开涂鸦：画布收起来，引擎侧也清掉挤出体，
            // 否则回到"无玩法"还会飘着上一次的图案。
            sketchCanvas.visibility = View.GONE
            if (sketch3D) surfaceView.sketchClear()
            sketch3D = false
            sketchPushed = false
        }
    }

    /**
     * 进入 / 退出 3D 检视。
     *
     * 进 3D 的语义（对应用户的话："画笔失效，变成正常的 3D 视图检视"）：
     *   * 画布**隐藏**，换成引擎的 3D 画面 —— 用户看到的是挤出后的实体；
     *   * 笔迹在这时才第一次交给引擎（归一化折线），之前引擎里什么都没有；
     *   * 相机重新可用（EngineSurfaceView 里 sketch 模式已经不吃单指了）。
     */
    private fun enterSketchMode(to3D: Boolean) {
        if (sketch3D == to3D) return
        sketch3D = to3D
        if (to3D) {
            // 先推几何再收画布：导出要用画布局部坐标做归一化，
            // 画布一旦 GONE 就没有宽高可读了。
            pushSketchIfNeeded()
            sketchCanvas.visibility = View.GONE
        } else {
            sketchCanvas.visibility = View.VISIBLE
        }
        // 画笔开关与"画布是否可见"必须同步切换：画布隐藏后 SurfaceView 仍在
        // 底下收触摸，引擎那边不知道 UI 已经切走，所以这里显式告诉它。
        surfaceView.sketchSetInspect(to3D)
        viewRevision++
    }

    /**
     * 把画布上的笔迹推给引擎（一次调用传完所有折线）。
     *
     * 只在**进 3D**时调用：2D 阶段引擎里不该有几何体，否则切回 2D 会看到
     * 上一次的挤出体在画布底下透出来。
     *
     * 引擎侧是"增量追加"（RLE 笔迹合并），所以每次推之前必须整清一遍，
     * 否则从 3D 退回 2D 再画一次进来，笔数会翻倍叠加。
     */
    private fun pushSketchIfNeeded() {
        surfaceView.sketchClear()
        val exported = sketchCanvas.exportStrokes()
        if (exported.isEmpty()) {
            // 空画布：什么都不交，3D 侧保持空（不会画出上一次的残影）。
            sketchPushed = false
            return
        }
        // 拼成一个 float 数组一次过 JNI，布局见 MbRenderer.nativeSketchPushStrokes。
        var len = 1
        for (s in exported) len += 1 + s.points.size + 1 + 4
        val flat = FloatArray(len)
        var p = 0
        flat[p++] = exported.size.toFloat()
        for (s in exported) {
            flat[p++] = (s.points.size / 2).toFloat()
            s.points.copyInto(flat, p)
            p += s.points.size
            flat[p++] = s.widthRatio
            s.rgba.copyInto(flat, p)
            p += 4
        }
        val ok = surfaceView.sketchPushStrokes(flat)
        sketchPushed = ok
        Log.i(MbRenderer.TAG, "涂鸦 -> 3D：${exported.size} 笔已提交 ok=$ok strokes=${surfaceView.sketchStrokeCount()}")
    }

    override fun onResume() {
        super.onResume()
        syncDisplayRotation()
    }

    /** 把当前 Display 的朝向喂给渲染面（决定手势坐标换算）。 */
    private fun syncDisplayRotation() {
        // Display 与 Surface.ROTATION_* 同值（0/90/180/270 的常量），这里只用
        // Surface 的常量，避免为一行代码引入第二个同名常量来源。
        val rotation: Int = try {
            @Suppress("DEPRECATION")
            windowManager.defaultDisplay.rotation
        } catch (e: Throwable) {
            Log.w(MbRenderer.TAG, "读不到 display rotation: ${e.message}")
            Surface.ROTATION_0
        }
        surfaceView.setDisplayRotation(rotation)
    }

    /**
     * 扫一遍预设模型目录。
     *
     * 在**后台线程**解包+扫描：assets 里几个 OBJ 一共 ~1MB，拷贝 + 目录遍历
     * 在低端机上够到卡一帧了，放主线程会让第一屏黑一下。
     * 结果回到主线程写状态（Compose 的 mutableState 只能在主线程改）。
     */
    private fun loadModelList() {
        val app = applicationContext
        Thread({
            val r = ModelCatalog.scan(app)
            runOnUiThread {
                when (r) {
                    is ModelScan.Ok -> {
                        modelScan = r
                        modelError = null
                        Log.i(MbRenderer.TAG, "预设模型 ${r.items.size} 个: " + r.items.joinToString { it.name })
                    }
                    is ModelScan.Failed -> {
                        modelScan = null
                        modelError = r.reason
                        Log.e(MbRenderer.TAG, "预设模型目录不可用: ${r.reason}")
                    }
                }
            }
        }, "model-scan").start()
    }

    /**
     * 读回上次运行的上屏分辨率。
     *
     * 在 onCreate 里调用（此时 Context 已就绪）。取不到就保持构造时的 1.0，
     * 也就是"第一次运行 = 100% 分辨率"。读失败**绝不**让 Activity 起不来：
     * 偏好只是可选的用户体验，不该成为崩溃点。
     */
    private fun restoreRenderScale() {
        val saved = try {
            getSharedPreferences(PREFS_NAME, MODE_PRIVATE).getFloat(KEY_RENDER_SCALE, 1.0f)
        } catch (e: Throwable) {
            Log.w(MbRenderer.TAG, "读上屏分辨率偏好失败，按 100% 处理: ${e.message}")
            1.0f
        }
        // 夹取一次：偏好文件可能被旧版本或手工改过。
        renderScale = if (saved.isFinite()) saved.coerceIn(1.0f / 4.0f, 1.0f) else 1.0f
        // 标记"当前生效值 = 恢复值"：否则滑块第一次松手会以为要重建，
        // 白白 detach/attach 一次交换链（会有一下黑闪）。
        appliedRenderScale = renderScale
        if (renderScale != 1.0f) {
            Log.i(MbRenderer.TAG, "恢复上屏分辨率 ${(renderScale * 100).roundToInt()}%")
        }
    }

    private fun saveRenderScale(scale: Float) {
        try {
            getSharedPreferences(PREFS_NAME, MODE_PRIVATE)
                .edit().putFloat(KEY_RENDER_SCALE, scale).apply()
        } catch (e: Throwable) {
            // 存不下只影响"下次启动的记忆"，本进程内的效果照常（引擎已经改了）。
            Log.w(MbRenderer.TAG, "保存上屏分辨率偏好失败: ${e.message}")
        }
    }

    private fun restoreTargetFps() {
        val saved = try {
            getSharedPreferences(PREFS_NAME, MODE_PRIVATE).getInt(KEY_TARGET_FPS, DEFAULT_TARGET_FPS)
        } catch (e: Throwable) {
            Log.w(MbRenderer.TAG, "读帧率上限偏好失败，按 $DEFAULT_TARGET_FPS 处理: ${e.message}")
            DEFAULT_TARGET_FPS
        }
        targetFps = saved.coerceIn(MIN_TARGET_FPS, MAX_TARGET_FPS)
        Log.i(MbRenderer.TAG, "恢复帧率上限 ${targetFps}fps")
    }

    private fun saveTargetFps(fps: Int) {
        try {
            getSharedPreferences(PREFS_NAME, MODE_PRIVATE).edit().putInt(KEY_TARGET_FPS, fps).apply()
        } catch (e: Throwable) {
            Log.w(MbRenderer.TAG, "保存帧率上限偏好失败: ${e.message}")
        }
    }

    override fun onDestroy() {
        Log.i(MbRenderer.TAG, "MainActivity.onDestroy")
        surfaceView.dispose()
        super.onDestroy()
    }

    companion object {
        /** 偏好文件名。只放 UI 侧的用户设置，引擎不读这个文件。 */
        private const val PREFS_NAME = "mb_prefs"

        /** 上屏分辨率缩放比（Float，0.25~1.0）。跨进程重启保留。 */
        private const val KEY_RENDER_SCALE = "render_scale"

        /** 帧率上限（Int，60~240）。跨进程重启保留。 */
        private const val KEY_TARGET_FPS = "target_fps"
        private const val DEFAULT_TARGET_FPS = 120
        private const val MIN_TARGET_FPS = 60
        private const val MAX_TARGET_FPS = 240
    }
}

// ---------------------------------------------------------------- 配色（与 HUD 一致）

private val kPanelBg = Color(0xCC0E1016)
private val kPanelBorder = Color(0x55263148)
private val kAccent = Color(0xFF7FD3FF)
private val kTextDim = Color(0xFF8899AA)
private val kTextBody = Color(0xFFBBBBCC)
private val kGreen = Color(0xFF7FE0A0)
private val kSelectedBg = Color(0xFF1F3A55)
private val kButtonBg = Color(0xE2454A5C)
private val kButtonActive = Color(0xE2246B8F)

/**
 * 五个玩法，**名字与顺序**以《魔法功能预览》文档为准（用户 2026-11-12 裁定）：
 *
 *   1 魔法涂鸦   2 魔法积木   3 魔法叠叠乐   4 魔法捏捏乐   5 魔法印章
 *
 * `implemented` 决定按钮是否可点。**未实现的必须置灰并注明**，
 * 不能做成"点了没反应"或"点了高亮但画不出东西"—— 那两种都比明说更糟：
 * 用户会以为是自己操作错了。
 *
 * 注意区分"名称"与"引擎是否已接线"：
 *   * `implemented = true` 只表示**上屏渲染路径**已接（`SceneRenderer::set_play_mode`
 *     认得这个 id 并且能画出来）。
 *   * 引擎侧现状：目前只有 `sketch` 真正接通了上屏。`blocks` / `stack` 的
 *     L4 实现与验收走**无头 CLI**（`blocks-sim`），尚**未**接到 Android 上屏。
 *     所以这里只有涂鸦是 true —— 与引擎能力严格一致，不虚标。
 *   * `stamp`（魔法印章）与 `none`（魔法捏捏乐，文档原文"暂不考虑"）
 *     在 L4 里连设计都没有。
 */
private enum class PlayMode(
    val label: String,
    val id: String,
    val implemented: Boolean
) {
    None("无玩法", "none", true),
    Sketch("魔法涂鸦", "sketch", true),
    Blocks("魔法积木", "blocks", false),
    Stack("魔法叠叠乐", "stack", false),
    Squishy("魔法捏捏乐", "squishy", false),
    Stamp("魔法印章", "stamp", false),
}

/**
 * 未实现玩法在按钮上的提示文案。
 *
 * 单独提出来而不是散在各处：这句话是**产品承诺**（"这不是坏了，是还没做"），
 * 改动它应该是一次有意的决定，而不是随手拼字。
 */
private const val kNotImplementedHint = "未实现"

/**
 * Compose 覆盖层（UI 布局 v2）：
 *
 *   [左] 预设模型列表            [中] 3D 画面（不挡手势）            [右] 功能列表
 *
 * 左右两列都用 `fillMaxHeight` 撑满高度、`width` 固定；中间**没有**任何满屏容器，
 * 保证 SurfaceView 能收到单指拖拽（Compose 只拦截自己命中的按钮/列表区域）。
 */
@Composable
private fun OverlayUi(
    status: String,
    perf: EngineSurfaceView.PerfSnapshot,
    hudVisible: Boolean,
    onToggleHud: () -> Unit,
    onResetView: () -> Unit,
    onZoomIn: () -> Unit,
    onZoomOut: () -> Unit,
    rotationMode: Int,
    onSelectRotationMode: (Int) -> Unit,
    msaaLevels: List<Int>,
    msaaCurrent: Int,
    onSelectMsaa: (Int) -> Unit,
    renderScale: Float,
    renderSize: String,
    onRenderScaleChange: (Float, Boolean) -> Unit,
    targetFps: Int,
    onTargetFpsChange: (Int, Boolean) -> Unit,
    modelScan: ModelScan?,
    modelError: String?,
    selectedModel: ModelItem?,
    onToggleHudVisible: () -> Unit,
    onSelectModel: (ModelItem?) -> Unit,
    onRefreshModels: () -> Unit,
    playMode: PlayMode,
    onSelectPlayMode: (PlayMode) -> Unit,
    sketch3D: Boolean,
    sketchTool: SketchCanvasView.SketchTool,
    sketchStrokeCount: Int,
    onSelectSketchTool: (SketchCanvasView.SketchTool) -> Unit,
    onToggleSketch3D: (Boolean) -> Unit,
    onSketchUndo: () -> Unit,
    onSketchClear: () -> Unit,
    // ---- 材质面板 ----
    materialPresets: List<MaterialPresetInfo>,
    materialPresetId: Int,
    materialParams: FloatArray,
    materialTransparent: Boolean,
    materialError: String?,
    onSelectMaterialPreset: (Int) -> Unit,
    onMaterialParamChange: (Int, Float, Boolean) -> Unit,
    // ---- 天空盒 + 环境 ----
    skyBoxNames: List<String>,
    skyBoxError: String?,
    selectedSkyBox: String?,
    onSelectSkyBox: (String?) -> Unit,
    envIntensity: Float,
    exposure: Float,
    onEnvIntensityChange: (Float, Boolean) -> Unit,
    onExposureChange: (Float, Boolean) -> Unit,
    onPanelWidthMeasured: (leftPx: Int, rightPx: Int) -> Unit
) {
    Row(
        modifier = Modifier.fillMaxSize().padding(10.dp),
        horizontalArrangement = Arrangement.SpaceBetween,
        verticalAlignment = Alignment.Top
    ) {
        // ------------------------------------------------ 左：预设模型列表
        ModelPanel(
            scan = modelScan,
            error = modelError,
            selected = selectedModel,
            onSelect = onSelectModel,
            onRefresh = onRefreshModels,
            onWidthMeasured = { w -> onPanelWidthMeasured(w, 0) }
        )

        Spacer(Modifier.width(12.dp))

        // ------------------------------------------------ 中：HUD（顶部，不挡拖拽）
        Column(
            modifier = Modifier.weight(1f).padding(top = 2.dp),
            horizontalAlignment = Alignment.CenterHorizontally
        ) {
            if (hudVisible) {
                Column(
                    modifier = Modifier
                        .background(Color(0x990E1016), RoundedCornerShape(12.dp))
                        .padding(horizontal = 12.dp, vertical = 7.dp)
                ) {
                    Text(
                        text = "MagicBlocks · " +
                            (selectedModel?.name ?: "内置立方体"),
                        color = kAccent,
                        fontSize = 13.sp,
                        fontWeight = FontWeight.Bold
                    )
                    Spacer(Modifier.size(2.dp))
                    Text(text = "左右滑转视角 · 双指缩放/平移", color = kTextBody, fontSize = 10.sp)
                    Spacer(Modifier.size(5.dp))
                    PerfIndicator(perf)
                    Spacer(Modifier.size(3.dp))
                    Text(text = status, color = kTextDim, fontSize = 9.sp, maxLines = 2, overflow = TextOverflow.Ellipsis)
                }
            }
        }

        Spacer(Modifier.width(12.dp))

        // ------------------------------------------------ 右：功能列表
        FunctionPanel(
            msaaLevels = msaaLevels,
            msaaCurrent = msaaCurrent,
            renderScale = renderScale,
            renderSize = renderSize,
            hudVisible = hudVisible,
            playMode = playMode,
            onZoomIn = onZoomIn,
            onZoomOut = onZoomOut,
            onResetView = onResetView,
            rotationMode = rotationMode,
            onSelectRotationMode = onSelectRotationMode,
            onToggleHudVisible = onToggleHudVisible,
            onSelectMsaa = onSelectMsaa,
            onRenderScaleChange = onRenderScaleChange,
            targetFps = targetFps,
            onTargetFpsChange = onTargetFpsChange,
            onSelectPlayMode = onSelectPlayMode,
            sketch3D = sketch3D,
            sketchTool = sketchTool,
            sketchStrokeCount = sketchStrokeCount,
            onSelectSketchTool = onSelectSketchTool,
            onToggleSketch3D = onToggleSketch3D,
            onSketchUndo = onSketchUndo,
            onSketchClear = onSketchClear,
            materialPresets = materialPresets,
            materialPresetId = materialPresetId,
            materialParams = materialParams,
            materialTransparent = materialTransparent,
            materialError = materialError,
            onSelectMaterialPreset = onSelectMaterialPreset,
            onMaterialParamChange = onMaterialParamChange,
            skyBoxNames = skyBoxNames,
            skyBoxError = skyBoxError,
            selectedSkyBox = selectedSkyBox,
            onSelectSkyBox = onSelectSkyBox,
            envIntensity = envIntensity,
            exposure = exposure,
            onEnvIntensityChange = onEnvIntensityChange,
            onExposureChange = onExposureChange,
            onWidthMeasured = { w -> onPanelWidthMeasured(0, w) }
        )
    }
}

/**
 * fps 性能指示条。
 *
 * 只做"显示"这一件事：数据全部来自 [EngineSurfaceView.currentPerf]，
 * 它是在引擎渲染成功后真实统计出来的（详见那边的注释）。
 *
 * 大号数字 = 引擎实际每秒渲染帧数（每秒成功 render 次数），也就是帧率上限
 * 直接约束的那个值；上限 120 时它应在 120 附近，而不是引擎的满速能力值。
 *
 * 颜色分档是给人看的门槛，不是精度：
 *   >=50 绿（满帧附近） / 30~49 黄（明显掉帧但还能用） / <30 红（卡）
 *   fps==0 灰：还没采到第一个窗口（刚启动），或引擎一帧都没成功。
 */
@Composable
private fun PerfIndicator(perf: EngineSurfaceView.PerfSnapshot) {
    val loopFps = perf.fps
    val color = when {
        loopFps <= 0f -> Color(0xFF666C7A)
        loopFps >= 50f -> Color(0xFF7FE0A0)
        loopFps >= 30f -> Color(0xFFE8C15A)
        else -> Color(0xFFE8665A)
    }
    Row(verticalAlignment = Alignment.Bottom) {
        Text(
            text = if (loopFps <= 0f) "--" else "%.0f".format(loopFps),
            color = color,
            fontSize = 22.sp,
            fontWeight = FontWeight.Bold
        )
        Spacer(Modifier.size(3.dp))
        Column {
            Text("引擎 fps", color = color, fontSize = 11.sp)
            // 平均/峰值耗时：平均告诉你稳态，峰值告诉你有没有偶发卡顿。
            if (perf.engineMs > 0f) {
                Text(
                    text = "引擎耗时 %.1f ms  等上屏 %.1f ms  峰值 %.0f ms".format(
                        perf.engineMs, perf.waitMs, perf.frameMsMax),
                    color = kTextDim,
                    fontSize = 9.sp
                )
            }
        }
        Spacer(Modifier.size(8.dp))
        Text("MSAA ${perf.msaa}x", color = kTextDim, fontSize = 9.sp)
        // CPU / GPU 占用：判断"帧率低是算不过来还是画不过来"就看这一行。
        // GPU 在本机读不到（MTK/Mali 的 devfreq 节点对 app uid 拒绝、gfxinfo
        // 服务在 app uid 下不可见），所以显示 n/a —— 绝不填假数字。
        Spacer(Modifier.size(8.dp))
        Text(
            text = buildString {
                append("CPU ")
                append(if (perf.cpuPct >= 0f) "%.0f%%".format(perf.cpuPct) else "n/a")
                append("   GPU ")
                when {
                    perf.gpuPct >= 0 -> append("${perf.gpuPct}%")
                    perf.gpuMs >= 0f -> append("%.1fms".format(perf.gpuMs))
                    else -> append("n/a")
                }
            },
            color = kTextDim,
            fontSize = 9.sp
        )
        // 失败率只在真的出现失败时才显示，正常运行时不要占地方。
        if (perf.renderFailRate > 0f) {
            Spacer(Modifier.size(6.dp))
            Text(
                text = "失败 %.0f%%".format(perf.renderFailRate),
                color = Color(0xFFE8665A),
                fontSize = 9.sp
            )
        }
    }
}

/** 左列：预设模型列表。把"空列表 / 读不到目录 / 正在扫"三种情况分开画。 */
@Composable
private fun ModelPanel(
    scan: ModelScan?,
    error: String?,
    selected: ModelItem?,
    onSelect: (ModelItem?) -> Unit,
    onRefresh: () -> Unit,
    onWidthMeasured: ((Int) -> Unit)? = null
) {
    PanelColumn(title = "预设模型", onWidthMeasured = onWidthMeasured) {
        LazyColumn(
            modifier = Modifier.fillMaxHeight(0.86f).fillMaxSize(),
            contentPadding = PaddingValues(vertical = 4.dp)
        ) {
            item {
                ModelRow(
                    label = "内置立方体",
                    sub = "不加载文件",
                    enabled = true,
                    selected = selected == null,
                    accent = kAccent
                ) { onSelect(null) }
            }
            when {
                error != null -> item {
                    Column(Modifier.padding(horizontal = 8.dp, vertical = 6.dp)) {
                        Text("目录不可用", color = Color(0xFFFF9E9E), fontSize = 12.sp)
                        Text(error, color = kTextDim, fontSize = 10.sp)
                    }
                }
                scan == null -> item {
                    Text(
                        "扫描中…",
                        color = kTextDim,
                        fontSize = 12.sp,
                        modifier = Modifier.padding(horizontal = 8.dp, vertical = 6.dp)
                    )
                }
                (scan as ModelScan.Ok).items.isEmpty() -> item {
                    Text(
                        "目录里没有 OBJ",
                        color = kTextDim,
                        fontSize = 12.sp,
                        modifier = Modifier.padding(horizontal = 8.dp, vertical = 6.dp)
                    )
                }
                else -> items((scan as ModelScan.Ok).items) { m ->
                    ModelRow(
                        label = m.name,
                        sub = if (m.ok) "${m.bytes / 1024} KB" else m.message,
                        enabled = m.ok,
                        selected = selected?.path == m.path,
                        accent = if (m.ok) kGreen else Color(0xFFFF9E9E)
                    ) { if (m.ok) onSelect(m) }
                }
            }
        }
        Spacer(Modifier.height(6.dp))
        SmallButton(
            text = "重新扫描",
            onClick = onRefresh,
            modifier = Modifier.fillMaxWidth()
        )
    }
}

/** 列表里的一行：名字 + 副标题（大小 / 错误原因）。 */
@Composable
private fun ModelRow(
    label: String,
    sub: String,
    enabled: Boolean,
    selected: Boolean,
    accent: Color,
    onClick: () -> Unit
) {
    Column(
        modifier = Modifier
            // 只撑宽、不撑高：行高必须由内容决定。
            // 之前这里是 fillMaxSize()，在 LazyColumn / Column 里会被撑满父容器，
            // 单行变成一大块空白（真机上量到 468dp 高）。
            .fillMaxWidth()
            .padding(vertical = 1.dp)
            .clip(RoundedCornerShape(8.dp))
            .background(if (selected) kSelectedBg else Color(0x221A1F2B))
            .border(
                width = 1.dp,
                color = if (selected) accent else Color(0x1AFFFFFF),
                shape = RoundedCornerShape(8.dp)
            )
            .clickable(enabled = enabled) { onClick() }
            .padding(horizontal = 8.dp, vertical = 5.dp)
            .alpha(if (enabled) 1f else 0.45f)
    ) {
        Text(
            text = (if (selected) "▶ " else "") + label,
            color = if (selected) accent else Color.White,
            fontSize = 12.sp,
            fontWeight = FontWeight.SemiBold,
            maxLines = 1,
            overflow = TextOverflow.Ellipsis
        )
        Text(
            text = sub,
            color = kTextDim,
            fontSize = 9.sp,
            maxLines = 1,
            overflow = TextOverflow.Ellipsis
        )
    }
}

/** 右列：功能列表（视图操作 / 抗锯齿 / 玩法）。 */
@Composable
private fun FunctionPanel(
    msaaLevels: List<Int>,
    msaaCurrent: Int,
    renderScale: Float,
    renderSize: String,
    targetFps: Int,
    onTargetFpsChange: (Int, Boolean) -> Unit,
    hudVisible: Boolean,
    playMode: PlayMode,
    onZoomIn: () -> Unit,
    onZoomOut: () -> Unit,
    onResetView: () -> Unit,
    rotationMode: Int,
    onSelectRotationMode: (Int) -> Unit,
    onToggleHudVisible: () -> Unit,
    onSelectMsaa: (Int) -> Unit,
    onRenderScaleChange: (Float, Boolean) -> Unit,
    onSelectPlayMode: (PlayMode) -> Unit,
    sketch3D: Boolean,
    sketchTool: SketchCanvasView.SketchTool,
    sketchStrokeCount: Int,
    onSelectSketchTool: (SketchCanvasView.SketchTool) -> Unit,
    onToggleSketch3D: (Boolean) -> Unit,
    onSketchUndo: () -> Unit,
    onSketchClear: () -> Unit,
    // ---- 材质面板 ----
    materialPresets: List<MaterialPresetInfo>,
    materialPresetId: Int,
    materialParams: FloatArray,
    materialTransparent: Boolean,
    materialError: String?,
    onSelectMaterialPreset: (Int) -> Unit,
    onMaterialParamChange: (Int, Float, Boolean) -> Unit,
    // ---- 天空盒 + 环境 ----
    skyBoxNames: List<String>,
    skyBoxError: String?,
    selectedSkyBox: String?,
    onSelectSkyBox: (String?) -> Unit,
    envIntensity: Float,
    exposure: Float,
    onEnvIntensityChange: (Float, Boolean) -> Unit,
    onExposureChange: (Float, Boolean) -> Unit,
    onWidthMeasured: ((Int) -> Unit)? = null
) {
    PanelColumn(title = "功能", takeRestHeight = true, onWidthMeasured = onWidthMeasured) {
        // 一行两颗的小按钮：缩放。
        Row(
            modifier = Modifier.fillMaxWidth(),
            horizontalArrangement = Arrangement.spacedBy(6.dp)
        ) {
            SmallButton("−", onClick = onZoomOut, modifier = Modifier.weight(1f))
            SmallButton("+", onClick = onZoomIn, modifier = Modifier.weight(1f))
        }
        Gap()
        SmallButton(
            text = "复位视角",
            onClick = onResetView,
            modifier = Modifier.fillMaxWidth()
        )
        Gap()
        // ---- 旋转方式 ----
        SectionLabel("旋转方式")
        Row(
            modifier = Modifier.fillMaxWidth(),
            horizontalArrangement = Arrangement.spacedBy(6.dp)
        ) {
            SmallButton(
                "环绕",
                onClick = { onSelectRotationMode(0) },
                modifier = Modifier.weight(1f),
                active = rotationMode == 0
            )
            SmallButton(
                "旋转模型",
                onClick = { onSelectRotationMode(1) },
                modifier = Modifier.weight(1f),
                active = rotationMode == 1
            )
        }
        Gap()
        SmallButton(
            text = if (hudVisible) "隐藏信息" else "显示信息",
            onClick = onToggleHudVisible,
            modifier = Modifier.fillMaxWidth()
        )

        // ---- 抗锯齿 ----
        SectionLabel("抗锯齿 MSAA")
        msaaLevels.forEach { lv ->
            // 档位直接来自设备上报（vkGetPhysicalDeviceImageFormatProperties），
            // 不会出现"点了 8x 却悄悄退回 4x"的假按钮。
            SmallButton(
                text = if (lv <= 1) "关闭" else "${lv}x",
                onClick = { onSelectMsaa(lv) },
                modifier = Modifier.fillMaxWidth(),
                active = lv == msaaCurrent
            )
            Gap()
        }
        Text(
            "当前 ${if (msaaCurrent > 1) "${msaaCurrent}x" else "关闭"}",
            color = kTextDim,
            fontSize = 9.sp,
            modifier = Modifier.padding(bottom = 2.dp)
        )

        // ---- 上屏分辨率 ----
        //
        // 这是填充率的**第一**决定因素：2160x1440 @ MSAA4 的整屏写是本场景
        // ~15ms/帧的大头，降到 50% 就是 1/4 的像素量。
        // 拖动时只更新本地状态（swatch 跟手），松手才真正重建交换链 ——
        // 每动一格就重建一次会让画面疯狂闪。
        SectionLabel("上屏分辨率")
        Text(
            "${(renderScale * 100).roundToInt()}%  $renderSize",
            color = kTextDim,
            fontSize = 9.sp,
            modifier = Modifier.padding(bottom = 2.dp)
        )
        Slider(
            value = renderScale,
            // 拖动中只更新数值（滑块跟手 + 文本实时变化）；
            // 真正重建交换链在 onValueChangeFinished（松手）时做 ——
            // 每动一格就 detach/attach 会让画面疯狂闪。
            onValueChange = { onRenderScaleChange(it, false) },
            onValueChangeFinished = {
                // 松手提交通知：用同一个 handler，但把 commit 置真。
                // 闭包里需要当前值，而 renderScale 是参数本身（调用方状态），
                // 所以这里直接用 value 的最终值——Compose 保证此时已更新。
                onRenderScaleChange(renderScale, true)
            },
            valueRange = 0.25f..1.0f,
            steps = 14,  // 25%..100% 每 5% 一档
            modifier = Modifier.fillMaxWidth().height(28.dp),
            colors = SliderDefaults.colors(
                thumbColor = kAccent,
                activeTrackColor = kAccent,
                inactiveTrackColor = kButtonBg
            )
        )

        // ---- 帧率上限 ----
        //
        // 与上屏分辨率一样：拖动时只更新数值（滑块跟手 + 文本实时变化），
        // 松手才落盘。区别是帧率切换很轻（不重建交换链、下一拍生效），
        // 所以拖动中就可以一直推给引擎，用户能即时看到画面帧率的变化。
        SectionLabel("帧率上限")
        Text(
            "${targetFps} fps",
            color = kTextDim,
            fontSize = 9.sp,
            modifier = Modifier.padding(bottom = 2.dp)
        )
        Slider(
            value = targetFps.toFloat(),
            onValueChange = { onTargetFpsChange(it.roundToInt(), false) },
            onValueChangeFinished = { onTargetFpsChange(targetFps, true) },
            valueRange = 60f..240f,
            steps = 179,   // 60..240 每 1fps 一档
            modifier = Modifier.fillMaxWidth().height(28.dp),
            colors = SliderDefaults.colors(
                thumbColor = kAccent,
                activeTrackColor = kAccent,
                inactiveTrackColor = kButtonBg
            )
        )

        // ---- 玩法 ----
        SectionLabel("玩法")
        // 文档规定的五个玩法，两行 + 一行一颗（第 5 个独占一行左侧）。
        //
        // 顺序**必须**是文档顺序：涂鸦 / 积木 / 叠叠乐 / 捏捏乐 / 印章。
        // 未实现的按钮置灰且不可点，标签后面缀「未实现」——
        // 让用户一眼看出"这个功能还没做"，而不是怀疑自己点错了。
        val modes = listOf(
            PlayMode.Sketch, PlayMode.Blocks, PlayMode.Stack,
            PlayMode.Squishy, PlayMode.Stamp
        )
        modes.chunked(2).forEach { pair ->
            Row(
                modifier = Modifier.fillMaxWidth(),
                horizontalArrangement = Arrangement.spacedBy(6.dp)
            ) {
                pair.forEach { m ->
                    SmallButton(
                        text = if (m.implemented) m.label else "${m.label}·$kNotImplementedHint",
                        onClick = { onSelectPlayMode(m) },
                        modifier = Modifier.weight(1f),
                        active = m == playMode,
                        enabled = m.implemented
                    )
                }
                // 奇数个时补一个空位，避免最后一颗按钮被拉伸成整行宽。
                if (pair.size == 1) Spacer(Modifier.weight(1f))
            }
            Gap()
        }

        // ---- 玩法专属操作 ----
        //
        // 只在该玩法激活时出现：涂鸦之外没人需要"画笔/橡皮/变成3D"，
        // 常驻显示会让功能列表变长、把模型列表挤下去。
        if (playMode == PlayMode.Sketch) {
            SectionLabel(if (sketch3D) "3D 检视中" else "画布工具")
            if (sketch3D) {
                // 3D 阶段笔是失效的（用户原话："画笔失效，变成正常的 3D 视图检视"），
                // 所以这里不摆画笔/橡皮，只留一条回 2D 的路。
                SmallButton(
                    text = "返回 2D 继续画",
                    onClick = { onToggleSketch3D(false) },
                    modifier = Modifier.fillMaxWidth(),
                    active = true
                )
                Gap()
            } else {
                Row(
                    modifier = Modifier.fillMaxWidth(),
                    horizontalArrangement = Arrangement.spacedBy(6.dp)
                ) {
                    SmallButton(
                        "画笔",
                        onClick = { onSelectSketchTool(SketchCanvasView.SketchTool.Brush) },
                        modifier = Modifier.weight(1f),
                        active = sketchTool == SketchCanvasView.SketchTool.Brush
                    )
                    SmallButton(
                        "橡皮擦",
                        onClick = { onSelectSketchTool(SketchCanvasView.SketchTool.Eraser) },
                        modifier = Modifier.weight(1f),
                        active = sketchTool == SketchCanvasView.SketchTool.Eraser
                    )
                }
                Gap()
                SmallButton(
                    text = "变成3D",
                    // 空画布时按钮点不动：进 3D 只会看到一片空，纯属误导。
                    onClick = { if (sketchStrokeCount > 0) onToggleSketch3D(true) },
                    modifier = Modifier.fillMaxWidth(),
                    active = sketchStrokeCount > 0
                )
                Gap()
            }
            Row(
                modifier = Modifier.fillMaxWidth(),
                horizontalArrangement = Arrangement.spacedBy(6.dp)
            ) {
                SmallButton(
                    if (sketch3D) "退回 2D" else "撤销一笔",
                    onClick = onSketchUndo,
                    modifier = Modifier.weight(1f)
                )
                SmallButton("清空画布", onClick = onSketchClear, modifier = Modifier.weight(1f))
            }
            Gap()
        }

        MaterialSection(
            presets = materialPresets,
            presetId = materialPresetId,
            params = materialParams,
            transparent = materialTransparent,
            error = materialError,
            onSelectPreset = onSelectMaterialPreset,
            onParamChange = onMaterialParamChange
        )

        SkySection(
            names = skyBoxNames,
            error = skyBoxError,
            selected = selectedSkyBox,
            onSelect = onSelectSkyBox,
            envIntensity = envIntensity,
            exposure = exposure,
            onEnvIntensityChange = onEnvIntensityChange,
            onExposureChange = onExposureChange
        )
    }
}

/**
 * 材质面板：预设列表 + 参数滑条。
 *
 * 布局取舍：
 *   * 预设用**两列小按钮**而不是下拉框 —— 16 个预设一屏放得下，
 *     下拉框要多一次点击才能看到当前有哪些，而这里"一眼看全"更适合试色。
 *   * 滑条只有 5 条（粗糙度/金属度/自发光/不透明度/环境亮度），
 *     基色 RGB 合并成一条"基色"（同时改三通道，保持色相、只调明度），
 *     否则 3 条滑条 + 3 条数字标签会把面板撑得放不下天空盒。
 */
@Composable
private fun MaterialSection(
    presets: List<MaterialPresetInfo>,
    presetId: Int,
    params: FloatArray,
    transparent: Boolean,
    error: String?,
    onSelectPreset: (Int) -> Unit,
    onParamChange: (Int, Float, Boolean) -> Unit
) {
    SectionLabel("材质")

    if (presets.isEmpty()) {
        Text("材质表为空", color = kTextDim, fontSize = 9.sp)
        Gap()
        return
    }

    // 预设按钮：两列。
    presets.chunked(2).forEach { pair ->
        Row(
            modifier = Modifier.fillMaxWidth(),
            horizontalArrangement = Arrangement.spacedBy(6.dp)
        ) {
            pair.forEach { p ->
                SmallButton(
                    text = p.nameZh,
                    onClick = { onSelectPreset(p.id) },
                    modifier = Modifier.weight(1f),
                    active = p.id == presetId
                )
            }
            if (pair.size == 1) Spacer(Modifier.weight(1f))
        }
        Gap()
    }

    // 当前预设没有对应项（自定义材质）时明确说出来，而不是让所有按钮都不高亮。
    if (presetId < 0) {
        Text("当前：自定义", color = kTextDim, fontSize = 9.sp, modifier = Modifier.padding(bottom = 2.dp))
    }

    // ---- 参数滑条 ----
    //
    // 拖动中（commit=false）只更新本地状态、**不**调 JNI：
    // Compose 的 Slider 每帧都会回调，一次拖动几十次 JNI + 一次实例缓冲重传，
    // 在低端机上会把拖动本身拖卡。松手（commit=true）才真正交给引擎。
    val r = params[MaterialParam.BASE_COLOR_R]
    val g = params[MaterialParam.BASE_COLOR_G]
    val b = params[MaterialParam.BASE_COLOR_B]

    ParamSlider(
        label = "粗糙度",
        value = params[MaterialParam.ROUGHNESS],
        onValueChange = { v, commit -> onParamChange(MaterialParam.ROUGHNESS, v, commit) }
    )
    ParamSlider(
        label = "金属度",
        value = params[MaterialParam.METALLIC],
        onValueChange = { v, commit -> onParamChange(MaterialParam.METALLIC, v, commit) }
    )
    ParamSlider(
        label = "自发光",
        value = params[MaterialParam.EMISSIVE],
        onValueChange = { v, commit -> onParamChange(MaterialParam.EMISSIVE, v, commit) }
    )
    // 不透明度只在透明材质下可调：不透明材质把 alpha 拉到 0.5 也画不出玻璃，
    // 因为混合状态是管线状态 —— 必须切到透明预设才有意义。
    ParamSlider(
        label = if (transparent) "不透明度" else "不透明度（需透明材质）",
        value = params[MaterialParam.BASE_COLOR_A],
        enabled = transparent,
        onValueChange = { v, commit -> onParamChange(MaterialParam.BASE_COLOR_A, v, commit) }
    )
    // 基色：同时缩放 RGB 三通道（.max() 作参考），保持色相只调明度。
    // 这是一条"够用就好"的滑条：精确调色应当用预设或以后的取色器。
    val brightness = maxOf(r, g, b)
    ParamSlider(
        // 「基色明度」只改材质反照率(albedo)的最大通道；IBL 的入射光强度在
        // 天空盒区的「环境亮度」。两者在着色器里相乘，不是同一个量。
        label = "基色明度",
        value = brightness,
        onValueChange = { v, commit ->
            if (brightness > 1e-4f) {
                // 保持三通道比例，只缩放到拖到的明度。
                val k = v / brightness
                onParamChange(MaterialParam.BASE_COLOR_R, (r * k).coerceIn(0f, 1f), commit)
                onParamChange(MaterialParam.BASE_COLOR_G, (g * k).coerceIn(0f, 1f), commit)
                onParamChange(MaterialParam.BASE_COLOR_B, (b * k).coerceIn(0f, 1f), commit)
            } else {
                // 全黑没有比例可保持：按拖到的明度铺中性灰。旧代码这里 k 恒为 1，
                // 乘出来还是 0 —— 滑条拖到 0 之后就永远抬不起来了。
                onParamChange(MaterialParam.BASE_COLOR_R, v, commit)
                onParamChange(MaterialParam.BASE_COLOR_G, v, commit)
                onParamChange(MaterialParam.BASE_COLOR_B, v, commit)
            }
        }
    )

    if (error != null) {
        Text(error, color = Color(0xFFE8665A), fontSize = 9.sp, modifier = Modifier.padding(top = 2.dp))
    }
}

/** 天空盒 + 环境光照（IBL 总开关、曝光）。 */
@Composable
private fun SkySection(
    names: List<String>,
    error: String?,
    selected: String?,
    onSelect: (String?) -> Unit,
    envIntensity: Float,
    exposure: Float,
    onEnvIntensityChange: (Float, Boolean) -> Unit,
    onExposureChange: (Float, Boolean) -> Unit
) {
    SectionLabel("天空盒")
    if (error != null) {
        Text(error, color = Color(0xFFE8665A), fontSize = 9.sp, modifier = Modifier.padding(bottom = 2.dp))
    }
    // "无" 是清单第一条：关掉天空盒 = 纯色背景 + 无环境光。
    // 它不是降级，是物理上正确的选择（没有环境可反射，金属就会变暗）。
    SmallButton(
        text = "无天空盒",
        onClick = { onSelect(null) },
        modifier = Modifier.fillMaxWidth(),
        active = selected == null
    )
    Gap()
    if (names.isEmpty()) {
        Text("无可用背景", color = kTextDim, fontSize = 9.sp, modifier = Modifier.padding(bottom = 2.dp))
    } else {
        names.forEach { n ->
            SmallButton(
                text = n,
                onClick = { onSelect(n) },
                modifier = Modifier.fillMaxWidth(),
                active = n == selected
            )
            Gap()
        }
    }

    ParamSlider(
        label = "环境亮度",
        value = envIntensity,
        range = 0f..4f,
        onValueChange = onEnvIntensityChange
    )
    ParamSlider(
        label = "曝光",
        value = exposure,
        range = 0.1f..8f,
        onValueChange = onExposureChange
    )
}

/** 带数值标签的滑条（材质面板的所有参数都是 [0,1] 或明确区间）。 */
@Composable
private fun ParamSlider(
    label: String,
    value: Float,
    range: ClosedFloatingPointRange<Float> = 0f..1f,
    enabled: Boolean = true,
    onValueChange: (Float, Boolean) -> Unit
) {
    Text(
        "$label  ${"%.2f".format(value)}",
        color = if (enabled) kTextDim else Color(0xFF555A66),
        fontSize = 9.sp,
        modifier = Modifier.padding(top = 2.dp, bottom = 0.dp)
    )
    Slider(
        value = value.coerceIn(range.start, range.endInclusive),
        // 【t52-D7】拖动中也必须真的交给引擎 —— 改之前这里传 false，调用方直接
        // return，于是"拖滑条时三维画面一动不动，松手才跳一下"。
        // 现在拖动中就已经在改引擎里的值，松手只是再确认一次 + 回读对齐。
        onValueChange = { onValueChange(it, false) },
        // 松手时用**当前值**而不是 lambda 捕获的旧 `value`：Compose 的 capture
        // 可能是上一帧的快照，用它会在松手瞬间把滑条"退回"一点点。
        onValueChangeFinished = { onValueChange(value, true) },
        valueRange = range,
        enabled = enabled,
        modifier = Modifier.fillMaxWidth().height(24.dp),
        colors = SliderDefaults.colors(
            thumbColor = kAccent,
            activeTrackColor = kAccent,
            inactiveTrackColor = kButtonBg
        )
    )
}

@Composable
private fun PanelColumn(
    title: String,
    takeRestHeight: Boolean = false,
    onWidthMeasured: ((Int) -> Unit)? = null,
    content: @Composable ColumnScope.() -> Unit
) {
    Column(
        modifier = Modifier
            .width(196.dp)
            .fillMaxHeight()
            .background(kPanelBg, RoundedCornerShape(14.dp))
            .border(1.dp, kPanelBorder, RoundedCornerShape(14.dp))
            .padding(10.dp)
            // 把实测宽度报出去：2D 画布要按这个值让位，否则纸面会盖住面板按钮。
            // 用 onSizeChanged 而不是算 dp：字体缩放、旋转、以后改样式都自动跟上。
            .then(
                if (onWidthMeasured == null) Modifier
                else Modifier.onSizeChanged { onWidthMeasured(it.width) }
            )
    ) {
        Text(title, color = kAccent, fontSize = 13.sp, fontWeight = FontWeight.Bold)
        Spacer(Modifier.height(6.dp))
        if (takeRestHeight) {
            // 内容区撑满剩余高度并允许纵向滚动：窄屏 / 玩法变多时
            // 不会再把后面的按钮挤出屏幕（之前就是这个问题）。
            //
            // ⚠️ `fillMaxHeight()` 不能省。只有 `weight(1f)` 时，这一列在
            // 父级的**无界**测量下会按内容长高，于是 verticalScroll 拿到的
            // 视口和内容一样高 —— 滚动条画出来了却滚不动，后面的内容被裁掉、
            // 永远点不到（实测：天空盒一多，「玩法 / 画布工具」整块沉到屏幕外）。
            Column(
                modifier = Modifier
                    .fillMaxWidth()
                    .fillMaxHeight()
                    .weight(1f)
                    .verticalScroll(rememberScrollState()),
                content = content
            )
        } else {
            Column(modifier = Modifier.fillMaxWidth(), content = content)
        }
    }
}

/** 小节间距。所有纵向间隔都走这里，改一处就整体收紧/放松。 */
@Composable
private fun Gap() = Spacer(Modifier.height(5.dp))

/** 小节标题（抗锯齿 / 玩法）。 */
@Composable
private fun SectionLabel(text: String) {
    Spacer(Modifier.height(10.dp))
    Text(text, color = kAccent, fontSize = 11.sp, fontWeight = FontWeight.SemiBold)
    Spacer(Modifier.height(5.dp))
}

/**
 * 统一的小号按钮。
 *
 * 为什么不用 Material3 的默认 Button：它自带 minHeight = 40.dp 和较大的默认内边距，
 * 排成一列时每颗都像一块砖（真机上量到 48dp/颗）。这里显式压到 30dp、去掉默认
 * 内边距、只用 10dp 水平内边距，一行能放下两颗还不挤。
 *
 * 不用 Button 而自己画 Row，是因为 Material3 的 ButtonDefaults.MinHeight 无法单独
 * 覆盖（必须同时给 Modifier.height），而 Modifier.height 会与 contentPadding 打架，
 * 出现文字被裁的情况。自己控制颜色和点击更直接。
 */
@Composable
private fun SmallButton(
    text: String,
    onClick: () -> Unit,
    modifier: Modifier = Modifier,
    active: Boolean = false,
    // false = 置灰且**不可点**。为什么不是"点了给个 toast 说未实现"：
    // 灰按钮本身就在说"现在不能点"，再弹一次提示是噪音；
    // 真正要避免的是"看起来能点、点了没反应"。
    enabled: Boolean = true
) {
    val bg = when {
        !enabled -> Color(0x33FFFFFF)      // 半透明：比正常按钮暗一档
        active -> kButtonActive
        else -> kButtonBg
    }
    val borderColor = when {
        !enabled -> Color(0x18FFFFFF)
        active -> kAccent
        else -> Color(0x22FFFFFF)
    }
    val textColor = if (enabled) Color.White else Color(0x66FFFFFF)

    Box(
        modifier = modifier
            .height(30.dp)
            .clip(RoundedCornerShape(8.dp))
            .background(bg)
            .border(
                width = 1.dp,
                color = borderColor,
                shape = RoundedCornerShape(8.dp)
            )
            // 关键：enabled=false 时**完全不响应点击**。
            // Compose 的 clickable(enabled=false) 会吞掉手势，不会漏到下面的 SurfaceView，
            // 所以这也在"防止误触启动玩法"上是对的。
            .clickable(enabled = enabled) { onClick() }
            .padding(horizontal = 8.dp),
        contentAlignment = Alignment.Center
    ) {
        Text(
            text = text,
            color = textColor,
            fontSize = 12.sp,
            maxLines = 1,
            overflow = TextOverflow.Ellipsis
        )
    }
}
