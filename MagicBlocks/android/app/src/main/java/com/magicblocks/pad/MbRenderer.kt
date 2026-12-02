package com.magicblocks.pad

import android.content.Context
import android.util.Log
import android.view.Surface
import java.io.File
import java.io.IOException

/**
 * 材质参数编号 —— 前 7 项与 C++ 侧 `kMaterialParamSpecs` 的前 7 行**逐个对齐**。
 *
 * 【t52-D2】这张表**不再是参数集合的真值来源**。真值在 C++ 侧的
 * `kMaterialParamSpecs`（CPU 侧人为绑定的参数表），由 [MbRenderer.nativeMaterialParamNames]
 * 与 [MbRenderer.nativeMaterialParams] 逐位返回。这里的常量只服务既有滑条：
 * 它们按编号签好了，一次全量迁移会把 UI 一起拖进来（D7 是 P2 的事）。
 *
 * **加参数时不要往这里加常量**：用 [MbRenderer.setMaterialParamByName] 按名字改，
 * 滑条由 `nativeMaterialParamNames()` 动态生成。
 */
object MaterialParam {
    const val BASE_COLOR_R = 0
    const val BASE_COLOR_G = 1
    const val BASE_COLOR_B = 2
    const val BASE_COLOR_A = 3
    const val ROUGHNESS = 4
    const val METALLIC = 5
    const val EMISSIVE = 6

    /** 旧滑条用到的最小长度（== 前 7 行的下界）。**不是**参数总数。 */
    const val COUNT = 7
}

/** 一个内置材质预设（[MbRenderer.nativeListMaterialPresets] 的一行）。 */
data class MaterialPresetInfo(
    val id: Int,
    val nameZh: String,
    val nameEn: String,
    val roughness: Float,
    val metallic: Float,
    val transparent: Boolean,
    /** 着色器配方名（面板副标题用，说明"这个材质走哪条渲染路径"）。 */
    val recipe: String,
)

/**
 * 引擎侧的 JNI 绑定。
 *
 * 这里**只**做转发：不碰 Vulkan、不看像素、不做任何回读。
 * 真正的渲染全部在 C++ 侧直接写进 Surface 的 swapchain image，
 * 再 vkQueuePresentKHR 交给系统合成 —— 根本没有 CPU 读像素这一步。
 */
object MbRenderer {
    const val TAG = "MagicBlocks"

    init {
        System.loadLibrary("magicblocks")
    }

    /** 由 C++ 侧回调，把引擎的错误打进 logcat（不让它在 native 里被静默吞掉）。 */
    @JvmStatic
    fun logNative(msg: String) {
        Log.e(TAG, "[native] $msg")
    }

    external fun nativeCreate(): Long
    external fun nativeSurfaceCreated(handle: Long, window: Long, width: Int, height: Int): Boolean
    external fun nativeSurfaceDestroyed(handle: Long)

    /** 同一块 Surface 上只重建交换链（保留 VkSurfaceKHR），MSAA/缩放/尺寸变化走这里。 */
    external fun nativeReconfigureSurface(handle: Long, width: Int, height: Int): Boolean

    /** 上一帧拆分耗时 [cpu_us, total_us]；cpu_us 不含 present 等待。 */
    external fun nativeFrameTiming(handle: Long): LongArray

    external fun nativeRenderFrame(
        handle: Long,
        qx: Float,
        qy: Float,
        qz: Float,
        qw: Float,
        scale: Float,
        panX: Float,
        panY: Float
    ): Boolean
    external fun nativeStatus(handle: Long): String
    external fun nativeDestroy(handle: Long)

    /** 设定 MSAA 采样数。必须在 [EngineSession.attachSurface] **之前**调用。 */
    external fun nativeSetMsaa(handle: Long, samples: Int)

    /** 实际生效的采样数（设备不支持时会低于请求值）。 */
    external fun nativeMsaaSamples(handle: Long): Int

    external fun nativeSetRenderScale(handle: Long, s: Float)
    external fun nativeRenderScale(handle: Long): Float
    external fun nativeRenderWidth(handle: Long): Int
    external fun nativeRenderHeight(handle: Long): Int

