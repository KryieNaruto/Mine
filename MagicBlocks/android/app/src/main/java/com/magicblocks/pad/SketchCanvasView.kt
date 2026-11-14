package com.magicblocks.pad

import android.annotation.SuppressLint
import android.content.Context
import android.graphics.Canvas
import android.graphics.Color
import android.graphics.Matrix
import android.graphics.Paint
import android.graphics.Path
import android.graphics.RectF
import android.util.AttributeSet
import android.util.Log
import android.view.MotionEvent
import android.view.View
import android.widget.FrameLayout
import androidx.ink.authoring.InProgressStrokeId
import androidx.ink.authoring.InProgressStrokesFinishedListener
import androidx.ink.authoring.InProgressStrokesView
import androidx.ink.brush.Brush
import androidx.ink.brush.StockBrushes
import androidx.ink.strokes.Stroke

/**
 * 2D 画布：Google Ink 的 [InProgressStrokesView] + 一层 Canvas 底图。
 *
 * 为什么要多这一层，而不是只用 [InProgressStrokesView]：
 *
 *  * Ink 的视图只负责"**正在画**的那一笔"（低延迟前缓冲）。一笔画完之后，
 *    它会通过 `onStrokesFinished` 把 [Stroke] 交出去，视图自己不再保留 —— 这是刻意的
 *    （否则历史笔迹会一直堆在低延迟层里，性能会烂）。所以"已经画好的笔迹"
 *    必须有地方画：这里用最普通的 `android.graphics.Canvas` 把它们重绘一遍。
 *
 *  * 也让"橡皮擦"变得干净：橡皮不是真的改 Ink 的历史，而是从自己的笔迹列表里
 *    按路径剔除。Ink 侧的 [Stroke] 对象是 immutable 的，改不了，也没必要改。
 *
 * 坐标系只有一套：**像素坐标**，原点 = 本 View 左上角。Ink 的 [Stroke] 存的就是
 * 落笔时的像素坐标，与导出给引擎的坐标完全一致，中间不做任何 DPI 换算 ——
 * 一旦引入换算，"画在哪、挤出就在哪"这条链就会在某个密度上悄悄错位。
 */
