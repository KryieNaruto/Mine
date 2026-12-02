// MagicBlocks —— JNI 桥：把 SceneRenderer 暴露给 Kotlin。
//
// 设计原则：Kotlin 侧不做任何 Vulkan 相关的事，只调用这几个函数。
// 所有错误都以字符串返回/回调给 Kotlin 打 logcat —— 不静默吞掉。
#include <jni.h>

#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

#if defined(MB_ANDROID_USE_NDK)
#include <android/native_window.h>
#include <android/native_window_jni.h>
#endif

#include "magicblocks/primitives/material_presets.h"
#include "magicblocks/primitives/model_catalog.h"
#include "scene_renderer.h"

namespace {

using magicblocks::android::SceneRenderer;

inline jlong pack(SceneRenderer* p) { return reinterpret_cast<jlong>(p); }
inline SceneRenderer* unpack(jlong h) { return reinterpret_cast<SceneRenderer*>(h); }

// 浮点 → 文本。用 snprintf 而不是 std::to_string：后者在 C locale 下没问题，
// 但有些 NDK 库里 to_string(float) 会按系统 locale 输出逗号小数点，
// 而 Kotlin 侧用 toFloatOrNull() 解析时只认 '.'。
std::string format_float(float v) {
  char buf[32];
  std::snprintf(buf, sizeof(buf), "%.4f", static_cast<double>(v));
  return std::string(buf);
}

// ShaderKey 只存 32 位 names 哈希（不存字符串），面板要显示"这个材质走哪条
// 渲染配方"就得把哈希翻回名字。名字表很小（五个），直接线性比对最省事，
// 也避免了新增全局字符串表。查不到就回 "0x<hex>"，绝不假装知道。
std::string shader_recipe_name(std::uint32_t hash) {
  namespace sn = magicblocks::primitives::shader_names;
  static const char* const kNames[] = {sn::kStandardPbr, sn::kStandardUnlit, sn::kStrokeRibbon,
                                       sn::kLine2d, sn::kPickId};
  for (const char* n : kNames) {
    if (magicblocks::primitives::shader_name_hash(n) == hash) return std::string(n);
  }
  char buf[16];
  std::snprintf(buf, sizeof(buf), "0x%08x", hash);
  return std::string(buf);
}

// 把 C++ 侧的错误送到 Kotlin 的 MbRenderer.logNative(String)。
// 找不到类/方法时不抛异常（JNI 里抛异常会让后续调用全部失效）。
void log_native(JNIEnv* env, const std::string& msg) {
  if (!env) return;
  jclass cls = env->FindClass("com/magicblocks/pad/MbRenderer");
  if (!cls) {
    env->ExceptionClear();
    return;
  }
  jmethodID mid = env->GetStaticMethodID(cls, "logNative", "(Ljava/lang/String;)V");
  if (!mid) {
    env->ExceptionClear();
    env->DeleteLocalRef(cls);
    return;
  }
  jstring js = env->NewStringUTF(msg.c_str());
  env->CallStaticVoidMethod(cls, mid, js);
  if (env->ExceptionCheck()) env->ExceptionClear();
  env->DeleteLocalRef(js);
  env->DeleteLocalRef(cls);
}

}  // namespace