    /** 设备支持的采样数，逗号分隔（如 "1,4,8"）。 */
    external fun nativeSupportedMsaa(handle: Long): String

    /**
     * 扫描一个**真实目录**下的预设模型（只列 OBJ，不解析）。
     *
     * 返回格式（字段用 '\t' 分隔）：
     *   首行 "ok"            → 后面每行 name \t path \t bytes \t ok(0/1) \t message
     *   首行 "err\t<原因>"   → 目录不存在/不可读（**不是**空列表）
     */
    external fun nativeListModels(directory: String): String

    /** 切到某个预设模型。失败返回 false 且渲染器保持原状（不会被切回立方体）。 */
    external fun nativeLoadModel(handle: Long, path: String, name: String): Boolean

    /** 切回内置立方体。 */
    external fun nativeClearModel(handle: Long)

    /**
     * 切换玩法模式。
     *
     * [mode] 是**模式 id**（"none" / "sketch"），不是玩法中文名 ——
     * 中文名只存在于 `src/features/`，UI 层用 id 传值。
     *
     * 返回 false 表示这个 id 还没接（或引擎拒绝），原因已打进 logcat。
     * 调用方必须据此回滚按钮状态，**不要**假定切换成功。
     */
    external fun nativeSetPlayMode(handle: Long, mode: String): Boolean

    /** 当前玩法模式 id（默认 "none"）。 */
    external fun nativePlayMode(handle: Long): String

    /** 旋转方式：0 = 环绕（相机转），1 = 旋转模型（相机固定、模型转）。 */
    external fun nativeSetRotationMode(handle: Long, mode: Int): Boolean

    /**
     * 送一个笔事件。kind：0=Begin 1=Move 2=End 3=Cancel。
     *
     * px/py 是**相对 Surface 的屏幕像素**（左上原点），换算由 C++ 侧做。
     * 返回 true = 这一笔已提交（画布上多了一笔）。
     */
    external fun nativeSketchInput(handle: Long, px: Float, py: Float, kind: Int): Boolean

    external fun nativeSketchUndo(handle: Long): Boolean
    external fun nativeSketchClear(handle: Long): Boolean
    external fun nativeSketchStrokeCount(handle: Long): Int

    /**
     * 整批折线提交：2D 画布画完之后，一次把所有笔迹交给引擎做 3D 挤出。
     *
     * [flat] 布局：`[strokeCount, pointCount, x,y,..., widthRatio, ...]`。
     * 点数与笔数占的是 **float 槽位**（取值时强转 int），这样只需要一个数组参数。
     *
     * 返回 true = 整批都进了文档；false = **整批作废**（不会留下半份）。
     */
    external fun nativeSketchPushStrokes(handle: Long, flat: FloatArray): Boolean

    /**
     * 进出 3D 检视态。
     *
     * 进 3D 后 2D 画布会被隐藏，但 SurfaceView 仍在底下收触摸 —— 引擎侧要
     * 因此让画笔失效（见 SceneRenderer::set_sketch_inspect），否则在 3D 里
     * 拖一下转视角就会顺手多画出一笔。
     */
    external fun nativeSketchSetInspect(handle: Long, on: Boolean): Boolean

    /** Surface -> ANativeWindow*。这个指针由引擎持有，不需要也不允许 Kotlin 释放。 */
    external fun nativeWindowFromSurface(surface: Surface): Long

    // ---------------------------------------------------------------- 材质面板

    /**
     * 内置材质预设表。
     *
     * 返回格式（与 [nativeListModels] 同一套）：
     *   首行 "ok"
     *   每行：id \\t 中文名 \\t 英文名 \\t 粗糙度 \\t 金属度 \\t 透明(0/1) \\t 着色器配方
     *
     * id 的**顺序就是面板从上到下的顺序**，UI 不要重排。
     */
    external fun nativeListMaterialPresets(): String

    /** 切材质预设。[presetId] 越界 → false，当前材质**保持不变**。 */
    external fun nativeSetMaterialPreset(handle: Long, presetId: Int): Boolean

