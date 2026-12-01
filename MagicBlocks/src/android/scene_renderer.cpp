// MagicBlocks —— Android 场景渲染器实现
#include "scene_renderer.h"
#include <android/log.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <set>
#include <system_error>
#include <utility>
#include <vector>

#if defined(MB_ANDROID_USE_NDK)
#include <android/native_window.h>
#endif

// 后端内部头：按交换链附件形状建管线需要 AttachmentShape 与 VulkanRenderDevice。
// 这是 backend/ 之外唯一 include 它们的文件（src/android/），符合 G3
// —— 它不写任何 Vk* 类型，只用 AttachmentShape/Format 这类 device 层值类型。
#include "backend/vulkan/vulkan_render_device.h"
#include "backend/vulkan/vulkan_swapchain.h"
// 【t52 t19】只为 log_vma_stats（VMA 真实账本）而引入；纯测量，不参与任何分配决策。
#include "backend/vulkan/vulkan_allocator.h"

#include "magicblocks_shaders.h"

// 零依赖 PNG 解码器（IBL 需要 CPU 侧的六面原始像素 —— 立方体贴图没有 readback）。
#include "core/image_io.h"

// Radiance HDR(.hdr / RGBE)解码 + 等距柱状 → 六面烘焙：天空盒现在可以直接
// 来自一张 HDR 全景，不必先离线切成六面 PNG。
#include "magicblocks/primitives/equirect.h"
#include "magicblocks/resources/hdr_image.h"

// 模型/立方体的顶点定义（48 字节/顶点）。**内置立方体现在也是这个格式**，
// 所以所有管线都按同一条流去读 —— 详见 build_cube_prim_vertices()。
// 曾经的 36 字节布局已删除，理由见 scene_renderer.h 里 struct Vertex 的注释。
#include "magicblocks/primitives/mesh.h"
// 顶点流契约的唯一权威：shader 反射表 + C++ 结构体逐字段对账。
// check_item_vertex_contract 用 find_vertex_input / validate_vertex_layout。
#include "magicblocks/resources/shader_reflection.h"
// ShaderKey / shader_names：材质 → 哪个 shader 入口 的映射起点。
#include "magicblocks/primitives/shader_library.h"
// 内置立方体包成 ILoadedModel 需要它（set_scene_items 只认 ILoadedModel*）。
#include "magicblocks/primitives/model_catalog.h"
#include "magicblocks/primitives/mesh_factory.h"

namespace magicblocks::android {

namespace {
constexpr float kPi = 3.14159265358979323846f;
constexpr float kDegToRad = kPi / 180.0f;
static_assert(sizeof(PushConstants) == 128, "push constant 必须是 128 字节");

// ---- 涂鸦画布的世界尺寸与检视相机距离 ----
//
// 画布 2.0 x 1.0：宽高比 **必须**等于 2D 纸面（SketchCanvasView.CANVAS_ASPECT = 2f），
// 否则 push_stroke 按比例缩放会把图案压扁。
//
// 相机距离按"灰板刚好铺满视口"反算：fov_y = 60°，距离 d 处可见高度
// = 2·d·tan(30°)。让画布高度 1.0 占满再留 8% 边距：
//     d = 1.0 / (2·tan(30°)) * 1.08 ≈ 0.87 * 1.08 ≈ 0.94
// 取 0.94。用户进 3D 看到的就是 2D 那张纸原样放大，而不是缩在远处一小块。
constexpr float kSketchCanvasWidth = 2.0f;
constexpr float kSketchCanvasHeight = 1.0f;
constexpr float kSketchCameraDist = 0.94f;

struct FaceDef {
  float normal[3];
  float corners[4][3];
  float color[3];
};

// 每面按"从外面看逆时针"给出四角（与背面剔除的 FrontFace 一致）。
//
// ============================================================================
// t52-D9：颜色从"六面标签色"改成"同一基色 × 面朝向系数"
// ============================================================================
//
// 改之前这里六个面是六个**饱和标签色**（红 / 青 / 绿 / 紫 / 黄 / 橙）。PBR 通路
// 起来之后它有两个问题，而这正是用户那张"黄褐色实心方块"截图的来源：
//
//   ① PBR 片元着色器**不读顶点色**（pbr.slang 的 albedo_from_vertex_color
//      直接 return material_base），所以这些标签色对 PBR 画面毫无影响 ——
//      它们只是"看起来像调试画面"的遗留，却在 cube.frag 兜底通路里真的生效。
//   ② 一旦兜底通路被走到，屏上就是**一块饱和的黄/橙**（+Z 面 0.95/0.80/0.20
//      与 -Z 面 0.95/0.55/0.15 都是黄褐系），而默认取景正好只看见 +Z 面 ——
//      于是"一整块黄褐色实心方块"逐字成立，连"面与面之间有色差"都看不到。
//
// 现在六个面共用**同一个基色**，只用"面朝向系数"把它们压暗：+Y 最亮（0.92，
// 朝上），+Z / +X 略暗（0.78 / 0.70，两个侧面），−X / −Y / −Z 更暗。
//
// 为什么这个系数是"几何烘焙"而不是"再上一层光照"：
//   环境项在默认中性环境下是**严格常量**（对法线不敏感，见 PbrFlatBlockD9
//   第 1 组用例），方向光又几乎只照 +Y 面 —— 于是"暗面之间"没有任何可分辨的
//   梯度。把朝向差异烘焙进顶点色是**唯一**不依赖 IBL 内容的办法，而且它
//   恰好在 cube.frag 兜底通路里也生效（那条通路的算式是 vColor * diffuse）。
//
// 为什么不改 IBL（比如给中性环境加渐变）：那会把"中性环境是严格常量"这条
// 契约推翻，而 kIblNeutralConfig 降到 32²/16² 的"与分辨率无关"结论完全建立在
// 它之上（见 ibl.h 的实测记录）。为了画面观感去动那条契约是拿地基换墙面。
constexpr float kCubeFaceBase[3] = {0.62f, 0.64f, 0.68f};  // 中性冷灰，不偏黄

const FaceDef kFaces[6] = {
    {{1, 0, 0},
     {{0.5f, -0.5f, 0.5f}, {0.5f, -0.5f, -0.5f}, {0.5f, 0.5f, -0.5f}, {0.5f, 0.5f, 0.5f}},
     {0.70f * kCubeFaceBase[0], 0.70f * kCubeFaceBase[1], 0.70f * kCubeFaceBase[2]}},
    {{-1, 0, 0},
     {{-0.5f, -0.5f, -0.5f}, {-0.5f, -0.5f, 0.5f}, {-0.5f, 0.5f, 0.5f}, {-0.5f, 0.5f, -0.5f}},
     {0.46f * kCubeFaceBase[0], 0.46f * kCubeFaceBase[1], 0.46f * kCubeFaceBase[2]}},
    {{0, 1, 0},
     {{-0.5f, 0.5f, 0.5f}, {0.5f, 0.5f, 0.5f}, {0.5f, 0.5f, -0.5f}, {-0.5f, 0.5f, -0.5f}},
     {0.92f * kCubeFaceBase[0], 0.92f * kCubeFaceBase[1], 0.92f * kCubeFaceBase[2]}},
    {{0, -1, 0},
     {{-0.5f, -0.5f, -0.5f}, {0.5f, -0.5f, -0.5f}, {0.5f, -0.5f, 0.5f}, {-0.5f, -0.5f, 0.5f}},
     {0.30f * kCubeFaceBase[0], 0.30f * kCubeFaceBase[1], 0.30f * kCubeFaceBase[2]}},
    {{0, 0, 1},
     {{-0.5f, -0.5f, 0.5f}, {0.5f, -0.5f, 0.5f}, {0.5f, 0.5f, 0.5f}, {-0.5f, 0.5f, 0.5f}},
     {0.78f * kCubeFaceBase[0], 0.78f * kCubeFaceBase[1], 0.78f * kCubeFaceBase[2]}},
    {{0, 0, -1},
     {{0.5f, -0.5f, -0.5f}, {-0.5f, -0.5f, -0.5f}, {-0.5f, 0.5f, -0.5f}, {0.5f, 0.5f, -0.5f}},
     {0.38f * kCubeFaceBase[0], 0.38f * kCubeFaceBase[1], 0.38f * kCubeFaceBase[2]}},
};

std::vector<Vertex> build_vertices() {
  std::vector<Vertex> v;
  v.reserve(24);
  // RGBA8 归一化：kFaces 的颜色是 0..1 的 float，写入前要转成 8bit。
  // 用 (x * 255 + 0.5) 四舍五入 —— 直接截断会让 0.95 变成 242 而不是 242，
  // 而 0.30 * 255 = 76.5 截断成 76、四舍五入成 77，六面配色会整体偏暗一点点。
  const auto to_u8 = [](float x) {
    const float c = x < 0.0f ? 0.0f : (x > 1.0f ? 1.0f : x);
    return static_cast<std::uint8_t>(c * 255.0f + 0.5f);
  };
  for (const FaceDef& f : kFaces) {
    for (int c = 0; c < 4; ++c) {
      Vertex vert{};
      vert.position[0] = f.corners[c][0];
      vert.position[1] = f.corners[c][1];
      vert.position[2] = f.corners[c][2];
      vert.normal[0] = f.normal[0];
      vert.normal[1] = f.normal[1];
      vert.normal[2] = f.normal[2];
      // 颜色由 Vec3(float) 变成 RGBA8 —— 存储宽度变了，语义不变（仍是面标签）。
      vert.color[0] = to_u8(f.color[0]);
      vert.color[1] = to_u8(f.color[1]);
      vert.color[2] = to_u8(f.color[2]);
      vert.color[3] = 255;  // 不透明
      // 立方体不贴图，但 cubeVS 的顶点流现在声明了 location 3 (uv)，派生流
      // 按四角给 0/1 —— 既不越界，也让"这条流真的被读"有据可查。
      vert.uv[0] = (c == 1 || c == 2) ? 1.0f : 0.0f;
      vert.uv[1] = (c >= 2) ? 1.0f : 0.0f;
      v.push_back(vert);
    }
  }
  return v;
}

// ============================================================================
// 内置立方体的顶点流 —— 36 字节，交给 cubeVS 那对调试着色器
// ============================================================================
//
// 【这份缓冲服务谁】
//   只服务 pipeline_（cube_pipeline_desc → kCubeVS + kCubeFS）。这是
//   "没加载预设模型"时的兜底画面：model_ == nullptr ⇒ record_into 走
//   pipeline_ 分支，见 render_frame 里 drawing_model 的判定。
//
// 【为什么是 36 字节，不是 48】
//   唯一权威是 shader：kCubeVS 从 debug.slang 的
//       struct cubeVSMBVertexInput {
//           [[vk::location(0)]] float3 inPosition;
//           [[vk::location(1)]] float3 inNormal;
//           [[vk::location(2)]] float3 inColor;
//       };
//   反射出来是 stride 36 / 3 属性（magicblocks_shader_reflection.h 的
//   kCubeVSStreams = {0, 36, false, ..., 3}）。**顶点格式由 shader 决定**，
//   C++ 结构体只是给它喂数的搬运工 —— 这一点是 2026-11-16 用户裁定：
//   "vertexInput 无需 set，也不需要名字，其自己有 location"。
//
// 【这里曾经踩过的坑，别再走回去】
//   曾经把这份数据摊成 48 字节 primitives::Vertex（多出 uv + 把颜色换成
//   RGBA8），然后把布局键的模块名写成 scene 想要 48B 布局。后果是两层
//   错误叠在一起：
//     ① 键写错模块（cubeVS 在 debug 模块）→ 查表失败 → abort（真机开机崩）；
//     ② 就算键写对，kCubeVS 要 3 属性/36B，48B 数据喂不进去 → 仍然 abort。
//   而真正危险的是"如果它不 abort"：36B 步长读 48B 数据，从第二个顶点起每个
//   字段错位、每个三角形三个角各自飞走，**Vulkan 一条 validation 消息都没有**。
//   所以这里宁可让 build 出 36B，也不做"48B 数据 + 36B 布局"的错配。
//
// 【顶点色是面标签，不是白】
//   cube.frag 的算式是 outColor = vColor * diffuse，它把顶点色当作基色用，
//   六面各一个饱和色才能看出朝向。这跟 PBR 通路无关 —— PBR 吃的是
//   prim::Vertex（48B，见 mesh.h），走的是 pbr_pipeline_desc，不读这份缓冲。
std::vector<Vertex> build_cube_vertices() { return build_vertices(); }

std::vector<std::uint32_t> build_indices() {
  std::vector<std::uint32_t> idx;
  idx.reserve(36);
  for (std::uint32_t f = 0; f < 6; ++f) {
    const std::uint32_t base = f * 4;
    idx.push_back(base + 0);
    idx.push_back(base + 1);
    idx.push_back(base + 2);
    idx.push_back(base + 0);
    idx.push_back(base + 2);
    idx.push_back(base + 3);
  }
  return idx;
}

// ============================================================================
// t52-D9：默认取景 —— "一进来就能看出这是个立方体"
// ============================================================================
//
// 用户报的「立方体渲染成一整块黄褐色实心方块」，第一层成因是**取景**：
//
//   Kotlin 侧 EngineSurfaceView 的初始姿态是 q = (0,0,0,1)（单位四元数），
//   camera_view_proj 把它还原成 back = +Z、eye = 2.6·(+Z)，眼睛正对着 +Z 面。
//   于是屏上**只有一个面** —— 几何上就是一块方块，与光照、材质、着色器全都无关。
//
// 再叠加默认中性环境的辐照度是严格常量（实测 6 面 1536 像素 R/G/B 全 196..196，
// 见 PbrFlatBlockD9.NeutralIrradianceIsConstantSoDiffuseCannotDependOnNormal），
// 漫反射与法线无关 → 那一个面被均匀照亮 → 数学上必然是一整块纯色。
//
// 所以默认姿态必须给一个"能看见三个面"的斜角。
//
// 选 35°/25° 的理由：
//   · 三个可见面各占可观的屏幕面积（+Z 偏下、+X 偏右、+Y 偏上），不是"擦边"；
//   · 与场景方向光 kLightDir = normalize(0.45, 0.85, 0.30) 配合后，+Y 面被点亮、
//     +X/+Z 只吃环境项 —— 顶上亮、两个侧面同亮，读起来是"一块被上面照着的方块"，
//     这正是 Pad 上该有的样子；
//   · 与交互用的同一套四元数（右乘增量）完全兼容：用户一拖就接管，不存在
//     "复位回一个姿态、拖动又从另一个姿态算起"的分叉。
//
// 【为什么放在 C++ 而不是只改 Kotlin 的初值】
//   Kotlin 那边复位视角（resetView）会把 q 设回 (0,0,0,1)，JNI 侧也必须一致；
//   但更根本的原因是：**回归用例要能断言这个姿态**。测试是 host 侧 C++ gtest，
//   它拿不到 Kotlin 的字段初值，只能调 camera_view_proj —— 而那个函数只在
//   q 为单位四元数时走这里。两处各写一份 35°/25° 才是真正的漂移源，
//   所以姿态的唯一来源放在这里，Kotlin 侧只保留"复位 = 单位四元数"这一句。
//
// 【绝不夹取】不是欧拉角：这里只是"当用户没给过任何姿态时"的初值选择，
//   一旦用户拖动（q 偏离单位四元数），下面仍然走自由四元数那条路，360° 无死角。
constexpr float kDefaultHomePitchDeg = 25.0f;  // 俯视：眼睛在上方往下看
constexpr float kDefaultHomeYawDeg = 35.0f;    // 绕竖直轴转开，让 +X 面也进画面

// 单位四元数探测器：q 与 (0,0,0,1) 的夹角小于这个阈值就认为是"用户还没动过"。
//
// 1e-4 ≈ 0.011°，远小于任何一次手势的最小增量（单帧小角积分），所以不会
// 出现"拖了一下又被摆回去"；又大到能吸收 JNI 来回传输的浮点误差与 Kotlin
// 归一化后的末位抖动（单位四元数经 float 往返后 w 可能变成 0.99999994）。
constexpr float kHomeQuatEpsilon = 1e-4f;

// q * Rx(pitch) * Ry(yaw) —— 与 Kotlin 侧 applyLocalRotation 的乘序**逐字一致**。
//
// 为什么必须在 C++ 侧重算而不是"把 35°/25° 硬编成四个数写死"：
//   写死四个数就等于把乘序约定抄了一份；哪天 Kotlin 侧改成 Ry*Rx，两处会
//   静默分叉，而画面只是"角度看起来不太对"，不会报错。
void quat_rotate_home(float* qx, float* qy, float* qz, float* qw) {
  const float hp = kDefaultHomePitchDeg * 0.5f * kDegToRad;
  const float hy = kDefaultHomeYawDeg * 0.5f * kDegToRad;
  const float sp = std::sin(hp), cp = std::cos(hp);
  const float sy = std::sin(hy), cy = std::cos(hy);
  // Rx * Ry（roll = 0）
  const float ax = sp * cy;
  const float ay = cp * sy;
  const float az = -sp * sy;
  const float aw = cp * cy;
  // q = identity * d = d
  *qx = ax;
  *qy = ay;
  *qz = az;
  *qw = aw;
}

// 把一个**已有的** IMesh 包成 ILoadedModel。
//
// 为什么需要它：`set_scene_items` 只认 `ILoadedModel*`（它同时拥有 mesh 与两个
// 缓冲，生命周期自洽 —— 见 SceneItem::model 的注释），而内置立方体是**程序化
// 生成**的，没有 OBJ 文件可读。model_catalog.h 的两个公开工厂都要 OBJ 输入
// （load_and_upload_model 要路径、upload_model_from_text 要文本），
// 所以这里做一个最小适配器。
//
// 为什么不用"把立方体转成 OBJ 文本再 upload_model_from_text"：
// 那会**重新上传一份缓冲**，而现成的 vertex_buffer_/index_buffer_ 就在手上 ——
// 白费一次 GPU 分配，还会让"画面用的是哪份缓冲"变成两个可能。
//
// 为什么不去改 model_catalog.h 加一个公开工厂：那是 L3 的公共契约，
// 为一个只服务本文件的用途扩公共 API 不划算。特例被限制在这个文件里。
//
// ⚠️ `load()` 返回的是**合成值**，不是"从文件加载的结果"：name 会标注
// [procedural]，stats 全 0，source_bounds 就是几何本身的包围盒。
// 不要把它当成真实的加载记录去读（比如据 stats 做什么重试逻辑）。
class ProceduralModel final : public prim::ILoadedModel {
 public:
  ProceduralModel(std::unique_ptr<prim::IMesh> mesh, const prim::MeshData& cpu,
                  std::string name)
      : mesh_(std::move(mesh)), cpu_(cpu), name_(std::move(name)) {
    result_.data = cpu_;
    result_.source_bounds = cpu_.bounds;
    result_.applied_scale = 1.0f;
    result_.error = prim::MeshLoadError::kNone;
    result_.message = "程序化生成（无文件来源）";
  }

  const std::string& name() const override { return name_; }
  const prim::IMesh* mesh() const override { return mesh_.get(); }
  const prim::MeshData& cpu_data() const override { return cpu_; }
  const prim::ModelLoadResult& load() const override { return result_; }
  prim::u64 gpu_bytes() const override { return mesh_ != nullptr ? mesh_->gpu_bytes() : 0; }