extern "C" {

JNIEXPORT jlong JNICALL
Java_com_magicblocks_pad_MbRenderer_nativeCreate(JNIEnv* env, jclass) {
  auto* r = new SceneRenderer();
  std::string err;
  if (!r->init(&err)) {
    // 不返回 0：让 Kotlin 的 status() 能读到失败原因。
    log_native(env, "init 失败: " + err);
  }
  return pack(r);
}

JNIEXPORT jboolean JNICALL
Java_com_magicblocks_pad_MbRenderer_nativeSurfaceCreated(JNIEnv* env, jclass, jlong handle,
                                                         jlong window, jint width, jint height) {
  auto* r = unpack(handle);
  if (!r) return JNI_FALSE;
  std::string err;
  void* win = reinterpret_cast<void*>(static_cast<std::intptr_t>(window));
  if (!r->attach_surface(win, static_cast<int>(width), static_cast<int>(height), &err)) {
    log_native(env, "attach_surface 失败: " + err);
    // 【t52 #3】失败必须在这里把 native 侧清干净，不能只记日志就返回 JNI_FALSE。
    //
    // 为什么非补不可：Kotlin 侧拿到 false 之后 surfaceAttached 保持 false，
    // 而 MbRenderer.detachSurface() 的守卫是
    //     if (handle == 0L || !surfaceAttached) return
    // —— 它**因此永远不会**调到 nativeSurfaceDestroyed。
    // 于是 native 侧任何残留（交换链、窗口引用、按链形状建的管线）都没有人再拆，
    // 一直留到进程退出。这条路径就是"建链失败 → 页永不归还"的那条缺口。
    // detach_surface() 自身幂等（链/窗口都可能为空），重复调用无害；
    // 它是唯一会走到 release_window() → release_image_page 的收尾点。
    r->detach_surface();
    return JNI_FALSE;
  }
  return JNI_TRUE;
}

JNIEXPORT void JNICALL
Java_com_magicblocks_pad_MbRenderer_nativeSurfaceDestroyed(JNIEnv*, jclass, jlong handle) {
  if (auto* r = unpack(handle)) r->detach_surface();
}

JNIEXPORT jboolean JNICALL
Java_com_magicblocks_pad_MbRenderer_nativeReconfigureSurface(JNIEnv* env, jclass, jlong handle,
                                                             jint width, jint height) {
  auto* r = unpack(handle);
  if (!r) return JNI_FALSE;
  std::string err;
  if (!r->reconfigure_surface(static_cast<int>(width), static_cast<int>(height), &err)) {
    log_native(env, "reconfigure_surface 失败: " + err);
    return JNI_FALSE;
  }
  return JNI_TRUE;
}

JNIEXPORT jlongArray JNICALL
Java_com_magicblocks_pad_MbRenderer_nativeFrameTiming(JNIEnv* env, jclass, jlong handle) {
  // 3 个量：0=acquire 等待（上屏侧背压）、1=录制+提交、2=整帧。
  jlong out[3] = {0, 0, 0};
  if (auto* r = unpack(handle)) {
    out[0] = static_cast<jlong>(r->last_frame_acquire_us());
    out[1] = static_cast<jlong>(r->last_frame_cpu_us());
    out[2] = static_cast<jlong>(r->last_frame_total_us());
  }
  jlongArray arr = env->NewLongArray(3);
  if (arr != nullptr) env->SetLongArrayRegion(arr, 0, 3, out);
  return arr;
}

JNIEXPORT jboolean JNICALL
Java_com_magicblocks_pad_MbRenderer_nativeRenderFrame(JNIEnv* env, jclass, jlong handle, jfloat qx,
                                                      jfloat qy, jfloat qz, jfloat qw, jfloat scale,
                                                      jfloat pan_x, jfloat pan_y) {
  auto* r = unpack(handle);
  if (!r) return JNI_FALSE;
  std::string err;
  if (!r->render_frame(qx, qy, qz, qw, scale, pan_x, pan_y, &err)) {
    log_native(env, "render_frame 失败: " + err);
    return JNI_FALSE;
  }
  return JNI_TRUE;
}

JNIEXPORT jstring JNICALL
Java_com_magicblocks_pad_MbRenderer_nativeStatus(JNIEnv* env, jclass, jlong handle) {
  auto* r = unpack(handle);
  const std::string s = r ? r->status_text() : std::string("handle=null");
  return env->NewStringUTF(s.c_str());
}

JNIEXPORT void JNICALL
Java_com_magicblocks_pad_MbRenderer_nativeDestroy(JNIEnv*, jclass, jlong handle) {
  delete unpack(handle);
}

// ---- MSAA 开关 ----
//
// 采样数必须在 attach_surface **之前**设定（交换链要按它决定建几张 MS 图），
// 所以这是一个"先设值、再 attach"的接口，不是 attach 之后能偷偷改的开关。
// Kotlin 侧切换 MSAA 的做法就是 detach → set → attach，与这里配套。

JNIEXPORT void JNICALL
Java_com_magicblocks_pad_MbRenderer_nativeSetMsaa(JNIEnv*, jclass, jlong handle, jint samples) {
  auto* r = unpack(handle);
  if (r != nullptr) r->set_msaa_samples(samples > 0 ? static_cast<std::uint32_t>(samples) : 1u);
}

// 实际生效的采样数：设备不支持时会低于请求值，UI 要显示这个值而不是请求值。
JNIEXPORT jint JNICALL
Java_com_magicblocks_pad_MbRenderer_nativeMsaaSamples(JNIEnv*, jclass, jlong handle) {
  auto* r = unpack(handle);
  return r ? static_cast<jint>(r->effective_msaa_samples()) : 1;
}

// 设备支持的采样数，逗号分隔（如 "1,4,8"）。
// 用字符串而不是 jintArray：省掉一次数组构造 + 逐元素读，Kotlin 侧 split 一下即可。
JNIEXPORT jstring JNICALL
Java_com_magicblocks_pad_MbRenderer_nativeSupportedMsaa(JNIEnv* env, jclass, jlong handle) {
  auto* r = unpack(handle);
  std::string s;
  if (r != nullptr) {
    const auto lv = r->supported_msaa_levels();
    for (std::size_t i = 0; i < lv.size(); ++i) {
      if (i) s += ',';
      s += std::to_string(lv[i]);
    }
  }
  if (s.empty()) s = "1";
  return env->NewStringUTF(s.c_str());
}

// ---- 上屏分辨率缩放 ----
//
// 与 MSAA 一样是"先设值、再 attach"的接口：交换链按 scale 倍的尺寸建。
// Kotlin 侧改滑杆的做法同样是 detach → set → attach。
JNIEXPORT void JNICALL
Java_com_magicblocks_pad_MbRenderer_nativeSetRenderScale(JNIEnv*, jclass, jlong handle, jfloat s) {
  auto* r = unpack(handle);
  if (r != nullptr) r->set_render_scale(static_cast<float>(s));
}

JNIEXPORT jfloat JNICALL
Java_com_magicblocks_pad_MbRenderer_nativeRenderScale(JNIEnv*, jclass, jlong handle) {
  auto* r = unpack(handle);
  return r ? static_cast<jfloat>(r->render_scale()) : 1.0f;
}

// 缩放后交换链的像素宽度（UI 显示 "1944x1296" 用）。
JNIEXPORT jint JNICALL
Java_com_magicblocks_pad_MbRenderer_nativeRenderWidth(JNIEnv*, jclass, jlong handle) {
  auto* r = unpack(handle);
  return r ? static_cast<jint>(r->render_width()) : 0;
}

JNIEXPORT jint JNICALL
Java_com_magicblocks_pad_MbRenderer_nativeRenderHeight(JNIEnv*, jclass, jlong handle) {
  auto* r = unpack(handle);
  return r ? static_cast<jint>(r->render_height()) : 0;
}

// ---- 预设模型列表 ----
//
// 列表数据来自 `primitives::scan_model_dir`（只列目录、读文件大小，不解析 OBJ），
// 由**资源代理**（Kotlin 的 ModelCatalog）把 APK assets 解到缓存目录后把路径传进来。
//
// 返回格式：每行一个条目，字段用 '\t' 分隔，顺序固定
//     name \t path \t bytes \t ok(0/1) \t message
// 首行为 "ok" 或 "err\t<原因>"：目录不存在/不可读时**必须**能与"空目录"区分开。

JNIEXPORT jstring JNICALL
Java_com_magicblocks_pad_MbRenderer_nativeListModels(JNIEnv* env, jclass, jstring directory) {
  if (!directory) return env->NewStringUTF("err\t目录为 null");
  const char* raw = env->GetStringUTFChars(directory, nullptr);
  if (!raw) return env->NewStringUTF("err\t读取路径失败");
  const std::string dir(raw);
  env->ReleaseStringUTFChars(directory, raw);

  const auto scanned = magicblocks::primitives::scan_model_dir(dir);
  std::string out;
  if (!scanned.ok()) {
    out = "err\t" + scanned.message();
  } else {
    out = "ok\n";
    for (const auto& m : scanned.value()) {
      out += m.name;
      out += '\t';
      out += m.path;
      out += '\t';
      out += std::to_string(m.bytes);
      out += '\t';
      out += m.ok ? '1' : '0';
      out += '\t';
      out += m.message;
      out += '\n';
    }
  }
  return env->NewStringUTF(out.c_str());
}

// 切到某个预设模型。成功返回 true；失败返回 false（原因写进 status_text）。
// 失败时渲染器**保持原状** —— 这条契约由 SceneRenderer::load_model 保证。
JNIEXPORT jboolean JNICALL
Java_com_magicblocks_pad_MbRenderer_nativeLoadModel(JNIEnv* env, jclass, jlong handle,
                                                    jstring path, jstring name) {
  auto* r = unpack(handle);
  if (!r) return JNI_FALSE;
  if (!path) return JNI_FALSE;

  const char* raw_path = env->GetStringUTFChars(path, nullptr);
  if (!raw_path) return JNI_FALSE;
  const std::string p(raw_path);
  env->ReleaseStringUTFChars(path, raw_path);

  std::string n;
  if (name) {
    const char* raw_name = env->GetStringUTFChars(name, nullptr);
    if (raw_name) {
      n = raw_name;
      env->ReleaseStringUTFChars(name, raw_name);
    }
  }

  std::string err;
  if (!r->load_model(p, n, &err)) {
    log_native(env, err);
    return JNI_FALSE;
  }
  return JNI_TRUE;
}

// 切回内置立方体。
JNIEXPORT void JNICALL
Java_com_magicblocks_pad_MbRenderer_nativeClearModel(JNIEnv*, jclass, jlong handle) {
  if (auto* r = unpack(handle)) r->clear_model();
}

// ---- 玩法（play mode）----
//
// ⚠️ 这一层**只知道"模式 id"**，不知道任何玩法名词（层纯净性约束 G7）。
// id 由 UI 传进来、原样转给 SceneRenderer；不认识的 id 会被拒绝并写进 last_error，
// **不会**静默切换 —— UI 必须拿到 false 才好把按钮状态回滚。

JNIEXPORT jboolean JNICALL
Java_com_magicblocks_pad_MbRenderer_nativeSetPlayMode(JNIEnv* env, jclass, jlong handle,
                                                      jstring mode) {
  auto* r = unpack(handle);
  if (!r) return JNI_FALSE;
  std::string m = "none";
  if (mode) {
    const char* raw = env->GetStringUTFChars(mode, nullptr);
    if (raw) {
      m = raw;
      env->ReleaseStringUTFChars(mode, raw);
    }
  }
  std::string err;
  if (!r->set_play_mode(m, &err)) {
    log_native(env, err);
    return JNI_FALSE;
  }
  return JNI_TRUE;
}

// 旋转方式：0 = 环绕（相机转），1 = 旋转模型（相机固定、模型转）。
// 与 nativeSetPlayMode 同口径：只转交整数，不做任何模式名解释。
JNIEXPORT jboolean JNICALL
Java_com_magicblocks_pad_MbRenderer_nativeSetRotationMode(JNIEnv*, jclass, jlong handle,
                                                          jint mode) {
  auto* r = unpack(handle);
  if (!r) return JNI_FALSE;
  r->set_rotation_mode(static_cast<int>(mode));
  return JNI_TRUE;
}

// 当前模式 id（"none" / "sketch" / ...）。
JNIEXPORT jstring JNICALL
Java_com_magicblocks_pad_MbRenderer_nativePlayMode(JNIEnv* env, jclass, jlong handle) {
  auto* r = unpack(handle);
  const std::string s = r ? r->play_mode() : std::string("none");
  return env->NewStringUTF(s.c_str());
}

// 笔输入。kind：0=Begin 1=Move 2=End 3=Cancel（与 primitives::StrokeEventKind 同值）。
// px/py 是**屏幕像素**（相对 Surface，左上原点），不是归一化坐标 —— 换算在 C++ 侧做，
// 因为画布平面/相机都在那边，Kotlin 不该知道。
//
// 返回 true = 这一笔已提交（画布上多了一笔），false = 还在画 / 被丢弃（太短、越界）。
JNIEXPORT jboolean JNICALL
Java_com_magicblocks_pad_MbRenderer_nativeSketchInput(JNIEnv* env, jclass, jlong handle,
                                                      jfloat px, jfloat py, jint kind) {
  auto* r = unpack(handle);
  if (!r) return JNI_FALSE;
  std::string err;
  if (!r->sketch_input(px, py, kind, &err)) {
    if (!err.empty()) log_native(env, err);
    return JNI_FALSE;
  }
  return JNI_TRUE;
}

JNIEXPORT jboolean JNICALL
Java_com_magicblocks_pad_MbRenderer_nativeSketchUndo(JNIEnv* env, jclass, jlong handle) {
  auto* r = unpack(handle);
  if (!r) return JNI_FALSE;
  std::string err;
  if (!r->sketch_undo(&err)) {
    log_native(env, err);
    return JNI_FALSE;
  }
  return JNI_TRUE;
}

JNIEXPORT jboolean JNICALL
Java_com_magicblocks_pad_MbRenderer_nativeSketchClear(JNIEnv* env, jclass, jlong handle) {
  auto* r = unpack(handle);
  if (!r) return JNI_FALSE;
  std::string err;
  if (!r->sketch_clear(&err)) {
    log_native(env, err);
    return JNI_FALSE;
  }
  return JNI_TRUE;
}

JNIEXPORT jint JNICALL
Java_com_magicblocks_pad_MbRenderer_nativeSketchStrokeCount(JNIEnv*, jclass, jlong handle) {
  auto* r = unpack(handle);
  return r ? static_cast<jint>(r->sketch_stroke_count()) : 0;
}

// 整批折线提交（2D 画布 → 3D 挤出）。
//
// 为什么一次传 N 笔而不是每笔一次 JNI：三笔就要 3 次跨语言调用 + 3 次加锁，
// 而且每笔都要走一遍 begin/end 的状态机。这里一次进门、一次出门，
// C++ 侧也只置一次"网格脏"，渲染线程下一帧只重建一遍。
//
// `flat` 的布局（由 Kotlin 侧拼好）：
//   [strokeCount,
//    pointCount_0, then 2*pointCount_0 floats, widthRatio_0, r,g,b,a,
//    pointCount_1, then 2*pointCount_1 floats, widthRatio_1, r,g,b,a, ...]
// 点数/笔数都是 int 槽位（用 float 数组传，取值时强转）—— 避免再开第二个
// 数组参数，JNI 里每多一个数组就多一次 Get*ArrayElements 拷贝。
//
// 返回 true = 整批都进了文档；false = 中途失败，**整批作废**（见 C++ 侧注释）。
JNIEXPORT jboolean JNICALL
Java_com_magicblocks_pad_MbRenderer_nativeSketchPushStrokes(JNIEnv* env, jclass, jlong handle,
                                                            jfloatArray flat) {
  auto* r = unpack(handle);
  if (!r || flat == nullptr) return JNI_FALSE;

  const jsize n = env->GetArrayLength(flat);
  if (n < 1) return JNI_FALSE;
  std::vector<float> buf(static_cast<std::size_t>(n));
  env->GetFloatArrayRegion(flat, 0, n, buf.data());

  std::size_t pos = 0;
  const int strokes = static_cast<int>(buf[pos++]);
  if (strokes <= 0) return JNI_FALSE;

  std::string err;
  if (!r->begin_push_strokes(&err)) {
    log_native(env, err);
    return JNI_FALSE;
  }
  for (int s = 0; s < strokes; ++s) {
    if (pos >= buf.size()) {
      log_native(env, "nativeSketchPushStrokes: 数组提前结束（读数越界）");
      r->end_push_strokes(&err);
      return JNI_FALSE;
    }
    const auto pts = static_cast<std::size_t>(buf[pos++]);
    if (pos + pts * 2 + 5 > buf.size()) {
      log_native(env, "nativeSketchPushStrokes: 点数超出数组长度");
      r->end_push_strokes(&err);
      return JNI_FALSE;
    }
    const float* xy = buf.data() + pos;
    pos += pts * 2;
    const float w = buf[pos++];
    const float* rgba = buf.data() + pos;
    pos += 4;
    if (!r->push_stroke(xy, pts, w, rgba, &err)) {
      log_native(env, err);
      r->end_push_strokes(&err);  // 关掉这一批，不留半份状态
      return JNI_FALSE;
    }
  }
  if (!r->end_push_strokes(&err)) {
    log_native(env, err);
    return JNI_FALSE;
  }
  return JNI_TRUE;
}

// 进出 3D 检视态。
//
// 进 3D 后 2D 画布视图被隐藏，但 SurfaceView 仍在底下继续收触摸事件 ——
// 只靠 Kotlin 侧藏控件挡不住，引擎必须在喂进文档之前落闸，否则在 3D 里
// 拖一下转视角就会顺手多画一笔。这里不需要错误回传：状态设置是纯赋值，
// 返回值只用来告诉 Kotlin "引擎还在"。
JNIEXPORT jboolean JNICALL
Java_com_magicblocks_pad_MbRenderer_nativeSketchSetInspect(JNIEnv*, jclass, jlong handle,
                                                            jboolean on) {
  auto* r = unpack(handle);
  if (!r) return JNI_FALSE;
  r->set_sketch_inspect(on == JNI_TRUE);
  return JNI_TRUE;
}

// ---- 材质面板 ----
//
// 这一层**只做类型搬运**：Kotlin 传 id / 参数编号 / 浮点值，转交给
// SceneRenderer，再把结果写成 String 回传。所有校验都在引擎里做
// （越界报错、不钳制），这样"UI 拖到 1.5 应该看到报错"这条语义只有一份实现。

// 预设列表。格式（与 nativeListModels 同一套"制表符分隔 + 首行状态"）：
//     ok
//     id \t 中文名 \t 英文名 \t 粗糙度 \t 金属度 \t 透明(0/1) \t 说明
// UI 用它一次性把下拉框和滑条初值填好，避免每一项都过一次 JNI。
JNIEXPORT jstring JNICALL
Java_com_magicblocks_pad_MbRenderer_nativeListMaterialPresets(JNIEnv* env, jclass) {
  std::string out = "ok\n";
  const magicblocks::device::u32 n = magicblocks::primitives::material_preset_count();
  for (magicblocks::device::u32 i = 0; i < n; ++i) {
    const auto* p = magicblocks::primitives::material_preset_at(i);
    if (p == nullptr) continue;
    out += std::to_string(p->id);
    out += '\t';
    out += p->name;
    out += '\t';
    out += p->name_en;
    out += '\t';
    out += format_float(p->desc.params.roughness);
    out += '\t';
    out += format_float(p->desc.params.metallic);
    out += '\t';
    out += p->desc.transparent ? '1' : '0';
    out += '\t';
    out += shader_recipe_name(p->desc.shader.name_hash);
    out += '\n';
  }
  return env->NewStringUTF(out.c_str());
}

// 切预设。id 越界 → false，渲染器保持原材质（由 SceneRenderer 保证）。
JNIEXPORT jboolean JNICALL
Java_com_magicblocks_pad_MbRenderer_nativeSetMaterialPreset(JNIEnv* env, jclass, jlong handle,
                                                            jint preset_id) {
  auto* r = unpack(handle);
  if (!r) return JNI_FALSE;
  if (preset_id < 0) {
    log_native(env, "nativeSetMaterialPreset: 预设 id 不能为负");
    return JNI_FALSE;
  }
  std::string err;
  if (!r->set_material_preset(static_cast<std::uint32_t>(preset_id), &err)) {
    log_native(env, err);
    return JNI_FALSE;
  }
  return JNI_TRUE;
}

// 改单个参数。param 见 MaterialParamId（0=R,1=G,2=B,3=A,4=粗糙度,5=金属度,6=自发光）。
// 越界 → false 且**不钳制**（UI 要能看到"这个值不合法"，而不是拖到头静默截断）。
//
// 【t52-D2】下面两条 native 出口保留整型编号，是因为 Kotlin 侧 `MaterialParam`
// 对象与 JNI 签名已经按编号签好了（UI 全量迁移是 D7/P2 的事）。但**编号到参数的
// 映射不再由枚举决定**，而是查 `kMaterialParamSpecs` 这张表 —— 也就是说，
// 加参数时即使不动枚举，`nativeMaterialParams` 返回的数组也会自动变长。
JNIEXPORT jboolean JNICALL
Java_com_magicblocks_pad_MbRenderer_nativeSetMaterialParam(JNIEnv* env, jclass, jlong handle,
                                                           jint param, jfloat value) {
  auto* r = unpack(handle);
  if (!r) return JNI_FALSE;
  if (param < 0 ||
      static_cast<std::uint32_t>(param) >= magicblocks::primitives::kMaterialParamSpecCount) {
    log_native(env, "nativeSetMaterialParam: 参数编号越界");
    return JNI_FALSE;
  }
  std::string err;
  if (!r->set_material_param(static_cast<magicblocks::primitives::MaterialParamId>(param), value,
                             &err)) {
    log_native(env, err);
    return JNI_FALSE;
  }
  return JNI_TRUE;
}

// 【t52-D2 主路径】按**名字**改一个参数，不再经过整型编号。
//
// 这条出口是"参数集合由反射 + CPU 绑定决定"在 JNI 层的样子：名字不认识就是明确失败，
// 没有编号、没有枚举、也没有"第 7 个之后的都不支持"这种隐含上限。
// Kotlin 侧的新代码应该走这条（`setMaterialParamByName`），旧滑条维持编号口径。
JNIEXPORT jboolean JNICALL
Java_com_magicblocks_pad_MbRenderer_nativeSetMaterialParamByName(JNIEnv* env, jclass, jlong handle,
                                                                 jstring name, jfloat value) {
  auto* r = unpack(handle);
  if (!r) return JNI_FALSE;
  if (name == nullptr) {
    log_native(env, "nativeSetMaterialParamByName: 名字为空");
    return JNI_FALSE;
  }
  const char* raw = env->GetStringUTFChars(name, nullptr);
  if (raw == nullptr) return JNI_FALSE;   // OOM：JVM 已经抛了 OutOfMemoryError
  std::string err;
  const bool ok = r->set_material_param_by_name(raw, value, &err);
  env->ReleaseStringUTFChars(name, raw);
  if (!ok) {
    log_native(env, err);
    return JNI_FALSE;
  }
  return JNI_TRUE;
}

// 一次读出当前材质的全部参数（顺序 == `kMaterialParamSpecs` == UI 面板顺序）。
// 为什么不逐个 get：滑条每帧都要重绘，7 次 JNI 调用 + 7 个反射字段太贵。
//
// 数组长度现在是 `kMaterialParamSpecCount`，**不再是写死的 7**：表里加一行，
// 这里返回的数组自动跟着变长，Kotlin 侧按 `MaterialParam.COUNT` 读也不会越界
// （COUNT 是给旧滑条用的下界，多出来的参数由新代码按名字访问）。
JNIEXPORT jfloatArray JNICALL
Java_com_magicblocks_pad_MbRenderer_nativeMaterialParams(JNIEnv* env, jclass, jlong handle) {
  auto* r = unpack(handle);
  if (!r) return nullptr;
  constexpr magicblocks::device::u32 n = magicblocks::primitives::kMaterialParamSpecCount;
  float v[n] = {};
  const auto& params = r->material().params;
  for (magicblocks::device::u32 i = 0; i < n; ++i) {
    magicblocks::primitives::material_param_get(params, i, &v[i]);
  }
  jfloatArray arr = env->NewFloatArray(static_cast<jsize>(n));
  if (arr != nullptr) {
    env->SetFloatArrayRegion(arr, 0, static_cast<jsize>(n), v);
  }
  return arr;
}

// 参数名的有序清单（给 UI 动态生成滑条）。返回 `kMaterialParamSpecCount` 个名字，
// 顺序与 `nativeMaterialParams` 逐位对应 —— 两者必须一起读，所以这里也由表驱动。
JNIEXPORT jobjectArray JNICALL
Java_com_magicblocks_pad_MbRenderer_nativeMaterialParamNames(JNIEnv* env, jclass, jlong handle) {
  (void)handle;   // 名字清单与具体 session 无关，是编译期的表
  constexpr magicblocks::device::u32 n = magicblocks::primitives::kMaterialParamSpecCount;
  jclass str_cls = env->FindClass("java/lang/String");
  if (str_cls == nullptr) return nullptr;
  jobjectArray arr = env->NewObjectArray(static_cast<jsize>(n), str_cls, nullptr);
  if (arr == nullptr) return nullptr;
  for (magicblocks::device::u32 i = 0; i < n; ++i) {
    const auto* spec = magicblocks::primitives::material_param_spec_at(i);
    if (spec == nullptr) return nullptr;
    jstring s = env->NewStringUTF(spec->name_en);
    if (s == nullptr) return nullptr;
    env->SetObjectArrayElement(arr, static_cast<jsize>(i), s);
    env->DeleteLocalRef(s);
  }
  return arr;
}

// 当前预设 id（-1 表示自定义材质，没有对应预设）。
JNIEXPORT jint JNICALL
Java_com_magicblocks_pad_MbRenderer_nativeMaterialPresetId(JNIEnv*, jclass, jlong handle) {
  auto* r = unpack(handle);
  if (!r) return -1;
  return static_cast<jint>(r->material_preset_id());
}

// 当前材质是否透明（UI 用它决定要不要点亮"不透明度"滑条）。
JNIEXPORT jboolean JNICALL
Java_com_magicblocks_pad_MbRenderer_nativeMaterialTransparent(JNIEnv*, jclass, jlong handle) {
  auto* r = unpack(handle);
  if (!r) return JNI_FALSE;
  return r->material().transparent ? JNI_TRUE : JNI_FALSE;
}

// 环境亮度（IBL 总开关，0..4）与曝光（0.1..8）。这两个是场景参数，直接钳制。
JNIEXPORT void JNICALL
Java_com_magicblocks_pad_MbRenderer_nativeSetEnvIntensity(JNIEnv*, jclass, jlong handle,
                                                          jfloat v) {
  if (auto* r = unpack(handle)) r->set_env_intensity(v);
}

JNIEXPORT jfloat JNICALL
Java_com_magicblocks_pad_MbRenderer_nativeEnvIntensity(JNIEnv*, jclass, jlong handle) {
  auto* r = unpack(handle);
  return r ? r->env_intensity() : 0.0f;
}

JNIEXPORT void JNICALL
Java_com_magicblocks_pad_MbRenderer_nativeSetExposure(JNIEnv*, jclass, jlong handle, jfloat v) {
  if (auto* r = unpack(handle)) r->set_exposure(v);
}

JNIEXPORT jfloat JNICALL
Java_com_magicblocks_pad_MbRenderer_nativeExposure(JNIEnv*, jclass, jlong handle) {
  auto* r = unpack(handle);
  return r ? r->exposure() : 1.0f;
}

// ---- 天空盒 ----
//
// 与模型列表同一套格式：首行状态 + 每行一个候选名。
// 扫描是纯文件名操作（不读像素、不建 GPU 资源），首屏就能调。
JNIEXPORT jstring JNICALL
Java_com_magicblocks_pad_MbRenderer_nativeListSkyBoxes(JNIEnv* env, jclass, jstring directory) {
  if (!directory) return env->NewStringUTF("err\t目录为 null");
  const char* raw = env->GetStringUTFChars(directory, nullptr);
  if (!raw) return env->NewStringUTF("err\t读取路径失败");
  const std::string dir(raw);
  env->ReleaseStringUTFChars(directory, raw);

  std::string out = "ok\n";
  for (const auto& name : magicblocks::android::SceneRenderer::list_sky_boxes(dir)) {
    out += name;
    out += '\n';
  }
  return env->NewStringUTF(out.c_str());
}

// 设天空盒。失败 → false 且**保留原天空盒**（不会变成"没天空"）。
JNIEXPORT jboolean JNICALL
Java_com_magicblocks_pad_MbRenderer_nativeSetSkyBox(JNIEnv* env, jclass, jlong handle,
                                                    jstring directory, jstring base_name) {
  auto* r = unpack(handle);
  if (!r) return JNI_FALSE;
  if (!directory || !base_name) return JNI_FALSE;

  const char* raw_dir = env->GetStringUTFChars(directory, nullptr);
  if (!raw_dir) return JNI_FALSE;
  const std::string dir(raw_dir);
  env->ReleaseStringUTFChars(directory, raw_dir);

  const char* raw_name = env->GetStringUTFChars(base_name, nullptr);
  if (!raw_name) return JNI_FALSE;
  const std::string name(raw_name);
  env->ReleaseStringUTFChars(base_name, raw_name);

  std::string err;
  if (!r->set_sky_box(dir, name, &err)) {
    log_native(env, err);
    return JNI_FALSE;
  }
  return JNI_TRUE;
}

JNIEXPORT void JNICALL
Java_com_magicblocks_pad_MbRenderer_nativeClearSkyBox(JNIEnv*, jclass, jlong handle) {
  if (auto* r = unpack(handle)) r->clear_sky_box();
}

// 当前天空盒名（空字符串 = 没有）。UI 用它回填下拉框选中项。
JNIEXPORT jstring JNICALL
Java_com_magicblocks_pad_MbRenderer_nativeSkyBoxName(JNIEnv* env, jclass, jlong handle) {
  auto* r = unpack(handle);
  if (!r) return env->NewStringUTF("");
  return env->NewStringUTF(r->sky_box_name().c_str());
}

// Surface -> ANativeWindow*。ANativeWindow_fromSurface 会给引用计数 +1，
// 这**一个**引用由引擎持有：attach_surface 成功后一直在用，detach_surface 时由
// SceneRenderer 调 ANativeWindow_release 还掉。所以这里**不能** release。
JNIEXPORT jlong JNICALL
Java_com_magicblocks_pad_MbRenderer_nativeWindowFromSurface(JNIEnv* env, jclass,
                                                            jobject surface) {
  if (!surface) return 0;
#if defined(MB_ANDROID_USE_NDK)
  ANativeWindow* win = ANativeWindow_fromSurface(env, surface);
  return static_cast<jlong>(reinterpret_cast<std::intptr_t>(win));
#else
  (void)env;
  return 0;
#endif
}

}  // extern "C"