    /**
     * 改当前材质的一个参数。
     *
     * [param] 见 MaterialParam：0=R 1=G 2=B 3=A 4=粗糙度 5=金属度 6=自发光。
     * 值越界 → false 且**不钳制**（滑条要把错误显示出来，而不是静默截断）。
     *
     * 【t52-D2】这条出口只为既有滑条保留。编号到参数的映射现在查 C++ 侧的
     * `kMaterialParamSpecs`，不再由枚举决定 —— 用它访问"第 7 个之后的参数"是错的，
     * 那些参数请走 [nativeSetMaterialParamByName]。
     */
    external fun nativeSetMaterialParam(handle: Long, param: Int, value: Float): Boolean

    /**
     * 按**名字**改当前材质的一个参数（t52-D2 的主路径）。
     *
     * 名字来自 [nativeMaterialParamNames]；不认识的名字 → false（明确失败，不回退）。
     * 加参数时不需要改 Kotlin 侧任何一个常量。
     */
    external fun nativeSetMaterialParamByName(handle: Long, name: String, value: Float): Boolean

    /**
     * 当前材质的全部参数值，顺序 == [nativeMaterialParamNames]。
     * handle 无效 → null。长度由 C++ 侧的参数表决定（不是写死的 7）。
     */
    external fun nativeMaterialParams(handle: Long): FloatArray?

    /**
     * 参数名的有序清单（`base_color_r`, `roughness`, …），给 UI 动态生成滑条用。
     * 顺序与 [nativeMaterialParams] 逐位对应。
     */
    external fun nativeMaterialParamNames(handle: Long): Array<String>?

    /** 当前预设 id；-1 表示当前是自定义材质（没有对应预设）。 */
    external fun nativeMaterialPresetId(handle: Long): Int

    /** 当前材质是否透明（决定"不透明度"滑条是否可用）。 */
    external fun nativeMaterialTransparent(handle: Long): Boolean

    /** 环境亮度（IBL 总开关，0..4）。超出自动钳制。 */
    external fun nativeSetEnvIntensity(handle: Long, v: Float)
    external fun nativeEnvIntensity(handle: Long): Float

    /** 曝光（0.1..8），编码前线性乘在最终颜色上。超出自动钳制。 */
    external fun nativeSetExposure(handle: Long, v: Float)
    external fun nativeExposure(handle: Long): Float

    // ---------------------------------------------------------------- 天空盒

    /**
     * 扫描 cubeMap 目录下的候选天空盒（纯文件名，不读像素）。
     *
     * 返回格式：首行 "ok" 或 "err\\t<原因>"，之后每行一个候选名。
     * 目录不存在返回 "ok" + 空列表（"还没放资源"是合法状态）。
     */
    external fun nativeListSkyBoxes(directory: String): String

    /** 设天空盒。失败 → false 且**保留原天空盒**（不会变成"没天空"）。 */
    external fun nativeSetSkyBox(handle: Long, directory: String, baseName: String): Boolean

    /** 关掉天空盒：回到纯色背景 + 无环境光照的渲染。 */
    external fun nativeClearSkyBox(handle: Long)

    /** 当前天空盒名（空字符串 = 没有）。 */
    external fun nativeSkyBoxName(handle: Long): String
}

/**
 * 把 [Surface] 的生命周期和渲染调用包起来，给 Compose 用。
 *
 * 注意：所有方法都必须在**同一个线程**（Android View 的 UI 线程）调用，
 * 因为 Vulkan 设备/交换链是在那个线程上创建和使用的。
 */
class EngineSession {
    private var handle: Long = 0L
    // "现在挂着一块能上屏的 surface" —— 只用于 renderFrame 的前置判断。
    private var surfaceAttached = false
    // 【t52 #3】"native 侧被碰过、可能有东西要拆" —— 与上面那个是**两个事实**。
    //
    // 为什么必须分开：attach 失败时会话里可能已经躺了半条链（native 侧建链成功、
    // 建管线失败），而 surfaceAttached 是 false。以前 detachSurface() 的守卫直接看
    // surfaceAttached，于是那条半成品链永远不会被拆，它的 MS/深度图页永久漏着。
    // 现在只要 nativeSurfaceCreated 被调过（无论成败）就置 true，detach 一定会走到 native。
    private var nativeTouched = false