 private:
  std::unique_ptr<prim::IMesh> mesh_;
  prim::MeshData cpu_;
  std::string name_;
  prim::ModelLoadResult result_;
};

// mesh 为空 → 返回 nullptr（调用方负责报错）。
//
// 注：当前唯一调用者（把内置立方体包成 ILoadedModel 的 cube_model_）已删除，
// 见 create_resources 里的说明。保留本函数是因为 ProceduralModel 仍是
// "程序化几何 → ILoadedModel" 的合法路径，只是眼下没有人走。
[[maybe_unused]] std::unique_ptr<prim::ILoadedModel> wrap_mesh_as_loaded_model(
    std::unique_ptr<prim::IMesh> mesh, const prim::MeshData& cpu, const std::string& name) {
  if (mesh == nullptr) return nullptr;
  return std::unique_ptr<prim::ILoadedModel>(
      new ProceduralModel(std::move(mesh), cpu, name + " [procedural]"));
}

// 两条管线描述**故意不放进**上面的匿名 namespace：它们的布局契约必须能被测试
// 断言（声明在 scene_renderer.h，测试在
// tests/magicblocks_android_scene_renderer_test.cpp）。"36 字节步长去读 48 字节
// 数据"这类错误编译期完全看不出来，跑起来也不报错，只能靠断言钉住。
}  // namespace

// 内置立方体顶点流的对外视图（t52-D9）。
//
// 为什么要有这一行：`kFaces` 的顶点色是"黄褐色"这个词的直接来源，而它只服务
// 兜底通路 cube.frag —— PBR 通路根本不读顶点色（pbr.slang 的
// albedo_from_vertex_color 直接 return material_base）。也就是说这份数据
// 一旦被改坏，PBR 画面**一点变化都没有**，只有"某天 PBR 没就绪、画面掉到兜底
// 通路"时才会突然变成一块奇怪的纯色。这种"只在 fallback 里现形"的数据
// 必须能被用例直接量出来，否则只能靠肉眼在 pad 上看。
std::vector<Vertex> cube_vertices_for_test() { return build_vertices(); }

// 把 C++ 侧顶点结构体的**真实字节布局**描述成反射层的 StructDecl。
// 这是"反射为唯一权威"这条约束的落地点：反射说 shader 要什么，这里说
// C++ 实际给什么，两者在 validate_vertex_layout 里**逐字段对账**。
// 任何一边单独改动都会被挡在建设备之前，而不是变成一张错位后依然"能出图"的画面。
//
// 为什么用 offsetof 自动化而不是手抄数字：
//   手抄的 offset 只是"我以为是那样"。一旦结构体加字段/改格式，
//   手抄值不会变，于是校验照样通过、画面开始炸 —— 那正是 36B/48B 那次事故的
//   复现路径。offsetof 由编译器算，改结构体就自动跟着变。
//
// 🔁 注意 field_count 必须与 shader 顶点流的属性个数一致：反射层按
//   location 升序把第 i 个属性对到第 i 个字段，多一个少一个都直接报错。
//
// 【两份声明，对应两个消费者 —— 这不是"两份几何来源"】
//   顶点格式的权威是 shader，两条管线读的本来就是两种格式：
//     · cube_pipeline_desc → kCubeVS 要 36B / 3 属性（vec3 色、无 uv）
//     · model/pbr        → l3SceneVS/pbrSceneVS 要 48B / 4 属性（RGBA8 色 + uv）
//   所以这里必须能描述两种结构体，而不是拿一个 4 字段的声明去校验 3 属性的
//   shader —— 那正是本次 abort 的来源（"shader 声明 3 个属性，结构体声明 4 个"）。
res::reflect::StructDecl vertex_struct_decl() {
  using prim::Vertex;
  static const res::reflect::FieldDecl kFields[] = {
      {"position", offsetof(Vertex, position), sizeof(float) * 3, res::reflect::ScalarKind::Float,
       static_cast<res::u32>(offsetof(Vertex, normal) - offsetof(Vertex, position) -
                             sizeof(float) * 3)},
      {"normal", offsetof(Vertex, normal), sizeof(float) * 3, res::reflect::ScalarKind::Float,
       static_cast<res::u32>(offsetof(Vertex, color) - offsetof(Vertex, normal) - sizeof(float) * 3)},
      {"color", offsetof(Vertex, color), 4, res::reflect::ScalarKind::Unorm, 0},
      {"uv", offsetof(Vertex, uv), sizeof(float) * 2, res::reflect::ScalarKind::Float, 0},
  };
  res::reflect::StructDecl d;
  d.name = "magicblocks::primitives::Vertex";
  d.size = static_cast<res::u32>(sizeof(Vertex));
  d.fields = kFields;
  d.field_count = static_cast<res::u32>(sizeof(kFields) / sizeof(kFields[0]));
  return d;
}

// 立方体顶点流的字节布局（scene_renderer::Vertex = primitives::Vertex，48B）。
//
// 与 kCubeVS 的反射契约逐项对应（4 属性）：
//   location 0 / inPosition / offset 0  / 12B  float3
//   location 1 / inNormal   / offset 16 / 12B  float3
//   location 2 / inColor    / offset 32 /  4B  **归一化 RGBA8**
//   location 3 / inUv       / offset 36 /  8B  float2
// stride 48 == sizeof(primitives::Vertex)。
//
// 【offset 全部来自 offsetof，不手抄】三个填充洞（12..16、28..32、44..48）
// 是 prim::Vertex 为 16B 对齐刻意留的，手抄 16/32/36 会在结构体一改时立刻漂，
// 而校验照样通过 —— 那正是 8..14 事故的形态。
// 【color 是 Unorm】4 字节 RGBA8，与 float4 声明对账靠"标量种类 + 宽度"这一
// 唯一允许的压缩组合（见 mb_shader_tool.cpp 的 allowed_compression）。
// 【2026-11-16：两块声明合并成一份】
//
// 立方体与模型/ PBR 用的是**同一个结构体** primitives::Vertex（48B / 4 属性），
// 所以只能有**一份** StructDecl。此前这里另抄了一份 —— 抄的那份把三个填充洞
// 全写成 0，于是 validate_vertex_layout 报
//   "字段 normal 的偏移是 16，但按声明推出来应当是 12"
// 然后立方体管线布局整个变成空（bindings.size()==0），既画不出东西也不崩。
//
// 这一格的教训值得记下来：填充洞是**结构体声明的一部分**（_pad0/_pad1/_pad2
// 是真字段），它不在反射契约里，但它必须出现在 StructDecl 里，否则对账用的
// 是"紧凑排列"的假想布局而不是真实内存布局。现在只有 vertex_struct_decl 一处
// 计算 padding，两个调用点共用，抄错的可能性被彻底移除。
res::reflect::StructDecl cube_struct_decl() {
  res::reflect::StructDecl d = vertex_struct_decl();
  d.name = "magicblocks::primitives::Vertex（内置立方体 48B）";
  return d;
}
// 顶点布局反射键 —— **必须是具名常量**,不许在调用点现写字符串字面量。
//
// 为什么:键由一个"模块名"和一个"入口名"拼成,两个都写对才算命中;写错了
// 编译器不会报、链接器不会报,只在运行期 make_vertex_layout 返回 Invalid。
// 而 reflected_vertex_layout 的失败策略是 fail-loud(std::abort),于是一个
// typo 直接变成**开机崩**。2026-11-14 真机实测就是这一条:
//
//   #01 reflected_vertex_layout(EntryKey const&, unsigned int)  <- abort
//   #02 cube_pipeline_desc(unsigned int, bool)
//   #03 SceneRenderer::rebuild_pipeline_for_swapchain(...)
//   #04 SceneRenderer::attach_surface(...)
//   #05 Java_com_magicblocks_pad_MbRenderer_nativeSurfaceCreated
//
// 当时调用点写的是 scene 模块的 cubeVS（三段的键写成 模块=scene、入口=cubeVS、
// 阶段=vertex），而 cubeVS 在反射表里属于 **debug** 模块
// （shaders/generated/magicblocks_shader_reflection.h 里它是
//  模块 debug / 符号 kCubeVS / 入口 cubeVS / 阶段 vertex）。
// 也就是说"模块名写成了 scene"，反射表里根本没有这个组合。
// 更刺眼的是同一函数的下一行 vs.spirv = kCubeVS —— 字节码取的是 kCubeVS,
// 布局却按一个不存在的键去找,两者不是同一个来源。
//
// 提成具名常量至少让 typo 有唯一的落脚点:改这里一处,三个调用点一起跟着走,
// 也不会再出现"字面量散落 + 每次手抄"的形态。
//
// 注：上面的事故叙述刻意不写完整的错误键字面量 —— 全文件里出现引号包裹的
// cubeVS 只有下面这一处定义。叙述用"模块名写成了 scene"表达同一件事，读的人
// 仍然知道错在哪，而 grep 这个入口名时不会混进一串注释。
const res::reflect::EntryKey kCubeVSKey{"debug", "cubeVS", "vertex"};
// l3SceneVS / pbrSceneVS 在反射表里各自属于 scene / pbr 模块,已逐条核对存在。
const res::reflect::EntryKey kL3SceneVSKey{"scene", "l3SceneVS", "vertex"};
const res::reflect::EntryKey kL3SceneFSKey{"scene", "l3SceneFS", "fragment"};
const res::reflect::EntryKey kPbrSceneVSKey{"pbr", "pbrSceneVS", "vertex"};
// t31 B：pbr 的片元块（binding 7）。VS 的块在 binding 0，两者同名同形但必须
// 落在**不同** binding 上 —— descriptor set layout 是管线级的。
//
// 入口名必须是 "pbrSceneFS" 而不是 "pbrSceneFSpc"：
// `.slang` 里 `void pbrSceneFS(...)` 是入口，`pbrSceneFSpc` 是块名。
// 反射表按 OpEntryPoint 名索引，写成 "pbrSceneFSpc" 会**查不到** —— 而这个键
// 只用于合并槽位表，查不到会 abort，所以不会静默放过。
const res::reflect::EntryKey kPbrSceneFSKey{"pbr", "pbrSceneFS", "fragment"};
// t34 B：cube 的片元块 —— cubeFS 本身没有描述符，这里保留空键只为留痕。
const res::reflect::EntryKey kCubeFSKey{"debug", "cubeFS", "fragment"};

// ---------------------------------------------------------------- t31 B:UBO 槽位
//
// 把一条管线的**所有阶段**的反射槽位表合并成管线级的一张。
//
// 为什么必须合并而不是各 get 各的：`PipelineDesc::descriptorSlots` 描述的是
// VkDescriptorSetLayout，而 descriptor set layout 是**管线级**的 ——
// VS 与 FS 共用同一份。只取其中一个阶段的表，另一个阶段声明的 binding 就
// 不在 layout 里，vkCmdBindDescriptorSets 绑不上（或绑上了读到垃圾）。
//
// 同 (set,binding) 出现在多个阶段时：kind / count / uniform_block_bytes 必须
// 逐项相同（否则是 shader 自己自相矛盾，此后端建不出合法 layout），
// stage_mask 取并集 —— 与 mb_shader_tool 在烘焙期做的合并同一条口径
// （那边对 scene/pbr 打的 "stageFlags 由 0x1 并到 0x11" note 就是这件事）。
//
// fail-loud：任何一步拿不到或对不上都 abort。静默丢掉一条槽位的后果是
// "某个 binding 明明 shader 在用、layout 里却没有"，而那会退化成
// 静默错色（校验层对"没绑的描述符"不总是报），不是崩溃。
// t34 B：按**入口**取该入口的原始描述符声明，而不是先走 make_descriptor_slots。
//
// 为什么不能用 make_descriptor_slots 再做合并：它把 Cube 和 Texture2D 都压成
// `DescriptorKind` 的两个值，但 **StorageBuffer 和 UniformBuffer 共用同一个
// (set,binding) 是合法且常见的**——
//     pbrSceneVS: set=0 binding=0 = pbrSceneVSpc   (UNIFORM_BUFFER)
//     pbrSceneFS: set=0 binding=0 = uIrradiance    (COMBINED_IMAGE_SAMPLER)
// 两条不同**阶段**读的是各自的变量，Vulkan 允许一个 set 里同一 binding 在不同
// 阶段的 stageFlags 下描述不同类型。所以合并的判据必须是"同一个阶段不能对同一
// (set,binding) 有两种说法"，而不是"整条管线只能有一种"。
//
// 这里改用反射原始表：键是 (set,binding,kind)，kind 取 shader 侧的描述符类型
// （UNIFORM_BUFFER=6 / STORAGE_BUFFER=7 / COMBINED_IMAGE_SAMPLER=1），
// stage_mask 取并集。两个阶段真的"抢"同一个槽位（同阶段两种类型）才 abort。
res::DescriptorKind kind_of_reflected_type(res::u32 descriptor_type, bool is_cube) {
  switch (descriptor_type) {
    case res::reflect::kUniformBuffer:
      return res::DescriptorKind::UniformBuffer;
    case res::reflect::kDescriptorStorageBuffer:
      return res::DescriptorKind::StorageBuffer;
    default:
      return is_cube ? res::DescriptorKind::Cube : res::DescriptorKind::Texture2D;
  }
}

// 一条管线的**布局槽位表**：每个 (set,binding) 只出现一次。
//
// ★ 为什么不能按 kind 拆成两条：Vulkan 的 VkDescriptorSetLayout 里一个 binding 号
//   只能出现一次，而**不同阶段**允许对同一 binding 声明不同类型 —— t34 B 之后
//   pbr 就是这种形态：
//       pbrSceneVS: set=0 binding=0 = pbrSceneVSpc  (UNIFORM_BUFFER)
//       pbrSceneFS: set=0 binding=0 = uIrradiance   (COMBINED_IMAGE_SAMPLER)
//   所以这张表是 **layout 视图**：一条 binding，kind 取**本阶段里声明它的那个**
//   最具体类型，stage_mask 取并集。真要按阶段区分类型，那是后端的活
//   （vulkan_pipeline.cpp 的反射合并按阶段收）。
//
// 判据用"同一 (set,binding) 上 count 与块大小必须自洽"：
//   · 两边都是 UniformBuffer → 块大小必须相同（同一个常量块）；
//   · 有一边不是 UniformBuffer → 是另一个阶段的另一个描述符，块大小取那一条。
// 同一 (set,binding) 在同一阶段里出现两次（真·重复）才 abort。
std::vector<res::DescriptorSlot> reflected_pipeline_slots(
    const std::vector<res::reflect::EntryKey>& keys) {
  struct Acc {
    res::DescriptorSlot slot{};
    bool has_ubo = false;
    bool has_non_ubo = false;
  };
  std::vector<Acc> accs;
  for (const res::reflect::EntryKey& key : keys) {
    auto spec = res::reflect::find_descriptors(key);
    if (!spec.ok()) {
      __android_log_print(ANDROID_LOG_ERROR, "MB",
                          "[MB][pipeline_slots] 反射取描述符失败（入口 %s）: %s",
                          res::reflect::describe_key(key).c_str(),
                          spec.status().message.c_str());
      std::abort();
    }
    for (res::u32 i = 0; i < spec.value()->binding_count; ++i) {
      const res::reflect::DescriptorBinding& d = spec.value()->bindings[i];
      const res::DescriptorKind kind = kind_of_reflected_type(d.descriptor_type, d.is_cube);
      const res::u32 count = d.count == 0 ? 1u : d.count;
      const bool is_ubo = (kind == res::DescriptorKind::UniformBuffer);

      // ---- 先按 (set,binding,kind) 收：同一个描述符被几个阶段看到 ----
      //
      // ★ 键里必须带 kind。pbr 在 set=0 binding=0 上有**两个**描述符：
      //     pbrSceneVS → pbrSceneVSpc（UNIFORM_BUFFER, 112 字节）
      //     pbrSceneFS → uIrradiance （COMBINED_IMAGE_SAMPLER, 0 字节）
      //   Vulkan 允许不同阶段读同号 binding 的不同类型。按 (set,binding) 收
      //   就会把这两条挤进一格，然后把"采样器"和"常量块"当成互相矛盾。
      bool already = false;
      for (const Acc& a : accs) {
        if (a.slot.set != d.set || a.slot.binding != d.binding) continue;
        if ((is_ubo ? a.has_ubo : a.has_non_ubo) == false) continue;
        if (a.slot.kind != kind) continue;
        already = true;
        break;
      }
      if (!already) {
        for (Acc& a : accs) {
          if (a.slot.set != d.set || a.slot.binding != d.binding) continue;
          if (a.slot.kind != kind) continue;
          if ((is_ubo ? a.has_ubo : a.has_non_ubo)) continue;
          // 同一描述符的第二次出现：数组长度与块大小必须一致，阶段位取并集。
          if (a.slot.count != count) {
            __android_log_print(ANDROID_LOG_ERROR, "MB",
                                "[MB][pipeline_slots] set=%u binding=%u 的数组长度不一致 "
                                "(%u/%u) —— 入口 %s",
                                d.set, d.binding, a.slot.count, count,
                                res::reflect::describe_key(key).c_str());
            std::abort();
          }
          if (is_ubo && a.slot.uniform_block_bytes != d.block_bytes) {
            __android_log_print(ANDROID_LOG_ERROR, "MB",
                                "[MB][pipeline_slots] set=%u binding=%u 的常量块大小不一致 "
                                "(%u/%u 字节) —— 入口 %s",
                                d.set, d.binding, a.slot.uniform_block_bytes, d.block_bytes,
                                res::reflect::describe_key(key).c_str());
            std::abort();
          }
          a.slot.stage_mask |= d.stage_flags;
          (is_ubo ? a.has_ubo : a.has_non_ubo) = true;
          already = true;
          break;
        }
      }
      if (already) continue;

      Acc a;
      a.slot.set = d.set;
      a.slot.binding = d.binding;
      a.slot.kind = kind;
      a.slot.stage_mask = d.stage_flags;
      a.slot.count = count;
      a.slot.uniform_block_bytes = d.block_bytes;
      a.has_ubo = is_ubo;
      a.has_non_ubo = !is_ubo;
      accs.push_back(a);
    }
  }

  // ---- 再折成 layout 视图：每个 (set,binding) 只留一条 ----
  //
  // VkDescriptorSetLayout 里一个 binding 号只能出现一次，所以两种类型在这里
  // 合并成一条：stage_mask 取并集（漏一位就是 07988），kind 优先 UniformBuffer
  // （后端拿它做 range 下限校验，采样器没有这条约束）。
  std::vector<res::DescriptorSlot> merged;
  merged.reserve(accs.size());
  for (const Acc& a : accs) {
    res::DescriptorSlot* have = nullptr;
    for (res::DescriptorSlot& m : merged) {
      if (m.set == a.slot.set && m.binding == a.slot.binding) {
        have = &m;
        break;
      }
    }
    if (have == nullptr) {
      merged.push_back(a.slot);
      have = &merged.back();
      if (have->stage_mask == 0) have->stage_mask = a.slot.stage_mask;
      continue;
    }
    have->stage_mask |= a.slot.stage_mask;
    if (a.slot.kind == res::DescriptorKind::UniformBuffer) {
      have->kind = res::DescriptorKind::UniformBuffer;
      have->uniform_block_bytes = a.slot.uniform_block_bytes;
      have->count = a.slot.count;
    }
  }
  std::string why;
  if (!res::validate_descriptor_slots(merged, &why)) {
    __android_log_print(ANDROID_LOG_ERROR, "MB",
                        "[MB][pipeline_slots] 合并后的槽位表不合法: %s", why.c_str());
    std::abort();
  }
#ifdef MB_DEBUG_PIPELINE_SLOTS
  for (const res::DescriptorSlot& m : merged) {
    std::fprintf(stderr, "[MB][dbg_slots] set=%u binding=%u kind=%d count=%u block=%u stage=0x%x\n",
                 m.set, m.binding, static_cast<int>(m.kind), m.count, m.uniform_block_bytes,
                 m.stage_mask);
  }
#endif
  return merged;
}

// 一条管线里被迁到 UBO 的那个**单一块**的尺寸（字节）。
//
// 数字一律取自反射的 `uniform_block_bytes`，不写死：C++ 侧要是自己算一遍
// std140，就又多了一份真值，而这份真值错了不会编译报错 —— 后端的
// `bytes_used < uniform_block_bytes` 才是那道真防线。
//
// 找不到 / 不是 UniformBuffer 槽 / 块大小为 0 全部 abort：
// 这三个都是"shader 与管线描述不同步"的形态，此时继续跑只会得到
// 一个"绑上去但读不到"的 UBO。
res::u32 pipeline_uniform_block_bytes(const std::vector<res::DescriptorSlot>& slots,
                                      res::u32 set, res::u32 binding) {
  for (const res::DescriptorSlot& s : slots) {
    if (s.set != set || s.binding != binding) continue;
    if (s.kind != res::DescriptorKind::UniformBuffer || s.uniform_block_bytes == 0) {
      __android_log_print(ANDROID_LOG_ERROR, "MB",
                          "[MB][pipeline_slots] set=%u binding=%u 不是非空 UBO 槽位"
                          "(kind=%d, block=%u 字节)",
                          set, binding, static_cast<int>(s.kind), s.uniform_block_bytes);
      std::abort();
    }
    return s.uniform_block_bytes;
  }
  __android_log_print(ANDROID_LOG_ERROR, "MB",
                      "[MB][pipeline_slots] set=%u binding=%u 没有在反射槽位表里声明",
                      set, binding);
  std::abort();
}

// t34 B：把一帧常量搬进 Uniform 缓冲并绑到指定槽位。
//
// 契约（读 vulkan_command.cpp 的实现得出，不是猜的）：
//   - 写的是**当前 in-flight 帧**那一份描述符集，同一帧内同管线的 draw 共享它 ——
//     所以调用方必须是"每帧一次"，逐 draw 变化会被静默覆盖；
//   - 块大小下限按反射校验（bytes_used < uniform_block_bytes → Invalid），
//     所以缓冲按 16 字节倍数上取，覆盖 std140 的尾部对齐（{vec2}: 8 → 16）；
//   - 缓冲必须 BufferUsage::Uniform，且先 reserve_pages(Uniform)（独立的桶，
//     给 Vertex 预取过页不算数）。
//
// 缓冲以 unique_ptr 出参交出：命令流只记句柄，必须活到 submit 之后。
res::Status bind_frame_ubo(res::ICommandList& cmd, res::u32 binding, const void* data,
                           std::size_t bytes, dev::IRenderDevice& device,
                           std::unique_ptr<res::IBuffer>* owner) {
  res::IMemoryAllocator* alloc = device.memory_allocator();
  if (alloc == nullptr) return res::Status::Invalid("UBO: 设备没有内存分配器");
  // 【t52 修显存泄漏】本函数每帧调用。原先无条件 reserve_pages(Uniform, 1)：
  // 每调用一次就新建一张 64 MiB 设备页，而 trim() 全仓无人调用、页永不回收，
  // 真机实测累计到 61 张 = 4.0 GB，桶内实际占用 0 KB。
  // 一张 64 MiB 页能装几十万个 16 B 的 UBO，桶里已有页就不再预取。
  if (alloc->page_count(res::MemoryKind::Uniform) == 0) {
    if (auto rs = alloc->reserve_pages(res::MemoryKind::Uniform, 1); !rs.ok()) return rs;
  }
  const std::size_t size = (bytes + 15u) & ~static_cast<std::size_t>(15u);
  std::vector<unsigned char> buf(size, 0u);
  std::memcpy(buf.data(), data, bytes);

  // 【t52 修泄漏】原先每帧 create_buffer 一个新 UBO 对象：对象一换，它内部的
  // 持久 staging 缓冲也跟着重建，于是每帧仍要新分配一张 staging 图像页
  // （回归用例实测 8 帧 +8 次分配）。改成复用调用方持有的那块，尺寸够就只重写。
  // 单队列上 flush_pending() 内部 submit + wait 排在前一帧已提交的绘制之后，
  // 复写安全（SketchSession::record_draw 早就是这个模式）。
  if (*owner == nullptr || (*owner)->size() < size) {
    res::BufferDesc bd;
    bd.size = static_cast<res::u32>(size);
    bd.usage = res::BufferUsage::Uniform;
    auto b = device.create_buffer(bd);
    if (!b.ok()) return b.status();
    *owner = std::move(b.value());
  }
  if (auto us = (*owner)->upload(buf.data(), size); !us.ok()) return us;
  (*owner)->flush_pending();
  if (auto bs = cmd.bind_uniform_buffer((*owner)->id(), binding); !bs.ok()) return bs;
  return res::Status::Ok_();
}

// 从 shader 反射拿顶点布局，并**当场**用调用方声明的结构体真值对账。
//
// ★ 失败策略：响亮，但**不杀进程**。
//
//   主检出的这一版曾经是 std::abort()。理由是"猜一个默认布局继续跑会把画面
//   画错且零报错"—— 那一条仍然成立，所以这里**绝不降级成一个看起来能用的
//   布局**。但 abort 的代价被低估了：它把整个宿主进程带走。
//     · 测试进程里，一条误配（例如把模块名写成 "scene" 而 cubeVS 其实住在
//       "debug"）会让**后面所有用例的结果全部丢失** —— 一次 abort 换来的是
//       "不知道还有没有别的问题"，而且 [vk-ERROR] 计数那道假绿闸门也跟着失效
//       （测试没跑到底，计数天然为 0）。
//     · Android 上，abort 是一次 native crash，日志里只剩一帧栈，业务侧已经
//       加载好的东西全部丢失。
//
//   所以改成：把完整原因写进日志（字段名/offset/宽度/stride 全在里面），
//   然后返回**空布局**。调用方的后续行为与"这个管线没有顶点输入"一致 ——
//   建管线时 Vulkan 会直接拒绝（缺 Location 0..N 的 Input-07904），
//   那是一条确定性、可归因、且**不影响其他用例**的失败；
//   而"空布局恰好也正确"的入口（几何由 SV_VertexID 生成）本来就不需要它。
//
//   为什么空布局是安全的兜底而不是"静默降级"：能走到这里的都是**反射已经失败**
//   的路径。空布局不可能让一条本该成功的管线悄悄跑起来 —— 它会缺 attribute，
//   Vulkan 必然拒绝。错误一样响，只是不再拖死进程。
//
//   想在测试里把这种误配变成硬失败：看日志里的 [MB][vertex_layout] 关键字，
//   或断言 make_vertex_layout 本身成功（那才是契约检查的正确位置）。
//
// 【结构体声明由调用方给，不用固定的那一份】
// 合并 t1 时这里一度改成无参、内部固定取 vertex_struct_decl()。那等于假设
// 全项目只有一种 CPU 顶点形状，而这不是事实：cube 走 debug::cubeVS（见
// cube_struct_decl），model/pbr 走 scene::l3SceneVS / pbr::pbrSceneVS
// （见 vertex_struct_decl）。硬编码成一份 declaration 会让其中一条必然失败 ——
// 这正是 t27 修的 "shader 声明 3 个属性，结构体声明 4 个字段"。
//
// 【t31：single_binding_only 参数已删除】
// 它曾经让 model_pipeline_desc 只保留 binding 0，理由写得很有说服力
// （"这条路径只绑 binding 0，声明了 binding 1 却没绑 = 未定义行为"）。
// 但前提是错的：kL3SceneVS 的 SPIR-V **无条件**读 i.inModel0..3 / i.inBaseColor /
// i.inMaterial / i.inMaterial2（location 8..14）。把这些流从布局里滤掉，
// 不是"少声明一条用不到的流"，而是**声明了有、布局里没有** ——
// 正是 VUID-VkGraphicsPipelineCreateInfo-Input-07904 的触发条件，
// 而且是每个 location 一条，一次报 7 条。
// 正确解法是让布局与产物一致、把那条流真绑上（见 ensure_model_instance），
// 不是继续在布局侧删东西。参数随之失去唯一使用者，删掉而不是留个默认 false。
res::VertexLayout reflected_vertex_layout(const res::reflect::EntryKey& key, res::u32 binding,
                                          const res::reflect::StructDecl& decl) {
  auto layout = res::reflect::make_vertex_layout(key);
  if (!layout.ok()) {
    __android_log_print(ANDROID_LOG_ERROR, "MB",
                        "[MB][vertex_layout] 反射产出顶点布局失败（入口 %s）: %s",
                        res::reflect::describe_key(key).c_str(),
                        layout.status().message.c_str());
    return res::VertexLayout{};
  }
  const res::Status v = res::reflect::validate_vertex_layout(key, binding, decl);
  if (!v.ok()) {
    // 这条消息本身就是"哪里对不上"的完整答案：字段名、offset、宽度、stride 全在里面。
    __android_log_print(ANDROID_LOG_ERROR, "MB",
                        "[MB][vertex_layout] C++ 结构体与反射契约不一致（入口 %s 绑定 %u）: %s",
                        res::reflect::describe_key(key).c_str(), binding, v.message.c_str());
    return res::VertexLayout{};
  }
  res::VertexLayout out = layout.value();
  if (const res::Status shape = res::reflect::validate_vertex_layout_shape(out, "reflected_vertex_layout");
      !shape.ok()) {
    __android_log_print(ANDROID_LOG_ERROR, "MB",
                        "[MB][vertex_layout] 过滤后的布局形状非法（入口 %s）: %s",
                        res::reflect::describe_key(key).c_str(), shape.message.c_str());
    // 与本函数另外两处失败同口径：返回空布局交给 Vulkan 确定性拒绝，不 abort
    // 拖死整个宿主进程。半成品布局绝不能往回传 —— 它形状已判非法。
    return res::VertexLayout{};
  }
  return out;
}

// 立方体管线：顶点布局与模型/PBR **完全同一条** 48 字节流。
//
// 【唯一改动的历史坑：模块名】
// 这条 desc 的顶点布局来自反射，而反射查询的三元组里 module 必须写对。
// kCubeVS/kCubeFS 属于 **debug** 模块（见 magicblocks_shader_reflection.h 里
// `inline constexpr Entry kCubeVS{"debug", "kCubeVS", "cubeVS", "vertex", ...}`），
// 不是 scene。写成 "scene" 时 find_entry 直接失败，而 reflected_vertex_layout
// 的策略是 fail-loud（std::abort()）—— 于是**任何**碰 cube/model/pbr_pipeline_desc
// 的调用（包括不起设备、只断言描述符槽位的单元测试）都会把整个进程 abort 掉，
// 连 gtest 的汇总都打不出来，看起来像"测试框架挂了"而不是"布局契约坏了"。
//
// 布局内容保持 48 字节 primitives::Vertex 不变：cube.frag 认的是这条流，模型与
// PBR 也共用它，两条流并存正是"三角面片全炸"的温床（见下方历史注释）。
res::PipelineDesc cube_pipeline_desc(res::u32 samples, bool with_depth) {
  res::PipelineDesc desc;

  // 【布局：48 字节 primitives::Vertex（4 属性）】
  //
  // 格式由 shader 决定，不由 C++ 偏好决定。kCubeVS 的输入契约（debug.slang）是
  //   location 0 / float3      / inPosition（offset 0，12B）
  //   location 1 / float3      / inNormal  （offset 16，12B）
  //   location 2 / UByte4Norm  / inColor   （offset 32， 4B）
  //   location 3 / float2      / inUv      （offset 36， 8B）
  // stride 48 == sizeof(primitives::Vertex)。
  //
  // 【2026-11-17：立方体与模型统一到同一个顶点格式】
  //   曾经 cube 用 36B（pos/nrm/col 全 float）、模型/PBR 用 48B，两条流并存。
  //   「48B 单一流」当时没做成，是因为 **cubeVS 的 SPIR-V 只声明 3 个属性** ——
  //   shader 侧没跟上，强行摊成 48B 就必然对不上（对账失败 → 布局为空）。
  //   现在 shader 侧补齐到 4 属性（cube.vert + debug.slang 同步），C++ 侧
  //   随之改成 prim::Vertex：两侧同一步长，单一流才真正成立。
  //
  //   这条历史值得留着：错配方向不分正反都致命 ——
  //     · 48B 数据 + 36B 布局 → 从第二个顶点起逐字段错位，三角形炸成尖刺；
  //     · 36B 数据 + 48B 布局 → 同一类错位，只是反向。
  //   两种情况 Vulkan 都**零报错**（它只按 stride 算偏移，不校验语义）。
  // 【布局不再手写】数字（location / format / offset）以前是照 .slang 源码抄的。
  // 抄错了不会编译报错，只会让"从第二个顶点起每个字段都错位"：
  // 立方体炸成尖刺，而 Vulkan 零报错（它只按 stride 算偏移，不校验语义）。
  // l3SceneVS 的实例参数就踩过这个坑 —— 源码写 4..10，slangc 实际给 8..14。
  // 现在 location / format / stride 全部来自反射产物，offset 来自 offsetof，
  // 两者在 reflected_vertex_layout 里对账，对不上就返回空布局并写日志（见该函数的注释）。
  //
  // 【键必须是 kCubeVSKey，不是任何手写的 scene 模块键】
  // cubeVS 的反射入口落在 **debug** 模块里（magicblocks_shader_reflection.h：
  // 模块 debug / 符号 kCubeVS / 入口 cubeVS / 阶段 vertex）。模块名写成 scene 时
  // make_vertex_layout 返回 Invalid（2026-11-14 真机开机崩就是这条）。
  // 而紧接着的 vs.spirv 取的是 kCubeVS、正确的 debug 模块产物：字节码与
  // 布局键必须指向同一个 shader，这里用同一个具名常量把二者绑死。
  // 反射表的模块名只有 debug/overlay/pbr/scene/sky 五个，写错不会有编译错误。
  //
  // 【只用 binding 0 是明确的，不是靠猜】kCubeVS 的反射产物只有一条顶点流
  // （stride 48 / 4 属性 / primitives::Vertex），没有实例流 —— 与 l3SceneVS
  // 的两条流不同。所以这里不需要 reflected_vertex_only_layout 去裁剪。
  desc.vertexLayout = reflected_vertex_layout(kCubeVSKey, 0, cube_struct_decl());

  res::ShaderModule vs;
  vs.stage = res::ShaderStage::Vertex;
  vs.spirv = reinterpret_cast<const std::uint8_t*>(magicblocks::shaders::kCubeVS);
  vs.size_bytes = magicblocks::shaders::kCubeVSSize;
  vs.entry_point = magicblocks::resources::reflect::entry_point_name_for_symbol("kCubeVS");

  res::ShaderModule fs;
  fs.stage = res::ShaderStage::Fragment;
  fs.spirv = reinterpret_cast<const std::uint8_t*>(magicblocks::shaders::kCubeFS);
  fs.size_bytes = magicblocks::shaders::kCubeFSSize;
  fs.entry_point = magicblocks::resources::reflect::entry_point_name_for_symbol("kCubeFS");

  desc.stages.push_back(vs);
  desc.stages.push_back(fs);
  // 【深度状态必须与 render pass 的附件一致】
  //
  // 交换链图像本身不带深度附件（VkSwapchainCreateInfoKHR 不允许声明），但
  // VulkanSwapchain 现在会**给每张交换链图另建一张深度图**
  // （见 vulkan_swapchain.cpp 的 create_swapchain_objects + depth_images_），
  // 所以上屏路径的 pass 是有深度附件的。管线必须跟随打开深度测试/写入，
  // 否则"管线带/不带深度附件"与 pass 不一致 → Vulkan 把绘制命令**静默丢弃**：
  // 不报错、不崩溃，屏幕只剩清屏色（OBJ 模型"深度错乱/看不见"就是这个症状）。
  //
  // 三处必须同口径，现已全部到位：
  //   1) VulkanSwapchain 为每张图建深度图，并暴露 has_depth() 探针；
  //   2) rebuild_pipeline_for_swapchain 里 shape.has_depth = swapchain_->has_depth()；
  //   3) 这里让 depthTest/depthWrite 跟随同一个 has_depth 真值。
  // 只改其中一处的症状分别是"静默不画"和"面互相穿透/深度错乱"。
  desc.depth.depthTest = with_depth;
  desc.depth.depthWrite = with_depth;
  desc.depth.depthOp = res::CompareOp::Less;
  // 背面剔除关闭（按需求显式关掉，不依赖 RasterState 的默认值）。
  //
  // 注意：这不是性能开关，反而是**多一点**开销（背面三角形要进光栅化再被
  // 深度测试挡掉）。OBJ 模型的三角形绕序来自第三方导出器，不保证与引擎的
  // FrontFace::CounterClockwise 一致；开背面剔除时，绕序反了的模型会整片消失。
  // 关掉它可以让任意绕序的模型都正常显示，代价由深度测试兜底。
  desc.raster.cull = res::CullMode::None;
  // t31 B：push constant 全量迁到 UBO。块由 shader 的 `[[vk::binding(0,0)]]`
  // 声明，槽位表直出反射（不手写 binding 号、不手写块大小）。
  //
  // push_constant_bytes = 0 是**结论**而不是省事：产物里 cubeVS 的块已经不是
  // push constant 了，留一个没人推的数字只会让
  // VUID-vkCmdPushConstants-offset-01796 那一族继续有落脚点。
  desc.push_constant_bytes = 0;
  desc.sampled_texture_slots = 0;
  desc.descriptorSlots = reflected_pipeline_slots({kCubeVSKey, kCubeFSKey});
  // 管线的采样数**必须**与交换链 render pass 的采样数逐项相同,否则
  // create_pipeline_for_shape 会直接拒绝(形状 samples=4 与 desc samples=1 不一致)。
  // 以前这里漏了赋值 → 恒为 1 → 开 ×4 必然建管线失败。
  desc.samples = samples;
  return desc;
}

// 模型专用管线：顶点布局必须与 primitives::mesh_vertex_layout() 逐字节一致。
//
// 这里曾经直接复用 cube_pipeline_desc()，而内置立方体的 Vertex 是 36 字节
// （pos3 + nrm3 + col3 全 float），模型网格的 Vertex 是 **48 字节**
// （pos3 + pad / nrm3 + pad / color ubyte4norm + uv2 + pad，见 mesh.h）。
// 用 36 字节的 stride 去读 48 字节的数据，第二个顶点就起在错位的字节上，
// 于是兔子的每个三角形都散成互不相连的碎片 —— 就是"三角形爆炸乱飞"。
//
// 颜色属性也被换了格式：模型是 RGBA8 归一化（location 2），不是 vec3。
// 模型没有颜色语义（loader 填白），着色器按法线明暗成灰白即可，但**格式和
// 偏移必须说对**，否则同样会读到邻居顶点的字节。
res::PipelineDesc model_pipeline_desc(res::u32 samples, bool with_depth) {
  res::PipelineDesc desc = cube_pipeline_desc(samples, with_depth);

  // 顶点布局同样由反射决定，并且**用的是另一个入口**（l3SceneVS）：模型管线
  // 与立方体管线现在吃同一份 48B 数据（cubeVS 经 t1 补齐 uv 后与 MeshVert 同形），
  // 但着色器入口不同，反射契约也可能不同 —— 各自独立校验，谁被改坏了就报谁。
  //
  // 【不再过滤 binding（t31）】这里曾经传 single_binding_only=true，理由是
  // "模型的绘制路径只绑 binding 0，实例流是 PBR 的职责"。那个理由在
  // **换字节码之后**就不成立了：l3SceneVS 无条件使用 i.*，实例流 8..14 是它
  // SPIR-V 的一部分。剥掉它 = 布局不覆盖 shader 声明的 location = 07904。
  //
  // 所以现在 binding 0 与 binding 1 都留在布局里，record_into 的 model 分支
  // 也必须真绑两块（见那里的 model_instance_buffer_）。
  desc.vertexLayout = reflected_vertex_layout(kL3SceneVSKey, 0, vertex_struct_decl());
  // ---- 字节码必须跟着布局一起换 ----
  //
  // 【t31 修的缺陷：VUID-VkGraphicsPipelineCreateInfo-Input-07904】
  //
  // 上面这一行把布局换成了 l3SceneVS 的反射产物（48B / 4 个属性 / location 0..3），
  // 但**字节码还是 cube_pipeline_desc 留下的 kCubeVS/kCubeFS**（36B / 3 个属性）。
  // 于是管线布局只声明了 location 0..2，而绑上去的顶点着色器要读 location 3（uv）：
  // 校验层逐管线报 07904「顶点着色器使用了管线布局未声明的 location」。
  //
  // 这一行以前是缺的，而且缺得很隐蔽 —— 因为模型**画得出来**。kCubeVS 只读
  // pos/normal/color 前三个位置，步长又由反射出的布局给（48B，是对的），
  // 所以前三个字段恰好读对，只有 uv 没人要。画面正常、帧率正常，唯一症状
  // 就是验证层那一串 07904。这正是"布局与字节码各说各话"能安静活下去的原因。
  //
  // 【为什么不是反过来把布局压成 3 属性/36B】
  //
  // 那条路是错的，且是历史事故的重演：这条管线画的是 mesh->vertex_buffer()，
  // 数据是 primitives::Vertex，**48 字节**（mesh_vertex_layout() 的 stride）。
  // 布局写成 36B，就是从第二个顶点起每个字段都错位 —— "兔子三角形爆炸乱飞"。
  // 按"管线跟着 .slang 走"的规矩，shader 早就声明了 4 个属性 48B，要改的是
  // 引擎侧绑错的那份字节码，不是把声明削到与错误字节码一致。
  //
  // pbr_pipeline_desc 在它自己那一段里已经 stages.clear() 后重推，所以这里
  // 换完不会影响 PBR —— 它本来就会覆盖。
  desc.stages.clear();
  {
    res::ShaderModule vs{};
    vs.stage = res::ShaderStage::Vertex;
    vs.spirv = reinterpret_cast<const std::uint8_t*>(magicblocks::shaders::kL3SceneVS);
    vs.size_bytes = magicblocks::shaders::kL3SceneVSSize;
    vs.entry_point = magicblocks::resources::reflect::entry_point_name_for_symbol("kL3SceneVS");
    desc.stages.push_back(vs);
  }
  {
    res::ShaderModule fs{};
    fs.stage = res::ShaderStage::Fragment;
    fs.spirv = reinterpret_cast<const std::uint8_t*>(magicblocks::shaders::kL3SceneFS);
    fs.size_bytes = magicblocks::shaders::kL3SceneFSSize;
    fs.entry_point = magicblocks::resources::reflect::entry_point_name_for_symbol("kL3SceneFS");
    desc.stages.push_back(fs);
  }

  // ---- push constant 大小也由反射决定，不沿用 cube 那一份 ----
  //
  // 两条 shader 恰好都是 128B（view_proj + 第二个 mat4），但那是**当前**的巧合，
  // 不是契约。沿用继承来的 sizeof(PushConstants) 等于让"cube 的 push 有多大"
  // 去决定"l3SceneVS 的 push 有多大"——将来 cubeVS 多一个字段，模型管线就会
  // 因为 push 装不下而建管线失败，报错却指向模型。改成按反射逐入口对账。
  // 【t34 B】l3SceneVS 的 128B 块已迁到 UBO（binding 0）。
  //
  // 上面那段"按反射逐入口对账 push 尺寸"的逻辑整体失效 —— 产物里已经没有
  // push 块，check_push_constants(key, 128) 必然失败。取而代之：
  //   - push_constant_bytes 归零（结论，不是省事）；
  //   - 槽位表由反射直出，块大小取 uniform_block_bytes 与 sizeof(PushConstants)
  //     逐项对账（这才是迁移后仍然要守的那条"两份真值必须相等"）。
  desc.push_constant_bytes = 0;
  desc.descriptorSlots = reflected_pipeline_slots({kL3SceneVSKey, kL3SceneFSKey});
  {
    const res::u32 model_ubo_bytes =
        pipeline_uniform_block_bytes(desc.descriptorSlots, 0, kSceneUboBinding);
    if (model_ubo_bytes != sizeof(PushConstants)) {
      std::fprintf(stderr,
                   "[MB][model_pipeline_desc] l3SceneVS 的 UBO 块是 %u 字节，"
                   "与 PushConstants(%zu) 不一致\n",
                   model_ubo_bytes, sizeof(PushConstants));
      std::abort();
    }
  }
  return desc;
}

// ---------------------------------------------------------------- PBR 管线
//
// PBR 管线与 model_pipeline_desc 的区别只有三处，但三处都必须说清楚：
//
//   ① 实例属性（binding 1）。PBR 的参数（base_color/roughness/metallic/emissive）
//      走**逐实例属性**而不是 push constant —— 这是 material.h 的设计表里
//      明确算过的那笔账：走 push constant 的话"换一个材质"= 一次 push + 一次 draw，
//      材质数直接等于 drawcall 数。走实例属性时同一 draw 里可以有任意多材质。
//      内置立方体本来不用实例属性，所以要给 PBR 补上 binding 1。
//
//   ② 命名描述符槽位表。PBR 片元要 3 张表（辐照度立方体、预滤波立方体、BRDF LUT），
//      这是 L1 的 PipelineDesc::descriptorSlots 存在的理由（X1 的
//      sampled_texture_slots 只能表达"一个 binding 里的 N 个 2D 纹理数组"，
//      表达不了"binding 1 是立方体、binding 2 是 2D"）。
//
//   ③ 混合与深度按材质来。不透明预设：不混合、写深度；玻璃：alpha 混合、不写深度。
//      两者是**不同的管线**（同 ShaderKey 不同 raster 会派生出不同管线），
//      所以 SceneRenderer 按当前材质是否透明分别缓存。
//
// 顶点布局与 model_pipeline_desc **完全相同**（48B primitives::Vertex）：
// 预设模型与 PBR 共用同一份网格数据，切材质只换管线不换几何。
res::PipelineDesc pbr_pipeline_desc(res::u32 samples, bool with_depth, bool transparent) {
  // 从模型管线起步：顶点布局（binding 0 的 48B Vertex）已经在里面了。
  res::PipelineDesc desc = model_pipeline_desc(samples, with_depth);

  // ---- ② 整个顶点布局改由**反射**产出，不再手写 location/offset/stride ----
  //
  // 旧写法是手工敲一串 `attr(4, ..., Float4, offsetof(...))`，注释写着"与
  // shaders/pbr_scene.vert 的 location 4..10 逐项对应"。它是**错的**，而且错得
  // 无声：
  //
  //   Slang 编译多参数 vertex entry point 时无视 `[[vk::location]]`，按参数
  //   顺序累积分配。`pbrSceneVS(MeshVert v, InstAttr i)` 里 MeshVert 有 4 个
  //   字段，于是 InstAttr 首字段从 4 被推到 8，整条实例流 4..10 → 8..14。
  //
  //   手写 4..10 → 引擎把 112B InstanceAttribs 填在 location 4..10，驱动按
  //   SPIR-V 在 8..14 取 → shader 读到的 model 矩阵是邻位垃圾 → 顶点全被投影
  //   到画面外 → **空图**。管线创建成功、提交成功、验证层一句话都不报。
  //
  // 现在从烘焙契约直接生成：location / format / offset / stride / instanced
  // 全部来自反射，`make_vertex_layout` 内部还会过 `validate_vertex_layout_shape`。
  // 源里写 4 而产物是 8 时，这里自然跟着产物走，不会再分叉。
  {
    // 与 cube/model 两条管线走**同一个**校验入口：布局来自反射，offset/宽度
    // 来自 offsetof(struct Vertex)，对不上就 abort。
    //
    // 这里以前只调 make_vertex_layout（不校验 C++ 侧），于是"反射说 location 3
    // 是 float2 @ 40，而 C++ 把 uv 挪到了别处"这种事不会被发现 —— 布局本身
    // 自洽，只是它描述的不是我们实际喂进去的那份数据。
    // 这里**不**过滤 binding：PBR 真的同时绑 binding 0（逐顶点 48B）
    // 和 binding 1（逐实例 112B），见 record_into 的 pbr 分支两处
    // bind_vertex_buffer。所以实例流必须留在布局里。
    desc.vertexLayout = reflected_vertex_layout(kPbrSceneVSKey, 0, vertex_struct_decl());
  }

  // ---- 着色器 ----
  desc.stages.clear();
  {
    res::ShaderModule vs{};
    vs.stage = res::ShaderStage::Vertex;
    vs.spirv = reinterpret_cast<const std::uint8_t*>(magicblocks::shaders::kPbrSceneVS);
    vs.size_bytes = magicblocks::shaders::kPbrSceneVSSize;
    vs.entry_point = magicblocks::resources::reflect::entry_point_name_for_symbol("kPbrSceneVS");
    desc.stages.push_back(vs);
  }
  {
    res::ShaderModule fs{};
    fs.stage = res::ShaderStage::Fragment;
    fs.spirv = reinterpret_cast<const std::uint8_t*>(magicblocks::shaders::kPbrSceneFS);
    fs.size_bytes = magicblocks::shaders::kPbrSceneFSSize;
    fs.entry_point = magicblocks::resources::reflect::entry_point_name_for_symbol("kPbrSceneFS");
    desc.stages.push_back(fs);
  }

  // ---- 2) 命名槽位表（IBL 三组表，共 7 个 binding）----
  //
  // 【改由反射直出，不再手写 7 条】手写表的性质和顶点布局手写完全一样：
  // 它是"我认为 shader 声明了这几个 binding"的第二个真值，会和产物漂移。
  // 漂移后的症状是**绑定号错位**——SSAO/IBL 的某张图落到别的槽位上，
  // 画面是"金属反射出一片与背景无关的颜色"或"BRDF 项全黑"，而
  // Vulkan 只会在验证层里报一句 binding 不存在的警告（甚至不报，因为
  // 描述符集按 layout 建、按 layout 绑，错位完全合法）。
  //
  // 反射表里 `uPrefiltered` 是一条 `set=0 binding=1 count=5`；L1 的
  // DescriptorSlot **用 count 承载数组长度**，所以它到这里仍然是一条槽位
  // （binding 1 / count 5），不会展开成 binding 1..5 五条。
  //
  // 这里曾经写的是「L1 的 DescriptorSlot 没有数组概念，展开由 L1 统一负责」，
  // 那句话是**错的**，而且错得很典型：shader 里声明的是一个 5 元素数组，
  // 展开成 5 个不相干的 binding 是在**改写 shader 的事实**；展开之后每条
  // descriptorCount 仍是 1，VUID-VkGraphicsPipelineCreateInfo-layout-07991
  // 照样报（数组大小 5 ≠ descriptorCount 1）—— 那只是把错误从「没表达数组」
  // 搬到了「表达成了别的东西」。
  desc.sampled_texture_slots = 0;  // 与 descriptorSlots 互斥（L1 校验会拒绝同时非空）
  desc.descriptorSlots.clear();
  // 【t34 B】改成 **管线级**合并表：FS 的 7 条采样槽 + VS/FS 各一条 UBO。
  //
  // 必须合并 VS 与 FS：descriptor set layout 是管线级的，两阶段共用同一份。
  // 只取 FS 的话，VS 的 pbrSceneVSpc（binding 0）就不在 layout 里 —— 绑不上，
  // 或绑到了 FS 的 irradiance 立方体槽位上（静默错值）。
  //
  // t1 合并时这里一度回到"只取 pbr::pbrSceneFS/fragment 一张表"的老写法。
  // 那是**退步**：少合并 VS 会让 binding 0 掉出 layout，正是上面那条 07991 的
  // 温床。故保留主检出的管线级合并。
  desc.descriptorSlots = reflected_pipeline_slots({kPbrSceneVSKey, kPbrSceneFSKey});

  // 逐项与"渲染器实际会去绑的槽位"对账。这张期望表是**下游约定**
  // （record_pbr_scene 里用的 kPbrBinding* 常量），它和反射是两条独立来源 ——
  // 两边比上了才说明"shader 声明的位置"与"引擎绑定的位置"是同一个。
  // 少了这一步，反射槽位表就算正确，绑定代码仍可能照旧写死在错位置，
  // 而两边都很"自洽"。
  //
  // 【t34 B】表里现在多一条 binding 7 的 UniformBuffer —— 它是本项从 push
  // constant 迁过来的 FS 块。VS 的块在 binding 0，**不在**这张表里：它属于
  // 另一条入口（pbrSceneVS），由下面的 reflected_pipeline_slots 并入管线级布局。
  {
    struct Expect {
      res::u32 binding;
      res::DescriptorKind kind;
      res::u32 count;  // 数组长度：一张表里有几个元素，就是 shader 里 [N] 的 N
    };
  // 期望表按 **shader 声明**写，一条一个 binding —— 不按「渲染器要绑几次」展开。
  // 后者是执行细节（每级粗糙度绑一次），前者才是契约。
  //
  // 2026-12-01：0..8 每条 binding 只有一种类型（见 scene_renderer.h 的
  // kPbrBindingIrradiance）：辐照度从 binding 0 挪到 8，因为目标真机
  // Mali-G57 不支持 VK_EXT_mutable_descriptor_type，"同号两类型"建不出管线。
  std::vector<Expect> want;
  want.push_back({kPbrVsUboBinding, res::DescriptorKind::UniformBuffer, 1});
  for (res::u32 i = 0; i < kPbrPrefilterLevels; ++i) {
    want.push_back({kPbrBindingPrefilteredBase + i, res::DescriptorKind::Cube, 1});
  }
  want.push_back({kPbrBindingBrdfLut, res::DescriptorKind::Texture2D, 1});
  want.push_back({kPbrFsUboBinding, res::DescriptorKind::UniformBuffer, 1});
  want.push_back({kPbrBindingIrradiance, res::DescriptorKind::Cube, 1});
  if (want.size() != desc.descriptorSlots.size()) {
    std::fprintf(stderr,
                 "[MB][pbr_pipeline_desc] 描述符槽位数量对不上：反射 %zu 个，绑定侧约定 %zu 个\n",
                 desc.descriptorSlots.size(), want.size());
    std::abort();
  }
  for (std::size_t i = 0; i < want.size(); ++i) {
    // 反射表**不保证**按 binding 号排序（描述符按声明顺序出现，常量块往往在最前），
    // 所以按 (set,binding) 查，不按下标比。
    const res::DescriptorSlot* got = nullptr;
    for (const res::DescriptorSlot& s : desc.descriptorSlots) {
      if (s.set == 0 && s.binding == want[i].binding) {
        got = &s;
        break;
      }
    }
    if (got == nullptr) {
      std::fprintf(stderr,
                   "[MB][pbr_pipeline_desc] 绑定侧约定 set=0 binding=%u 在反射里找不到\n",
                   want[i].binding);
      std::abort();
    }
    // count 也要比：只看 set/binding/kind 的话，"数组长度被写成 1"这种错
    // 完全查不出来，而它正是 07991 的成因 —— 那条验证层消息报的是
    // 「shader 里数组有 5 个元素，layout 里 descriptorCount 只有 1」。
    if (got->kind != want[i].kind || got->count != want[i].count) {
      std::fprintf(stderr,
                   "[MB][pbr_pipeline_desc] 描述符槽位 binding=%u 对不上：反射 {set=%u,binding=%u,"
                   "kind=%d,count=%u}，绑定侧约定 {set=0,binding=%u,kind=%d,count=%u}\n",
                   want[i].binding, got->set, got->binding, static_cast<int>(got->kind),
                   got->count, want[i].binding, static_cast<int>(want[i].kind), want[i].count);
      std::abort();
    }
  }
  }
  // ---- ③ 混合与深度 ----
  desc.blend.enabled = transparent;
  desc.depth.depthTest = with_depth;
  // 透明不写深度：否则玻璃会挡住它后面本来应该透出来的东西。
  desc.depth.depthWrite = with_depth && !transparent;
  desc.depth.depthOp = res::CompareOp::LessOrEqual;
  desc.raster.cull = res::CullMode::None;  // 与模型管线同口径（绕序来自第三方导出器）

  // 【t34 B】pbr 的 112B 块已迁到 UBO。
  //
  // 两个阶段各一块，且必须落在**不同** binding 上（VS=0 / FS=7）：
  // descriptor set layout 是管线级的，同号会被两个不同块抢占。
  // 槽位表由反射直出，块大小与 sizeof(PbrPushConstants) 逐项对账。
  desc.push_constant_bytes = 0;
  desc.descriptorSlots = reflected_pipeline_slots({kPbrSceneVSKey, kPbrSceneFSKey});
  {
    const res::u32 vs_bytes =
        pipeline_uniform_block_bytes(desc.descriptorSlots, 0, kPbrVsUboBinding);
    const res::u32 fs_bytes =
        pipeline_uniform_block_bytes(desc.descriptorSlots, 0, kPbrFsUboBinding);
    if (vs_bytes != sizeof(PbrPushConstants) || fs_bytes != sizeof(PbrPushConstants)) {
      std::fprintf(stderr,
                   "[MB][pbr_pipeline_desc] pbr 的 UBO 块是 VS=%u / FS=%u 字节，"
                   "与 PbrPushConstants(%zu) 不一致\n",
                   vs_bytes, fs_bytes, sizeof(PbrPushConstants));
      std::abort();
    }
  }
  desc.samples = samples;
  return desc;
}

SceneRenderer::~SceneRenderer() {
  // 【t52 D13 窗口 A】detach 之前必须先把在飞的帧等干净。
  //
  // 原来这里是 detach_surface() → device_.reset()，中间**一次等待都没有**。
  // 而 detach_surface() 一进去就 swapchain_.reset()，紧接着 release_window()
  // 把 ANativeWindow 还掉；如果这时 `mb-render` 正卡在 QueuePresentKHR 里等
  // BufferQueue 的 fence（真机冷启动 + MSAA4 + 2160x1440 能等数秒），它手上那张
  // surface 就已经被我们自己释放了 —— 崩溃点正好落在
  // Fence::waitForever ← BufferQueueProducer::queueBuffer ← Surface::queueBuffer
  // ← QueuePresentKHR ← present_current（D13 的栈）。
  //
  // 宪法：waits 只在销毁路径出现 —— 这里正是销毁路径，允许等。
  // 用设备自己的 drain（等在飞帧的 fence）而不是 vkDeviceWaitIdle：粒度更准。
  if (device_) device_->wait_idle();
  detach_surface();
  device_.reset();
}

bool SceneRenderer::init(std::string* err) {
  auto fail = [&](const std::string& m) {
    if (err) *err = m;
    last_error_ = m;
    return false;
  };

  dev::DeviceDesc dd;
  dd.app_name = "MagicBlocksPad";
  dd.enable_validation = false;
  // pad 上是真实的 Mali GPU —— 不能用软件光栅筛选。

  auto dr = dev::create_render_device(dd);
  if (!dr.ok()) return fail("创建设备失败: " + dr.message());
  device_ = dr.take();

  if (!create_resources(err)) return false;

  // ==========================================================================
  // 默认 IBL 在这里就绪 —— **必须早于 attach_surface**
  // ==========================================================================
  //
  // 为什么时序这么关键(这个 bug 不报错,只表现为"默认环境像没生效"):
  //   attach_surface → rebuild_pbr_pipelines() 开头有一句
  //     if (ibl_irradiance_ == nullptr || ibl_brdf_lut_ == nullptr ||
  //         ibl_prefiltered_.empty()) return true;      // 直接返回,不建管线
  //   也就是说 IBL 没就绪时 PBR 管线**根本不会被创建**。之后 record_into 里
  //   pbr_ready() 为假 → 画面一路落到 cube.frag 老通路。用户看到的还是老画面,
  //   而任何日志里都不会出现错误。
  //   所以"先建默认 IBL、再 attach"是这条链唯一的正确顺序。
  //
  // 顺序上 BRDF LUT 先建:它是环境无关的纯函数,且 build_ibl_brdf_lut 是全套
  // 预计算里最贵的一段(本机 Release 实测 256² 约 6.1 秒)。以前它被放在
  // set_sky_box 里,于是**每换一次天空盒**都要重算一份逐字节相同的结果 ——
  // 真机 19.7 秒的等待里有约三分之一花在这上面。现在它只在进程启动时算一次。
  if (!create_brdf_lut_once(err)) return false;
  if (!create_neutral_ibl(err)) return false;

  if (!init_material_and_scene(err)) return false;

  return true;
}

bool SceneRenderer::create_resources(std::string* err) {
  auto fail = [&](const std::string& m) {
    if (err) *err = m;
    last_error_ = m;
    return false;
  };

  // 只产出一份顶点数据：36 字节，与 kCubeVS 的反射契约（stride 36 / 3 属性）
  // 逐字节对齐。为什么是 36 而不是 48，见 build_cube_vertices 的长注释。
  const std::vector<Vertex> verts = build_cube_vertices();
  const std::vector<std::uint32_t> inds = build_indices();

  // 分配器的桶不会自动长页，必须显式预取（L1 既定契约）。
  res::IMemoryAllocator* alloc = device_->memory_allocator();
  for (res::MemoryKind kind :
       {res::MemoryKind::Vertex, res::MemoryKind::Index, res::MemoryKind::Staging}) {
    if (auto s = alloc->reserve_pages(kind, 1); !s.ok()) {
      return fail("预取内存页失败: " + s.message);
    }
  }

  // 顶点缓冲：按 36 字节/顶点分配，与 build_cube_vertices 的产出严格一致。
  // **不要用 sizeof(prim::Vertex) 算这里** —— 那是 48，会把 24 个 36 字节顶点
  // 按 48 字节的步长读，正是"三角形炸成尖刺且零报错"的注入口。
  res::BufferDesc vbd;
  vbd.size = verts.size() * sizeof(Vertex);
  vbd.usage = res::BufferUsage::Vertex;
  auto vb = device_->create_buffer(vbd);
  if (!vb.ok()) return fail("创建顶点缓冲失败: " + vb.message());
  vertex_buffer_ = vb.take();
  if (auto s = vertex_buffer_->upload(verts.data(), vbd.size); !s.ok()) {
    return fail("上传顶点失败: " + s.message);
  }
  vertex_buffer_->flush_pending();  // upload() 只是入队，必须 flush

  // 索引缓冲
  res::BufferDesc ibd;
  ibd.size = inds.size() * sizeof(std::uint32_t);
  ibd.usage = res::BufferUsage::Index;
  auto ib = device_->create_buffer(ibd);
  if (!ib.ok()) return fail("创建索引缓冲失败: " + ib.message());
  index_buffer_ = ib.take();
  if (auto s = index_buffer_->upload(inds.data(), ibd.size); !s.ok()) {
    return fail("上传索引失败: " + s.message);
  }
  index_count_ = static_cast<std::uint32_t>(inds.size());
  index_buffer_->flush_pending();

  // 【这里曾经把立方体包成 ILoadedModel（cube_model_），现已删除】
  //
  // 那段代码创建了 cube_model_，然后**从任何地方都没有再读过它** ——
  // record_into 的绘制分支只认 model_（由 load_model 赋值），cube 的兜底
  // 通路走 pipeline_。它唯一的作用是把顶点数据又摊成一份 48 字节的
  // prim::Vertex（prim::MeshData::vertices 的类型），逼着 vertex_buffer_
  // 必须按 48B 分配，于是 36B 的 kCubeVS 永远喂不进去。
  //
  // 也就是说：**它是一条从未运行、却在暗中把顶点格式钉死在 48B 的死路。**
  // 删掉它，cube 的顶点流才能回到 shader 真正要求的 36B。
  // 顺带：wrap_mesh_as_loaded_model 这个包装函数也随之失去唯一调用者（见上）。

  // 管线(attach 之前的初始管线永远是 1x:此时还没有交换链)
  auto pr = device_->create_pipeline(cube_pipeline_desc(1, false));
  if (!pr.ok()) return fail("创建管线失败: " + pr.message());
  pipeline_ = pr.take();
  pipeline_hash_ = pipeline_->hash();

  // 【t52 t19】资源建完的时刻打一份 VMA 真账本。这是回答"4 GB 归谁"的第二个采样点：
  // 它比交换链更早（此时还没有任何 MS/深度图），两者的差就是交换链贡献的部分。
  if (auto* paging = dynamic_cast<backend::VulkanPagingAllocator*>(alloc)) {
    paging->log_vma_stats("create_resources");
  }

  return true;
}

bool SceneRenderer::init_material_and_scene(std::string* err) {
  auto fail = [&](const std::string& m) {
    if (err != nullptr) *err = m;
    last_error_ = m;
    return false;
  };
  if (!device_) return fail("init_material_and_scene: 设备未初始化");

  // 1) 材质表：set_material_* 与 set_scene_items 的唯一来源。
  material_table_owner_ = prim::create_material_table();
  if (material_table_owner_ == nullptr) {
    return fail("init_material_and_scene: 创建材质表失败");
  }
  material_table_ = material_table_owner_.get();
  const prim::MaterialDesc default_material = prim::default_material_desc();
  auto slot = material_table_->intern(default_material);
  if (!slot.ok()) {
    return fail("init_material_and_scene: 注册默认材质失败: " + slot.message());
  }
  preview_material_slot_ = slot.value();
  material_cache_ = default_material;

  // 2) 内置立方体的 PBR 版本（48B primitives::Vertex，与 model/pbr 管线同一契约）。
  auto factory = prim::create_mesh_factory();
  if (factory == nullptr) return fail("init_material_and_scene: 创建网格工厂失败");
  prim::MeshData data = factory->cube();
  if (data.vertices.empty() || data.indices.empty()) {
    return fail("init_material_and_scene: 网格工厂给出空立方体");
  }
  const std::uint64_t vb_bytes =
      static_cast<std::uint64_t>(data.vertices.size()) * sizeof(prim::Vertex);
  const std::uint64_t ib_bytes =
      static_cast<std::uint64_t>(data.indices.size()) * sizeof(std::uint32_t);
  // 缓冲用 Staging 用途、persistent_map：create_mesh 内部用 write() 直写，
  // 与 primitives/model_catalog.cpp 的 upload_mesh 同一条路径。
  res::BufferDesc vbd;
  vbd.size = vb_bytes;
  vbd.usage = res::BufferUsage::Staging;
  vbd.persistent_map = true;
  auto vb = device_->create_buffer(vbd);
  if (!vb.ok()) {
    return fail("init_material_and_scene: 创建立方体顶点缓冲失败: " + vb.message());
  }
  default_cube_vb_ = vb.take();
  res::BufferDesc ibd;
  ibd.size = ib_bytes;
  ibd.usage = res::BufferUsage::Staging;
  ibd.persistent_map = true;
  auto ib = device_->create_buffer(ibd);
  if (!ib.ok()) {
    return fail("init_material_and_scene: 创建立方体索引缓冲失败: " + ib.message());
  }
  default_cube_ib_ = ib.take();

  auto mesh = prim::create_mesh(default_cube_vb_.get(), default_cube_ib_.get(),
                                0xFFFF0001u, data);
  if (mesh == nullptr) return fail("init_material_and_scene: create_mesh 失败");
  if (default_cube_vb_->pending_upload_bytes() != 0 ||
      default_cube_ib_->pending_upload_bytes() != 0) {
    return fail("init_material_and_scene: 直写路径上出现了待提交字节");
  }
  default_cube_model_ = wrap_mesh_as_loaded_model(std::move(mesh), data, "default_cube");
  if (default_cube_model_ == nullptr) {
    return fail("init_material_and_scene: 包装立方体模型失败");
  }

  // 3) 默认场景：一个立方体 item，材质 = 当前预览材质。
  auto_scene_ = true;
  refresh_auto_scene_item();
  return true;
}

void SceneRenderer::refresh_auto_scene_item() {
  if (!auto_scene_) return;
  const prim::ILoadedModel* m = model_ != nullptr ? model_.get() : default_cube_model_.get();
  if (m == nullptr) {
    scene_items_.clear();
    pbr_instance_dirty_ = true;
    return;
  }
  SceneItem item{};
  item.model = m;
  item.material = preview_material_slot_;
  item.world = prim::Mat4::identity();
  scene_items_.assign(1, item);
  pbr_instance_dirty_ = true;
}

void SceneRenderer::set_render_scale(float scale) {
  // 夹到 [0.25, 1.0]：低于 25% 画面糊到无法判断内容；高于 100% 没有意义
  // （交换链生成大于屏幕的图只是白花带宽）。
  if (!(scale > 0.0f)) scale = 1.0f;  // 同时挡住 NaN
  if (scale < 0.25f) scale = 0.25f;
  if (scale > 1.0f) scale = 1.0f;
  render_scale_ = scale;
}

bool SceneRenderer::attach_surface(void* window, int width, int height, std::string* err) {
  std::lock_guard<std::mutex> lk(mutex_);
  auto fail = [&](const std::string& m) {
    if (err) *err = m;
    last_error_ = m;
    return false;
  };

  if (!device_) return fail("attach_surface: 设备未初始化");
  if (!window) return fail("attach_surface: ANativeWindow 为空");
  if (width <= 0 || height <= 0) return fail("attach_surface: 尺寸非法");

  swapchain_.reset();
  release_window();

  dev::NativeSurface ns;
  ns.kind = dev::NativeSurface::Kind::Android;
  ns.a = window;
  ns.b = 0;

  // 走带采样的入口：set_requested_msaa 必须先于 init()，而公共面
  // create_swapchain() 不带采样参数。MSAA 不可用时后端会退回 1x 并打日志，
  // 不会让这里失败 —— 所以只有一条创建路径，别写成"先建一条再换一条"，
  // 那会白建一条交换链（连同它下面的 surface 与图）。
  //
  // 深度：swapchain image 自己不可能带深度，但玩法（涂鸦挤出体、以后的积木/
  // 叠叠乐）都是**实体**，没有深度就是穿帮。这里为每张交换链图另建一份深度图，
  // 建不出来时后端会退回"无深度"，我们用 swapchain_has_depth_ 问出真实结果，
  // 并让玩法管线的深度开关与之同口径（否则 vkCmdDraw 被静默丢弃）。
  // 上屏分辨率缩放：交换链按比例建小图，合成器负责放大铺满。
  //
  // 宽高比必须用**原始 surface 尺寸**算（下面 aspect 用的是 width_/height_），
  // 所以这里先记下 surface 的原尺寸，再用缩放后的尺寸建交换链。两者分开存：
  //   surface_width_/height_  → 宽高比、触摸坐标映射（永远用真实屏幕尺寸）
  //   width_/height_          → 交换链像素尺寸、viewport/scissor
  // 混用会让缩放后画面变形或触摸错位。
  surface_width_ = width;
  surface_height_ = height;
  const int sc_w = std::max(1, static_cast<int>(std::lround(width * render_scale_)));
  const int sc_h = std::max(1, static_cast<int>(std::lround(height * render_scale_)));

  const dev::Extent2D sc_extent{static_cast<dev::u32>(sc_w), static_cast<dev::u32>(sc_h)};
  auto* vkdev_sc = dynamic_cast<backend::VulkanRenderDevice*>(device_.get());
  dev::Result<std::unique_ptr<dev::ISwapchain>> sc =
      (vkdev_sc != nullptr)
          ? vkdev_sc->create_swapchain_with_msaa(ns, sc_extent, msaa_samples_, true)
          : device_->create_swapchain(ns, sc_extent);
  if (!sc.ok()) return fail("创建交换链失败: " + sc.message());
  // 【t52 #3：从这里往下，任何一步失败都必须回滚到"未 attach"的干净状态】
  //
  // 原来的写法把 `swapchain_ = sc.take()` 与 `native_window_ = window` 都放在
  // rebuild_pipeline_for_swapchain **之前**，而它后面还有两个 return false。
  // 失败时链和窗口都留在 native 侧，但 Kotlin 只拿到 `false`：
  //   · EngineSurfaceView.attach() 据此判定"没建出链"，不回填幂等快照；
  //   · MbRenderer.detachSurface() 的守卫 `!surfaceAttached` 又会直接 return；
  // 于是 swapchain_.reset()（release_image_page 全在这里）**永远不会被执行**，
  // 这一条链连同它的 MS/深度图页就永久漏在 native 里 —— 这是 D1 的一条独立缺口。
  //
  // 下面用一个作用域守卫保证：只要不是走到函数末尾的成功出口，就等价于
  // detach_surface()（拆链 + 放窗口 + 作废按链形状建的管线）。
  bool committed = false;
  // 局部结构体里不能直接用外层的私有成员，所以走成员函数指针。
  void (SceneRenderer::*const did_attach)() = &SceneRenderer::did_attach_;
  struct AttachRollback {
    SceneRenderer* self;
    bool* committed;
    void (SceneRenderer::*did_attach)();
    ~AttachRollback() {
      if (*committed) return;
      (self->*did_attach)();
    }
  } rollback{this, &committed, did_attach};
  native_window_ = window;  // 引用由 JNI 层产生，归本对象持有
  // 链也在这里落到成员上：下面那几段（采样数/尺寸/preTransform）都要读它。
  // 放在滚动守卫之后 —— 一旦从这里往下任何一步失败，守卫会把它 reset 掉。
  swapchain_ = sc.take();

  // 实际生效的采样数：设备不支持时后端会退回 1x（并已打日志）。
  // 后面建管线必须用**这个**值，否则管线按 4 采样建、pass 按 1 采样开，
  // vkCmdDraw 会被静默丢弃 —— 屏幕上只剩清屏色，且没有任何报错。
  effective_msaa_samples_ = 1;
  swapchain_has_depth_ = false;
  if (auto* vsc_samples = dynamic_cast<backend::VulkanSwapchain*>(swapchain_.get())) {
    effective_msaa_samples_ = vsc_samples->msaa_samples();
    swapchain_has_depth_ = vsc_samples->has_depth();
  }

  width_ = sc_w;
  height_ = sc_h;
  frame_count_ = 0;

  // 记录屏幕旋转：把 VkSurfaceTransformFlagBitsKHR 转成角度。
  // 这台 pad 是 ROTATE_90 —— 见头文件里对 width_/height_ 与手势方向的说明。
  pre_transform_ = 0;
  rotation_deg_ = 0;
  if (auto* vsc = dynamic_cast<backend::VulkanSwapchain*>(swapchain_.get())) {
    const std::uint32_t pt = vsc->pre_transform();
    pre_transform_ = pt;
    if (pt & VK_SURFACE_TRANSFORM_ROTATE_90_BIT_KHR) rotation_deg_ = 90;
    else if (pt & VK_SURFACE_TRANSFORM_ROTATE_180_BIT_KHR) rotation_deg_ = 180;
    else if (pt & VK_SURFACE_TRANSFORM_ROTATE_270_BIT_KHR) rotation_deg_ = 270;
  }

  // 管线必须按**交换链真实颜色格式**重建。
  // 理由：VkPipeline 绑定的 VkRenderPass 与 begin_pass 用的 render pass
  // 必须逐项兼容（格式/采样/深度）。create_resources() 里建的是离屏
  // RGBA8 形状，而 pad 的交换链可能是 RGBA8 也可能是 BGRA8，
  // 不匹配时 vkCmdDraw 被**静默丢弃** —— 屏幕上只剩清屏色，不报错。
  if (!rebuild_pipeline_for_swapchain(err)) return false;
  // PBR/天空盒管线依赖交换链形状；attach 完成后必须建一次（否则 record_into
  // 的 pbr_ready() 为假，画面一直停在 cube.frag 旧通路）。
  if (!rebuild_pbr_pipelines(err)) return false;

  committed = true;
  last_error_.clear();
  return true;
}

bool SceneRenderer::reconfigure_surface(int width, int height, std::string* err) {
  std::lock_guard<std::mutex> lk(mutex_);
  auto fail = [&](const std::string& m) {
    if (err) *err = m;
    last_error_ = m;
    return false;
  };

  if (!device_) return fail("reconfigure_surface: 设备未初始化");
  if (!swapchain_ || !native_window_) {
    return fail("reconfigure_surface: 当前没有已挂载的 surface");
  }
  if (width <= 0 || height <= 0) return fail("reconfigure_surface: 尺寸非法");

  auto* vsc = dynamic_cast<backend::VulkanSwapchain*>(swapchain_.get());
  if (!vsc) return fail("reconfigure_surface: 交换链不是 VulkanSwapchain");

  surface_width_ = width;
  surface_height_ = height;

  const int sc_w = std::max(1, static_cast<int>(std::lround(width * render_scale_)));
  const int sc_h = std::max(1, static_cast<int>(std::lround(height * render_scale_)));

  vsc->set_requested_msaa(msaa_samples_);
  vsc->set_requested_depth(true);

  const dev::Extent2D sc_extent{static_cast<dev::u32>(sc_w), static_cast<dev::u32>(sc_h)};
  // 尺寸不变时只重建 MS/深度附件（交换链与 surface 完全不动）——
  // 真机在同一 Surface 上重建交换链必崩。尺寸变了才走 rebuild。
  const dev::Extent2D cur = swapchain_->extent();
  dev::Status s = (cur.width == sc_extent.width && cur.height == sc_extent.height)
                      ? vsc->reconfigure_attachments(msaa_samples_, true)
                      : swapchain_->rebuild(sc_extent);
  if (!s.ok()) return fail("reconfigure_surface: 重建交换链失败: " + s.message);

  // 实际生效的采样数/深度开关：设备不支持时后端会退回（并已打日志）。
  // 建管线必须用**这个**值，否则管线与 pass 不兼容，vkCmdDraw 被静默丢弃。
  effective_msaa_samples_ = vsc->msaa_samples();
  swapchain_has_depth_ = vsc->has_depth();

  width_ = sc_w;
  height_ = sc_h;
  frame_count_ = 0;

  // 记录屏幕旋转：把 VkSurfaceTransformFlagBitsKHR 转成角度（与 attach_surface 同口径）。
  pre_transform_ = 0;
  rotation_deg_ = 0;
  {
    const std::uint32_t pt = vsc->pre_transform();
    pre_transform_ = pt;
    if (pt & VK_SURFACE_TRANSFORM_ROTATE_90_BIT_KHR) rotation_deg_ = 90;
    else if (pt & VK_SURFACE_TRANSFORM_ROTATE_180_BIT_KHR) rotation_deg_ = 180;
    else if (pt & VK_SURFACE_TRANSFORM_ROTATE_270_BIT_KHR) rotation_deg_ = 270;
  }

  if (!rebuild_pipeline_for_swapchain(err)) return false;
  if (!rebuild_pbr_pipelines(err)) return false;

  last_error_.clear();
  return true;
}

bool SceneRenderer::rebuild_pipeline_for_swapchain(std::string* err) {
  auto fail = [&](const std::string& m) {
    if (err) *err = m;
    last_error_ = m;
    return false;
  };

  auto* vkdev = dynamic_cast<backend::VulkanRenderDevice*>(device_.get());
  if (vkdev == nullptr) return fail("交换链渲染需要 VulkanRenderDevice");

  const device::Format fmt = swapchain_->format();
  backend::AttachmentShape shape{};
  shape.color_format = fmt;
  // 【深度开关必须与管线、与目标三者同口径】
  //
  // 交换链图像本身没有深度附件（VkSwapchainCreateInfoKHR 不允许声明），
  // 本工程的 VulkanSwapchain 现在会给每张图另建一份深度图（set_requested_depth），
  // 所以这里按**真实结果**填 has_depth —— 建深度图失败时后端会退回"无深度"，
  // 而 cube 管线的 depthTest 本来就是 false，两者仍然一致。
  //
  // 三者只要有一处不一致，管线与 pass 就不兼容，vkCmdDraw 被静默丢弃。
  shape.has_depth = swapchain_has_depth_;
  shape.depth_format = device::Format::D16_UNORM;
  // 必须用 **实际生效** 的采样数，且与交换链建 MS 图时的值一致。
  // 这里曾经硬编码 1，导致 MS 图建好却没任何管线/附件用它 —— 开了 ×4 等于没开。
  shape.samples = effective_msaa_samples_;
  // 2026-11-11（t6）：AttachmentShape 现在**带** from_swapchain，且必须置真。
  // 以前注释写着"没有这个字段，这个差异由设备层自行判定"——那句话是错的：
  // 设备层只在**回退分支**（自己 create_pass）里才有 from_swapchain，
  // 一旦复用管线自带 pass，管线 pass 的 finalLayout 恒为 GENERAL →
  // vkQueuePresentKHR 报 E-01430（must be in PRESENT_SRC_KHR but is in GENERAL），
  // 上屏帧被丢掉。现在两边同口径，pass_compatible() 也会比较它。
  shape.from_swapchain = true;

  auto pr = vkdev->create_pipeline_for_shape(cube_pipeline_desc(effective_msaa_samples_, swapchain_has_depth_), shape);
  if (!pr.ok()) return fail("按交换链形状建管线失败: " + pr.message());
  pipeline_ = pr.take();
  pipeline_hash_ = pipeline_->hash();

  // 模型管线同形状、同采样数，只换顶点输入布局。它必须跟立方体管线一起
  // 重建 —— 采样数一变，旧的模型管线就与 render pass 不兼容了。
  auto mp = vkdev->create_pipeline_for_shape(model_pipeline_desc(effective_msaa_samples_, swapchain_has_depth_), shape);
  if (!mp.ok()) return fail("按交换链形状建模型管线失败: " + mp.message());
  model_pipeline_ = mp.take();
  model_pipeline_hash_ = model_pipeline_->hash();

  // 玩法管线：同一套附件形状（格式/采样/深度/from_swapchain 必须逐项相同），
  // 只有顶点与实例布局不同（48B 顶点 + 112B 实例属性）。
  // 它必须在这里一起重建 —— 换 MSAA 档位等于换了 render pass，旧管线立刻不兼容。
  auto pp = vkdev->create_pipeline_for_shape(
      SketchSession::pipeline_desc(effective_msaa_samples_, swapchain_has_depth_), shape);
  if (!pp.ok()) return fail("按交换链形状建玩法管线失败: " + pp.message());
  play_pipeline_ = pp.take();
  play_pipeline_hash_ = play_pipeline_->hash();
  return true;
}

void SceneRenderer::release_window() {
  // 【t52 #2/D13：这里必须是"整条链都不存在了"，不能只放掉窗口】
  //
  // 原来的实现只做 `ANativeWindow_release` + 置空，而**不动 swapchain_**。
  // 于是出现一个状态自相矛盾的中间态：
  //     native_window_ == nullptr（窗口已经还给了 BufferQueue）
  //     swapchain_     != nullptr（VkSurfaceKHR 还在）
  // 而 present 的守卫判的是 `swapchain_ == VK_NULL_HANDLE || !surface_`
  // （见 vulkan_swapchain.cpp present_current 开头），它**看不到窗口已经没了**，
  // 照样拿这张交换链去 vkQueuePresentKHR —— 崩溃点于是落在
  // Surface::queueBuffer → BufferQueueProducer::queueBuffer → Fence::waitForever。
  //
  // 所以这里把"释放窗口"升级成"拆链"：先 swapchain_.reset()（它内部会等本设备
  // 在飞帧、销毁 MS/深度图并 release_image_page），再放窗口。
  // 顺序不能反：交换链析构要用到 native_（VkSurfaceKHR 由窗口创建），窗口先没了
  // 就没有 surface 可留到析构里。
  //
  // 调用点只有三处（attach_surface 开头、detach_surface、本类析构经 detach_surface），
  // 三处要的都是"把链和窗口一起干净地拆掉"，所以放这里最安全。
  // 不接受"只在 present 里补一个 is-null 检查"那种补法：那只把崩溃点挪走，
  // 状态本身仍然是自相矛盾的（窗口没了链还在，下一帧继续拿它取图）。
  if (swapchain_) {
    // 让设备自己的在飞帧先跑完：swapchain_.reset() 内部虽然会 drain，
    // 但那是在析构体里 —— 在它之前我们还持有这张 VkSurfaceKHR，
    // 提前 drain 一次不影响正确性，只是把"销毁路径允许的等待"显式化。
    if (device_) device_->wait_idle();
    swapchain_.reset();
  }
#if defined(MB_ANDROID_USE_NDK)
  if (native_window_) {
    ANativeWindow_release(reinterpret_cast<ANativeWindow*>(native_window_));
    native_window_ = nullptr;
  }
#else
  native_window_ = nullptr;
#endif
}

void SceneRenderer::did_attach_() {
  // 【t52 #3】attach_surface 的失败回滚。做成成员函数只为能碰到私有状态；
  // 逻辑等价于 detach_surface()：拆链（release_image_page 全在链析构里）→
  // 放窗口 → 作废按链形状建的管线。
  swapchain_.reset();
  release_window();
  pbr_pipeline_.reset();
  pbr_pipeline_blend_.reset();
  pbr_pipeline_hash_ = 0;
  pbr_pipeline_blend_hash_ = 0;
  for (auto& p : last_pose_) p.valid = false;
  last_error_ += "（已回滚到未 attach 状态）";
}

void SceneRenderer::detach_surface() {
  std::lock_guard<std::mutex> lk(mutex_);
  swapchain_.reset();  // 必须先于 device 销毁
  release_window();
  // 【t52 D9：管线**跟着交换链一起作废**】
  //
  // 管线是按交换链的附件形状建的（颜色格式 / has_depth / samples，见
  // rebuild_pipeline_for_swapchain）。交换链一走，这些形状就不再有归属：
  //   · 留着旧管线，attach_surface 里那条 rebuild 就会把**离屏路径**建的
  //     "无深度" 管线当自己的（下面 run_offscreen_frame 会按离屏形状重建），
  //     上屏那几帧会带着"管线不带深度附件，但当前 pass 有深度附件"去提交；
  //   · 而 detach → attach 正是真机上每次转屏/切前后台都会走的路径。
  // 所以这里显式清空：任何"当前没有 surface"的状态下，没有管线是**正确**的，
  // 而不是"有一份可能不匹配的管线"。
  //
  // 只清"按交换链形状建的"那四类；IBL 表、几何缓冲、材质与实例缓冲都留着
  // （它们与附件形状无关，attach 时要重建就太贵了）。
  pbr_pipeline_.reset();
  pbr_pipeline_blend_.reset();
  pbr_pipeline_hash_ = 0;
  pbr_pipeline_blend_hash_ = 0;
  // 交换链没了 → 下次拿到的 backbuffer 内容**未定义**，不能再依赖
  // "上一帧画的还在里面"。作废全部记录，逼下一帧整屏 clear。
  for (auto& p : last_pose_) p.valid = false;
}

bool SceneRenderer::content_unchanged(float qx, float qy, float qz, float qw, float scale,
                                      float pan_x, float pan_y) {
  // 按本帧 acquire 到的那张图取记录 —— 见 kMaxTrackedImages 的注释。
  const std::uint32_t key = swapchain_ ? swapchain_->current_image_key() : 0u;
  if (key >= kMaxTrackedImages) {
    // 图太多，追不动：本帧强制 clear，且不记状态（下次仍然强制 clear）。
    last_image_key_ = key;
    return false;
  }
  last_image_key_ = key;
  LastPose& p = last_pose_[key];
  const bool same = p.valid && p.qx == qx && p.qy == qy && p.qz == qz && p.qw == qw &&
                    p.scale == scale && p.pan_x == pan_x && p.pan_y == pan_y &&
                    p.play_revision == play_revision_ &&
                    p.width == width_ && p.height == height_ &&
                    p.samples == effective_msaa_samples_ && p.play_mode == play_mode_;
  p.qx = qx;
  p.qy = qy;
  p.qz = qz;
  p.qw = qw;
  p.scale = scale;
  p.pan_x = pan_x;
  p.pan_y = pan_y;
  p.play_revision = play_revision_;
  p.width = width_;
  p.height = height_;
  p.samples = effective_msaa_samples_;
  p.play_mode = play_mode_;
  p.valid = true;
  return same;
}

// 相机公式的**单一来源**（t52 D9）。
//
// 抽出来的理由不是"复用"，而是**证据的可迁移性**：离屏对比图要能代表 pad 上的
// 那一帧，就必须与上屏路径用同一份 view/proj 计算。以前这段只在 record_into
// 里，离屏路径只能照抄一遍 —— 照抄的那一份一旦漂移，离屏图就与 pad 无关了，
// 而漂移本身不会有任何报错（两边都"能出图"）。
//
// view_out 允许为 nullptr（只需要 view_proj 时）。aspect 由调用方给：
// record_into 用 surface 真实宽高比，离屏用离屏图宽高比。
prim::Mat4 SceneRenderer::camera_view_proj(float qx, float qy, float qz, float qw, float scale,
                                           float pan_x, float pan_y, float aspect,
                                           prim::Mat4* view_out) const {
  // ==========================================================================
  // 相机：**自由四元数**（Kotlin 侧每帧右乘增量进来）
  // ==========================================================================
  //
  // 三个硬要求必须同时满足：
  //   1. 左右拖 → 绕**当前相机自己的 up** 转（不是世界 Y）
  //   2. 上下拖 → 绕**当前相机自己的 right** 转
  //   3. 360° 无死角，**不能有任何角度夹取**
  //
  // 欧拉角做不到：它把“水平”写死成世界 Y（违反 1），且
  // 俯仰过 ±90° 会万向节锁死（违反 3）。
  //
  // 只有四元数能全部满足：四元数乘法里 **右乘 = 绕机体轴**，
  // 而“机体轴”的定义就是相机此刻的 right / up。Kotlin 侧每帧做
  //
  //       q ← q * Rx(Δpitch) * Ry(Δyaw)
  //
  // 于是第 1、2 条自动成立（完全不需要“取轴”这个动作），
  // 四元数没有奇点所以第 3 条也成立。
  //
  // 这里只把四个数还原成旋转矩阵并取列向量：
  //
  //     R = | 1-2(y²+z²)   2(xy-wz)     2(xz+wy)   |
  //         | 2(xy+wz)     1-2(x²+z²)   2(yz-wx)   |
  //         | 2(xz-wy)     2(yz+wx)     1-2(x²+y²) |
  //
  //     列 0 = right、列 1 = up、列 2 = back（相机看向 -back）
  //
  // 环绕关系：eye = center + dist * back，看向 center，up 用 R 的列 1。
  // 列 1 与列 2 天然正交，所以 make_look_at 不会退化——前提是
  // 四元数保持单位长度（Kotlin 每次右乘后都归一化）。
  // 相机距离。
  //
  // 立方体/模型：2.6，那是内建立方体（边长 1）的最佳观赏距离。
  // 涂鸦玩法：**按画布尺寸算**，让灰板刚好铺满视口 —— 用户的要求是
  // "画笔占用多少，3D 画面也是如此"，即 3D 里看到的就是 2D 那块纸。
  //
  // 推导：fov_y = 60° 时，距离 d 处可见高度 = 2·d·tan(30°)。要画布高度
  // （kSketchCanvasHeight）刚好占满，取 d = h / (2·tan30°)。再留 8% 边距
  // 免得边缘贴死 viewport（那会让用户觉得"被裁掉了"）。
  //
  // 注意这里**只改距离、不改画布几何**：画布的宽高比仍是 2:1，与 2D 纸面一致；
  // 距离只决定它在大屏幕上占多大。
  const float dist_base = (play_mode_ == "sketch") ? kSketchCameraDist : 2.6f;
  const float dist = dist_base / (scale > 0.05f ? scale : 0.05f);

  // ==========================================================================
  // 平移 == **纯视口平移**：视点恒在世界原点，只有眼睛在动
  // ==========================================================================
  //
  // 以前的写法是
  //     orbit_center = (pan_x, pan_y, 0)
  //     eye = orbit_center + dist * back
  // 即"把环绕中心一起搬走"。后果：双指一平移，物体的世界坐标没变、但相机
  // 绕着**新中心**转，于是"旋转视点"跟着平移跑了 —— 用户要的是
  // "只挪视口，旋转仍然绕着原点 (0,0,0)"。
  //
  // 现在视点恒为原点，平移只作用在 eye 上：
  //     eye = dist * back + pan_x * right + pan_y * up
  // 这样相机仍在看原点（target 永远是 (0,0,0)），只是站的位置偏了，效果就是
  // 整个画面在视口里平移 —— 和"移动取景框"而不是"搬走物体"。
  //
  // 用相机自身的 right / up（R 的列 0 / 列 1）而不是世界 X/Y：否则相机转到
  // 侧面后，"往右拖"会把画面往世界 +X 推，看起来就是平移方向不跟手。
  const prim::Vec3 orbit_center{0.f, 0.f, 0.f};

  // ==========================================================================
  // t52-D9：默认姿态 —— 用户还没动过时给一个能看见三个面的斜角
  // ==========================================================================
  //
  // 必须放在**归一化之前**、且只作用于"用户从未拖动过"的那一个输入（单位四元数）。
  // 判据是"与 (0,0,0,1) 的差 < kHomeQuatEpsilon"，不是"qw 接近 1"—— 用 w 单独
  // 判定会把"绕某轴转了接近 360°"也误认成 home，那会让转满一圈后画面突然跳一下。
  //
  // 用户一旦拖动，q 立刻偏离单位四元数，本分支不再命中，后面仍然是那条
  // **自由四元数**路线（360° 无死角、无夹取）。所以这段只改"初值"，不改交互。
  //
  // 为什么显示面之间的差异也必须一起修（见上面的长注释）：光把视角转成斜角
  // 而光照仍是"常量环境 + 几乎纯顶光"，屏上会是"一个亮面 + 两个同色暗面"，
  // 侧面那两块仍然分不开。所以 Q4 里还把六个面的顶点色改成**同一基色 ×
  // 面朝向系数**（见 kFaces 的注释），让"暗面之间也有梯级"。
  float hx = qx, hy = qy, hz = qz, hw = qw;
  if (std::abs(qx) < kHomeQuatEpsilon && std::abs(qy) < kHomeQuatEpsilon &&
      std::abs(qz) < kHomeQuatEpsilon && std::abs(std::abs(qw) - 1.f) < kHomeQuatEpsilon) {
    quat_rotate_home(&hx, &hy, &hz, &hw);
  }

  const float qn = std::sqrt(hx * hx + hy * hy + hz * hz + hw * hw);
  const float iq = qn > 1e-6f ? 1.f / qn : 1.f;
  const float ux = hx * iq, uy = hy * iq, uz = hz * iq, uw = hw * iq;

  // R 的三列 = 机体轴在世界里的方向（列向量约定，与下面 up/back 的写法同源）：
  //   列 0 = right、列 1 = up、列 2 = back（相机看向 -back）
  const prim::Vec3 right{1.f - 2.f * (uy * uy + uz * uz), 2.f * (ux * uy + uw * uz),
                         2.f * (ux * uz - uw * uy)};
  const prim::Vec3 up{2.f * (ux * uy - uw * uz), 1.f - 2.f * (ux * ux + uz * uz),
                      2.f * (uy * uz + uw * ux)};
  const prim::Vec3 back{2.f * (ux * uz + uw * uy), 2.f * (uy * uz - uw * ux),
                        1.f - 2.f * (ux * ux + uy * uy)};

  const prim::Vec3 eye{
      dist * back.x + pan_x * right.x + pan_y * up.x,
      dist * back.y + pan_x * right.y + pan_y * up.y,
      dist * back.z + pan_x * right.z + pan_y * up.z,
  };
  const prim::Mat4 view = prim::make_look_at(eye, orbit_center, up);

  // 投影宽高比必须用**屏幕上实际呈现**的尺寸，而不是 swapchain image 的尺寸。
  //
  // 这台 pad 是横屏应用但面板物理竖置（ROTATE_90）。swapchain image 是
  // 2160x1440（未旋转），SurfaceFlinger 合成时把它旋转 90° 铺满屏幕，
  // 屏幕上看到的是 1440x2160 —— 两个方向的像素密度差 1.5 倍。
  //
  // 若直接用 image 的 2160/1440 = 1.5 当 aspect，画出来的正方体会被横向拉长
  // 1.5 倍（实测 891x396，宽高比 2.25 = 1.5 x 1.5），看起来就是个长方体。
  // 遇到 90/270 旋转时取倒数，让投影在最终屏幕朝向下正确。
  // 【2026-11-11 修】这张 cube / 模型的画面被拉成"竖直长条"的根因就在这里。
  //
  // 上面写的是对的：内容画在 2160x1440 的 image 里，合成器再整体转 90° 上屏，
  // 所以**投影必须按 image 自己的宽高比 1.5**，旋转由合成器负责。
  // 原代码在 rot90 时取倒数 → 用 0.667 做投影，x 方向被压 2.25 倍。
  // 合成器又把它转回横屏铺满，结果是：竖直方向占满、水平方向只剩 1/2.25
  // —— 屏幕上就是一根又高又窄的竖条（实测 891 宽 x 890 高那块颜色团）。
  //
  // 曾经这里的原因写的是"物理竖置面板，两个方向像素密度差 1.5 倍"，
  // 那个推理不成立：旋转是**刚性**变换，不改像素密度。
  // ⚠️ 宽高比必须用 **surface 真实尺寸**，不能用 width_/height_（那是缩放后的
  // 交换链像素尺寸）。两者在 render_scale=1 时相同；一旦降分辨率，用缩放后的
  // 尺寸算 aspect 会得到同样的比值（等比缩放不改比值），但取整误差会被放大，
  // 且语义上也不对 —— 反正真实尺寸就在这里，没有理由用它。
  //
  // 上面的 "surface 真实尺寸" 在抽取后由调用方算好传进来（aspect 参数）：
  // record_into 传 surface 宽高比，离屏路径传离屏图宽高比。取整/旋转的判定
  // 留在各自调用点，公式本身只有这一份。
  const prim::Mat4 proj = prim::make_perspective(60.f * kPi / 180.f, aspect, 0.1f, 100.f);
  if (view_out != nullptr) *view_out = view;
  return proj * view;
}

bool SceneRenderer::record_into(dev::IRenderTarget* target, float qx, float qy, float qz,
                                float qw, float scale, float pan_x, float pan_y,
                                std::string* err) {
  auto fail = [&](const std::string& m) {
    if (err) *err = m;
    last_error_ = m;
    return false;
  };

  auto cr = device_->create_command_list();
  if (!cr.ok()) return fail("创建命令列表失败: " + cr.message());
  res::ICommandList* cmd = cr.value().get();

  const int aw = surface_width_ > 0 ? surface_width_ : width_;
  const int ah = surface_height_ > 0 ? surface_height_ : height_;
  const float aspect = static_cast<float>(aw) / static_cast<float>(ah);
  prim::Mat4 view;
  const prim::Mat4 view_proj =
      camera_view_proj(qx, qy, qz, qw, scale, pan_x, pan_y, aspect, &view);

  // 记住本帧的姿态：触摸求交必须复用**同一个相机**，否则"手指点在 A、
  // 笔画出现在 B"。sync_session_camera 用与上面完全相同的公式重建相机。
  //
  // 【注意顺序】必须放在 PBR 分支之前：PBR 分支提前 return，漏掉这段会让
  // 触摸求交读到上一帧的姿态（表现为笔迹整体偏移一点，很难看出来）。
  last_q_[0] = qx;
  last_q_[1] = qy;
  last_q_[2] = qz;
  last_q_[3] = qw;
  last_scale_ = scale;
  last_pan_[0] = pan_x;
  last_pan_[1] = pan_y;

  // ============================== PBR 通路 ==============================
  //
  // 条件：没有激活玩法（涂鸦有自己的管线）、PBR 就绪（有 IBL + 管线）。
  //
  // 为什么要和涂鸦玩法并列而不是嵌在里面：涂鸦的网格已经是**世界坐标 + 逐实例
  // 颜色**，它的板结在 features/sketch 里，与 PBR 的材质语义无关。两者同时
  // 可用会让"当前这一帧画什么"变成三个分支的乘积，不值得。
  {
    // 每帧无条件清屏（见下面 begin_pass 处的长注释）。这里仍然调一次
    // content_unchanged() 只为维护 last_pose_ 记录，结果不再参与 clear 决策 ——
    // 传 false 下去就是"别跳过 clear"。
    (void)content_unchanged(qx, qy, qz, qw, scale, pan_x, pan_y);
    // ======================================================================
    // t52-D9：PBR 分支的**进入条件**必须包含"场景里真的有 item"
    // ======================================================================
    //
    // 用户报的画面是「立方体渲染成一整块黄褐色实心方块」，六面不分、明暗不分。
    // 定位结论（数值取证见 tests/magicblocks_android_scene_offscreen_test.cpp，
    // 完整成因链见 docs/t52-P2-d9-flat-block.md）是**两个缺陷叠加**：
    //
    //   ① 默认取景是"正对 +Z"（Kotlin 侧 q = 单位四元数）。这个姿态下屏上只有
    //      **一个面**（+Z）—— 立方体本来就是一块方块。而默认中性环境的辐照度是
    //      严格常量（辐照度表 6 面 1536 像素，R/G/B 全部 196..196），于是漫反射
    //      与法线无关：只剩下 +Z 面吃到的方向光（n·l = 0.298）那一份常量。
    //      一个面 + 均匀光照 = 数学上必然的"一整块纯色"。
    //   ② pbr_ready() 只判"设备与 IBL 就绪"，**不看场景里有没有 item**。
    //      JNI 桥从来没有给 SceneRenderer 注入过 scene_items_ / material_table_
    //      （set_scene_items 在 src/ 里零调用者），所以走 PBR 分支必然在
    //      record_pbr_scene 里撞上 "场景里没有 PBR item" → render_frame 返回 false
    //      → 那一帧**一个 draw 都没提交**，屏幕上留着的是交换链里未定义的旧内容。
    //
    // ②修在这里：没有 item 就不要进 PBR 分支（下面那条立方体兜底通路是能画
    // 东西的），并且**明说**当前显示的不是 PBR。绝不能让"进了 PBR 分支然后整帧
    // 失败"这种状态静默留在上屏路径里 —— 它同时压掉了可诊断的错误与可看的画面。
    //
    // 为什么不是"在 record_pbr_scene 里回落 cube.frag"：那条回落正是这一轮要
    // 消灭的东西（用户看到的会是面标签色的调试立方体，和材质滑条毫无关系）。
    // 缺 item 是**上游没接线**，属于要修接线的问题；这里只负责不把画面搞成空白。
    if (play_mode_ != "sketch" && pbr_ready() && !scene_items_.empty()) {
      if (!upload_material_instance(err)) return false;
      return record_pbr_scene(cmd, target, view_proj, view, qx, qy, qz, qw, scale, pan_x,
                              pan_y, /*static_frame=*/false, err);
    }
  }

  // 模型矩阵：**恒等**。物体待在世界原点不动，旋转全部由上面的相机实现。
  //
  // 这里曾经是 `world = rot_yaw * rot_pitch`（转物体）。改掉的两个理由：
  //   1. 转物体时两次旋转不交换 —— pitch 一大幅度，yaw 的表现就不再是干净的
  //      水平转，横竖两个方向互相污染；
  //   2. 用户要的是"摄像机检视模型"，不是"把模型拎起来转"：转相机时拖动方向
  //      恒等于画面转动方向，这才是看模型该有的手感。
  //
  // 别把 yaw/pitch 又搬回这里 —— 那会让轴向依赖重新分散到两个文件里。
  // OBJ 加载时已经做过归一化（ModelNormalize），模型本身就落在原点附近、
  // 尺寸约等于单位球，所以恒等矩阵下的取景与内置立方体一致。
  const prim::Mat4 world = prim::Mat4::identity();

  PushConstants pc{};
  std::memcpy(pc.view_proj, view_proj.m, sizeof(pc.view_proj));
  // 第二个字段：立方体按 kCubeVS 当 world 用，模型按 kL3SceneVS 当 normal_matrix 用。
  //
  // 两者**同源**：world 恒为单位阵（见上），单位阵也就是模型的法线矩阵
  // （模型加载时已等比归一化，没有非均匀缩放）。所以一个值同时喂两条管线
  // 是对的，不是"凑巧都能跑"。哪天真给模型加上非均匀缩放，这里就要拆成
  // 两个字段 —— 那时 push 会从 128B 变成 192B，超移动端上限，得改走实例流。
  static_assert(sizeof(pc.vertex_xform) == sizeof(world.m), "字段宽度必须一致");
  std::memcpy(pc.vertex_xform, world.m, sizeof(pc.vertex_xform));

  // 【已废弃：跳过整屏清除】
  //
  // 这里曾经有一个"画面没变化就 LOAD 上一帧、不 clear"的优化，判据是
  // content_unchanged()（相机姿态 / 玩法 / MSAA / 尺寸 / 笔画版本号都没变）。
  // 它在**任何**会动画的画面上都不成立：交换链是 mailbox/fifo 多图轮转，
  // "上一帧"指的是同一张图上次被画时，而那张图里残留的是当时的内容。
  // 相机一动，旧区域不会被新 draw 覆盖到，LOAD 下来就原样留在屏幕上 ——
  // 表现为拖影、历史轮廓叠加。涂鸦里尤其明显（灰板面积大、还开 alpha 混合）。
  //
  // 现在**每帧无条件清屏**。理由是这条优化省下的带宽换不回正确性：
  // 一旦画面里任何东西动了（相机旋转、模型动画、玩法内容变化），它就
  // 开始叠加历史帧；而"画面对不对"比"省一趟 clear"重要得多。
  //
  // content_unchanged() 仍然保留并每帧调用：它把本帧姿态记进 last_pose_，
  // 还有别处（如触摸求交）依赖这份记录。
  const bool same_as_last = content_unchanged(qx, qy, qz, qw, scale, pan_x, pan_y);
  (void)same_as_last;  // 只用来更新记录，不再参与 clear 决策
  const bool static_frame = false;
  res::RenderPassDesc pass{};
  pass.target = target;
  pass.clear_color = !static_frame;
  pass.clear_color_rgba[0] = 0.06f;
  pass.clear_color_rgba[1] = 0.07f;
  pass.clear_color_rgba[2] = 0.10f;
  pass.clear_color_rgba[3] = 1.0f;
  pass.clear_depth = !static_frame;
  pass.clear_depth_value = 1.0f;

  if (auto s = cmd->begin_pass(pass); !s.ok()) return fail("begin_pass: " + s.message);

  res::Viewport vp{};
  vp.width = static_cast<float>(width_);
  vp.height = static_cast<float>(height_);
  vp.min_depth = 0.f;
  vp.max_depth = 1.f;
  if (auto s = cmd->set_viewport(vp); !s.ok()) return fail("set_viewport: " + s.message);

  res::ScissorRect sc{};
  sc.width = static_cast<dev::u32>(width_);
  sc.height = static_cast<dev::u32>(height_);
  if (auto s = cmd->set_scissor(sc); !s.ok()) return fail("set_scissor: " + s.message);

  // （姿态记录已提前到 view_proj 之后 —— PBR 分支会提前 return，漏掉的话
  //   触摸求交会读到上一帧姿态。这里不再重复。）

  // ============================== 涂鸦玩法 ==============================
  //
  // 玩法激活时画的是**挤出实体**，不是立方体/模型：实体已在世界坐标里
  // （画布变换在 build 时烘焙进网格），世界矩阵恒等，靠 z 挤出方向朝观察者。
  //
  // 注意这里**不**清空模型状态：用户从涂鸦切回"无玩法"时原来的模型还在，
  // 不需要重新从列表里选一次。
  // 【空画布不进这个分支】
  //
  // 设备层有条护栏：一次提交里零个 draw → 直接判失败（"提交成功但没有任何
  // draw 被下发"）。这条护栏是对的（它挡的是"录了 pass 却什么都没画"这种
  // 静默缺陷），所以不能在那边放宽。
  //
  // 于是空画布（刚切进涂鸦 / 刚清空）必须回落到下面的立方体/模型分支：
  // 那一支至少画一个立方体，draw_calls > 0，护栏不触发。视觉上用户看到的是
  // 清屏色 + 立方体，而不是一块死黑的区域。
  if (play_mode_ == "sketch" && sketch_ && sketch_->initialized() &&
      play_pipeline_ != nullptr && sketch_->stroke_count() > 0) {
    // 文档若有改动，先在这里把它落成 GPU 网格。
    //
    // 必须在**渲染线程**上做：这里已经持着 mutex_、且还没 acquire 下一张图，
    // 慢一点最多只是这一帧晚到，不会像 UI 线程那样把已 acquire 的图像悬着。
    rebuild_sketch_mesh_locked();

    sketch_->set_camera_pose(qx, qy, qz, qw, scale, pan_x, pan_y, width_, height_);
    if (auto s = cmd->bind_pipeline(play_pipeline_.get(), play_pipeline_hash_); !s.ok()) {
      return fail("bind_pipeline(play): " + s.message);
    }
    if (!sketch_->record_draw(cmd, view_proj.m, play_pipeline_hash_, err)) return false;
    if (auto s = cmd->end_pass(); !s.ok()) return fail("end_pass: " + s.message);
    if (auto s = device_->submit_command_list(*cmd); !s.ok()) {
      return fail("提交命令列表失败: " + s.message);
    }
    return true;
  }

  // 涂鸦模式下但画布是空的：网格可能还是脏的，仍然在渲染线程上清一次，
  // 保证"清空画布"之后第一笔不会再看到旧网格。
  if (play_mode_ == "sketch" && sketch_ != nullptr) rebuild_sketch_mesh_locked();

  // 画哪一层：选了预设模型就画模型，否则画内置立方体。
  //
  // 两者**顶点布局不同**，所以管线也必须不同（格式由各自的 shader 决定）：
  //   内置立方体 : 36B/顶点 = pos3 + nrm3 + col3（vec3 float），配 cubeVS/cubeFS
  //   模型网格   : 48B/顶点 = pos3+pad / nrm3+pad / RGBA8 + uv2 + pad，
  //                配 l3SceneVS/l3SceneFS（PBR 通路则再加实例流与描述符槽位）
  //
  // 曾经这里写着"两者布局一致，共用同一条管线"—— 那句是错的，也是兔子
  // 三角形爆炸乱飞的直接原因：用 36B 的步长读 48B 的数据，从第二个顶点起
  // 每个字段都错位，三角形互不相连，而 Vulkan 一条报错都不会给。
  // 后来又走到另一个极端：把立方体数据摊成 48B 想让两边统一，但 cubeVS 的
  // SPIR-V 始终只声明 3 个属性，于是布局对不上、建管线直接 abort。
  // 教训是同一条：**格式跟着 shader 走，不跟着"想统一"的意图走。**
  bool drawing_model = false;
  const res::IBuffer* vb = vertex_buffer_.get();
  const res::IBuffer* ib = index_buffer_.get();
  std::uint32_t draw_indices = index_count_;
  if (model_ != nullptr) {
    const prim::IMesh* mesh = model_->mesh();
    if (mesh != nullptr && mesh->vertex_buffer() != nullptr && mesh->index_buffer() != nullptr &&
        model_pipeline_ != nullptr) {
      vb = mesh->vertex_buffer();
      ib = mesh->index_buffer();
      draw_indices = mesh->index_count();
      drawing_model = true;
    }
  }

  // 模型绘制前必须确保实例缓冲就绪：kL3SceneVS 的 SPIR-V 声明了实例流
  // location 8..14，管线布局里有 binding 1，下面会真绑它。
  // 放在 bind_pipeline 之前：它是一次设备上传（可能创建缓冲），不该夹在
  // 录制中途；失败也要在绑定任何东西之前就退出去。
  if (drawing_model && !ensure_model_instance(err)) return false;

  res::IPipeline* pipe = drawing_model ? model_pipeline_.get() : pipeline_.get();
  const std::uint64_t pipe_hash = drawing_model ? model_pipeline_hash_ : pipeline_hash_;
  if (auto s = cmd->bind_pipeline(pipe, pipe_hash); !s.ok()) {
    return fail("bind_pipeline: " + s.message);
  }
  // 【t34 B】view_proj + vertex_xform 从 push constant 迁到 UBO（binding 0）。
  //
  // cube 与 model 共用这一份 pc，两条管线各在自己的 set 上写 binding 0 ——
  // 它们描述符集互不相干，不会互相覆盖。
  //
  // 每帧一次：record_into 每帧只走到这里一遍（cube 一次 / model 一次），
  // 写入落在当前 in-flight 帧共享的那份描述符集上。若这个块逐 draw 变化，
  // 后写的会静默盖掉先写的。
  {
    std::unique_ptr<res::IBuffer>* owner = drawing_model ? &model_ubo_ : &cube_ubo_;
    if (auto s = bind_frame_ubo(*cmd, /*binding=*/0, &pc, sizeof(pc), *device_, owner);
        !s.ok()) {
      return fail("绑定场景 UBO: " + s.message);
    }
  }
  if (auto s = cmd->bind_vertex_buffer(vb->id(), 0, 0); !s.ok()) {
    return fail("bind_vertex_buffer: " + s.message);
  }
  // 模型管线还要绑实例流（binding 1）：kL3SceneVS 无条件使用 i.*，
  // 它的 SPIR-V 声明了 location 8..14，所以布局里有这条流，
  // **声明就必须真绑** —— 否则驱动读到未定义内存。
  //
  // 立方体管线（kCubeVS）没有实例流，布局里也没有 binding 1，
  // 对它调 bind_vertex_buffer(…, 1, …) 会因"管线未声明该 binding"被拒。
  if (drawing_model) {
    if (model_instance_buffer_ == nullptr) {
      return fail("bind_vertex_buffer: 模型实例缓冲未就绪（kL3SceneVS 声明了实例流 8..14，不能不绑）");
    }
    if (auto s = cmd->bind_vertex_buffer(model_instance_buffer_->id(), 1, 0); !s.ok()) {
      return fail("bind_vertex_buffer(model instances): " + s.message);
    }
  }
  if (auto s = cmd->bind_index_buffer(ib->id(), res::IndexFormat::UInt32, 0); !s.ok()) {
    return fail("bind_index_buffer: " + s.message);
  }

  res::DrawArgs da{};
  da.index_count = draw_indices;
  da.instance_count = 1;
  if (auto s = cmd->draw_indexed(da); !s.ok()) return fail("draw_indexed: " + s.message);
  if (auto s = cmd->end_pass(); !s.ok()) return fail("end_pass: " + s.message);

  // 真正下发 vkCmdDraw*：录得再对，不提交也不出图。
  if (auto s = device_->submit_command_list(*cmd); !s.ok()) {
    return fail("提交命令列表失败: " + s.message);
  }
  return true;
}

bool SceneRenderer::render_frame(float qx, float qy, float qz, float qw, float scale,
                                 float pan_x, float pan_y, std::string* err) {
  std::lock_guard<std::mutex> lk(mutex_);
  const auto t_frame0 = std::chrono::steady_clock::now();
  auto fail = [&](const std::string& m) {
    if (err) *err = m;
    last_error_ = m;
    return false;
  };

  if (!device_) return fail("render_frame: 设备未初始化");
  if (!swapchain_) return fail("render_frame: 没有 Surface");

  // 1) 取下一张可写 image（无回读）
  auto ar = swapchain_->acquire_next_image();
  if (ar.status == dev::ISwapchain::ImageStatus::OutOfDate) {
    // surface 尺寸变了：按当前 extent 重建后重试一次
    auto rb = swapchain_->rebuild(swapchain_->extent());
    if (!rb.ok()) return fail("交换链重建失败: " + rb.message);
    ar = swapchain_->acquire_next_image();
  }
  if (ar.status != dev::ISwapchain::ImageStatus::Ok || !ar.target) {
    return fail("acquire 失败: " + ar.message);
  }

  // acquire 的等待是上屏侧（60Hz 面板 / 缓冲回收）的背压，不是引擎开销：
  // 单独记，避免它把 MSAA 各档的引擎耗时压成同一个数字。
  const auto t_acquired = std::chrono::steady_clock::now();

  // 2) 录进这张 image 并提交
  if (!record_into(ar.target, qx, qy, qz, qw, scale, pan_x, pan_y, err)) {
    // 【录制失败也必须把图还回去】
    //
    // 图已经 acquire 了。这里直接 return，那张 presentable image 就再也不回
    // BufferQueue —— 3~5 张图全被吞掉之后，vkAcquireNextImageKHR 永久超时，
    // 渲染线程每秒重试几百次、画面彻底冻住，而唯一可见的错误变成"acquire 超时"
    // （真正的原因被它盖掉了）。
    //
    // 必须用 present_without_submit 而不是 present_current：后者会等
    // render_finished 信号量，而本帧没提交过、那颗信号量永远不会被 signal，
    // present 会永久阻塞。详见 device/swapchain.h 里的接口注释。
    (void)swapchain_->present_without_submit();
    return false;
  }

  // 3) 呈现到 Surface（无回读）
  const auto t_submit = std::chrono::steady_clock::now();
  const auto ps = swapchain_->present_current();
  last_frame_acquire_us_ = static_cast<std::uint64_t>(
      std::chrono::duration_cast<std::chrono::microseconds>(t_acquired - t_frame0).count());
  last_frame_cpu_us_ = static_cast<std::uint64_t>(
      std::chrono::duration_cast<std::chrono::microseconds>(t_submit - t_acquired).count());
  last_frame_total_us_ = static_cast<std::uint64_t>(
      std::chrono::duration_cast<std::chrono::microseconds>(
          std::chrono::steady_clock::now() - t_frame0).count());
  if (ps == dev::ISwapchain::ImageStatus::OutOfDate) {
    auto rb = swapchain_->rebuild(swapchain_->extent());
    if (!rb.ok()) return fail("present 后重建失败: " + rb.message);
    return true;  // 这帧丢了，下一帧就好
  }
  if (ps != dev::ISwapchain::ImageStatus::Ok) {
    return fail("present 失败(status=" + std::to_string(static_cast<int>(ps)) + ")");
  }

  ++frame_count_;
  last_error_.clear();
  return true;
}

// ---------------------------------------------------------------- 离屏（t52 D9）
//
// 【能力边界：**必须有 surface**】
//
// 这条路径复用的是**上屏那条**录制与提交通道（record_into → submit_command_list），
// 它提交时要求目标带 present 布局（交换链图才能转 PRESENT_SRC_KHR）。而本引擎的
// 离屏目标是普通 RGBA8 图，两者在 Vulkan 层不是同一个东西 —— 实测在
// submit_device_frame 里崩（0xC0000005），不是"能渲染但颜色不对"那种可绕过的失败。
//
// 所以这里**明确失败并说清原因**，绝不静默降级到一条"简化录制"：
//   一条简化录制出的图不能代表 pad 上那一帧，拿它当 D9 的证据就是假证据。
// 不带 surface 时调试 D9 的做法见 docs/t52-P2-d9-offscreen.md：
// 用 IBL / 材质参数 / 公式层面的**数值**取证（那些量与目标无关）。
bool SceneRenderer::run_offscreen_frame(int width, int height, float qx, float qy, float qz,
                                        float qw, float scale, float pan_x, float pan_y,
                                        std::vector<std::uint8_t>* out_rgba8, std::string* err) {
  auto fail = [&](const std::string& m) {
    if (err) *err = m;
    last_error_ = m;
    return false;
  };
  if (out_rgba8 == nullptr) return fail("run_offscreen_frame: 输出缓冲为空");
  if (!device_) return fail("run_offscreen_frame: 设备未初始化");
  if (width <= 0 || height <= 0) return fail("run_offscreen_frame: 尺寸非法");
  if (!swapchain_) {
    return fail(
        "run_offscreen_frame: 当前没有 surface —— 离屏目标与上屏交换链在提交路径上"
        "不是同一类目标（present 布局），本路径复用上屏录制，所以必须先 attach_surface。"
        "不带 surface 的 D9 取证见 docs/t52-P2-d9-offscreen.md 的数值取证一节。");
  }

  dev::TargetDesc td;
  td.kind = dev::TargetDesc::Kind::Offscreen;
  td.extent = {static_cast<dev::u32>(width), static_cast<dev::u32>(height)};
  // **必须带深度**：PBR 管线是在 with_depth=true 下建的（见 rebuild_pbr_pipelines），
  // 而 L1 有一条护栏 —— 管线带深度附件、当前 pass 却没有深度附件时，
  // bind_pipeline 直接失败（"管线带深度附件,但当前 pass 没有深度附件"）。
  // 这正是 cube_demo 离屏路径跑不动的原因，也是这里不能用 with_depth=false
  // 走"更简单"的形状的理由：那样得到的不是同一帧，而是另一个管线不匹配的错误。
  td.with_depth = true;
  auto tr = device_->create_offscreen_target(td);
  if (!tr.ok()) return fail("run_offscreen_frame: 创建离屏目标失败: " + tr.message());
  std::unique_ptr<dev::IRenderTarget> target = tr.take();

  {
    std::lock_guard<std::mutex> lk(mutex_);
    // 相机与上屏路径同一份公式。aspect 取离屏图自己的宽高比 —— 与 pad 上
    // 2160x1440 交换链的 1.5 相同，所以构图逐像素可比。
    //
    // ⚠️ **必须先补上"surface 不存在时"的尺寸**：
    //   record_into 的 viewport/scissor 读的是 width_/height_，而这两个成员
    //   只在 attach_surface 里赋值（离屏路径没有 surface）。
    //   不补就会走到 "set_viewport: width/height 必须 > 0"，于是一个看起来
    //   像"离屏渲染坏了"的错误，真正的原因是"没挂 surface"。
    //
    // ⚠️ **管线形状也必须与离屏目标一致**（t52 D9 实测踩到）：
    //   管线是按交换链形状建的（has_depth 跟着 swapchain_has_depth_），而离屏
    //   目标这里带深度附件。形状相同时不重建（复用，结果逐字节相同），
    //   形状不同才按离屏形状重建一次 —— 每帧重建会让"改素材质参数看像素"
    //   这类用例慢十倍，而它们要的正是逐帧可比。
    //
    // 全都在**还原**之后退出：离屏路径不改上屏状态（见头文件约束 ③）。
    const int saved_w = width_;
    const int saved_h = height_;
    const bool saved_depth = swapchain_has_depth_;
    const bool saved_in_use = offscreen_pipeline_in_use_;
    width_ = width;
    height_ = height;
    swapchain_has_depth_ = td.with_depth;
    offscreen_pipeline_in_use_ = true;
    if (!rebuild_pbr_pipelines(err, /*force=*/false)) {
      width_ = saved_w;
      height_ = saved_h;
      swapchain_has_depth_ = saved_depth;
      offscreen_pipeline_in_use_ = saved_in_use;
      return fail("run_offscreen_frame: 按离屏形状建管线失败: " + last_error_);
    }
    const prim::Mat4 view_proj = camera_view_proj(
        qx, qy, qz, qw, scale, pan_x, pan_y,
        static_cast<float>(width) / static_cast<float>(height), nullptr);
    const bool ok = record_into(target.get(), qx, qy, qz, qw, scale, pan_x, pan_y, err);
    width_ = saved_w;
    height_ = saved_h;
    swapchain_has_depth_ = saved_depth;
    offscreen_pipeline_in_use_ = saved_in_use;
    if (!ok) return fail("run_offscreen_frame: 录制失败: " + last_error_);
    (void)view_proj;
  }

  const std::size_t need = static_cast<std::size_t>(width) * static_cast<std::size_t>(height) * 4u;
  out_rgba8->assign(need, 0);
  if (auto s = target->readback_rgba8(out_rgba8->data(), need); !s.ok()) {
    return fail("run_offscreen_frame: 读回失败: " + s.message);
  }
  last_error_.clear();
  return true;
}

// ---------------------------------------------------------------- 预设模型

bool SceneRenderer::load_model(const std::string& path, const std::string& name,
                               std::string* err) {
  std::lock_guard<std::mutex> lk(mutex_);
  auto fail = [&](const std::string& m) {
    if (err) *err = m;
    last_error_ = m;
    return false;
  };

  if (!device_) return fail("load_model: 设备未初始化");
  if (path.empty()) return fail("load_model: 路径为空");

  // 上传要落库的分配器页：Vertex / Index / Staging 各预取一页（L1 既定契约，
  // 与 create_resources 同口径）。缺页时 device 会返回 OOM 并给出明确数字，
  // 这里再补一次是保证"第一次点列表就能成功"，而不是要点两次。
  res::IMemoryAllocator* alloc = device_->memory_allocator();
  for (res::MemoryKind kind :
       {res::MemoryKind::Vertex, res::MemoryKind::Index, res::MemoryKind::Staging}) {
    if (auto s = alloc->reserve_pages(kind, 1); !s.ok()) {
      return fail("load_model: 预取内存页失败: " + s.message);
    }
  }

  // 归一化口径与 L3 预设目录一致（包围盒对角线 → 1.0）：pad 上列表里几个模型
  // 的原始尺寸差 1~2 个数量级，不归一化的话切到球体就只剩一个像素点。
  // 失败时**不**改动现有 model_：用户点了个坏文件，画面应该保持原样。
  auto loaded = prim::load_and_upload_model(*device_, path, name.empty() ? path : name,
                                            prim::ModelNormalize{});
  if (!loaded.ok()) {
    return fail("load_model(" + name + ") 失败: " + loaded.message());
  }
  model_ = loaded.take();
  model_name_ = name;
  refresh_auto_scene_item();
  last_error_.clear();
  return true;
}

void SceneRenderer::clear_model() {
  std::lock_guard<std::mutex> lk(mutex_);
  model_.reset();
  model_name_.clear();
  refresh_auto_scene_item();
}

// ---------------------------------------------------------------- 场景 item

// 按 (模型指针, 首次出现序) 排序后分组。
//
// 【为什么第一关键字是**指针地址**而不是 IMesh::id()】
//   id() 看起来是天然的分组键，但它有两个坑，都会让"同一批 item 换个顺序
//   就换一种画法"：
//     ① IMesh::id() 是 u32，kInvalidMeshId == 0，而 0 在稀疏表语义里是
//        "合法但全 0"的保留值 —— 两个不同 mesh 都可能拿到 0；
//     ② 内置立方体目前根本没有 MeshId 体系（它是 create_mesh 里现给的 1，
//        预设 OBJ 的 id 由 loader 决定），两套编号没有共同的上位规则。
//   用指针地址做第一关键字，唯一性由对象本身保证，不依赖任何人正确分配 id。
//
// 【为什么第二关键字是"首次出现序"而不是别的】
//   指针地址只保证"不同模型不混在一组"，不保证同一批 item 的**组间顺序**稳定
//   （换一次分配就可能变）。首次出现序让顺序完全由调用方的 items 数组决定 ——
//   调用方给同样的 items，就得到同样的绘制顺序，截图 diff 不会抖动。
std::vector<SceneRenderer::ItemGroup> SceneRenderer::build_item_groups() const {
  std::vector<ItemGroup> groups;
  if (scene_items_.empty()) return groups;

  // 先按 (指针, 首现序) 排出稳定顺序的索引序列。
  std::vector<std::uint32_t> order(scene_items_.size());
  for (std::uint32_t i = 0; i < order.size(); ++i) order[i] = i;
  std::stable_sort(order.begin(), order.end(),
                   [this](std::uint32_t a, std::uint32_t b) {
                     const auto* pa = scene_items_[a].model;
                     const auto* pb = scene_items_[b].model;
                     if (pa != pb) return pa < pb;  // 指针地址：见上方说明
                     return a < b;                  // 同模型 → 首现序
                   });

  // 再按相邻同模型切组。因为排序是稳定的、且 instance 下标**必须等于**
  // scene_items_ 里的下标（实例缓冲就是按那个顺序排的），所以这里要求
  // 同模型的 item 在 scene_items_ 里出现时，它们的下标能构成连续区间。
  // 不连续时不能强行合并（会取错材质），拆成多个组 —— 代价是多次 draw，
  // 正确性优先。
  for (std::uint32_t idx : order) {
    const prim::ILoadedModel* m = scene_items_[idx].model;
    if (!groups.empty() && groups.back().model == m &&
        groups.back().first_instance + groups.back().instance_count == idx) {
      ++groups.back().instance_count;
      continue;
    }
    ItemGroup g;
    g.model = m;
    g.first_instance = idx;
    g.instance_count = 1;
    const prim::IMesh* mesh = m != nullptr ? m->mesh() : nullptr;
    g.index_count = mesh != nullptr ? mesh->index_count() : 0;
    groups.push_back(g);
  }
  return groups;
}

// 顶点流与该材质所用 shader 的反射要求是否一致。
//
// 【这是 36B/48B 那个 bug 的**唯一**防线】
//
//   历史故障：内置立方体顶点 36 字节（pos3+nrm3+col3），模型网格 48 字节
//   （pos3+pad / nrm3+pad / RGBA8+uv2+pad）。用 48B 步长去读 36B 数据时，
//   **Vulkan 不报任何错**，画面上是"每个三角形的三个角各自飞走"。
//   所以这条校验宁可拒绝，也不能放行。
//
//   权威来源是 shader 反射（magicblocks_shader_reflection.h 的烘焙产物）：
//     MaterialDesc → ShaderKey → 源文件名 → EntryKey → 反射出的 VertexStream
//                                              → 与 C++ 结构体逐字段对账
//   "逐字段对账"由 res::reflect::validate_vertex_layout 完成：它比对
//   stride / 每个 location 的格式与偏移 / 标量种类，任何一项不符都带
//   **字段名与 location** 报出来，不需要人肉反推。
//
// 【当前覆盖范围】已验证流 0（逐顶点，48B）。流 1（逐实例 112B）尚未对账，
//   因为 InstanceAttribs 的字段声明不在本文件里 —— 见函数末尾的说明。
bool SceneRenderer::check_item_vertex_contract(const SceneItem& item, std::string* err) const {
  auto fail = [&](const std::string& m) {
    if (err != nullptr) *err = m;
    return false;
  };
  if (item.model == nullptr) {
    return fail("set_scene_items: 有一项的 model 为空（必须是有效的 ILoadedModel 指针）");
  }
  const prim::IMesh* mesh = item.model->mesh();
  if (mesh == nullptr) {
    return fail("set_scene_items: model->mesh() 为空（ILoadedModel 不完整）");
  }
  if (mesh->vertex_buffer() == nullptr) {
    return fail("set_scene_items: mesh 的 vertex_buffer 为空");
  }
  if (mesh->index_buffer() == nullptr) {
    return fail("set_scene_items: mesh 的 index_buffer 为空");
  }
  if (mesh->index_count() == 0) {
    return fail("set_scene_items: mesh 的 index_count 为 0（画不出任何东西）");
  }

  // ---- 材质 → Slang 模块 + 顶点入口 ----
  //
  // ShaderKey 里只有 name_hash，**反推不出名字**。所以按已知模板名逐个哈希比对
  // 来确定它属于哪个模板。比不了就报错，绝不猜一个默认模板 —— 猜错等于拿 A 的
  // 顶点契约给 B 放行，正是本函数要防的事。
  const prim::MaterialDesc* md = nullptr;
  if (material_table_ != nullptr) md = material_table_->desc_of(item.material);
  if (md == nullptr) {
    return fail("set_scene_items: 材质槽位 " + std::to_string(item.material) +
                " 在材质表里查不到（槽位必须来自 IMaterialTable::intern）");
  }
  // 6 模块落地后一个 .slang 容纳多条管线，所以归属是 (模块名, 具名入口) 一对，
  // 不再是"源文件名 + main"。入口名带模块前缀，天然唯一。
  const char* shader_module = nullptr;
  const char* shader_entry = nullptr;
  if (md->shader.name_hash == prim::make_shader_key(prim::shader_names::kStandardPbr).name_hash) {
    shader_module = "pbr";
    shader_entry = "pbrSceneVS";  // std_pbr 对应的顶点入口
  }
  if (shader_module == nullptr) {
    return fail(
        "set_scene_items: 材质槽位 " + std::to_string(item.material) +
        " 的 ShaderKey(name_hash=" + std::to_string(md->shader.name_hash) +
        ") 没有登记对应的反射入口 —— 目前只有 std_pbr → pbr/pbrSceneVS 这一条映射。"
        "未登记的 shader 不能放行：放行就等于不校验顶点流，36B/48B 步长错配会在"
        "完全没有报错的情况下把几何炸开。");
  }

  // ---- 查反射 ----
  //
  // 三元组 (module, entry, stage) 任一为空都会被 find_entry 明确拒绝，
  // 不会退化成"查到一个最像的"。
  const res::reflect::EntryKey key{shader_module, shader_entry, "vertex"};
  auto spec = res::reflect::find_vertex_input(key);
  if (!spec.ok()) {
    return fail("set_scene_items: 查不到 " + res::reflect::describe_key(key) +
                " 的顶点流反射: " + spec.status().message);
  }

  // ---- 与 C++ 结构体逐字段对账 ----
  //
  // 这张 decl 是"我认为 primitives::Vertex 长这样"的声明，用 offsetof 写成
  // 编译期常量；校验器拿它和**反射表**比。两边都由独立来源决定，才能互相纠错 ——
  // 这正是"校验 C++ 结构体的 offsetof 与反射结果逐字段一致"的要求。
  const res::reflect::FieldDecl kFields[] = {
      {"position", static_cast<res::u32>(offsetof(prim::Vertex, position)), 12,
       res::reflect::ScalarKind::Float, 4},
      {"normal", static_cast<res::u32>(offsetof(prim::Vertex, normal)), 12,
       res::reflect::ScalarKind::Float, 4},
      {"color", static_cast<res::u32>(offsetof(prim::Vertex, color)), 4,
       res::reflect::ScalarKind::Unorm, 0},
      {"uv", static_cast<res::u32>(offsetof(prim::Vertex, uv)), 8,
       res::reflect::ScalarKind::Float, 4},
  };
  const res::reflect::StructDecl decl{"primitives::Vertex",
                                      static_cast<res::u32>(sizeof(prim::Vertex)), kFields, 4};
  // binding 0 = 逐顶点流（pbr_scene.vert 反射出来的流 0，stride 48）。
  const res::Status vst = res::reflect::validate_vertex_layout(*spec.value(), 0, decl);
  if (!vst.ok()) {
    return fail(
        "set_scene_items: mesh 的顶点流与该材质的 shader 契约不一致（这会让三角形的三个角"
        "各自飞走，而 Vulkan 一句话都不报）—— " + vst.message);
  }

  // ---- 流 1（逐实例 112B）：primitives::InstanceAttribs 的逐字段对账 ----
  //
  // 为什么必须补这一段：流 0 查过不等于流 1 查过。实例属性错位的症状比顶点错位
  // 更隐蔽 —— 模型矩阵四列全是垃圾，所有顶点被投影到屏幕外，**画面全空且零报错**
  // （2026-11-14 真实事故就是这个：手写表写 4..10，产物是 8..14）。
  // 只查流 0 时，那场事故照样能溜过去。
  //
  // offset 一律用 offsetof 写，不写字面量：字面量是第二个真值，会漂移。
  const res::reflect::FieldDecl kInstFields[] = {
      // model[16] 是 4 个 vec4，slang 侧对应 inModel0..3 四条 location。
      {"model0", static_cast<res::u32>(offsetof(prim::InstanceAttribs, model) + 0), 16,
       res::reflect::ScalarKind::Float, 0},
      {"model1", static_cast<res::u32>(offsetof(prim::InstanceAttribs, model) + 16), 16,
       res::reflect::ScalarKind::Float, 0},
      {"model2", static_cast<res::u32>(offsetof(prim::InstanceAttribs, model) + 32), 16,
       res::reflect::ScalarKind::Float, 0},
      {"model3", static_cast<res::u32>(offsetof(prim::InstanceAttribs, model) + 48), 16,
       res::reflect::ScalarKind::Float, 0},
      {"base_color", static_cast<res::u32>(offsetof(prim::InstanceAttribs, base_color)), 16,
       res::reflect::ScalarKind::Float, 0},
      // emissive 是 float[3]（12B），但 shader 侧打包成 vec4（location 13，
      // 80..95 跨 emissive + roughness）。宽度按 16 声明是**故意的**：
      // 它描述的是这条 location 覆盖的字节跨度，不是 emissive 自己的 sizeof。
      {"material", static_cast<res::u32>(offsetof(prim::InstanceAttribs, emissive)), 16,
       res::reflect::ScalarKind::Float, 0},
      // location 14 = metallic + _pad。起点是 metallic，不是 emissive。
      {"material2", static_cast<res::u32>(offsetof(prim::InstanceAttribs, metallic)), 16,
       res::reflect::ScalarKind::Float, 0},
  };
  const res::reflect::StructDecl inst_decl{"primitives::InstanceAttribs",
                                           static_cast<res::u32>(sizeof(prim::InstanceAttribs)),
                                           kInstFields, 7};
  const res::Status ist = res::reflect::validate_vertex_layout(*spec.value(), 1, inst_decl);
  if (!ist.ok()) {
    return fail(
        "set_scene_items: 实例属性流与该材质的 shader 契约不一致（模型矩阵会整块错位，"
        "所有顶点被投影到屏幕外，而 Vulkan 一句话都不报）—— " + ist.message);
  }
  return true;
}

// 【补上 world_render.h 里说的「合批前必须由渲染器改写」这一跳】
//
// 背景：`build_draw_requests()` 把 ECS 实体翻成 `DrawRequest` 时，
// `pipeline_hash` 一律填 `kUnresolvedPipelineHash`(=0)，注释写明
// 「合批前必须由渲染器改写」。但**从来没有任何渲染器消费过 DrawRequest**，
// 于是这一跳从未发生。
//
// 不改写的后果（都是静默的）：
//   - 所有请求的 pipeline_hash 都是 0 → 合批器认为它们是同一管线、
//     永远合并 → `BatchStats::pipeline_switches` **恒为 0**，而它是 §4.1
//     的门控指标（≤16）。指标恒 0 等于永远显示完美，测不出管线抖动。
//   - 若真把含哨兵值的请求交给 IPrimitiveRenderer::record_frame，
//     它会因为 `register_pipeline` 拒绝 0 而记 missing_pipelines ——
//     画面直接少画，且错误埋在帧统计里。
//
// 权威来源是 **IMaterial::pipeline_key()**，不是渲染器自己再算一遍：
// 那个值由 `hash_pipeline_key_material(shader, raster)` 算出，只包含
// ShaderKey 与 RasterState ——**不含**材质参数值。这一点很关键：
// 16 个预设里 15 个不透明、1 个玻璃，所以它们只落入 **2 个**管线键。
// 如果换成 hash_material_desc（含基色/粗糙度），每种颜色都会变成一次
// 管线切换，批次数与 pipeline_switches 会一起炸掉 —— 而且画面上完全
// 看不出问题，只是变慢，属于最难发现的一类退化。
dev::u64 SceneRenderer::resolve_pipeline_hash(prim::MaterialSlot slot, std::string* err) const {
  auto fail = [&](const std::string& m) {
    if (err != nullptr) *err = m;
    return prim::kUnresolvedPipelineHash;
  };
  if (material_table_ == nullptr) {
    return fail("resolve_pipeline_hash: 材质表未设置，无法把材质槽位解析成管线键");
  }
  const prim::IMaterial* mat = material_table_->material(slot);
  if (mat == nullptr) {
    return fail("resolve_pipeline_hash: 材质槽位 " + std::to_string(slot) +
                " 在材质表里查不到（槽位必须来自 IMaterialTable::intern）");
  }
  const dev::u64 key = mat->pipeline_key();
  // 派生出来的键恰好是哨兵值时必须报错：说明哈希退化，继续往下走
  // 就等于"改写过了还是未改写"，指标依旧失效。
  if (key == prim::kUnresolvedPipelineHash) {
    return fail("resolve_pipeline_hash: 材质槽位 " + std::to_string(slot) +
                " 派生的管线键恰好等于 kUnresolvedPipelineHash(0)，哈希退化了");
  }
  return key;
}

bool SceneRenderer::set_scene_items(const std::vector<SceneItem>& items, std::string* err) {
  std::lock_guard<std::mutex> lk(mutex_);
  auto fail = [&](const std::string& m) {
    if (err) *err = m;
    last_error_ = m;
    return false;
  };

  // 上限：见 kMaxPbrInstances 的说明（约束来自每帧整块重传，不是拍脑袋）。
  if (items.size() > kMaxPbrInstances) {
    return fail("set_scene_items: 给了 " + std::to_string(items.size()) + " 项，上限 " +
                std::to_string(kMaxPbrInstances) +
                "（实例缓冲每帧整块重传 112B×N；更大需要增量上传，不是调大这个上限）");
  }
  // 槽位校验必须有表可查，否则下面那条"材质槽位查不到"就永远为真/为假
  // 取决于指针是否为空，而不是取决于数据对不对。
  if (!items.empty() && material_table_ == nullptr) {
    return fail("set_scene_items: 材质表未设置（先调 set_material_table），无法校验材质槽位");
  }

  // 逐项校验。**全部通过才落值** —— 不做半个场景（改一半再报错，画面会自相矛盾）。
  for (const SceneItem& item : items) {
    if (!check_item_vertex_contract(item, err)) {
      return false;
    }
    const prim::MaterialDesc* md = material_table_->desc_of(item.material);
    if (md == nullptr) {
      return fail("set_scene_items: 材质槽位 " + std::to_string(item.material) +
                  " 在材质表里查不到（槽位必须来自 IMaterialTable::intern）");
    }
  }

  scene_items_ = items;
  auto_scene_ = false;
  // 实例缓冲的内容与条数都可能变了。
  pbr_instance_dirty_ = true;
  last_error_.clear();
  return true;
}

// ---------------------------------------------------------------- 材质

bool SceneRenderer::set_material_preset(std::uint32_t preset_id, std::string* err) {
  std::lock_guard<std::mutex> lk(mutex_);
  auto fail = [&](const std::string& m) {
    if (err) *err = m;
    last_error_ = m;
    return false;
  };
  const prim::MaterialPreset* p = prim::find_material_preset(preset_id);
  if (p == nullptr) {
    return fail("set_material_preset: 没有 id=" + std::to_string(preset_id) + " 的预设");
  }
  if (!set_material_locked(p->desc, err)) return false;
  material_preset_id_ = preset_id;
  return true;
}

bool SceneRenderer::set_material(const prim::MaterialDesc& desc, std::string* err) {
  std::lock_guard<std::mutex> lk(mutex_);
  if (!set_material_locked(desc, err)) return false;
  // 自定义材质不再对应任何内置预设。
  material_preset_id_ = prim::kMaterialPresetDefault;
  return true;
}

bool SceneRenderer::set_material_locked(const prim::MaterialDesc& desc, std::string* err) {
  auto fail = [&](const std::string& m) {
    if (err) *err = m;
    last_error_ = m;
    return false;
  };
  // 校验口径与 material_presets 完全一致（越界/NaN/透明标志不一致都拒绝）。
  std::string why;
  if (!prim::validate_material_desc(desc, &why)) {
    return fail("set_material: " + why);
  }
  if (material_table_ == nullptr) {
    return fail("set_material: 材质表未设置（先调 set_material_table）");
  }
  // 唯一来源是材质表：intern 拿到槽位。
  //
  // 【这里**不**改写场景里每一项的材质 —— 用户裁决】
  //
  // 原先这里是：
  //     for (SceneItem& item : scene_items_) item.material = slot.value();
  // 即"改预设 = 全场景换材质"。那是把 UI 的**预览/编辑材质**和**场景物品材质**
  // 混成了同一个概念，后果是：
  //   - 用户在面板上选个颜色预览一下，场景里所有物体（包括玻璃、玻璃旁边
  //     的石头）的材质**一起被覆盖**；
  //   - 于是"给某件物品单独指定材质"这件事根本存不住 —— 只要动过一次预设，
  //     之前 set_scene_items 逐件指定的材质全部丢失；
  //   - 更隐蔽的是：覆盖之后没人报错，画面看起来"正常"，用户只会觉得
  //     "我设的材质怎么又变回去了"。
  //
  // 裁决后的语义（UI 预览材质 与 场景物品材质互不影响）：
  //   - set_material_preset / set_material / set_material_param
  //       → 只更新"当前编辑/预览材质"（material_cache_），供 UI 回读与预览；
  //   - 场景物品的材质**只**由 set_scene_items 逐件指定。
  // 想让某件物品用新材质，就调 set_scene_items 重新给那一件的 material 槽位。
  //
  // 仍然 intern 一次：它把 desc 写进材质表并**校验**表能接受它（越界/NaN
  // 已在上面拦过，这里拦"表本身不可用"）。即使本帧暂时没有 item 用它，
  // 提前失败也比把坏 desc 存进 material_cache_ 更诚实 —— 后者会让预览
  // 读到一个表里不存在的材质。
  auto slot = material_table_->intern(desc);
  if (!slot.ok()) {
    return fail("set_material: 写入材质表失败: " + slot.message());
  }
  material_cache_ = desc;
  // 预览材质槽位变化 → 自动管理的单物体场景跟着换材质（UI 语义：
  // "当前材质"就是场景里那一个物体的材质）。
  preview_material_slot_ = slot.value();
  refresh_auto_scene_item();
  // 预览材质变了，实例缓冲里的材质参数可能过期（预览通路/未来的 set1 材质表
  // 会读它），下一帧重传一次。场景物品的材质没有变，但整块重传是当前的
  // 上传口径（无增量上传路径），这里置脏是**保守且正确**的。
  pbr_instance_dirty_ = true;
  last_error_.clear();
  return true;
}

bool SceneRenderer::set_material_param(prim::MaterialParamId param, float value,
                                       std::string* err) {
  std::lock_guard<std::mutex> lk(mutex_);
  auto fail = [&](const std::string& m) {
    if (err) *err = m;
    last_error_ = m;
    return false;
  };
  float lo = 0.0f, hi = 0.0f;
  if (!prim::material_param_range(static_cast<std::uint32_t>(param), &lo, &hi)) {
    return fail("set_material_param: 参数 id=" + std::to_string(static_cast<int>(param)) +
                " 不存在");
  }  // **不钳制**：用户拖到 1.5 应当看到明确报错，而不是"拖到头了但没反应"。
  // 越界值进 shader 会在低粗糙度区触发 GGX 的奇点，表现为一块死白亮斑，
  // 而从 UI 上完全看不出原因。
  if (!std::isfinite(value)) {
    return fail(std::string("set_material_param: ") +
                prim::material_param_name_zh(static_cast<std::uint32_t>(param)) +
                " 的值不是有限数");
  }
  if (value < lo || value > hi) {
    return fail(std::string("set_material_param: ") +
                prim::material_param_name_zh(static_cast<std::uint32_t>(param)) + "=" +
                std::to_string(value) + " 超出 [" + std::to_string(lo) + ", " +
                std::to_string(hi) + "]");
  }
  // 改的是**场景里所有 item 共用的那个材质**（UI 语义：当前材质）。
  // 实现走 set_material_locked：它会把改后的 desc intern 成新槽位并改写每一项的
  // SceneItem::material。**不能**只改 material_cache_.params —— 那份只是给 UI
  // 回读的缓存，改了它渲染路径读不到，表现就是"拖滑条画面不动"，
  // 而这个症状我们花了一整轮才定位到，不能再用第二个来源把它请回来。
  prim::MaterialDesc updated = material_cache_;
  prim::material_param_set(&updated.params, static_cast<std::uint32_t>(param), value);
  if (!set_material_locked(updated, err)) return false;
  last_error_.clear();
  return true;
}

// 【t52-D2】按名字改参数 —— 参数集合由 `kMaterialParamSpecs` 决定，不由枚举。
//
// 为什么不直接把名字转成编号再复用上面那个函数：那样等于让"名字"成为枚举的
// 又一层面纱，加参数时依然要回到枚举里排号。这里走的是名字 → 表行 → 偏移的
// 直接路径，`MaterialParamId` 完全不出现在这条链上。
bool SceneRenderer::set_material_param_by_name(const char* name_en, float value,
                                               std::string* err) {
  std::lock_guard<std::mutex> lk(mutex_);
  auto fail = [&](const std::string& m) {
    if (err) *err = m;
    last_error_ = m;
    return false;
  };
  if (name_en == nullptr || name_en[0] == '\0') {
    return fail("set_material_param_by_name: 参数名为空");
  }
  const prim::MaterialParamSpec* spec = prim::find_material_param(name_en);
  if (spec == nullptr) {
    // **不回退**到"最像的那个"：名字打错必须是明确失败，否则用户会以为改成功了。
    return fail(std::string("set_material_param_by_name: 没有名为 '") + name_en +
                "' 的参数（可用名字见 reflect::material_param_spec_at）");
  }
  // 与编号入口同样的口径：不钳制、拒绝非有限值。越界进 shader 会在低粗糙度区
  // 触发 GGX 奇点，表现为一块看不出原因的死白亮斑。
  if (!std::isfinite(value)) {
    return fail(std::string("set_material_param_by_name: ") + spec->name_zh +
                " 的值不是有限数");
  }
  if (value < spec->min_value || value > spec->max_value) {
    return fail(std::string("set_material_param_by_name: ") + spec->name_zh + "=" +
                std::to_string(value) + " 超出 [" + std::to_string(spec->min_value) + ", " +
                std::to_string(spec->max_value) + "]");
  }
  prim::MaterialDesc updated = material_cache_;
  if (!prim::material_param_set_by_name(&updated.params, name_en, value)) {
    return fail(std::string("set_material_param_by_name: 写入 '") + name_en + "' 失败");
  }
  if (!set_material_locked(updated, err)) return false;
  last_error_.clear();
  return true;
}

// ---------------------------------------------------------------- 天空盒

std::vector<std::string> SceneRenderer::list_sky_boxes(const std::string& cube_map_dir) {
  std::vector<std::string> out;
  // 目录不存在 / 扫描失败 → 空表（这是合法状态，不是错误：用户可以没有天空盒资源）。
  std::error_code ec;
  if (!std::filesystem::is_directory(cube_map_dir, ec)) return out;

  // cubeMap 目录里每个场景是一组 `<base>_right.png` … `<base>_back.png` 六个文件，
  // 或者一张等距柱状的 `<base>.hdr`。扫出"六面齐全"的 PNG base 与所有 HDR stem，
  // 按名字去重后一起列出。用后缀反推 base 比逐目录猜更稳
  // （有的资源是一个子目录，有的是平铺的一堆文件，两种都要认）。
  std::set<std::string> bases;
  std::set<std::string> hdr_bases;
  const char* const kSuffixes[res::kCubeFaceCount] = {"_right", "_left", "_top",
                                                       "_bottom", "_front", "_back"};
  for (const auto& entry : std::filesystem::directory_iterator(cube_map_dir, ec)) {
    if (ec) break;
    if (!entry.is_regular_file(ec)) continue;
    const std::string name = entry.path().filename().string();
    if (name.size() <= 4) continue;
    if (name.compare(name.size() - 4, 4, ".hdr") == 0) {
      // HDR 是一整张等距柱状图，不需要再凑六面。
      hdr_bases.insert(name.substr(0, name.size() - 4));
      continue;
    }
    if (name.compare(name.size() - 4, 4, ".png") != 0) continue;
    const std::string stem = name.substr(0, name.size() - 4);
    for (const char* suf : kSuffixes) {
      const std::string s(suf);
      if (stem.size() > s.size() &&
          stem.compare(stem.size() - s.size(), s.size(), s) == 0) {
        bases.insert(stem.substr(0, stem.size() - s.size()));
        break;
      }
    }
  }
  // 只保留六面真的都在的（少一面就不是完整的天空盒，列出来只会让用户点了报错）。
  std::set<std::string> names;
  for (const std::string& base : bases) {
    bool complete = true;
    for (const char* suf : kSuffixes) {
      if (!std::filesystem::is_regular_file(cube_map_dir + "/" + base + suf + ".png", ec)) {
        complete = false;
        break;
      }
    }
    if (complete) names.insert(base);
  }
  // 同一 base 同时有 PNG 与 HDR 时只出现一次（set 去重）。
  names.insert(hdr_bases.begin(), hdr_bases.end());
  out.assign(names.begin(), names.end());
  return out;
}

bool SceneRenderer::set_sky_box(const std::string& cube_map_dir, const std::string& base_name,
                                std::string* err) {
  // 【第一段：纯 CPU 的读图 + IBL 预计算 —— **不持锁**】
  //
  // 为什么必须把这一段挪出锁外：真机实测整条 IBL 预计算 19.7 秒，而此前它在
  // mutex_ 里跑 —— 渲染线程每一帧都要拿 mutex_ 才能录帧，于是切换天空盒期间
  // 画面**冻死近 20 秒**。现在锁只保护"提交资源"那几行（微秒级）。
  //
  // 代价是并发语义变了：两个 set_sky_box 可能同时在算。这不危险 ——
  // 它们各自算各自的 env/maps，提交时按锁内顺序**后者胜**，与"快速连点两个
  // 场景、最后一个生效"的直觉一致。用 device_ 指针做一次"设备还在"的判据，
  // 真正的资源创建仍全部发生在锁内。
  auto fail = [&](const std::string& m) {
    if (err) *err = m;
    return false;
  };
  if (base_name.empty()) return fail("set_sky_box: 场景名为空");

  // 先把六张面读进 CPU（后续 IBL 要用同一份像素）。
  //
  // 为什么要自己读而不是从 ICubeMap 读回：立方体**没有** readback
  // （ICubeMap 的接口上没有 readback_rgba8，见 ibl.h 的说明），而 IBL 的
  // 三张表必须在**线性亮度**上积分 —— 必须拿到原始 8bit 像素。
  prim::IblEnvironment env;
  if (!load_cube_faces_to_environment(cube_map_dir, base_name, &env, err)) return false;

  // CPU 侧预计算 —— 只算**环境相关**的两张表（辐照度 32²、预滤波 128²×5）。
  //
  // BRDF LUT **不在这里**：build_ibl_brdf_lut 的签名里没有 env 参数，它只依赖
  // IblConfig，所以对任何天空盒产出的都是逐字节相同的表。以前它在这个链里，
  // 于是每切一次天空盒就重算约 6.1 秒（本机 Release 实测）的重复工作，占整套
  // 预计算(约 7.6 秒)的 80%。现在它归 init 的 create_brdf_lut_once()，终身复用。
  //
  // 分段调用而不用 build_ibl_maps：手机上前两段耗时相差一个数量级，
  // 一次性调用时日志里只有"总共十几秒"这一个数，根本看不出是哪一段吃掉了时间。
  // 分段各打一条，下次调参才有依据。
  struct Stage {
    const char* name;
    double ms;
  };
  Stage stages[2] = {{"辐照度", 0}, {"预滤波", 0}};
  prim::IblMaps maps;
  {
    const prim::IblConfig cfg = prim::kIblDefaultConfig;
    auto timed = [](auto&& fn, double* out_ms) {
      const auto t0 = std::chrono::steady_clock::now();
      const dev::Status s = fn();
      const auto t1 = std::chrono::steady_clock::now();
      *out_ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
      return s;
    };
    if (!timed([&] { return prim::build_ibl_irradiance(env, cfg, &maps.irradiance); },
               &stages[0].ms)
             .ok() ||
        !timed([&] { return prim::build_ibl_prefiltered(env, cfg, &maps.prefiltered); },
               &stages[1].ms)
             .ok()) {
      return fail("set_sky_box(" + base_name + "): CPU 预计算失败");
    }
  }
  __android_log_print(ANDROID_LOG_INFO, "MagicBlocks",
                      "IBL 预计算: %s %.1fms | %s %.1fms = %.1fms "
                      "(辐照度 %u², 预滤波 %u²×%u; BRDF LUT 复用启动时那份)",
                      stages[0].name, stages[0].ms, stages[1].name, stages[1].ms,
                      stages[0].ms + stages[1].ms, maps.irradiance.base_size,
                      maps.prefiltered.base_size, maps.prefiltered.mip_levels);

  // 【第二段：创建 GPU 资源 —— 持锁】
  std::lock_guard<std::mutex> lk(mutex_);
  auto fail_locked = [&](const std::string& m) {
    if (err) *err = m;
    last_error_ = m;
    return false;
  };
  if (!device_) return fail_locked("set_sky_box: 设备未初始化");

  // 建 GPU 立方体（与 source_env 同源，所以背景与 IBL 必然一致）。
  const std::uint8_t* face_ptrs[res::kCubeFaceCount];
  for (std::uint32_t f = 0; f < res::kCubeFaceCount; ++f) {
    face_ptrs[f] = env.faces[f].data();
  }
  auto cube_r = prim::create_cube_map_from_pixels(*device_, env.width, env.height, face_ptrs);
  if (!cube_r.ok()) {
    return fail_locked("set_sky_box(" + base_name + "): 建立方体贴图失败: " + cube_r.message());
  }
  std::unique_ptr<res::ICubeMap> new_cube = cube_r.take();

  // 全部建到临时变量里：任何一步失败都**不改变**当前天空盒。
  //
  // 注意这里**没有** new_lut：BRDF LUT 与环境无关，由 init 的
  // create_brdf_lut_once() 建一次、全程复用。以前它在这里被每次重建，
  // 是本函数等待时间里最大的一块(约 6.1 秒)。
  std::unique_ptr<res::ICubeMap> new_irradiance;
  std::vector<std::unique_ptr<res::ICubeMap>> new_prefiltered;
  if (!upload_ibl_resources(maps, &new_irradiance, &new_prefiltered, err)) {
    return fail_locked("set_sky_box(" + base_name + "): IBL 上传失败（已保留原天空盒）: " +
                       (err != nullptr ? *err : std::string()));
  }

  // 采样器：立方体用 Linear + ClampToEdge（面内回绕会把边缘拉成条纹，
  // 见 sky.h 的 SkyPassDesc::sampler 注释）；BRDF LUT 复用同一个采样器
  // （两者要求的过滤/寻址完全一致）。
  res::SamplerDesc sd{};
  sd.min_filter = res::FilterMode::Linear;
  sd.mag_filter = res::FilterMode::Linear;
  sd.wrap_u = res::WrapMode::ClampToEdge;
  sd.wrap_v = res::WrapMode::ClampToEdge;

  auto samp_r = device_->create_sampler(sd);
  if (!samp_r.ok()) return fail_locked("set_sky_box: 建采样器失败: " + samp_r.message());

  // 提交：全部成功后才替换。
  sky_cube_ = std::move(new_cube);
  sky_box_name_ = base_name;
  ibl_irradiance_ = std::move(new_irradiance);
  ibl_prefiltered_ = std::move(new_prefiltered);
  ibl_cube_sampler_ = samp_r.take();
  // 现在生效的是**真实天空盒**，不再是中性环境。这个标记决定
  // using_neutral_ibl() 的返回值，以及日志/UI 里"这些材质在什么环境下看的"。
  neutral_ibl_active_ = false;

  // 天空盒通道（ISkyPass）：形状取决于交换链；有 surface 时建。
  if (swapchain_ != nullptr) {
    if (!rebuild_pbr_pipelines(err)) return fail_locked(*err);
  }
  last_error_.clear();
  return true;
}

// 关掉天空盒：回到**中性默认环境**（有环境光、无天空背景、清屏色背景）。
//
// 语义变化说明(这是有意的,不是降级):
//   以前清空之后 IBL 三张表全为 null → PBR 的环境项为 0 → 金属纯黑。
//   那让"关掉背景"和"材质失效"在画面上长得一样,用户无法区分是自己关了背景
//   还是材质切换坏了。
//   现在清空之后回到中性默认环境(启动时就建好的那份):环境光仍在，
//   只是没有具体天空可看、也没有具体环境可反射。金属依然能反映粗糙度/金属度,
//   只是反射的是一片中性灰 —— 物理上正确,且与"选了天空盒"在画面上可区分。
//
// 幂等：没有天空盒时调用不报错、不崩（UI 可能重复点），且会确保中性环境在场。
void SceneRenderer::clear_sky_box() {
  std::lock_guard<std::mutex> lk(mutex_);
  // 顺序无所谓，但先拆通道再拆贴图：通道持有 cube 的引用。
  sky_pass_.reset();
  sky_cube_.reset();
  sky_box_name_.clear();

  // 丢掉用户天空盒的 IBL，换回中性环境。
  // **BRDF LUT 不动**：它与环境无关，是整个进程共用的一份。
  ibl_irradiance_.reset();
  ibl_prefiltered_.clear();
  neutral_ibl_active_ = false;

  // 重建中性环境。失败**不吞掉**：没有环境光的 PBR 会在画面上表现为
  // "材质切了但没反应"，那正是我们要消灭的症状，必须让错误可见。
  std::string err;
  if (!create_neutral_ibl(&err)) {
    // create_neutral_ibl 内部已把原因写进 last_error_；这里保留它，
    // 不覆盖成更笼统的信息。同时保留 sky_* 已清空的状态（回到无背景）。
    return;
  }

  // 管线本身保留（形状没变，可以继续用）：只有 pass 依赖天空盒的资源。
  last_error_.clear();
}

// 按交换链形状重建 PBR 管线与天空盒通道。
//
// 形状必须与 rebuild_pipeline_for_swapchain 逐项相同（color_format / samples /
// has_depth / from_swapchain）—— 差异会让 vkCmdDraw 被静默丢弃。
bool SceneRenderer::rebuild_pbr_pipelines(std::string* err, bool force) {
  auto fail = [&](const std::string& m) {
    if (err) *err = m;
    last_error_ = m;
    return false;
  };
  // 先把旧管线清掉：形状变了（换 MSAA / 换分辨率）之后旧管线立即不兼容。
  //
  // 【t52 D9：同一形状不再重复建 —— 但**不跳过**】
  //
  // 这里曾经写成"形状相同就 return true"。那是错的，而且是那种**看起来更快**的
  // 错：`sky_pass_` 要等所有 GPU 资源都就绪之后才建得出来，而调用点里
  // set_sky_box 会带着新立方体再调一次本函数 —— 形状没变，跳过就把这次调用
  // 吞掉了，天空盒那张立方体永远不会到 pass 里（静默、无报错、画面只是没背景）。
  // 所以重建是**正常路径**，省时间要省在"真的不需要重建"的地方，而不是靠
  // 一个只看形状的早退。
  (void)force;
  pbr_pipeline_.reset();
  pbr_pipeline_blend_.reset();
  sky_pass_.reset();
  pbr_pipeline_hash_ = 0;
  pbr_pipeline_blend_hash_ = 0;
  pbr_pipeline_shape_valid_ = false;

  if (!device_) return fail("rebuild_pbr_pipelines: 设备未初始化");
  auto* vkdev = dynamic_cast<backend::VulkanRenderDevice*>(device_.get());
  if (vkdev == nullptr) return fail("rebuild_pbr_pipelines: 需要 VulkanRenderDevice");

  // 没有 IBL 就没有 PBR（见 pbr_ready()），不必建管线。
  //
  // 注意判据是"IBL 三张表在不在"，**不是** sky_cube_ 在不在：中性默认环境下
  // sky_cube_ 为 null（没有可显示的天空背景），但 IBL 表齐全 —— 那是一种
  // 合法的"有环境光、无天空背景"状态。曾经这里用 sky 相关判据的思路写过，
  // 后果是默认环境建好了却永远不建 PBR 管线，画面静默停在 cube.frag 老路径。
  if (ibl_irradiance_ == nullptr || ibl_brdf_lut_ == nullptr || ibl_prefiltered_.empty()) {
    return true;
  }

  backend::AttachmentShape shape{};
  shape.color_format = swapchain_->format();
  shape.has_depth = swapchain_has_depth_;
  shape.depth_format = device::Format::D16_UNORM;
  shape.samples = effective_msaa_samples_;
  shape.from_swapchain = true;

  // 不透明与透明各一条（同 ShaderKey + 不同 raster → 不同管线）。
  {
    auto pr = vkdev->create_pipeline_for_shape(
        pbr_pipeline_desc(effective_msaa_samples_, swapchain_has_depth_, /*transparent=*/false),
        shape);
    if (!pr.ok()) return fail("按交换链形状建 PBR 管线失败: " + pr.message());
    pbr_pipeline_ = pr.take();
    pbr_pipeline_hash_ = pbr_pipeline_->hash();
  }
  {
    auto pr = vkdev->create_pipeline_for_shape(
        pbr_pipeline_desc(effective_msaa_samples_, swapchain_has_depth_, /*transparent=*/true),
        shape);
    if (!pr.ok()) return fail("按交换链形状建 PBR 透明管线失败: " + pr.message());
    pbr_pipeline_blend_ = pr.take();
    pbr_pipeline_blend_hash_ = pbr_pipeline_blend_->hash();
  }

  // 天空盒通道。它与 PBR 共用同一张立方体 —— 背景与反射同源。
  // 中性默认环境（没有用户天空盒）时 sky_cube_ 为空：此时**只建 PBR 管线**，
  // 不建天空通道（背景走清屏色）。旧代码无条件建，prepare(nullptr) 直接失败。
  if (sky_cube_ != nullptr) {
    auto sky = prim::create_sky_pass(*device_);
    if (sky == nullptr) return fail("rebuild_pbr_pipelines: create_sky_pass 返回空");
    prim::SkyPassDesc sd{};
    sd.target_shape.color_format = shape.color_format;
    sd.target_shape.has_depth = shape.has_depth;
    sd.target_shape.samples = shape.samples;
    sd.cube = sky_cube_.get();
    // 天空盒要求 Linear + ClampToEdge（面内回绕会把边缘拉成条纹）。
    sd.sampler.min_filter = res::FilterMode::Linear;
    sd.sampler.mag_filter = res::FilterMode::Linear;
    sd.sampler.wrap_u = res::WrapMode::ClampToEdge;
    sd.sampler.wrap_v = res::WrapMode::ClampToEdge;
    if (auto s = sky->prepare(sd); !s.ok()) {
      return fail("rebuild_pbr_pipelines: 天空盒 prepare 失败: " + s.message);
    }
    sky_pass_ = std::move(sky);
  }
  // 记下这份管线是按**哪个形状**建的 —— 上面那条"形状相同就跳过"的判据
  // 完全依赖这四个字段。不记就等于每帧重建（正确但慢），记错就跳过了该建的。
  pbr_pipeline_shape_color_ = shape.color_format;
  pbr_pipeline_shape_depth_ = shape.has_depth;
  pbr_pipeline_shape_samples_ = shape.samples;
  pbr_pipeline_shape_from_swapchain_ = shape.from_swapchain;
  pbr_pipeline_shape_valid_ = true;
  return true;
}

// 读六张面 PNG → IblEnvironment（CPU，纯文件 IO）。
bool SceneRenderer::load_cube_faces_to_environment(const std::string& cube_map_dir,
                                                   const std::string& base_name,
                                                   prim::IblEnvironment* out, std::string* err) {
  auto fail = [&](const std::string& m) {
    if (err) *err = m;
    last_error_ = m;
    return false;
  };
  if (out == nullptr) return fail("load_cube_faces: out 为空");

  // HDR 优先:`<dir>/<base>.hdr`(等距柱状单图)→ CPU 烘成六面 RGBA8。
  // 只有不存在时才退回原来的六面 PNG 路径。两条路径产出的 IblEnvironment
  // 形状相同,后面的 IBL 预计算/上传完全不分叉。
  {
    const std::string hdr_path = cube_map_dir + "/" + base_name + ".hdr";
    std::error_code hdr_ec;
    if (std::filesystem::is_regular_file(hdr_path, hdr_ec)) {
      auto img = res::load_radiance_hdr(hdr_path);
      if (!img.ok()) {
        return fail("load_cube_faces: 读 HDR 失败: " + hdr_path + "（" + img.message() + "）");
      }
      const res::HdrImage& hdr = img.value();
      // 512 是移动端"画质/带宽"的既有折中(与打包进 APK 的六面 PNG 同尺寸)。
      // exposure 传 0 = auto:按中位亮度自动曝光,否则室内场景整片发黑。
      if (auto s = prim::equirect_to_environment(hdr.rgb.data(), hdr.width, hdr.height, 512, 0.0f,
                                                 out);
          !s.ok()) {
        return fail("load_cube_faces: HDR → 六面失败: " + hdr_path + "（" + s.message + "）");
      }
      // 六面 RGBA8 只用于天空盒显示；IBL 直接对浮点辐射度积分，保住 8bit
      // 装不下的小太阳/高频高光。
      if (auto s2 = prim::set_hdr_source(out, hdr.width, hdr.height, hdr.rgb.data());
          !s2.ok()) {
        return fail("load_cube_faces: HDR 浮点源失败: " + s2.message);
      }
      __android_log_print(ANDROID_LOG_INFO, "MagicBlocks",
                          "天空盒 HDR: %s %ux%u -> 512 六面，IBL 走浮点源", base_name.c_str(),
                          hdr.width, hdr.height);
      return true;
    }
  }

  std::vector<std::uint8_t> faces[res::kCubeFaceCount];
  std::uint32_t w = 0, h = 0;
  const prim::CubeFacePaths paths{cube_map_dir, base_name};
  for (std::uint32_t f = 0; f < res::kCubeFaceCount; ++f) {
    const std::string path = paths.path(static_cast<res::CubeFace>(f));
    // read_png_rgba8 是引擎自带的零依赖解码器（src/core/image_io.h），
    // 与 create_cube_map_from_faces 用的是同一个 —— 两条路径读出的像素必然一致。
    magicblocks::ImageRgba8 img;
    std::string read_err;
    if (!magicblocks::read_png_rgba8(path, &img, &read_err)) {
      return fail("load_cube_faces: 读图失败: " + path + "（" + read_err + "）");
    }
    if (f == 0) {
      w = img.width;
      h = img.height;
    } else if (img.width != w || img.height != h) {
      return fail("load_cube_faces: 六面尺寸不一致（第 " + std::to_string(f) + " 面是 " +
                  std::to_string(img.width) + "x" + std::to_string(img.height) +
                  "，第 0 面是 " + std::to_string(w) + "x" + std::to_string(h) + "）");
    }
    faces[f] = std::move(img.pixels);
  }
  const std::uint8_t* ptrs[res::kCubeFaceCount];
  for (std::uint32_t f = 0; f < res::kCubeFaceCount; ++f) ptrs[f] = faces[f].data();
  if (auto s = prim::make_environment(w, h, ptrs, out); !s.ok()) {
    return fail("load_cube_faces: " + s.message);
  }
  return true;
}

// 上传 IBL 的**环境相关**两张表（辐照度 + 预滤波）。
//
// 注意函数名与参数的变化:以前这里还顺带传 BRDF LUT,那条路让"每换一个天空盒
// 就重算一份逐字节相同的 LUT"成立 —— LUT 与环境无关(签名里没有 env),现在
// 归 create_brdf_lut_once() 一次建好。这里只管真正依赖环境的那两张。
//
// **不**改动 SceneRenderer 的成员（失败可安全丢弃）。
bool SceneRenderer::upload_ibl_resources(const prim::IblMaps& maps,
                                         std::unique_ptr<res::ICubeMap>* irradiance,
                                         std::vector<std::unique_ptr<res::ICubeMap>>* prefiltered,
                                         std::string* err) {
  auto fail = [&](const std::string& m) {
    if (err) *err = m;
    last_error_ = m;
    return false;
  };
  if (!device_) return fail("IBL 上传: 设备未初始化");

  // ① 先**预取纹理页**，再传。
  //
  // 【真机实测的失败】少了这一步，天空盒切换会走到：
  //   build_ibl: 上传 BRDF LUT 失败: VulkanTexture(256x256, size=262144):
  //   内存不足: ... [桶 Texture];当前页无空位 —— 请先 reserve_pages() 预取整页
  // 分配器**从不**自己触发 VMA（M1/M2 的硬约束：热路径 0 次 VMA 调用），
  // 所以"用之前先预取"是调用方的义务。此前的 create_resources 只预取了
  // Vertex/Index/Staging 三个桶，Texture 桶一直是 0 页 —— 之前没人从这条路
  // 传纹理，所以一直没暴露。
  //
  // 放在上传**之前**而不是预计算之前：预计算已经在锁外做完了（见 set_sky_box），
  // 这里只剩微秒级的上传，预取必须紧挨着它的唯一使用者。
  // 设备页 64 MB，一页足够装下辐照度 + 5 级预滤波 + BRDF LUT（合计 ~1.7 MB）。
  {
    res::IMemoryAllocator* alloc = device_->memory_allocator();
    if (alloc == nullptr) return fail("IBL 上传: 设备没有内存分配器");
    if (alloc->page_count(res::MemoryKind::Texture) == 0) {
      if (auto s = alloc->reserve_pages(res::MemoryKind::Texture, 1); !s.ok()) {
        return fail("IBL 上传: 预取纹理页失败: " + s.message);
      }
    }
  }

  // ① CPU 侧预计算已由 set_sky_box 在**锁外**分段完成，这里只管上传。
  //
  // ② 辐照度：单级立方体。
  {
    prim::IblCubeMips single;
    single.base_size = maps.irradiance.base_size;
    single.mip_levels = 1;
    for (std::uint32_t f = 0; f < res::kCubeFaceCount; ++f) {
      single.levels[f].push_back(maps.irradiance.levels[f][0]);
    }
    auto r = prim::upload_ibl_cube(*device_, single);
    if (!r.ok()) return fail("IBL 上传: 辐照度失败: " + r.message());
    *irradiance = r.take();
  }

  // ③ 预滤波：**每一级单独一张立方体**。
  //
  // 原因：ICubeMap 没有 mip 链（vulkan_cubemap.cpp 里 ici.mipLevels = 1 写死），
  // upload_ibl_cube 对 mip_levels != 1 明确返回 Unsupported —— 这是刻意的，
  // 静默只传第 0 级会让所有材质都变成镜子（粗糙度完全失效）。
  //
  // 代价是显存：128² + 64² + 32² + 16² + 8² ≈ 6 × 21.8k 像素 × 4B ≈ 660KB。
  // 对移动端完全可接受，换来的是"粗粗糙度能正确采到低通结果"。
  prefiltered->clear();
  prefiltered->reserve(maps.prefiltered.mip_levels);
  for (std::uint32_t m = 0; m < maps.prefiltered.mip_levels; ++m) {
    prim::IblCubeMips single;
    single.base_size = maps.prefiltered.level_size(m);
    single.mip_levels = 1;
    for (std::uint32_t f = 0; f < res::kCubeFaceCount; ++f) {
      single.levels[f].push_back(maps.prefiltered.levels[f][m]);
    }
    auto r = prim::upload_ibl_cube(*device_, single);
    if (!r.ok()) {
      return fail("IBL 上传: 预滤波第 " + std::to_string(m) + " 级失败: " + r.message());
    }
    prefiltered->push_back(r.take());
  }

  return true;
}

// BRDF LUT 的一次性创建。**与环境无关**，所以进程生命周期内只做一次。
//
// 为什么把它从 set_sky_box 里搬出来：build_ibl_brdf_lut 的签名里就没有
// IblEnvironment 参数 —— 它只依赖 IblConfig。以前它却在 set_sky_box 的
// `irr || pre || lut` 链里，于是每切一次天空盒就重算一份**逐字节相同**的结果。
// 本机 Release 实测 256² 约 6.1 秒，占整套预计算(约 7.6 秒)的 80%。
//
// 失败必须显式返回 false：没有 LUT 的 PBR 会在镜面项上采到未定义内容，
// 而那种画面"看起来只是有点怪"，没人能联想到 LUT 上。
bool SceneRenderer::create_brdf_lut_once(std::string* err) {
  auto fail = [&](const std::string& m) {
    if (err) *err = m;
    last_error_ = m;
    return false;
  };
  if (!device_) return fail("create_brdf_lut_once: 设备未初始化");
  if (ibl_brdf_lut_ != nullptr) return true;  // 幂等

  res::IMemoryAllocator* alloc = device_->memory_allocator();
  if (alloc == nullptr) return fail("create_brdf_lut_once: 设备没有内存分配器");
  if (alloc->page_count(res::MemoryKind::Texture) == 0) {
    if (auto s = alloc->reserve_pages(res::MemoryKind::Texture, 1); !s.ok()) {
      return fail("create_brdf_lut_once: 预取纹理页失败: " + s.message);
    }
  }

  // 【t52 D15】启动 LUT 用 128²：它与环境无关、终身复用，128²×256 次积分
  // 已经收敛；原来的 256²×1024 在真机上要 ~12 s，全部压在 UI 线程上，
  // 是"点开 app 十几秒黑屏"的主因（t18 实测 create_resources 12.03 s）。
  prim::IblConfig lut_cfg = prim::kIblDefaultConfig;
  lut_cfg.brdf_lut_size = 128;
  prim::IblTexture2D lut;
  if (auto s = prim::build_ibl_brdf_lut(lut_cfg, &lut); !s.ok()) {
    return fail("create_brdf_lut_once: 预计算失败: " + s.message);
  }
  auto r = prim::upload_ibl_texture(*device_, lut);
  if (!r.ok()) return fail("create_brdf_lut_once: 上传失败: " + r.message());
  ibl_brdf_lut_ = r.take();
  return true;
}

// 中性默认环境的建立：严格常量环境 + kIblNeutralConfig。
//
// 只做"环境相关"的两张表(辐照度/预滤波)；BRDF LUT 由 create_brdf_lut_once
// 独立负责 —— 两者生命周期不同(一个跟环境走、一个跟进程走)，混在一起正是
// 之前那个"每次切天空盒重算 LUT"的性能 bug 的成因。
bool SceneRenderer::create_neutral_ibl(std::string* err) {
  auto fail = [&](const std::string& m) {
    if (err) *err = m;
    last_error_ = m;
    return false;
  };
  if (!device_) return fail("create_neutral_ibl: 设备未初始化");

  // ① 严格常量环境。尺寸取 8²：常量环境下任何 >= 2 的尺寸结果都一样
  //    （见 ibl.h 的实测数据），8² 足够让立方体面内插值不露出量化台阶。
  prim::IblEnvironment env;
  if (auto s = prim::make_neutral_environment(8, &env); !s.ok()) {
    return fail("create_neutral_ibl: " + s.message);
  }

  // ② CPU 预计算。用中性档：常量环境下 16²/32² 与 32²/128² 逐字节相同
  //    （实测见 ibl.h），全质量档纯属浪费 1.4 秒。
  prim::IblCubeMips irr;
  prim::IblCubeMips pre;
  const prim::IblConfig cfg = prim::kIblNeutralConfig;
  {
    const dev::Status st1 = prim::build_ibl_irradiance(env, cfg, &irr);
    if (!st1.ok()) return fail("create_neutral_ibl: 辐照度预计算失败: " + st1.message);
    const dev::Status st2 = prim::build_ibl_prefiltered(env, cfg, &pre);
    if (!st2.ok()) return fail("create_neutral_ibl: 预滤波预计算失败: " + st2.message);
  }

  // ③ 上传。失败时**不改动成员**（upload_ibl_resources 的契约）。
  std::unique_ptr<res::ICubeMap> new_irr;
  std::vector<std::unique_ptr<res::ICubeMap>> new_pre;
  prim::IblMaps maps;
  maps.irradiance = std::move(irr);
  maps.prefiltered = std::move(pre);
  if (!upload_ibl_resources(maps, &new_irr, &new_pre, err)) {
    return fail("create_neutral_ibl: 上传失败: " + (err != nullptr ? *err : std::string()));
  }

  // ④ 采样器：与真实天空盒同口径（Linear + ClampToEdge）。
  //    面内回绕会把立方体边缘拉成条纹（见 sky.h 的说明）。
  if (ibl_cube_sampler_ == nullptr) {
    res::SamplerDesc sd{};
    sd.min_filter = res::FilterMode::Linear;
    sd.mag_filter = res::FilterMode::Linear;
    sd.wrap_u = res::WrapMode::ClampToEdge;
    sd.wrap_v = res::WrapMode::ClampToEdge;
    auto samp = device_->create_sampler(sd);
    if (!samp.ok()) return fail("create_neutral_ibl: 建采样器失败: " + samp.message());
    ibl_cube_sampler_ = samp.take();
  }

  // ⑤ 提交。
  ibl_irradiance_ = std::move(new_irr);
  ibl_prefiltered_ = std::move(new_pre);
  neutral_ibl_active_ = true;
  __android_log_print(ANDROID_LOG_INFO, "MagicBlocks",
                      "使用内置中性默认 IBL（无天空盒）: 严格常量环境 %.3f 线性灰, "
                      "辐照度 %u², 预滤波 %u²×%u",
                      prim::kNeutralEnvironmentLinearGray,
                      prim::kIblNeutralConfig.irradiance_size,
                      prim::kIblNeutralConfig.prefilter_size,
                      prim::kIblNeutralConfig.prefilter_mip_levels);
  return true;
}


bool SceneRenderer::pbr_ready() const {
  // 没有 IBL 也能渲染 PBR（只是环境项为 0），但那样金属会是全黑 —— 那不是
  // 有用的画面。所以"PBR 可用" = 有材质 + 有 IBL + 管线建好。
  //
  // 【默认环境让这条判据在冷启动就为真】
  //   以前 ibl_irradiance_ 只在用户**选了天空盒**之后才非空，于是冷启动第一帧
  //   pbr_ready() 恒为假 → 画面落到 cube.frag 老通路 → 用户看到的立方体是
  //   面标签色的调试画面，拖材质滑条毫无反应，于是得出"材质联动是坏的"。
  //   现在中性默认环境在 init 里就建好，这条判据冷启动即为真，
  //   **不需要先选天空盒就能验收 16 预设 × 7 参数**。
  // 【门控只看"设备与 IBL 就绪"，**不看**场景里有没有 item】
  //
  // 这条单一职责是刻意的：把"场景还空着"混进来，会让"设备坏了"和"还没加
  // 模型"涨成同一个信号，两类完全不同的故障就分不清了。空场景由
  // record_pbr_scene 报一条 last_error_（见那里），不在这里拦。
  //
  // 也不能反过来让"有 item"成为必要条件：那样冷启动第一帧就为假 →
  // 落到 cube.frag 老通路 → 用户看到面标签色的调试画面、拖材质滑条毫无反应，
  // 于是得出"材质联动是坏的"。这正是之前那个体验问题的成因。
  // 【透明性的真源和 record_pbr_scene 必须是同一个】
  //
  // 这里曾经读 material_cache_.transparent（"最后一次 set_material_preset 的材质"）。
  // 它和场景里实际的 item 无关，于是出现两种静默错：
  //   - material_cache_ 是玻璃、场景全是石头 → 这里要求 blend 管线存在，
  //     而 record_pbr_scene 实际要用不透明管线 → 门控与实际不一致；
  //   - 反过来 material_cache_ 是不透明的、场景里有玻璃 → 门控只检查了
  //     不透明管线，玻璃那一组建管线失败就会落到非 PBR 分支。
  // 现在两边都从**场景 item 各自的材质槽位**推导。
  const bool transparent = scene_transparent_from_items();
  return ibl_irradiance_ != nullptr && ibl_brdf_lut_ != nullptr &&
         (transparent ? pbr_pipeline_blend_ != nullptr : pbr_pipeline_ != nullptr);
}

// 场景 item 是否走透明管线。**不报错、不校验**：它只回答"该看哪条管线"，
// 混用/查不到材质的判定留给 record_pbr_scene（那里才有 fail 通道）。
//
// 判据：只要**有任何一件**是透明材质就返回 true。
// 为什么不是"全部透明才 true"：混用场景在 record_pbr_scene 里会明确失败，
// 这里返回 true 只是让 pbr_ready() 把 blend 管线也纳入就绪条件，
// 避免"注定失败的帧"表现为 pbr_ready()=true 然后录制里才失败 —— 那会让
// 用户看到黑屏而不是错误。真正的判定只有一处，不在这里重复。
bool SceneRenderer::scene_transparent_from_items() const {
  return transparent_item_count() != 0;
}

std::size_t SceneRenderer::transparent_item_count() const {
  if (material_table_ == nullptr) return 0;
  std::size_t n = 0;
  for (const SceneItem& item : scene_items_) {
    const prim::MaterialDesc* md = material_table_->desc_of(item.material);
    if (md != nullptr && md->transparent) ++n;
  }
  return n;
}

// 实例数下限 1：设备帧在**单实例**时不绑实例缓冲（见 sketch_session.cpp 的
// kMinInstances 注释），缓冲不能是 0 字节。上限见 kMaxPbrInstances。
constexpr std::size_t kPbrInstanceCapacityMin = 1;

// 模型管线的实例流（t31）。**一条**，内容是"单位阵 + 默认材质"。
//
// 为什么要它：kL3SceneVS 无条件用 i.*（见 model_pipeline_desc 的说明），
// 它的 SPIR-V 声明了 location 8..14。布局里有这些 location，就必须真绑一块
// 实例缓冲，否则 draw 时驱动读未定义内存。
//
// 为什么内容恒定：模型通路的相机绕物体转、物体自己不动（world 恒为单位阵），
// 且只有一个模型、没有逐实例材质。所以建一次就够，不像 PBR 那样需要按
// 场景/材质变化重传。
bool SceneRenderer::ensure_model_instance(std::string* err) {
  auto fail = [&](const std::string& m) {
    if (err) *err = m;
    last_error_ = m;
    return false;
  };
  if (!device_) return fail("ensure_model_instance: 设备未初始化");
  if (model_instance_buffer_ != nullptr) return true;  // 建过就不动

  prim::InstanceAttribs ia{};
  // 单位阵（列主序）。写死而不是从 Mat4::identity() 拷：这里要的就是"不变"，
  // 任何依赖当前相机/模型状态的值都会让这条缓冲需要跟着重传。
  const float kIdentity[16] = {1.f, 0.f, 0.f, 0.f,
                               0.f, 1.f, 0.f, 0.f,
                               0.f, 0.f, 1.f, 0.f,
                               0.f, 0.f, 0.f, 1.f};
  for (int k = 0; k < 16; ++k) ia.model[k] = kIdentity[k];
  // 默认材质：不透明白、无自发光、粗糙。与 prim::default_material_preset() 的
  // 基线一致，保证模型在未选材质时与 PBR 通路的观感一致。
  ia.base_color[0] = 1.0f;
  ia.base_color[1] = 1.0f;
  ia.base_color[2] = 1.0f;
  ia.base_color[3] = 1.0f;
  ia.emissive[0] = 0.0f;
  ia.emissive[1] = 0.0f;
  ia.emissive[2] = 0.0f;
  ia.roughness = 0.5f;
  ia.metallic = 0.0f;

  res::BufferDesc bd{};
  bd.size = sizeof(prim::InstanceAttribs);
  bd.usage = res::BufferUsage::Vertex;
  auto br = device_->create_buffer(bd);
  if (!br.ok()) return fail("ensure_model_instance: 建实例缓冲失败: " + br.message());
  model_instance_buffer_ = br.take();
  if (auto s = model_instance_buffer_->upload(&ia, sizeof(ia)); !s.ok()) {
    return fail("ensure_model_instance: 写实例缓冲失败: " + s.message);
  }
  model_instance_buffer_->flush_pending();
  return true;
}

bool SceneRenderer::upload_material_instance(std::string* err) {
  auto fail = [&](const std::string& m) {
    if (err) *err = m;
    last_error_ = m;
    return false;
  };
  if (!device_) return fail("upload_material_instance: 设备未初始化");

  // 场景/材质没变就不动 GPU：一次设备页上传是 vkCmdCopyBuffer + 一次 submit 等待，
  // 对"用户没碰任何滑杆"的帧来说纯属浪费，还会持续消耗 Staging 槽位。
  if (!pbr_instance_dirty_ && pbr_instance_buffer_ != nullptr) return true;

  // 一条 item = 一条 InstanceAttribs，顺序与 scene_items_ 一致
  // （分组绘制靠 first_instance + instance_count 从这里切片，见 build_item_groups）。
  const std::size_t count = scene_items_.empty() ? kPbrInstanceCapacityMin
                                                 : scene_items_.size();
  std::vector<prim::InstanceAttribs> rows(count);
  for (std::size_t i = 0; i < scene_items_.size(); ++i) {
    const SceneItem& item = scene_items_[i];
    prim::InstanceAttribs& ia = rows[i];
    // 世界矩阵直接 memcpy（列主序，与 shader 的期望同序）。
    for (int k = 0; k < 16; ++k) ia.model[k] = item.world.m[k];

    // 材质参数**只能**来自材质表：item.material 是唯一权威来源。
    // 取不到就是 set_scene_items 的校验漏了 —— 明确报错，绝不回落默认材质
    // （回落的表现是"这个物体的材质没生效"，正是我们要消灭的症状）。
    const prim::MaterialDesc* md =
        material_table_ != nullptr ? material_table_->desc_of(item.material) : nullptr;
    if (md == nullptr) {
      return fail("upload_material_instance: 材质槽位 " + std::to_string(item.material) +
                  " 在材质表里查不到（材质表为空或槽位已失效）");
    }
    const prim::StandardParams& p = md->params;
    // 材质参数 → 实例顶点流：**按 kMaterialParamRoutes 搬，不在这里认字段名**。
    //
    // 改动前这里是 10 行手抄（`ia.base_color[0] = p.base_color[0];` …），
    // 与 D5 里那些手抄结构体表是同一个病：加一个参数它不会自己过来，
    // 而 GPU 读到脏数据时 Vulkan 一句报错都没有 —— `clearcoat` 就这样
    // "到了 CPU 结构体却没到 GPU"。
    //
    // 现在只有一句。`upload_material_params` 返回它实际搬了几条 route，
    // 与表长不等就是表本身坏了（static_assert 已保证不会，这里是运行期双保险）：
    // 返回值小于表长意味着某个 route 的名字在参数表里查不到 —— 那等于静默丢参数，
    // 必须大声失败而不是画出一块没有该效果的材质。
    const prim::u32 moved = prim::upload_material_params(p, &ia);
    if (moved != prim::kMaterialParamRouteCount) {
      return fail("upload_material_instance: 材质参数搬运不完整（" + std::to_string(moved) +
                  "/" + std::to_string(prim::kMaterialParamRouteCount) +
                  " 条 route 生效）—— kMaterialParamRoutes 有名字在参数表里查不到");
    }
  }

  const std::size_t bytes = rows.size() * sizeof(prim::InstanceAttribs);
  // 缓冲要么没建过、要么**装不下当前实例数**（用户换了模型数/场景 item 数变了）。
  // 装不下时继续往旧缓冲里写就是越界 —— 要重建。
  // pbr_instance_capacity_ 记录现有缓冲的**条数**，不是字节数（避免每次除 sizeof）。
  if (pbr_instance_buffer_ == nullptr || pbr_instance_capacity_ < rows.size()) {
    res::BufferDesc bd{};
    bd.size = bytes;
    bd.usage = res::BufferUsage::Vertex;
    auto br = device_->create_buffer(bd);
    if (!br.ok()) return fail("upload_material_instance: 建实例缓冲失败: " + br.message());
    pbr_instance_buffer_ = br.take();
    pbr_instance_capacity_ = rows.size();
  }
  if (auto s = pbr_instance_buffer_->upload(rows.data(), bytes); !s.ok()) {
    return fail("upload_material_instance: 写实例缓冲失败: " + s.message);
  }
  pbr_instance_buffer_->flush_pending();
  pbr_instance_dirty_ = false;
  // 计数放在**写完且 flush 之后**：上面的几个 return false 分支不该让计数上涨，
  // 否则"上传失败"会被当成"上传过"，instance_upload_count() 这个探针就失去意义。
  ++instance_upload_count_;
  return true;
}

bool SceneRenderer::record_pbr_scene(res::ICommandList* cmd, dev::IRenderTarget* target,
                                     const prim::Mat4& view_proj, const prim::Mat4& view,
                                     float qx, float qy, float qz, float qw, float scale,
                                     float pan_x, float pan_y, bool static_frame,
                                     std::string* err) {
  (void)qx;
  (void)qy;
  (void)qz;
  (void)qw;
  (void)scale;
  (void)pan_x;
  (void)pan_y;
  auto fail = [&](const std::string& m) {
    if (err) *err = m;
    last_error_ = m;
    return false;
  };
  if (cmd == nullptr) return fail("record_pbr_scene: 命令列表为空");
  if (!pbr_ready()) return fail("record_pbr_scene: PBR 未就绪");

  // ---- 1) 每个 pass 的开始 ----
  //
  // 天空盒与场景**共用一个 pass**：天空盒用全屏三角形铺满，场景几何带深度测试
  // 盖在上面。分两个 pass 会多一次 clear + 一次 attachment 切换，
  // 在移动端（tile-based）上等于把整个 tile 写两遍。
  res::RenderPassDesc pass{};
  pass.target = target;
  // 有天空盒时由天空盒自己铺满 → 整屏 clear 是纯浪费（跳过）。
  // 没天空盒时用清屏色兜底。
  pass.clear_color = !static_frame && sky_pass_ == nullptr;
  pass.clear_color_rgba[0] = 0.06f;
  pass.clear_color_rgba[1] = 0.07f;
  pass.clear_color_rgba[2] = 0.10f;
  pass.clear_color_rgba[3] = 1.0f;
  pass.clear_depth = !static_frame;
  pass.clear_depth_value = 1.0f;
  if (auto s = cmd->begin_pass(pass); !s.ok()) return fail("begin_pass(pbr): " + s.message);

  res::Viewport vp{};
  vp.width = static_cast<float>(width_);
  vp.height = static_cast<float>(height_);
  vp.min_depth = 0.f;
  vp.max_depth = 1.f;
  if (auto s = cmd->set_viewport(vp); !s.ok()) return fail("set_viewport(pbr): " + s.message);

  res::ScissorRect sc{};
  sc.width = static_cast<dev::u32>(width_);
  sc.height = static_cast<dev::u32>(height_);
  if (auto s = cmd->set_scissor(sc); !s.ok()) return fail("set_scissor(pbr): " + s.message);

  // ---- 2) 天空盒（先画，铺满整屏）----
  if (sky_pass_ != nullptr && sky_cube_ != nullptr) {
    // 天空盒只需要"视线朝向"，不需要平移：
    // make_sky_view_rotation_inverse(CameraSnapshot) 从 pose 重建视图矩阵的
    // 3x3 旋转部分（平移强制为零），从 desc 重建投影（只用到 kind / fov /
    // near-far / viewport 宽高比）。因此这里从 record_into 算好的 view 里
    // 把位姿拆回来：
    //   view 第 3 列（m[12..14]）= -R^T·t  →  eye = -transpose(R3)·t
    //   view 第 3 行（m[2],m[6],m[10]）= -f →  look = -该行
    const float* vm = view.m;
    const float tx = vm[12], ty = vm[13], tz = vm[14];
    const float eye_x = -(vm[0] * tx + vm[1] * ty + vm[2] * tz);
    const float eye_y = -(vm[4] * tx + vm[5] * ty + vm[6] * tz);
    const float eye_z = -(vm[8] * tx + vm[9] * ty + vm[10] * tz);
    const float fwd_x = -vm[2], fwd_y = -vm[6], fwd_z = -vm[10];

    prim::CameraSnapshot cam{};
    cam.desc.kind = prim::ProjectionKind::Perspective;
    cam.desc.viewport.width = width_;
    cam.desc.viewport.height = height_;
    cam.pose.position = prim::Vec3{eye_x, eye_y, eye_z};
    cam.pose.target = prim::Vec3{eye_x + fwd_x, eye_y + fwd_y, eye_z + fwd_z};
    cam.pose.up = prim::Vec3{0.0f, 1.0f, 0.0f};

    prim::SkyRecordOptions opt{};
    // 与场景共用 pass → 天空盒**不**清屏、也不清深度（深度已经由上面的
    // begin_pass 清过了；再清一次会把"天空盒 pass 自己清"的语义搅乱）。
    opt.clear_color = false;
    opt.clear_depth = false;
    if (auto s = sky_pass_->record(*cmd, cam, opt); !s.ok()) {
      return fail("record(sky): " + s.message);
    }
  }

  // ---- 3) 绑定 PBR 管线与三张 IBL 表 ----
  //
  // 透明/不透明是**两条管线**（blend 与 depthWrite 烘焙在管线里，不可运行时改）。
  //
  // 【逐件透明是唯一真源，不再看 material_cache_】
  //
  //   混合与写深度是**管线状态**而不是描述符状态，所以"这一件该不该透明"
  //   必须逐件从**它自己的材质槽位**读出来：item.material → 材质表 → MaterialDesc。
  //
  //   曾经这里读的是 `material_cache_.transparent` —— 那是"最后一次
  //   set_material_preset 设的材质"，和场景里到底有哪些 item 毫无关系。
  //   后果是**一个值带偏整个场景**：用户给某一件选了玻璃材质，若 material_cache_
  //   恰好不是它，整帧所有几何都按不透明画（玻璃变成实心块，且 Vulkan 不报错）；
  //   反过来更糟 —— 只要 material_cache_ 是玻璃，连石头都会被画成半透明。
  //   两种都是静默错，画面"看起来能跑"，正是最难查的那一类。
  //
  // 【分组】build_item_groups 目前只按**模型**分组。叠加透明维度有两种形态：
  //   - 一帧里所有 item 的透明性一致（绝大多数场景）：现状即可，一条管线画完；
  //   - 跨材质混用（同时有透明与不透明）：必须按透明性拆成两组、不透明先画
  //     透明后画（透明要看到后面的不透明结果）。
  //   第二种当前的数据结构还表达不了（同一模型下透明/不透明实例会被并进
  //   一个 ItemGroup），所以**明确报错**而不是取其中之一糊过去（D8 不静默降级）。
  //   等 SceneItem 拿到逐件 transparent 字段（B-4 待用户批准）后在这里拆组。
  //
  // 逐件从**各自的材质槽位**取 true/false，然后要求全帧一致。
  bool any_opaque = false;
  bool any_transparent = false;
  for (const SceneItem& item : scene_items_) {
    const prim::MaterialDesc* md =
        material_table_ != nullptr ? material_table_->desc_of(item.material) : nullptr;
    if (md == nullptr) {
      // set_scene_items 已经拦过；走到这里说明材质表在设场景之后被换掉了。
      return fail("record_pbr_scene: 材质槽位 " + std::to_string(item.material) +
                  " 在材质表里查不到（材质表在 set_scene_items 之后被换掉了？）");
    }
    if (md->transparent) {
      any_transparent = true;
    } else {
      any_opaque = true;
    }
    if (any_opaque && any_transparent) break;  // 混用已经成立，不必再看剩下的
  }
  // 【两种状态不会同时缺席】场景非空且每件都查到了材质，所以至少一个为真。
  // 真出现"都假"说明 scene_items_ 为空 —— 由下面 groups.empty() 的检查负责报错，
  // 这里选不透明只是给那条报错留一条能走通的路（选透明会让 pbr_ready() 的
  // 管线指针为空的诊断变得含糊）。
  if (any_opaque && any_transparent) {
    // 【这是 fail-loud，不是能力不足的托词】
    //
    // 静默取其中之一会画出**看起来正常**的一帧：玻璃被画成实心块（或者石头
    // 被画成半透明），几何位置全对、没有验证层报错、fps 也正常。
    // 用户只会觉得"这个材质好像不太对"，而这条线索会一路指错方向。
    return fail(
        "record_pbr_scene: 同一帧里同时存在透明与不透明材质，当前脚手架无法正确分组"
        "（透明/不透明是管线状态，必须拆成两组、不透明先画）。"
        "请把场景拆成两帧，或等 SceneItem 支持逐件 transparent 字段。"
        "这项检查是刻意失败的：静默按其中一个值画，玻璃会变成实心块且没有任何报错。");
  }
  const bool scene_transparent = any_transparent;
  res::IPipeline* pipe = scene_transparent ? pbr_pipeline_blend_.get() : pbr_pipeline_.get();
  const std::uint64_t pipe_hash =
      scene_transparent ? pbr_pipeline_blend_hash_ : pbr_pipeline_hash_;
  if (auto s = cmd->bind_pipeline(pipe, pipe_hash); !s.ok()) {
    return fail("bind_pipeline(pbr): " + s.message);
  }

  // 三组 IBL 表：辐照度（binding 8）、预滤波 ×5（binding 1..5）、BRDF LUT（binding 6）。
  // IBL 表：辐照度（binding 8）、预滤波 ×5（binding 1..5）、BRDF LUT（binding 6）。
  //
  // **5 张预滤波立方体全部绑定**，粗糙度插值在片元里做（见 pbr_scene.frag 的
  // prefiltered_at）。以前这里只按材质的 roughness 挑最近的一张绑上去，于是
  // 粗糙度滑条只能落在 5 个离散值上，拖动时画面会硬跳；而且材质一换就要
  // 重绑。全绑之后 binding 与粗糙度无关，材质切换只动实例缓冲。
  if (auto s = cmd->bind_sampled_cube(ibl_irradiance_->id(), ibl_cube_sampler_->id(),
                                      kPbrBindingIrradiance);
      !s.ok()) {
    return fail("bind_sampled_cube(irradiance): " + s.message);
  }
  for (res::u32 i = 0; i < kPbrPrefilterLevels; ++i) {
    if (i >= ibl_prefiltered_.size() || ibl_prefiltered_[i] == nullptr) {
      return fail("bind_sampled_cube(prefiltered): 缺少第 " + std::to_string(i) + " 级");
    }
    if (auto s = cmd->bind_sampled_cube(ibl_prefiltered_[i]->id(), ibl_cube_sampler_->id(),
                                        kPbrBindingPrefilteredBase + i);
        !s.ok()) {
      return fail("bind_sampled_cube(prefiltered #" + std::to_string(i) + "): " + s.message);
    }
  }
  if (auto s = cmd->bind_sampled_texture_at(ibl_brdf_lut_->id(), ibl_cube_sampler_->id(),
                                            kPbrBindingBrdfLut);
      !s.ok()) {
    return fail("bind_sampled_texture_at(brdf_lut): " + s.message);
  }

  // ---- 4) push constant（96B：view_proj + viewport + misc）----
  PbrPushConstants pc{};
  std::memcpy(pc.view_proj, view_proj.m, sizeof(pc.view_proj));
  pc.viewport[0] = static_cast<float>(width_);
  pc.viewport[1] = static_cast<float>(height_);
  pc.viewport[2] = 0.f;
  pc.viewport[3] = 0.f;
  // 相机世界位置：从视图矩阵反算 —— view 的第 4 列是 -R^T * t，
  // 所以 eye = -R^T * (view * (0,0,0))。这里直接用 view 的逆变换：
  //   eye = -transpose(R) * t，其中 R 是 view 的 3x3，t 是 view 的平移列。
  // Mat4 是列主序 m[col*4+row]。
  {
    const float* m = view.m;
    const float tx = m[12], ty = m[13], tz = m[14];
    // R^T 的三行 = view 的三列的前三行
    const float ex = -(m[0] * tx + m[1] * ty + m[2] * tz);
    const float ey = -(m[4] * tx + m[5] * ty + m[6] * tz);
    const float ez = -(m[8] * tx + m[9] * ty + m[10] * tz);
    pc.misc[0] = ex;
    pc.misc[1] = ey;
    pc.misc[2] = ez;
    pc.misc[3] = exposure_;
  }
  // lighting：环境光强度 / 方向光强度。
  //
  // 这两行是 set_env_intensity() 的**唯一消费者**。改动前 shader 里写死
  // kEnvIntensity = 3.0，于是 JNI 调 set_env_intensity(4.0) 能存进去、
  // getter 也读得到、单测也绿，画面却一动不动 —— 用户拖滑条看不到任何反应。
  //
  // 下限再钳一次 0：setter 已钳 [0,4]，但 env_intensity_ 是公有可写路径之外的
  // 成员，这里防御一次比在上层漏钳时算出负光照要好（负光 = 纯黑，很难归因）。
  pc.lighting[0] = env_intensity_ < 0.f ? 0.f : env_intensity_;
  // 方向光强度：与原 shader 硬编码 kDirectIntensity = 1.0 保持一致。
  // 目前不是可调项，写常量即可；将来开放时改成成员变量，shader 侧不用动。
  pc.lighting[1] = 1.0f;
  pc.lighting[2] = 0.f;  // 预留
  pc.lighting[3] = 0.f;  // 预留
  // 【t34 B】pbr 的 112B 块从 push constant 迁到 UBO。
  //
  // 两处：VS 在 binding 0、FS 在 binding 7（同一份字节，两条槽位）。
  // 必须分开绑 —— descriptor set layout 是管线级的，两个阶段各有一个
  // ConstantBuffer 声明；只绑一个，另一个阶段就读到未写的描述符。
  //
  // 位置在 draw 循环**之前**：这个块整帧只有一个值（view_proj / 相机参数 /
  // 光照强度），逐 draw 不变，符合 UBO 通道"一帧一份 set"的前提。
  if (auto s = bind_frame_ubo(*cmd, kPbrVsUboBinding, &pc, sizeof(pc), *device_,
                              &pbr_vs_ubo_);
      !s.ok()) {
    return fail("绑定 pbr VS UBO: " + s.message);
  }
  if (auto s = bind_frame_ubo(*cmd, kPbrFsUboBinding, &pc, sizeof(pc), *device_,
                              &pbr_fs_ubo_);
      !s.ok()) {
    return fail("绑定 pbr FS UBO: " + s.message);
  }

  // ---- 5) 几何：按模型分组，组内一次实例化 draw ----
  //
  // 【这是"Model 绑定 Material 即可更新渲染效果"的落点】
  //   一个 SceneItem = 几何 + 材质 + 变换。材质参数已经在实例缓冲里逐条排好
  //   （见 upload_material_instance），这里只按**模型**分组：
  //     同一模型的 N 个 item → 一次 bind_vertex_buffer + 一次 draw_indexed，
  //     instance_count = N，每个 instance 各自带自己的材质。
  //   于是"同一帧画 2 个模型、各自不同材质"**不需要** N 次
  //   set_material_preset + N 次 draw —— 换材质只是改 SceneItem::material，
  //   下一帧该物体就用新材质。
  //
  // 内置立方体与预设 OBJ 走**同一条**路径：cube 也是一个 ILoadedModel
  // （见 create_resources），所以这里没有任何 "if (cube)" 分支。
  const std::vector<ItemGroup> groups = build_item_groups();
  if (groups.empty()) {
    // 空场景：不画任何 PBR 几何，但**不回落**默认材质、也不回落 cube.frag
    // （后者正是这一整轮在消灭的东西）。记一条可见的错误让 UI 能显示原因。
    return fail("record_pbr_scene: 场景里没有 PBR item（scene_items_ 为空）；未绘制任何 PBR 几何");
  }
  if (pbr_instance_buffer_ == nullptr) {
    return fail("record_pbr_scene: 实例缓冲为空（upload_material_instance 未成功）");
  }
  // 实例缓冲是**整块**绑定一次的：所有组共用它，靠 firstInstance 切片。
  if (auto s = cmd->bind_vertex_buffer(pbr_instance_buffer_->id(), kPbrBindingPerInstance, 0);
      !s.ok()) {
    return fail("bind_vertex_buffer(pbr instances): " + s.message);
  }

  for (const ItemGroup& g : groups) {
    const prim::IMesh* mesh = g.model->mesh();
    if (mesh == nullptr || mesh->vertex_buffer() == nullptr || mesh->index_buffer() == nullptr) {
      // set_scene_items 已经校验过，走到这里是内部状态不一致。
      return fail("record_pbr_scene: 分组里的模型几何不完整");
    }
    if (auto s = cmd->bind_vertex_buffer(mesh->vertex_buffer()->id(), kPbrBindingPerVertex, 0);
        !s.ok()) {
      return fail("bind_vertex_buffer(pbr): " + s.message);
    }
    if (auto s = cmd->bind_index_buffer(mesh->index_buffer()->id(), res::IndexFormat::UInt32, 0);
        !s.ok()) {
      return fail("bind_index_buffer(pbr): " + s.message);
    }

    res::DrawArgs da{};
    da.index_count = g.index_count;
    da.instance_count = g.instance_count;
    // 从实例缓冲的第 first_instance 条开始取 —— 组的实例下标是连续的
    // （build_item_groups 保证），所以这就能把"这一组的材质"取对。
    da.first_instance = g.first_instance;
    if (auto s = cmd->draw_indexed(da); !s.ok()) return fail("draw_indexed(pbr): " + s.message);
  }

  if (auto s = cmd->end_pass(); !s.ok()) return fail("end_pass(pbr): " + s.message);
  if (auto s = device_->submit_command_list(*cmd); !s.ok()) {
    return fail("提交命令列表失败(pbr): " + s.message);
  }
  return true;
}


std::vector<std::uint32_t> SceneRenderer::supported_msaa_levels() const {
  // 直接转发设备 caps：这是驱动 vkGetPhysicalDeviceImageFormatProperties
  // 查出来的真实结果，不是猜的。UI 拿它来循环切换，就不会点到不支持的档位。
  if (!device_) return {1u};
  const auto& lv = device_->caps().supported_msaa_levels;
  if (lv.empty()) return {1u};  // 老后端没填这个字段时至少保证 1x 可用
  return lv;
}

std::string SceneRenderer::status_text() const {
  std::string s = "frames=" + std::to_string(frame_count_);
  s += " size=" + std::to_string(width_) + "x" + std::to_string(height_);
  s += swapchain_ ? " surface=ok" : " surface=none";
  s += " rot=" + std::to_string(rotation_deg_);
  s += " model=" + (model_ ? model_name_ : std::string("cube"));
  s += " play=" + play_mode_;
  // IBL 来源必须能在现场一眼看到：用户报"金属不对"时，第一个要排除的就是
  // "他其实在看中性占位环境而不是自己选的天空盒"。
  s += neutral_ibl_active_ ? " ibl=neutral" : " ibl=skybox";
  s += swapchain_has_depth_ ? " depth=on" : " depth=off";
  if (sketch_ && play_mode_ == "sketch") s += " " + sketch_->status_text();
  if (!last_error_.empty()) s += " last_error=" + last_error_;
  return s;
}

// ================================================================ 玩法

bool SceneRenderer::set_play_mode(const std::string& mode_id, std::string* err) {
  std::lock_guard<std::mutex> lk(mutex_);
  auto fail = [&](const std::string& m) {
    if (err) *err = m;
    last_error_ = m;
    return false;
  };

  // "none" 永远可用：它是"回到立方体/模型演示"。切回来时**不销毁**涂鸦会话
  // （笔画还在，切回去画面立即可见；销毁重建反而要重传几何）。
  if (mode_id == "none") {
    play_mode_ = "none";
    last_error_.clear();
    return true;
  }

  if (mode_id == "sketch") {
    if (!device_) return fail("set_play_mode: 设备未初始化");
    if (play_pipeline_ == nullptr) {
      return fail("set_play_mode: 玩法管线未就绪（Surface 还没 attach?）");
    }
    if (!sketch_) {
      // 画布参数：2.0 x 1.0 的世界平面，贴在 XY 上、法线朝 +z（正对默认视角），
      // 挤出厚度 0.08。
      //
      // 宽高比**必须**等于 2D 画布的宽高比（SketchCanvasView.CANVAS_ASPECT = 2f）。
      // 曾经这里是 2.0 x 1.5（4:3），而纸面是 2:1，于是 push_stroke 按 4:3 缩放
      // 归一化坐标把图案压扁 —— 看到的就是笔画歪斜、灰板像斜插着。
      featsketch::CanvasParams cp;
      cp.width = 2.0f;
      cp.height = 1.0f;
      cp.extrude_thickness = 0.08f;
      cp.clamp_to_canvas = true;
      cp.min_spacing = 0.008f;         // 约 2 个像素的外接距离，去掉抖动重采样
      cp.max_points_per_stroke = 1024; // 上屏一笔不需要 4096 个点
      auto session = std::make_unique<SketchSession>();
      if (!session->init(device_.get(), cp, err)) return false;
      sketch_ = std::move(session);
    }
    play_mode_ = "sketch";
    last_error_.clear();
    return true;
  }

  // 其余玩法（积木 / 叠叠乐 / 印章）尚未在这条上屏路径上接线。
  // 明确失败，并且**不改变**当前玩法 —— 用户按下去发现没反应，
  // 比"切到了一个画不出东西的模式"更容易诊断。
  return fail("set_play_mode: 玩法 " + mode_id + " 尚未接入上屏渲染");
}

void SceneRenderer::set_sketch_inspect(bool on) {
  sketch_inspect_ = on;
  // 进出检视态时把"手正在画"的状态清掉：否则在 3D 里抬起手指后，
  // Canvas 仍停在 drawing=1，回到 2D 的第一笔会与残留的按下状态连起来。
  // 用 Cancel 是它本来就有的语义（整笔丢弃、文档不变），不需要新接口。
  if (on && sketch_) sketch_->feed_screen(0.0f, 0.0f, prim::StrokeEventKind::Cancel);
}

bool SceneRenderer::sketch_input(float px, float py, int kind, std::string* err) {
  std::lock_guard<std::mutex> lk(mutex_);
  auto fail = [&](const std::string& m) {
    if (err) *err = m;
    last_error_ = m;
    return false;
  };
  if (play_mode_ != "sketch" || !sketch_) return fail("sketch_input: 未处于涂鸦玩法");
  if (width_ <= 0 || height_ <= 0) return fail("sketch_input: 视口尺寸无效");

  // 屏幕像素 → 交换链图像像素。
  //
  // 视口是 swapchain image 的 width_ x height_，而触摸事件的坐标是**屏幕**
  // 尺寸；两者只在"图像与屏幕 1:1"时相等。这台 pad 恰好是这样（IDENTITY
  // preTransform、SurfaceView 铺满），所以这里是比例换算而不是恒等 ——
  // 换个设备/分屏时自动正确，不需要再改一处。
  //
  // 调用方（Kotlin）送进来的已经是像素坐标，比例由它按视口算好再乘，
  // 这里只做纵向翻转（见下）。为了让 C++ 侧不依赖 Kotlin 的视口认知，
  // Kotlin 送来的已经是 **image 像素**坐标，所以这里不做缩放。

  prim::StrokeEventKind k = prim::StrokeEventKind::Move;
  switch (kind) {
    case 0: k = prim::StrokeEventKind::Begin; break;
    case 1: k = prim::StrokeEventKind::Move; break;
    case 2: k = prim::StrokeEventKind::End; break;
    case 3: k = prim::StrokeEventKind::Cancel; break;
    default: return fail("sketch_input: 未知事件类型 " + std::to_string(kind));
  }

  // 3D 检视态：画笔失效。
  //
  // 2D 画布视图在进入 3D 后会被隐藏，但 SurfaceView 仍在底下，触摸照样会
  // 送到这里 —— 只靠 UI 层藏控件挡不住，必须在**喂进文档之前**落闸。
  // 语义上这不是"错误"，所以返回 false 而不是 fail()：用户在 3D 里拖动
  // 是想转视角，不该在状态栏上挂一行红字。
  if (sketch_inspect_) return false;

  // 相机必须与本帧画面一致：render_frame 每帧会在录制前刷新一次，
  // 但**第一帧还没渲染就按下**时也要有可用相机，所以这里无条件再同步一次
  // （纯数学，微秒级；比"猜测第一次渲染已经发生"稳）。
  sketch_->set_camera_pose(last_q_[0], last_q_[1], last_q_[2], last_q_[3], last_scale_,
                           last_pan_[0], last_pan_[1], width_, height_);

  const bool committed = sketch_->feed_screen(px, py, k);
  if (committed) {
    // 【只标记，不重建】GPU 网格留给渲染线程的下一帧（见 rebuild_sketch_mesh_locked）。
    //
    // 这里曾经是 `if (!sketch_->rebuild(err)) return false;` —— 直接在 UI 线程上
    // 持着 mutex_ 跑 build_meshes（全部笔画重算 + 建新缓冲 + 上传 + flush）。
    // 手势提交的瞬间，渲染线程正好在 acquire 与 submit 之间，于是它排队等锁；
    // 这一帧的交换链图像已经 acquire、却迟迟不 present，连续几帧后
    // BufferQueue 无可用缓冲 → "dequeueBuffer timed out (-38)" → 画面永久卡死
    // （内存里 frames 计数冻住、fps=0，而 UI 线程看起来一切正常）。
    sketch_dirty_ = true;
    ++play_revision_;  // 画面内容变了 —— 不能跳过整屏 clear
    last_error_.clear();
    return true;
  }
  last_error_.clear();
  return false;
}

bool SceneRenderer::sketch_undo(std::string* err) {
  std::lock_guard<std::mutex> lk(mutex_);
  auto fail = [&](const std::string& m) {
    if (err) *err = m;
    last_error_ = m;
    return false;
  };
  if (!sketch_) return fail("sketch_undo: 涂鸦会话未建立");
  if (!sketch_->undo()) return fail("sketch_undo: 没有可撤销的笔画");
  sketch_dirty_ = true;  // 同 sketch_input：GPU 重建交给渲染线程
  ++play_revision_;      // 画面内容变了 —— 不能跳过整屏 clear
  last_error_.clear();
  return true;
}

bool SceneRenderer::sketch_clear(std::string* err) {
  std::lock_guard<std::mutex> lk(mutex_);
  auto fail = [&](const std::string& m) {
    if (err) *err = m;
    last_error_ = m;
    return false;
  };
  if (!sketch_) return fail("sketch_clear: 涂鸦会话未建立");
  sketch_->clear();
  sketch_dirty_ = true;
  ++play_revision_;  // 画面内容变了 —— 不能跳过整屏 clear
  last_error_.clear();
  return true;
}

std::size_t SceneRenderer::sketch_stroke_count() {
  std::lock_guard<std::mutex> lk(mutex_);
  return sketch_ ? sketch_->stroke_count() : 0;
}

// ---------------------------------------------------------------- 整条折线提交
//
// 与 sketch_input 的分工：那条是手写时的逐点流，这条是"画布画完了整条交过来"。
// 两条最终都落到 SketchSession 的同一份文档上，所以 3D 侧不需要知道
// 笔迹是从哪条路径来的 —— 挤出、撤销、清空全都一致。

bool SceneRenderer::begin_push_strokes(std::string* err) {
  std::lock_guard<std::mutex> lk(mutex_);
  auto fail = [&](const std::string& m) {
    if (err) *err = m;
    last_error_ = m;
    return false;
  };
  if (play_mode_ != "sketch" || !sketch_) return fail("begin_push_strokes: 未处于涂鸦玩法");
  push_pending_ = true;
  last_error_.clear();
  return true;
}

bool SceneRenderer::push_stroke(const float* points, std::size_t point_count,
                                float width_ratio, const float rgba[4], std::string* err) {
  std::lock_guard<std::mutex> lk(mutex_);
  auto fail = [&](const std::string& m) {
    // 失败时把整批作废：半份文档比没有更糟 —— 画布上看得见、3D 里却少一笔，
    // 用户会以为是挤出算法坏了。
    push_pending_ = false;
    if (err) *err = m;
    last_error_ = m;
    return false;
  };
  if (!push_pending_) return fail("push_stroke: 未调用 begin_push_strokes");
  if (!sketch_) return fail("push_stroke: 涂鸦会话未建立");
  if (points == nullptr || point_count < 2) return fail("push_stroke: 点数不足 2");

  if (!sketch_->push_stroke(points, point_count, width_ratio, rgba, err)) {
    return fail(err && !err->empty() ? *err : "push_stroke: 折线被拒绝");
  }
  last_error_.clear();
  return true;
}

bool SceneRenderer::end_push_strokes(std::string* err) {
  std::lock_guard<std::mutex> lk(mutex_);
  auto fail = [&](const std::string& m) {
    push_pending_ = false;
    if (err) *err = m;
    last_error_ = m;
    return false;
  };
  if (!push_pending_) return fail("end_push_strokes: 未调用 begin_push_strokes");
  push_pending_ = false;
  // 同 sketch_input：只标记脏，网格重建留给渲染线程（否则会卡死 BufferQueue）。
  sketch_dirty_ = true;
  ++play_revision_;
  last_error_.clear();
  return true;
}

void SceneRenderer::rebuild_sketch_mesh_locked() {
  if (!sketch_dirty_ || !sketch_) return;
  // 先清标志再重建：即使这一刻 rebuild 失败，也不要每帧重试同一份坏几何
  // （那会把一次失败放大成每帧几十毫秒的浪费）。失败原因由 last_error_ 暴露。
  sketch_dirty_ = false;
  std::string why;
  if (!sketch_->rebuild(&why)) {
    last_error_ = why;
    return;
  }
  // rebuild 成功会覆盖 last_error_ 之外的状态；这里只清掉涂鸦子系统的错误，
  // 不越权清理渲染错误（那个由 render_frame 自己维护）。
  last_error_.clear();
}

}  // namespace magicblocks::android