@SuppressLint("ViewConstructor")
@OptIn(androidx.ink.authoring.ExperimentalInkHandoffApi::class)
class SketchCanvasView @JvmOverloads constructor(
    context: Context,
    attrs: AttributeSet? = null,
) : FrameLayout(context, attrs) {

    /** 画好的一笔。inProgress 层交出来的 [Stroke] + 落笔时用的颜色。 */
    class CommittedStroke(
        val stroke: Stroke,
        val color: Int,
        val width: Float,
        /** 折算到**画布归一化坐标**（0..1）后的折线，供引擎挤出用。 */
        val points: FloatArray,
    )

    /** 工具：笔 / 橡皮。 */
    var tool: SketchTool = SketchTool.Brush
        set(value) {
            field = value
            inkView.cancelUnfinishedStrokes()
            activePointerId = -1
            // 换工具时把正在画的那一笔收掉，否则会留一条半截线。
            invalidate()
        }

    /** 笔色（ARGB）。 */
    var inkColor: Int = COLOR_INK
        set(value) {
            field = value
            rebuildBrush()
        }

    /** 笔宽（像素）。 */
    var inkWidth: Float = 8f
        set(value) {
            field = value.coerceIn(MIN_WIDTH, MAX_WIDTH)
            rebuildBrush()
        }

    /** 画布内容变化（提交一笔 / 撤销 / 清空）时回调。 */
    var onContentChanged: (() -> Unit)? = null

    /** 笔画数量变化时回调，UI 用它控制「撤销」按钮的可用态。 */
    var onStrokeCountChanged: ((Int) -> Unit)? = null

    // ------------------------------------------------------------ 子视图

    private val inkView = InProgressStrokesView(context).apply {
        // 透明底：底下的画布层负责画"纸"和已完成的笔迹。
        setBackgroundColor(Color.TRANSPARENT)
        // 纸面外的触摸必须能穿透到下层（工具面板）—— 自己不该是可点/可聚焦的。
        isClickable = false
        isFocusable = false
    }

    /** 已完成笔迹的绘制层，压在 Ink 层**下面**。 */
    private val paperView = PaperView(context)

    /** 画布纸面范围（像素）。留一圈 margin，别让笔贴着屏幕边被系统手势吃掉。 */
    private val canvasRect = RectF()

    private val inkMatrix = Matrix()

    // ------------------------------------------------------------ 笔迹数据

    private val strokes = ArrayList<CommittedStroke>()

    /** 当前正在画的那一笔的 pointerId（-1 = 没有）。 */
    private var activePointerId = -1

    /** 正在画的那一笔的颜色/宽度快照 —— 画到一半改工具不应该把这一笔染色。 */
    private var activeColor = COLOR_INK
    private var activeWidth = inkWidth

    private var brush: Brush = makeBrush(inkColor, inkWidth)

    private var strokeId: InProgressStrokeId? = null

    /**
     * 每笔落笔时的 (颜色, 宽度) 快照，按 Ink 的笔 id 索引。
     *
     * 为什么不能直接用 activeColor：交接（harvest 轮询）可能比落笔晚几十到
     * 几百毫秒，期间用户可能已经换色。用当前值会让早画的笔染上晚设的颜色，
     * 看起来像凭空多出重复笔画。见 handleInkFinished 的注释。
     */
    private val strokeStyles = HashMap<InProgressStrokeId, Pair<Int, Float>>()

    private val finishedListener = object : InProgressStrokesFinishedListener {
        override fun onStrokesFinished(finishedStrokes: Map<InProgressStrokeId, Stroke>) {
            handleInkFinished(finishedStrokes)
        }
    }

    init {
        // 先加纸面，再加 Ink 层 —— 后者必须在上面才能拿到低延迟前缓冲。
        addView(paperView, LayoutParams(LayoutParams.MATCH_PARENT, LayoutParams.MATCH_PARENT))
        addView(inkView, LayoutParams(LayoutParams.MATCH_PARENT, LayoutParams.MATCH_PARENT))
        setWillNotDraw(false)
        // 本 View 是叠在 Compose 之上的全屏层，**不能**默认吃掉所有触摸：
        // 只有纸面矩形内才归画布，矩形外交给下层的工具面板/模型列表。
        // （不设这个的话，右侧「变成3D」等按钮全被画布挡住点不到。）
        isClickable = false
        isFocusable = false
        rebuildBrush()
    }

    /** 纸面矩形（像素）：画布只在这里画、也只在这里收触摸。 */
    fun canvasBounds(): RectF = RectF(canvasRect)

    /** 左右两侧功能面板的像素宽度；负数 = 未告知，用兜底比例。 */
    private var sideInsetLeft = -1f
    private var sideInsetRight = -1f

    private fun rebuildBrush() {
        brush = makeBrush(inkColor, inkWidth)
    }

    private fun makeBrush(color: Int, widthPx: Float): Brush =
        // marker 是圆头实心笔，最接近"普通画笔"的手感；
        // epsilon 取笔宽的一小段，够平滑又不至于把拐角磨圆。
        Brush.createWithColorIntArgb(
            StockBrushes.marker(),
            color,
            widthPx,
            (widthPx * EPSILON_RATIO).coerceIn(0.5f, 4f),
        )

    // ------------------------------------------------------------ 生命周期

    override fun onAttachedToWindow() {
        super.onAttachedToWindow()
        inkView.addFinishedStrokesListener(finishedListener)
    }

    override fun onDetachedFromWindow() {
        inkView.removeFinishedStrokesListener(finishedListener)
        inkView.cancelUnfinishedStrokes()
        strokeId = null
        activePointerId = -1
        super.onDetachedFromWindow()
    }

    override fun onSizeChanged(w: Int, h: Int, oldw: Int, oldh: Int) {
        super.onSizeChanged(w, h, oldw, oldh)
        // 纸面：左右两侧要给功能面板让位，否则纸面矩形会盖住按钮上的触摸。
        //
        // 本 View 是全屏叠在 Compose 之上的，纸面矩形 = 收触摸的范围。纸面一旦
        // 盖到右侧「玩法/画布工具」面板上，那些按钮就再也点不到了（实测
        // 「变成3D」按下去毫无反应，因为事件被画布吃掉）。
        //
        // 面板宽度由 MainActivity 实测后通过 [setSideInsets] 告知；没告知时退回
        // 一个保守比例，至少不会盖住。
        val leftInset = if (sideInsetLeft >= 0f) sideInsetLeft else w * FALLBACK_PANEL_RATIO
        val rightInset = if (sideInsetRight >= 0f) sideInsetRight else w * FALLBACK_PANEL_RATIO
        val margin = w * CANVAS_MARGIN_RATIO
        canvasRect.set(
            leftInset + margin,
            margin,
            w - rightInset - margin,
            h - margin,
        )
        // 纸张是 2:1 的，与 3D 侧 featsketch CanvasParams 的 width/height 对齐，
        // 这样"画在哪、挤出就在哪"不需要任何额外裁剪。
        //
        // 【顺序】必须先 fitToAspect 再通知 paperView —— 曾经是反的：
        // 先 canvasRect.set(...) 给纸面、再 fit 修正，纸面用的仍是未修正的
        // 全区域 rect。后果是纸面画得比实际可用区域大，而墨水视图按修正后的
        // rect 收触摸/导出归一化坐标，两边对不上 —— 表现就是笔迹整体偏移、
        // 以及"画一笔冒出别的笔画"。
        fitToAspect(canvasRect, CANVAS_ASPECT)
        paperView.canvasRect.set(canvasRect)
        paperView.invalidate()
    }

    /**
     * 告诉画布左右两侧被功能面板占掉了多少像素（实测值，不是猜的比例）。
     *
     * Compose 侧量完面板宽度后调用；传负数表示"不知道，用兜底比例"。
     */
    fun setSideInsets(leftPx: Float, rightPx: Float) {
        if (sideInsetLeft == leftPx && sideInsetRight == rightPx) return
        sideInsetLeft = leftPx
        sideInsetRight = rightPx
        if (width > 0 && height > 0) onSizeChanged(width, height, width, height)
    }

    /** 把 rect 就地收成一个给定宽高比、居中、尽量大的框。 */
    private fun fitToAspect(rect: RectF, aspect: Float) {
        val cx = rect.centerX()
        val cy = rect.centerY()
        var w = rect.width()
        var h = w / aspect
        if (h > rect.height()) {
            h = rect.height()
            w = h * aspect
        }
        rect.set(cx - w * 0.5f, cy - h * 0.5f, cx + w * 0.5f, cy + h * 0.5f)
    }

    // ------------------------------------------------------------ 触摸

    /**
     * 触摸分发：画布区域内走画笔，画布外交回父容器（相机）。
     *
     * 用 [MotionEvent.transform] 把事件平移到 Ink 视图的局部坐标，这样两者
     * 共用同一套像素坐标，不必做任何手算偏移。
     */
    override fun dispatchTouchEvent(ev: MotionEvent): Boolean {
        // 允许多指时的"非画布手指"落到相机上：只拦画布内的第一根手指。
        if (ev.actionMasked == MotionEvent.ACTION_DOWN) {
            if (!canvasRect.contains(ev.x, ev.y)) return false
            return handleInkDown(ev)
        }
        if (activePointerId < 0) return false
        return handleInkEvent(ev)
    }

    private fun handleInkDown(ev: MotionEvent): Boolean {
        val pointerId = ev.getPointerId(0)
        activeWidth = if (tool == SketchTool.Eraser) eraserWidth() else inkWidth

        if (tool == SketchTool.Eraser) {
            // 橡皮走自己的路径剔除逻辑，完全不进 Ink：
            // 让 Ink 去画一条"透明的轨迹"再删除反而更容易出错。
            activePointerId = pointerId
            lastErase = floatArrayOf(ev.x, ev.y)
            eraseAt(ev.x, ev.y, from = null)
            return true
        }

        activeColor = inkColor
        activePointerId = pointerId
        // 每次落笔都换一个新 Brush：颜色/宽度可能在这笔画完之前被 UI 改掉。
        val b = makeBrush(activeColor, activeWidth)
        val started = runCatching {
            inkView.startStroke(ev, pointerId, b, inkMatrix, inkMatrix)
        }.onFailure { Log.w(TAG, "startStroke 失败: $it") }.getOrNull()
        strokeId = started
        // 落笔的这一刻把颜色/宽度钉在 id 上：交接时按 id 取回（见 handleInkFinished）。
        if (started != null) strokeStyles[started] = activeColor to activeWidth
        return true
    }

    private fun handleInkEvent(ev: MotionEvent): Boolean {
        val pointerId = activePointerId
        when (ev.actionMasked) {
            MotionEvent.ACTION_MOVE -> {
                if (tool == SketchTool.Eraser) {
                    // 一次 MOVE 可能跨了很远，按历史点插值，避免快速划走时漏擦。
                    val idx = ev.findPointerIndex(pointerId)
                    if (idx < 0) return true
                    eraseAt(ev.getX(idx), ev.getY(idx), from = lastErase)
                    lastErase = floatArrayOf(ev.getX(idx), ev.getY(idx))
                    return true
                }
                val id = strokeId ?: return true
                runCatching { inkView.addToStroke(ev, pointerId, id) }
                    .onFailure { Log.w(TAG, "addToStroke 失败: $it") }
                return true
            }

            MotionEvent.ACTION_UP, MotionEvent.ACTION_POINTER_UP -> {
                val idx = ev.actionIndex
                if (ev.getPointerId(idx) != pointerId) return true
                if (tool == SketchTool.Eraser) {
                    activePointerId = -1
                    lastErase = null
                    notifyChanged()
                    return true
                }
                val id = strokeId
                if (id != null) {
                    runCatching { inkView.finishStroke(ev, pointerId, id) }
                        .onFailure { Log.w(TAG, "finishStroke 失败: $it") }
                    // 主动要一次交接：Ink 默认有数百毫秒的 handoff 防抖，
                    // 不催的话 onStrokesFinished 会明显延后（甚至要等下一次落笔
                    // 才把上一笔交出来），表现为"画完一笔，stamp 里还是 0 笔"。
                    //
                    // requestHandoff 标了 ExperimentalInkHandoffApi（类上已 @OptIn）：
                    // 它属于"低延迟前缓冲 → HWUI 稳定层"的交接接口，alpha 期间
                    // 不保证签名稳定。包一层 runCatching 就是为此 —— 将来它挪位置时
                    // 只是这一笔不主动催交接（退化为 Ink 自己的防抖节奏），
                    // 不该让整个画布崩掉。
                    runCatching { inkView.requestHandoff() }
                        .onFailure { Log.w(TAG, "requestHandoff 失败: $it") }
                    // 监听器在这台设备上不可靠（实测 finishStroke 之后
                    // onStrokesFinished 一次都没来过），所以交完再主动捞一次。
                    inkView.postDelayed({ harvestFinishedStrokes() }, HANDOFF_POLL_MS)
                }
                // 不要在这里清 strokeId：finishedListener 会用 id 反查，
                // 清早了那一笔就丢了（表现为"笔画一闪就没了"）。
                activePointerId = -1
                strokeId = null
                return true
            }

            MotionEvent.ACTION_CANCEL -> {
                strokeId?.let { runCatching { inkView.cancelStroke(it, ev) } }
                strokeId = null
                activePointerId = -1
                lastErase = null
                invalidate()
                return true
            }
        }
        return true
    }

    /** 橡皮上一次的位置（用于插值）。 */
    private var lastErase: FloatArray? = null

    private fun eraserWidth(): Float = inkWidth * ERASER_RATIO

    /**
     * 橡皮：把与 [x],[y] 半径内相交的笔迹从列表里剔除。
     *
     * 粒度是**整笔**而不是局部擦除 —— 这与 Ink 的数据模型一致（[Stroke] 不可拆），
     * 也符合"简易画布"的定位：要精细修改就撤销重画。
     */
    private fun eraseAt(x: Float, y: Float, from: FloatArray?) {
        val r = eraserWidth() * 0.5f
        val removed = strokes.removeAll { hitStroke(it, from, x, y, r) }
        if (removed) notifyChanged()
    }

    private fun hitStroke(s: CommittedStroke, from: FloatArray?, x: Float, y: Float, r: Float): Boolean {
        val pts = s.points
        if (pts.size < 4) return false
        val px = toPixels(pts)
        if (from == null) {
            return polylineHitsDisk(px, x, y, r)
        }
        // 一段划过去的路径：按段检测，避免快速划擦漏掉中间笔迹。
        return polylineHitsSegment(px, from[0], from[1], x, y, r)
    }

    /** 折线是否存在某点距 (x,y) 小于 r。 */
    private fun polylineHitsDisk(pts: FloatArray, x: Float, y: Float, r: Float): Boolean {
        val r2 = r * r
        for (i in pts.indices step 2) {
            val dx = pts[i] - x
            val dy = pts[i + 1] - y
            if (dx * dx + dy * dy <= r2) return true
        }
        // 采样点稀疏时，两点之间可能隔着一段，补一次线段检测。
        val rr = r + 1f
        for (i in 0 until pts.size - 2 step 2) {
            if (segSegDist2(pts[i], pts[i + 1], pts[i + 2], pts[i + 3], x, y, x, y) <= rr * rr) return true
        }
        return false
    }

    /** 折线是否与线段 (ax,ay)-(bx,by) 在 r 距离内相交。 */
    private fun polylineHitsSegment(pts: FloatArray, ax: Float, ay: Float, bx: Float, by: Float, r: Float): Boolean {
        val r2 = r * r
        for (i in 0 until pts.size - 2 step 2) {
            if (segSegDist2(pts[i], pts[i + 1], pts[i + 2], pts[i + 3], ax, ay, bx, by) <= r2) return true
        }
        return false
    }

    /** 两条线段间的最短距离平方（采样点不够密时用）。 */
    private fun segSegDist2(
        p1x: Float, p1y: Float, p2x: Float, p2y: Float,
        q1x: Float, q1y: Float, q2x: Float, q2y: Float,
    ): Float {
        // 用采样化求近似：在两条线段上各取若干点，其余情况由端点距离兜底。
        var best = minOf(
            pointSegDist2(p1x, p1y, q1x, q1y, q2x, q2y),
            pointSegDist2(p2x, p2y, q1x, q1y, q2x, q2y),
            pointSegDist2(q1x, q1y, p1x, p1y, p2x, p2y),
            pointSegDist2(q2x, q2y, p1x, p1y, p2x, p2y),
        )
        // 相交时距离为 0。
        if (segmentsIntersect(p1x, p1y, p2x, p2y, q1x, q1y, q2x, q2y)) best = 0f
        return best
    }

    private fun pointSegDist2(px: Float, py: Float, ax: Float, ay: Float, bx: Float, by: Float): Float {
        val vx = bx - ax
        val vy = by - ay
        val len2 = vx * vx + vy * vy
        val t = if (len2 <= 1e-6f) 0f else (((px - ax) * vx + (py - ay) * vy) / len2).coerceIn(0f, 1f)
        val dx = ax + vx * t - px
        val dy = ay + vy * t - py
        return dx * dx + dy * dy
    }

    private fun segmentsIntersect(
        ax: Float, ay: Float, bx: Float, by: Float,
        cx: Float, cy: Float, dx: Float, dy: Float,
    ): Boolean {
        fun cross(ox: Float, oy: Float, px: Float, py: Float, qx: Float, qy: Float) =
            (px - ox) * (qy - oy) - (py - oy) * (qx - ox)

        val d1 = cross(ax, ay, bx, by, cx, cy)
        val d2 = cross(ax, ay, bx, by, dx, dy)
        val d3 = cross(cx, cy, dx, dy, ax, ay)
        val d4 = cross(cx, cy, dx, dy, bx, by)
        return ((d1 > 0f && d2 < 0f) || (d1 < 0f && d2 > 0f)) &&
            ((d3 > 0f && d4 < 0f) || (d3 < 0f && d4 > 0f))
    }

    /** 归一化坐标 → 像素坐标（供命中测试用）。 */
    private fun toPixels(pts: FloatArray): FloatArray {
        val out = FloatArray(pts.size)
        for (i in pts.indices step 2) {
            out[i] = pts[i] * canvasRect.width() + canvasRect.left
            out[i + 1] = pts[i + 1] * canvasRect.height() + canvasRect.top
        }
        return out
    }

    /**
     * 主动从 Ink 那里捞已完成的笔迹。
     *
     * 为什么不能只靠 [InProgressStrokesFinishedListener]：本站实测（真机、alpha11）
     * `startStroke`/`finishStroke` 都成功了，`onStrokesFinished` 却**一次都没有
     * 回调**过 —— Ink 的交接走"低延迟前缓冲 → HWUI 稳定层"的 Choreographer 路径，
     * 在某些设备/布局下这条路径不产生结束事件。
     *
     * 所以落笔结束后主动轮询 `getFinishedStrokes()`：它返回的是 Ink 内部已经
     * 稳定下来的笔迹集合，可靠性不依赖回调。两条路径都按 id 去重，谁先到都行。
     */
    private fun harvestFinishedStrokes() {
        // 【不要在这里调 sync()】
        //
        // 曾经为了"逼"低延迟层把笔迹交出来，这里调了
        //     inkView.sync(HANDOFF_SYNC_MS = 32ms, MILLISECONDS)
        // 它的语义是**阻塞当前线程**直到交接完成、或超时。实测每次抬手后
        // 前两轮拿不到（finished=0），于是每轮都耗满 32ms 超时 —— UI 线程
        // 白等 32~65ms，表现就是"画笔奇卡无比"。而 Ink 的交接本身走
        // Choreographer 的自然节奏，根本不需要我们催。
        //
        // 现在改成**纯轮询、零阻塞**：getFinishedStrokes() 是普通 getter，
        // 拿不到就下一拍再来（见下面的 postDelayed 重试）。交接该完成时
        // 自然就完成了，只是晚几十毫秒，不影响手感 —— 反而因为不再卡 UI
        // 线程，落笔跟手得多。
        //
        // 方法名直接调用：Ink 的这个 getter 没有生成 Kotlin 属性访问器
        // （javap 里是 getFinishedStrokes()，但 IDE/编译器不认 `finishedStrokes`）。
        @Suppress("UNNECESSARY_NOT_NULL_ASSERTION")
        val finished = inkView.getFinishedStrokes()
        if (finished.isEmpty()) {
            // 还没稳定下来：再等一轮，最多几次就放弃（用户可能只是点了下屏幕）。
            if (handoffPollsLeft > 0) {
                handoffPollsLeft--
                inkView.postDelayed({ harvestFinishedStrokes() }, HANDOFF_POLL_MS)
            }
            return
        }
        handoffPollsLeft = HANDOFF_MAX_POLLS
        handleInkFinished(finished)
    }

    /** 本次落笔后还能再轮询几轮。 */
    private var handoffPollsLeft = HANDOFF_MAX_POLLS

    /** 已收下的 Ink 笔迹 id，用于去重（同一个 id 只会被收一次）。 */
    private val consumedStrokeIds = HashSet<InProgressStrokeId>()

    /**
     * 收下 Ink 交出来的已完成笔迹。
     *
     * 【这里绝不能调 inkView.removeFinishedStrokes()】
     *
     * 踩过两次：
     *   1) 先是在回调里 post 到下一帧再 remove —— 每次 remove 让"已完成集合"变化，
     *      Ink 认为这又是一次完成事件，于是 3 万多次回调把 UI 线程打满；
     *   2) 后来改成同步 + 重入标志，仍然 StackOverflowError —— 因为
     *      InProgressStrokesView 内部有**两条**通知路径（shapesCompletedListener
     *      与 addFinishedStrokesListener），remove 会经由另一条路径在
     *      finally 复位*之后*再次进到这里，标志形同虚设。
     *
     * 正确做法是根本不动 Ink 的历史：自己按 id 去重即可。Ink 那一份已完成笔迹
     * 留在它内部（它自己会在需要时回收），我们不再读它。
     */
    private fun handleInkFinished(finished: Map<InProgressStrokeId, Stroke>) {
        if (finished.isEmpty()) return
        var added = false
        for ((id, stroke) in finished) {
            if (!consumedStrokeIds.add(id)) continue
            val pts = normalizedPolyline(stroke) ?: continue
            // 【颜色/宽度必须取那一笔自己的，不能用 activeColor】
            //
            // activeColor/activeWidth 是"**此刻**画笔的样子"。交接（harvest 轮询）
            // 可能比落笔晚几十到几百毫秒 —— 用户画完一笔立刻换颜色再画第二笔时，
            // 第一笔会在交接时读到**第二笔**的颜色，于是两笔撞色、看起来像
            // "莫名其妙冒出来一条重复的笔画"。按 id 回查落笔时记下的快照才对。
            val snap = strokeStyles[id]
            strokeStyles.remove(id)
            strokes.add(
                CommittedStroke(
                    stroke,
                    snap?.first ?: activeColor,
                    snap?.second ?: activeWidth,
                    pts,
                ),
            )
            added = true
        }
        if (added) notifyChanged()
    }

    /**
     * 把 Ink 的采样点折算成归一化折线（0..1，画布局部）。
     *
     * 直接用**采样点**而不是 Ink 生成的外轮廓网格：挤出用的是中心线 + 厚度，
     * 中心线更稳，而且采样点数量少一个量级，传给引擎更轻。
     */
    private fun normalizedPolyline(stroke: Stroke): FloatArray? {
        val inputs = stroke.inputs
        val n = inputs.size
        if (n < 2) return null
        val w = canvasRect.width()
        val h = canvasRect.height()
        if (w <= 0f || h <= 0f) return null
        val out = FloatArray(n * 2)
        for (i in 0 until n) {
            val input = inputs[i]
            out[i * 2] = (input.x - canvasRect.left) / w
            out[i * 2 + 1] = (input.y - canvasRect.top) / h
        }
        return out
    }

    private fun notifyChanged() {
        invalidate()
        paperView.invalidate()
        onStrokeCountChanged?.invoke(strokes.size)
        onContentChanged?.invoke()
    }

    // ------------------------------------------------------------ 对外

    /** 已完成的笔画数。 */
    fun strokeCount(): Int = strokes.size

    /** 撤销最后一笔。返回 false = 画布已空。 */
    fun undo(): Boolean {
        if (strokes.isEmpty()) return false
        strokes.removeAt(strokes.size - 1)
        notifyChanged()
        return true
    }

    /** 清空画布。返回 false = 本来就是空的。 */
    fun clear(): Boolean {
        if (strokes.isEmpty()) return false
        strokes.clear()
        consumedStrokeIds.clear()
        notifyChanged()
        return true
    }

    /**
     * 导出给引擎的笔画：每笔一条归一化折线 + 颜色 + 笔宽（相对画布高度的比例）。
     *
     * 返回的是扁平数组，`[count, (x0,y0,x1,y1,...,w,color/1e9)]` 这种结构不好读，
     * 所以直接给结构化的 list，由调用方决定怎么塞给 JNI。
     */
    fun exportStrokes(): List<ExportedStroke> = strokes.mapNotNull { s ->
        if (s.points.size < 4) return@mapNotNull null
        val c = s.color
        ExportedStroke(
            points = s.points.copyOf(),
            // 引擎侧的厚度是"世界单位"，画布高度映射成 1.0，所以这里按高度归一。
            widthRatio = if (canvasRect.height() > 0f) s.width / canvasRect.height() else 0f,
            // 画面上的颜色原样带过去：2D 画的是蓝笔，3D 挤出就该是蓝的。
            rgba = floatArrayOf(
                ((c shr 16) and 0xFF) / 255f,
                ((c shr 8) and 0xFF) / 255f,
                (c and 0xFF) / 255f,
                ((c ushr 24) and 0xFF) / 255f,
            ),
        )
    }

    class ExportedStroke(
        val points: FloatArray,
        val widthRatio: Float,
        val rgba: FloatArray,
    )

    // ------------------------------------------------------------ 纸面绘制

    private inner class PaperView(context: Context) : View(context) {
        val canvasRect = RectF()
        private val paperPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
            color = COLOR_PAPER
            style = Paint.Style.FILL
        }
        private val borderPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
            color = COLOR_BORDER
            style = Paint.Style.STROKE
            strokeWidth = 3f
        }
        private val strokePaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
            style = Paint.Style.STROKE
            strokeCap = Paint.Cap.ROUND
            strokeJoin = Paint.Join.ROUND
        }
        private val path = Path()

        init {
            // 纸面外是纯透明：本层铺满全屏，涂不涂只由 canvasRect 决定。
            setBackgroundColor(Color.TRANSPARENT)
            isClickable = false
            isFocusable = false
        }

        override fun onDraw(canvas: Canvas) {
            val r = canvasRect
            if (r.isEmpty) return
            canvas.drawRoundRect(r, CORNER_RADIUS, CORNER_RADIUS, paperPaint)
            canvas.drawRoundRect(r, CORNER_RADIUS, CORNER_RADIUS, borderPaint)

            // 已完成的笔迹：都用中心线描边重画。比逐个回放 Ink 的网格省事得多，
            // 而且 2D 预览只需要"看起来是那根线"，最终形态由 3D 挤出决定。
            canvas.save()
            canvas.clipRect(r)
            for (s in strokes) {
                val pts = s.points
                if (pts.size < 4) continue
                path.reset()
                for (i in pts.indices step 2) {
                    val x = pts[i] * r.width() + r.left
                    val y = pts[i + 1] * r.height() + r.top
                    if (i == 0) path.moveTo(x, y) else path.lineTo(x, y)
                }
                strokePaint.color = s.color
                strokePaint.strokeWidth = s.width.coerceAtLeast(1f)
                canvas.drawPath(path, strokePaint)
            }
            canvas.restore()
        }
    }

    /** 工具枚举。 */
    enum class SketchTool { Brush, Eraser }

    companion object {
        private const val TAG = "SketchCanvas"

        private const val COLOR_INK = 0xFF1B3A6B.toInt()
        private const val COLOR_PAPER = 0xFFF7F5F0.toInt()
        private const val COLOR_BORDER = 0xFFB9B2A4.toInt()

        private const val MIN_WIDTH = 1f
        private const val MAX_WIDTH = 96f
        private const val EPSILON_RATIO = 0.08f
        private const val ERASER_RATIO = 4f
        private const val CANVAS_MARGIN_RATIO = 0.06f
        /** 兜底：面板宽度未知时，左右各让出这么多屏宽。 */
        private const val FALLBACK_PANEL_RATIO = 0.19f
        private const val CANVAS_ASPECT = 2f
        private const val CORNER_RADIUS = 16f

        /**
         * 落笔后捞笔迹的轮询间隔 / 最多轮数。
         *
         * 间隔从 120ms 缩到 16ms（≈ 一帧）：轮询现在是**零阻塞**的普通 getter
         * （不再调 sync 白等超时），所以可以放心地密一点 —— 交接一完成就立刻
         * 接住，纸面上的笔迹最多晚一帧出现，用户看着就是"抬手即成"。
         * 最多轮 30 次 ≈ 0.5 秒还没交出来就放弃（正常是毫秒级）。
         */
        private const val HANDOFF_POLL_MS = 16L
        private const val HANDOFF_MAX_POLLS = 30
    }
}