    /** 引擎是否已经成功建好（设备 + 管线 + 缓冲）。 */
    var ready = false
        private set

    fun create() {
        if (handle != 0L) return
        handle = MbRenderer.nativeCreate()
        ready = handle != 0L
        Log.i(MbRenderer.TAG, "引擎句柄=0x${handle.toString(16)}")
    }

    /**
     * Surface 就绪时调用：在这张 Surface 上建交换链。
     * 成功后引擎就能直接渲染到它上面 —— 全程零 CPU 回读。
     */
    fun attachSurface(surface: Surface, width: Int, height: Int): Boolean {
        if (handle == 0L) return false
        val window = MbRenderer.nativeWindowFromSurface(surface)
        if (window == 0L) {
            Log.e(MbRenderer.TAG, "拿不到 ANativeWindow（Surface 可能已失效）")
            return false
        }
        // 【t52 #3】native 侧在这一刻已经动过状态了（可能建出链、可能建到一半失败），
        // 所以"native 是否被碰过"必须**独立于**成败来记，不能只靠返回值。
        // 以前 `surfaceAttached = ok` 把两件事压成一个事实，失败时两件都成了 false：
        //   "这次没 attach 成功" + "native 侧没东西要拆" —— 后者是错的。
        nativeTouched = true
        val ok = MbRenderer.nativeSurfaceCreated(handle, window, width, height)
        surfaceAttached = ok
        Log.i(MbRenderer.TAG, "attachSurface ${width}x$height -> $ok")
        return ok
    }

    /**
     * 保留当前 Surface，只按新参数重建交换链。
     * 失败返回 false，调用方应退回完整 detach→attach 或保持现状。
     */
    fun reconfigureSurface(width: Int, height: Int): Boolean {
        if (handle == 0L || !nativeTouched) return false
        return MbRenderer.nativeReconfigureSurface(handle, width, height)
    }

    /** 上一帧拆分耗时 [cpu_us, total_us]；cpu_us 不含 present 等待。 */
    fun lastFrameTiming(): LongArray =
        if (handle == 0L) longArrayOf(0, 0) else MbRenderer.nativeFrameTiming(handle)

    fun detachSurface() {
        if (handle == 0L || !nativeTouched) return
        MbRenderer.nativeSurfaceDestroyed(handle)
        surfaceAttached = false
        nativeTouched = false
    }

    /**
     * 渲染并直接呈现一帧。
     *
     * qx/qy/qz/qw 是相机姿态的单位四元数，scale 是双指缩放倍数，
     * panX/panY 是世界空间的平移偏移（Kotlin 侧已按可视宽度换算）。
     */
    fun render(qx: Float, qy: Float, qz: Float, qw: Float, scale: Float, panX: Float, panY: Float): Boolean {
        if (handle == 0L || !surfaceAttached) return false
        return MbRenderer.nativeRenderFrame(handle, qx, qy, qz, qw, scale, panX, panY)
    }

    fun status(): String = if (handle == 0L) "no-handle" else MbRenderer.nativeStatus(handle)

    /** 切到 `path` 指向的 OBJ（`name` 只用于日志/状态显示）。失败时画面保持原状。 */
    fun loadModel(path: String, name: String): Boolean =
        handle != 0L && MbRenderer.nativeLoadModel(handle, path, name)

    /** 切回内置立方体。 */
    fun clearModel() {
        if (handle != 0L) MbRenderer.nativeClearModel(handle)
    }

    /**
     * 设定 MSAA 采样数，返回**实际生效**的值。
     *
     * 采样数是交换链的属性（决定建几张多采样图），不能在 attach 之后改，
     * 所以这里要求调用方先 detachSurface() —— 由 [EngineSurfaceView.applyMsaa]
     * 负责整个 detach → set → attach 的时序。
     */
    fun setMsaa(samples: Int) {
        if (handle == 0L) return
        MbRenderer.nativeSetMsaa(handle, samples)
    }

    fun msaaSamples(): Int = if (handle == 0L) 1 else MbRenderer.nativeMsaaSamples(handle)

    // ---- 上屏分辨率缩放 ----

    /**
     * 设定上屏分辨率缩放比（0.25~1.0）。交换链按这个比例建图，合成器放大铺满。
     *
     * 与 MSAA 同理：尺寸是交换链的属性，必须先 detachSurface() 再设置。
     * 由 [EngineSurfaceView.applyRenderScale] 负责 detach → set → attach 的时序。
     */
    fun setRenderScale(scale: Float) {
        if (handle == 0L) return
        MbRenderer.nativeSetRenderScale(handle, scale)
    }

    fun renderScale(): Float = if (handle == 0L) 1f else MbRenderer.nativeRenderScale(handle)

    /** 当前交换链的像素宽度（已按缩放比取整）。未 attach 时为 0。 */
    fun renderWidth(): Int = if (handle == 0L) 0 else MbRenderer.nativeRenderWidth(handle)

    fun renderHeight(): Int = if (handle == 0L) 0 else MbRenderer.nativeRenderHeight(handle)

    // ---- 玩法 ----

    /**
     * 切玩法。返回 false 表示没切成功（id 未接 / 引擎拒绝），调用方需回滚 UI。
     *
     * 切换是**同步**的：返回 true 时引擎内部状态已经变了，下一次 render() 就是新玩法。
     */
    fun setPlayMode(mode: String): Boolean =
        handle != 0L && MbRenderer.nativeSetPlayMode(handle, mode)

    fun playMode(): String = if (handle == 0L) "none" else MbRenderer.nativePlayMode(handle)

    /** 旋转方式：0 = 环绕（相机转），1 = 旋转模型（相机固定、模型转）。 */
    fun setRotationMode(mode: Int): Boolean =
        handle != 0L && MbRenderer.nativeSetRotationMode(handle, mode)

    /** 送一个笔事件（屏幕像素）。true = 这一笔已落地。 */
    fun sketchInput(px: Float, py: Float, kind: Int): Boolean =
        handle != 0L && MbRenderer.nativeSketchInput(handle, px, py, kind)

    fun sketchUndo(): Boolean = handle != 0L && MbRenderer.nativeSketchUndo(handle)

    fun sketchClear(): Boolean = handle != 0L && MbRenderer.nativeSketchClear(handle)

    fun sketchStrokeCount(): Int = if (handle == 0L) 0 else MbRenderer.nativeSketchStrokeCount(handle)

    /** 整批折线提交（2D 画布 → 3D 挤出）。布局见 [MbRenderer.nativeSketchPushStrokes]。 */
    fun sketchPushStrokes(flat: FloatArray): Boolean =
        handle != 0L && MbRenderer.nativeSketchPushStrokes(handle, flat)

    /** true = 已进入 3D 检视态（此时画笔失效，触摸只用于转视角）。 */
    fun sketchSetInspect(on: Boolean): Boolean =
        handle != 0L && MbRenderer.nativeSketchSetInspect(handle, on)

    /** 设备支持的采样数档位（升序，至少含 1）。 */
    fun supportedMsaa(): List<Int> =
        if (handle == 0L) listOf(1)
        else MbRenderer.nativeSupportedMsaa(handle)
            .split(',')
            .mapNotNull { it.trim().toIntOrNull() }
            .sorted()
            .ifEmpty { listOf(1) }

    // ---- 材质面板 ----

    /**
     * 内置材质预设表（解析好的）。
     *
     * 纯静态数据，不需要 handle —— 首屏还没 attach surface 时就能拿去填下拉框。
     * 失败（理论上不会）返回空表，面板会显示"无预设"而不是崩。
     */
    fun materialPresets(): List<MaterialPresetInfo> =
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
                    recipe = f[6],
                )
            }
            .toList()

    /** 切预设。false = 被引擎拒绝（越界），调用方要把选中态回滚。 */
    fun setMaterialPreset(presetId: Int): Boolean =
        handle != 0L && MbRenderer.nativeSetMaterialPreset(handle, presetId)

    /** 改一个参数（按编号，既有滑条用）。false = 值非法，**引擎侧没有写入**。 */
    fun setMaterialParam(param: Int, value: Float): Boolean =
        handle != 0L && MbRenderer.nativeSetMaterialParam(handle, param, value)

    /**
     * 按名字改一个参数（t52-D2 主路径）。
     *
     * 名字来自 [materialParamNames]；不认识 → false。**加参数不需要改这里的任何常量。**
     */
    fun setMaterialParamByName(name: String, value: Float): Boolean =
        handle != 0L && MbRenderer.nativeSetMaterialParamByName(handle, name, value)

    /** 参数名的有序清单；未就绪返回空数组。顺序与 [materialParams] 逐位对应。 */
    fun materialParamNames(): Array<String> =
        if (handle == 0L) emptyArray() else MbRenderer.nativeMaterialParamNames(handle) ?: emptyArray()

    /** 当前材质参数，顺序同 [materialParamNames]。未就绪返回全 0。 */
    fun materialParams(): FloatArray =
        if (handle == 0L) FloatArray(MaterialParam.COUNT)
        else MbRenderer.nativeMaterialParams(handle) ?: FloatArray(MaterialParam.COUNT)

    /** 当前预设 id；-1 = 自定义。 */
    fun materialPresetId(): Int = if (handle == 0L) -1 else MbRenderer.nativeMaterialPresetId(handle)

    fun materialTransparent(): Boolean =
        handle != 0L && MbRenderer.nativeMaterialTransparent(handle)

    fun setEnvIntensity(v: Float) {
        if (handle != 0L) MbRenderer.nativeSetEnvIntensity(handle, v)
    }

    fun envIntensity(): Float = if (handle == 0L) 1f else MbRenderer.nativeEnvIntensity(handle)

    fun setExposure(v: Float) {
        if (handle != 0L) MbRenderer.nativeSetExposure(handle, v)
    }

    fun exposure(): Float = if (handle == 0L) 1f else MbRenderer.nativeExposure(handle)

    // ---- 天空盒 ----

    /** 候选天空盒名列表。目录不存在 → 空表（不是错误）。 */
    fun skyBoxes(cubeMapDir: String): List<String> =
        MbRenderer.nativeListSkyBoxes(cubeMapDir)
            .lineSequence()
            .dropWhile { it.startsWith("ok") || it.startsWith("err") }
            .map { it.trim() }
            .filter { it.isNotEmpty() }
            .toList()

    /** 设天空盒。false = 失败且**原天空盒保持不变**。 */
    fun setSkyBox(cubeMapDir: String, baseName: String): Boolean =
        handle != 0L && MbRenderer.nativeSetSkyBox(handle, cubeMapDir, baseName)

    fun clearSkyBox() {
        if (handle != 0L) MbRenderer.nativeClearSkyBox(handle)
    }

    fun skyBoxName(): String = if (handle == 0L) "" else MbRenderer.nativeSkyBoxName(handle)

    fun destroy() {
        if (handle == 0L) return
        detachSurface()
        MbRenderer.nativeDestroy(handle)
        handle = 0L
        surfaceAttached = false
        nativeTouched = false
        ready = false
    }
}

/** 一个预设模型条目（由引擎目录扫描给出，UI 只负责显示 name）。 */
data class ModelItem(
    val name: String,
    val path: String,
    val bytes: Long,
    val ok: Boolean,
    val message: String
)

/** 预设模型目录的扫描结果。"空目录"和"目录读不到"是两件事，必须分开报。 */
sealed class ModelScan {
    data class Ok(val items: List<ModelItem>) : ModelScan()
    data class Failed(val reason: String) : ModelScan()
}

/**
 * 预设模型目录的**资源代理**。
 *
 * 引擎（`scan_model_dir`）只认真实文件路径，不认识 APK 里的 assets ——
 * 所以这里先把 assets 下的 OBJ 解到 cacheDir，再把那个目录交给引擎扫描。
 * 复制是按 "大小 + mtime + 数量" 跳过已是最新的文件：每次启动多花一次
 * 目录比对，换掉几十 MB 的重复拷贝。
 *
 * 注意：这里**只做文件搬运**，不解析 OBJ、不猜模型名 —— 名字由引擎扫描给出。
 */
object ModelCatalog {

    const val ASSET_DIR = "res/models"

    fun scan(context: Context): ModelScan {
        val dir = try {
            materialize(context)
        } catch (e: Exception) {
            return ModelScan.Failed("解包 assets/${ASSET_DIR} 失败: ${e.message}")
        }
        val raw = try {
            MbRenderer.nativeListModels(dir.absolutePath)
        } catch (e: Throwable) {
            // 引擎还没 init 时 nativeListModels 是纯目录扫描，不依赖句柄；真抛了就是缺陷。
            return ModelScan.Failed("nativeListModels 异常: ${e.message}")
        }

        val lines = raw.split('\n')
        if (lines.isEmpty() || lines[0] != "ok") {
            val reason = lines.firstOrNull()?.removePrefix("err\t") ?: "未知错误"
            return ModelScan.Failed("目录不可用（$reason）：$dir")
        }
        val items = lines.drop(1).filter { it.isNotEmpty() }.mapNotNull { line ->
            val f = line.split('\t')
            if (f.size < 5) return@mapNotNull null
            ModelItem(
                name = f[0],
                path = f[1],
                bytes = f[2].toLongOrNull() ?: 0L,
                ok = f[3] == "1",
                message = f[4]
            )
        }
        return ModelScan.Ok(items)
    }

    /** 把 assets/res/models 解到 cacheDir/models，返回该目录。 */
    private fun materialize(context: Context): File {
        val outDir = File(context.cacheDir, "models")
        if (!outDir.exists() && !outDir.mkdirs()) {
            throw IOException("无法创建目录 $outDir")
        }
        val assets = context.assets
        val names = assets.list(ASSET_DIR) ?: emptyArray()
        // 先清掉上次解出来、现在资产里已经没有的文件，否则列表会显示"幽灵模型"。
        val wanted = names.filter { it.endsWith(".obj", ignoreCase = true) }.toSet()
        outDir.listFiles()?.forEach { f ->
            if (f.isFile && f.name !in wanted && f.name != STAMP_FILE) f.delete()
        }

        // 判断"缓存里的那份是不是 APK 里这一份"：只比**内容长度**。
        //
        // 为什么不用时间戳：AssetFileDescriptor 没有 lastModified，只有 length；
        // 而"同一路径长度相同但内容不同"在模型资源上只可能是有人改了模型——
        // 那种情况靠下面的 cacheStamp 兜住：App 版本号一变就整目录重解包。
        val cacheStamp = File(outDir, STAMP_FILE)
        val currentStamp = context.packageManager
            .getPackageInfo(context.packageName, 0).lastUpdateTime.toString()
        val stampFresh = cacheStamp.isFile && cacheStamp.readText() == currentStamp
        if (!stampFresh) {
            outDir.listFiles()?.forEach { it.deleteRecursively() }
            outDir.mkdirs()
            Log.i(MbRenderer.TAG, "模型缓存失效（App 更新），重新解包")
        }

        for (name in wanted) {
            val dst = File(outDir, name)
            val assetPath = "$ASSET_DIR/$name"
            val srcLen: Long = try {
                assets.openFd(assetPath).use { it.length }
            } catch (e: IOException) {
                // 压缩存储的资产没有 fd → 拿不到条目长度，只能靠 cacheStamp 判断。
                -1L
            }
            val fresh = stampFresh && dst.isFile && (srcLen < 0L || dst.length() == srcLen)
            if (fresh) continue
            assets.open(assetPath).use { input ->
                dst.outputStream().use { output -> input.copyTo(output) }
            }
            Log.i(MbRenderer.TAG, "解包模型 $name（${dst.length()} 字节）")
        }
        cacheStamp.writeText(currentStamp)
        return outDir
    }

    private const val STAMP_FILE = ".stamp"
}

/**
 * 天空盒资源：把 `assets/res/cubeMap/` 解到缓存目录，再让引擎扫描。
 *
 * 为什么天空盒必须解到文件系统：引擎的 `SceneRenderer::set_sky_box` 要
 * 读六张 PNG 做 IBL 积分（它是 `std::filesystem` + PNG 解码路径），
 * APK 里的 assets 不在文件系统上，只能先落地。
 *
 * 目录结构是**平铺**的：cubeMap 下直接放
 * `<base>_right/_left/_top/_bottom/_front/_back.png`。
 * 引擎的 `list_sky_boxes` 也正是扫"平铺文件 + 按后缀反推 base"，
 * 所以这里必须保持同样的布局 —— 解成子目录会让引擎一个都认不出来。
 */
object SkyBoxCatalog {

    const val ASSET_DIR = "res/cubeMap"

    /** 等距柱状 HDR 全景的资产目录（解到与六面 PNG 同一个 outDir）。 */
    const val HDR_ASSET_DIR = "res/hdr"

    /** 六张面的后缀 —— 必须与引擎 `sky.h` 的 `cube_face_suffix()` 一致。 */
    private val FACE_SUFFIXES = listOf("right", "left", "top", "bottom", "front", "back")

    /**
     * 解包并返回 cubeMap 根目录。失败抛 [IOException]（调用方决定怎么报）。
     *
     * 缓存策略与 [ModelCatalog] 一致：App 更新（lastUpdateTime 变）就整目录重解，
     * 否则只补缺失的文件 —— 天空盒一张图 1~4MB，每次启动全解会拖慢首屏。
     */
    fun materialize(context: Context): File {
        val outDir = File(context.cacheDir, "cubeMap")
        if (!outDir.exists() && !outDir.mkdirs()) {
            throw IOException("无法创建目录 $outDir")
        }

        val cacheStamp = File(outDir, STAMP_FILE)
        val currentStamp = context.packageManager
            .getPackageInfo(context.packageName, 0).lastUpdateTime.toString()
        val stampFresh = cacheStamp.isFile && cacheStamp.readText() == currentStamp
        if (!stampFresh) {
            outDir.listFiles()?.forEach { it.deleteRecursively() }
            outDir.mkdirs()
            Log.i(MbRenderer.TAG, "天空盒缓存失效（App 更新），重新解包")
        }

        val assets = context.assets
        val files = assets.list(ASSET_DIR) ?: emptyArray()
        for (name in files) {
            if (!name.endsWith(".png", ignoreCase = true)) continue
            val dst = File(outDir, name)
            // 长度非 0 即认为已解好：PNG 不可能空，而全量哈希校正每启动一次要读几十 MB。
            if (stampFresh && dst.isFile && dst.length() > 0L) continue
            assets.open("$ASSET_DIR/$name").use { input ->
                dst.outputStream().use { output -> input.copyTo(output) }
            }
            Log.i(MbRenderer.TAG, "解包天空盒 $name（${dst.length()} 字节）")
        }

        // 引擎按 `<dir>/<base>.hdr` 找 HDR、按 `<dir>/<base>_right.png` 找六面 PNG，
        // 所以两类文件必须平铺在**同一个** outDir（cacheDir/cubeMap）。HDR 用同一套
        // stamp / "长度非 0 即已解好" 逻辑。
        val hdrFiles = assets.list(HDR_ASSET_DIR) ?: emptyArray()
        for (name in hdrFiles) {
            if (!name.endsWith(".hdr", ignoreCase = true)) continue
            val dst = File(outDir, name)
            if (stampFresh && dst.isFile && dst.length() > 0L) continue
            assets.open("$HDR_ASSET_DIR/$name").use { input ->
                dst.outputStream().use { output -> input.copyTo(output) }
            }
            Log.i(MbRenderer.TAG, "解包天空盒 HDR $name（${dst.length()} 字节）")
        }
        cacheStamp.writeText(currentStamp)
        return outDir
    }

    /** 校验某个场景是否六面齐全（缺面在引擎侧会明确报错，这里先筛掉）。 */
    fun isComplete(cubeMapDir: File, scene: String): Boolean = FACE_SUFFIXES.all { s ->
        File(cubeMapDir, "${scene}_$s.png").isFile
    }

    private const val STAMP_FILE = ".stamp"
}

