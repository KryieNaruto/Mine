// MagicBlocks L3 —— 方向背景(sky)通道实现
//
// 契约与用法见 include/magicblocks/primitives/sky.h。本文件只做三件事:
//   1. 六面 PNG → L1 立方体贴图(失败即报错,不降级);
//   2. 相机 → 「逆投影 × 视图旋转的逆」矩阵(只含旋转,这是"随转不移"的来源);
//   3. 一次全屏三角形 draw 的录制(不写深度、不读时间)。
//
// 本文件**不包含任何 Vk***(G3),也不出现玩法名(G7)。
#if !defined(NOMINMAX)
#define NOMINMAX
#endif

#include "magicblocks/primitives/sky.h"

#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>

#include "core/image_io.h"
#include "magicblocks/resources/cpu_vertex_structs.h"
#include "magicblocks/resources/shader_reflection.h"
#include "magicblocks_shaders.h"

namespace magicblocks::primitives {

namespace {

namespace shaders = magicblocks::shaders;
namespace reflect = resources::reflect;

// push constant 只有一个 mat4(逆投影 × 视图旋转的逆),且只属于 fragment 阶段:
// 规则 I 之后 skyVS 用顶点属性拿序号,产物里没有 push 块(见 record() 的说明)。
//
// 【t34 B:已从 push constant 迁到 UBO】
// 块本身没变(仍是那一个 mat4),搬的是**载体**:参数类常量一律走
// std140 uniform buffer,不再占 push constant 空间。
//
// 大小从反射读、不写死:反射的 `uniform_block_bytes` 才是后端
// `bytes_used < uniform_block_bytes` 那道硬校验的真值,自己再算一遍
// std140 就多了一份会静默漂移的真源。
constexpr u32 kSkyUboBinding = 1;

// 反射查不到时的兜底只用于"给自己人看的报错",不参与分配 —— 分配必须走反射。
constexpr const char* kSkyFSSymbol = "kSkyFS";

// 全屏三角形的顶点数。名字里的"全屏三角形"不是修辞:三个顶点由
// `uint gl_VertexIndex` 索引那条 0,1,2 的 uint32 缓冲生成。
constexpr u32 kFullscreenTriangleVertices = 3;

// 天空盒的采样方式:Filter Linear / wrap ClampToEdge(sky.h 的明文要求)。
resources::SamplerDesc default_sky_sampler() {
  resources::SamplerDesc s;
  s.min_filter = resources::FilterMode::Linear;
  s.mag_filter = resources::FilterMode::Linear;
  s.mip_filter = resources::FilterMode::Nearest;  // mip_levels = 1,不参与
  s.wrap_u = resources::WrapMode::ClampToEdge;
  s.wrap_v = resources::WrapMode::ClampToEdge;
  s.compare = resources::CompareOp::Disabled;
  return s;
}

bool sampler_is_usable_for_sky(const resources::SamplerDesc& s) {
  return s.min_filter == resources::FilterMode::Linear &&
         s.mag_filter == resources::FilterMode::Linear &&
         s.wrap_u == resources::WrapMode::ClampToEdge &&
         s.wrap_v == resources::WrapMode::ClampToEdge &&
         s.compare == resources::CompareOp::Disabled;
}

bool shape_equal(const SkyTargetShape& a, const SkyTargetShape& b) {
  return a.color_format == b.color_format && a.has_depth == b.has_depth && a.samples == b.samples;
}

// 顶点布局:全屏三角形没有几何数据,但**必须**喂一个 uint 索引流。
//
// 规则 I 的结论（改过一次载体,这里记全过程）：
//   GLSL 的 gl_VertexIndex 在 Slang 里有三条候选载体,只有第三条能用。
//   1. `SV_VertexID` —— 语法最自然,但 Slang 会额外发
//      `OpCapability DrawParameters`。部分驱动直接拒收
//      ("Unsupported capability 4427"),Android 模拟器整条管线建不起来。
//   2. push constant —— 编译能过、布局自洽,但语义上装不下:push 是**逐 draw**
//      的,而顶点序号是**逐顶点**的。一条 draw 塞一个值,三个顶点拿到同一个序号,
//      全屏三角形退化成零面积 → 画面一片空白。这正是"构建期断言只能拦布局算错,
//      拦不住载体装不下"。
//   3. 注入顶点属性 `uint gl_VertexIndex : VERTEXID` —— 唯一同时满足
//      "capability 干净"与"逐顶点取值"的载体。产物里它就是
//      Location 0、VK_FORMAT_R32_UINT,于是引擎必须绑一条 **uint32 索引流**。
//
// 所以这里不是"占位",是真数据:内容必须是 0,1,2 —— 索引值决定全屏三角形的顶点。
// stride 4、格式 UInt、3 个元素。之前那块 12 字节全零 float3 占位缓冲喂进去,
// shader 会把每个顶点都读成 0 号,B 和 C 顶点塌到 A 上。
constexpr u32 kIndexVertexStride = 4;

// 注入索引属性的字段台账（t52-D6：CPU 那一半，见 resources/cpu_vertex_structs.h）。
//
// 这条流和别的流不一样：**CPU 侧没有结构体**，字节由调用方自己拼一个
// `const uint32_t indices[3] = {0,1,2}`。所以这里声明的是"调用方手工组装出来的
// 那条 uint32 数组"的形状 —— 一个 4 字节 uint @0。它不是"占位"：反射说
// location 0 是 R32_UINT 4B，这里就说 CPU 送 4B uint，两边必须逐字节对上。
inline constexpr reflect::CpuVertexField kInjectedVertexIndexFields[] = {
    {"gl_VertexIndex", 0u, 4u, false},
};
inline constexpr u32 kInjectedVertexIndexFieldCount =
    MB_VERTEX_FIELD_COUNT(kInjectedVertexIndexFields);
inline constexpr u32 kInjectedVertexIndexStride = 4u;

// 顶点布局:全屏三角形没有几何数据,但**必须**喂一个 uint 索引流。
// 布局本身来自 reflection（skyVS 的顶点流：binding 0 / location 0 / R32_UINT）
// + 上面那份人为声明，逐字段对账得出 —— 不再是手写 stride/format/offset。
//
// 对不上就返回空布局：调用方（record()）会据此硬失败，而不是拿一份手抄的
// 布局建管线。空布局的后果是"没有顶点输入"，比"格式写错、GPU 静默读垃圾"更容易发现。
resources::VertexLayout fullscreen_triangle_layout() {
  reflect::CpuVertexBinding binding;
  binding.cpu_struct = "injected::VertexIndex";
  binding.fields = kInjectedVertexIndexFields;
  binding.field_count = kInjectedVertexIndexFieldCount;
  binding.stride = kInjectedVertexIndexStride;

  auto layout = reflect::bind_cpu_vertex_streams(
      reflect::EntryKey{"sky", "skyVS", "vertex"}, &binding, 1);
  if (!layout.ok()) {
    std::fprintf(stderr, "[MagicBlocks] fullscreen_triangle_layout: %s\n",
                 layout.status().message.c_str());
    return resources::VertexLayout{};
  }
  return layout.value();
}

// 立方体上传前的 Staging 页预取。
//
// VulkanCubeMap 每面用一块 face_bytes 的 Staging scratch，而分页分配器不会
// 自己触发 VMA：allocate() 只在当前页还有空位时成功。缺了这一步，第一次
// 上传恰好蹭到页内空位，第二次切换天空盒就报“当前页无空位”（真机实测：
// 切一次天空盒后所有后续切换都失败）。与 SkyPass::prepare 的预取是同一契约。
Status reserve_staging_pages_for_face(device::IRenderDevice& device, u64 face_bytes) {
  auto* alloc = device.memory_allocator();
  if (alloc == nullptr) return Status::Ok_();  // 软件态没有分配器
  const u64 page = alloc->page_size(resources::MemoryKind::Staging);
  const u32 pages =
      (page == 0) ? 1u : static_cast<u32>((face_bytes + page - 1) / page);
  return alloc->reserve_pages(resources::MemoryKind::Staging, pages);
}

}  // namespace

// ---------------------------------------------------------------- 面文件命名

const char* cube_face_suffix(resources::CubeFace face) {
  switch (face) {
    case resources::CubeFace::PositiveX:
      return "_right";
    case resources::CubeFace::NegativeX:
      return "_left";
    case resources::CubeFace::PositiveY:
      return "_top";
    case resources::CubeFace::NegativeY:
      return "_bottom";
    case resources::CubeFace::PositiveZ:
      return "_front";
    case resources::CubeFace::NegativeZ:
      return "_back";
  }
  return "";
}

std::string CubeFacePaths::path(resources::CubeFace face) const {
  std::string p = dir;
  if (!p.empty() && p.back() != '/' && p.back() != '\\') p.push_back('/');
  p += base;
  p += cube_face_suffix(face);
  p += ".png";
  return p;
}

// ---------------------------------------------------------------- 六面 → 立方体贴图

Result<std::unique_ptr<resources::ICubeMap>> create_cube_map_from_faces(
    device::IRenderDevice& device, const std::string& cube_map_dir, const std::string& base_name) {
  if (cube_map_dir.empty()) {
    return Status::Invalid("create_cube_map_from_faces: 目录为空(资源根缺失)");
  }
  if (base_name.empty()) {
    return Status::Invalid(
        "create_cube_map_from_faces: 场景名为空(例如 qwantani_dusk_2_puresky_1k)");
  }
  const CubeFacePaths paths{cube_map_dir, base_name};

  // 先**全部读进来再建纹理**:这样"第六面缺失"不会留下一个占着 24 MB 的半成品。
  magicblocks::ImageRgba8 images[resources::kCubeFaceCount];
  for (u32 i = 0; i < resources::kCubeFaceCount; ++i) {
    const auto face = static_cast<resources::CubeFace>(i);
    const std::string p = paths.path(face);
    std::string err;
    if (!magicblocks::read_png_rgba8(p, &images[i], &err)) {
      // 缺失/读不动都是明确失败:message 里带**期望路径**,不让调用方去猜。
      // 用 IoError(Status 没有单独的 NotFound 码;路径 + 解码器原因都在 message 里)。
      return Status::Io("create_cube_map_from_faces: 读第 " + std::to_string(i) + " 面失败 (" +
                        p + "): " + err);
    }
    if (images[i].width == 0 || images[i].height == 0) {
      return Status::Unsupported("create_cube_map_from_faces: 第 " + std::to_string(i) + " 面(" +
                                 p + ")尺寸为 0");
    }
  }
  const u32 w = images[0].width;
  const u32 h = images[0].height;
  for (u32 i = 1; i < resources::kCubeFaceCount; ++i) {
    if (images[i].width != w || images[i].height != h) {
      return Status::Invalid("create_cube_map_from_faces: 六面尺寸不一致 —— 面 0 为 " +
                             std::to_string(w) + "x" + std::to_string(h) + ",面 " +
                             std::to_string(i) + " 为 " + std::to_string(images[i].width) + "x" +
                             std::to_string(images[i].height) + "(立方体贴图要求六面同尺寸)");
    }
  }

  resources::CubeMapDesc cd;
  cd.extent = {w, h};
  cd.format = device::Format::RGBA8_UNORM;
  cd.usage = resources::TextureUsage::Sampled;
  auto made = device.create_cube_map(cd);
  if (!made.ok()) {
    return Status(made.status().code,
                  std::string("create_cube_map_from_faces: 建设备纹理失败: ") + made.message());
  }
  std::unique_ptr<resources::ICubeMap> cube = made.take();
  if (const Status rs = reserve_staging_pages_for_face(device, cube->face_size()); !rs.ok()) {
    return rs;
  }
  for (u32 i = 0; i < resources::kCubeFaceCount; ++i) {
    const auto face = static_cast<resources::CubeFace>(i);
    const Status s = cube->upload_face(face, images[i].pixels.data(), images[i].byte_size());
    if (!s.ok()) return s;
  }
  const Status f = cube->flush();
  if (!f.ok()) return f;
  return cube;
}

Result<std::unique_ptr<resources::ICubeMap>> create_cube_map_from_pixels(
    device::IRenderDevice& device, u32 width, u32 height,
    const std::uint8_t* const faces[resources::kCubeFaceCount]) {
  if (width == 0 || height == 0) return Status::Invalid("create_cube_map_from_pixels: 尺寸为 0");
  if (faces == nullptr) return Status::Invalid("create_cube_map_from_pixels: faces 为空");
  for (u32 i = 0; i < resources::kCubeFaceCount; ++i) {
    if (faces[i] == nullptr) {
      return Status::Invalid("create_cube_map_from_pixels: 第 " + std::to_string(i) + " 面为空");
    }
  }
  resources::CubeMapDesc cd;
  cd.extent = {width, height};
  cd.format = device::Format::RGBA8_UNORM;
  cd.usage = resources::TextureUsage::Sampled;
  auto made = device.create_cube_map(cd);
  if (!made.ok()) return made.status();
  std::unique_ptr<resources::ICubeMap> cube = made.take();
  if (const Status rs = reserve_staging_pages_for_face(device, cube->face_size()); !rs.ok()) {
    return rs;
  }
  const u64 bytes = cube->face_size();
  for (u32 i = 0; i < resources::kCubeFaceCount; ++i) {
    const Status s = cube->upload_face(static_cast<resources::CubeFace>(i), faces[i], bytes);
    if (!s.ok()) return s;
  }
  const Status f = cube->flush();
  if (!f.ok()) return f;
  return cube;
}

// ---------------------------------------------------------------- 相机 → 方向矩阵

bool make_sky_view_rotation_inverse(const Mat4& view, const Mat4& proj, Mat4* out) {
  if (out == nullptr) return false;
  // 视图矩阵的平移列被**整列丢掉**:剩下一张正交的旋转矩阵(行列式 ±1)。
  // 这样它的逆仍然是纯旋转,天空方向与相机位置无关 —— 这正是
  // "平移不变、旋转才变"这条判据的数学来源。
  Mat4 rot;
  for (float& v : rot.m) v = 0.0f;
  for (int col = 0; col < 3; ++col) {
    for (int row = 0; row < 3; ++row) rot.at(col, row) = view.at(col, row);
  }
  rot.at(3, 3) = 1.0f;

  // 视图矩阵的 3x3 必须是正交阵(长度 1、两两正交);否则说明调用方给了带缩放的
  // 视图矩阵,那时"方向"没有定义。明确失败而不是悄悄归一化。
  const Vec3 r0{rot.at(0, 0), rot.at(0, 1), rot.at(0, 2)};
  const Vec3 r1{rot.at(1, 0), rot.at(1, 1), rot.at(1, 2)};
  const Vec3 r2{rot.at(2, 0), rot.at(2, 1), rot.at(2, 2)};
  const float eps = 1e-3f;
  if (std::fabs(length(r0) - 1.0f) > eps || std::fabs(length(r1) - 1.0f) > eps ||
      std::fabs(length(r2) - 1.0f) > eps || std::fabs(dot(r0, r1)) > eps ||
      std::fabs(dot(r0, r2)) > eps || std::fabs(dot(r1, r2)) > eps) {
    return false;
  }

  bool view_ok = false;
  bool proj_ok = false;
  const Mat4 inv_view = rot.inverse(&view_ok);
  const Mat4 inv_proj = proj.inverse(&proj_ok);
  if (!view_ok || !proj_ok) return false;

  // 顺序必须是 inv_view * inv_proj：Mat4 是列向量约定（C=A*B 先 B 后 A），
  // 而着色器里 mul(vec4, M) 等价于 M * vec4。
  // 写成 inv_proj * inv_view 会让 NDC→方向映射跨原点翻转：yaw≠0 时屏幕
  // 左右两侧落到相反半球，翻转线是一条 1px 硬边（表现为天空盒“接缝”），
  // 且中心方向也不是相机朝向。yaw=0 恰好看不出，所以长期没暴露。
  const Mat4 m = inv_view * inv_proj;
  std::memcpy(out->m, m.m, sizeof(out->m));
  return true;
}

bool make_sky_view_rotation_inverse(const CameraSnapshot& camera, Mat4* out) {
  if (out == nullptr) return false;
  const CameraPose& pose = camera.pose;
  const Vec3 f = normalize(pose.target - pose.position);
  const Vec3 up = normalize(pose.up);
  // 视线与 up 共线 → 右向量为零、视图矩阵退化。明确失败(与 ICamera 的 ±89.9°
  // 夹取同口径:合法性由相机保证,这里只做兜底)。
  if (length(f) < 1e-6f || length(up) < 1e-6f || std::fabs(dot(f, up)) > 0.9999f) return false;
  const Vec3 r = normalize(cross(f, up));
  const Vec3 u = cross(r, f);

  // 视图矩阵(右手系,+y 向上):行 = [r; u; -f],平移为零(见上面的说明)。
  Mat4 view;
  for (float& v : view.m) v = 0.0f;
  view.at(0, 0) = r.x;
  view.at(1, 0) = r.y;
  view.at(2, 0) = r.z;
  view.at(0, 1) = u.x;
  view.at(1, 1) = u.y;
  view.at(2, 1) = u.z;
  view.at(0, 2) = -f.x;
  view.at(1, 2) = -f.y;
  view.at(2, 2) = -f.z;
  view.at(3, 3) = 1.0f;

  // 投影:与 ICamera 同一套矩阵(透视 y 取负 = NDC +y 朝下,见 types.cpp)。
  Mat4 proj;
  if (camera.desc.kind == ProjectionKind::Orthographic) {
    proj = make_orthographic(-1.0f, 1.0f, -1.0f, 1.0f, camera.desc.near_plane,
                             camera.desc.far_plane, camera.desc.reverse_z);
  } else {
    constexpr float kPi = 3.14159265358979323846f;
    const float fov = camera.desc.fov_y_degrees * kPi / 180.0f;
    // 宽高比 = 1:方向只取决于"像素 → 方向"的映射,而全屏三角形的 NDC 覆盖
    // 整个视口;视口的实际宽高比由调用方在投影里编码 —— 这里用快照里的
    // viewport 尺寸还原(aspect = w/h),否则非方形目标会拉伸。
    const float aw = static_cast<float>(camera.desc.viewport.width);
    const float ah = static_cast<float>(camera.desc.viewport.height);
    const float aspect = (aw > 0.0f && ah > 0.0f) ? (aw / ah) : 1.0f;
    proj = make_perspective(fov, aspect, camera.desc.near_plane, camera.desc.far_plane,
                            camera.desc.reverse_z);
  }
  return make_sky_view_rotation_inverse(view, proj, out);
}

bool make_sky_camera_from_view(const Mat4& view, u32 viewport_width, u32 viewport_height,
                               float fov_y_degrees, float near_plane, float far_plane,
                               CameraSnapshot* out) {
  if (out == nullptr || viewport_width == 0 || viewport_height == 0) return false;
  const float* m = view.m;
  // Mat4 是列主序 m[col*4+row]。所以：
  //   - view 第 3 列（col=3）= -R^T·t  → m[12..14]
  //   - eye = -R^T·t，按行取时步长是 4（不是 3）：eye.r = -(m[r]*tx + m[4+r]*ty + m[8+r]*tz)
  //   - up = view 的第 2 行（row=1）→ (m[1], m[5], m[9])
  //   - fwd = -view 的第 3 行（row=2）→ -(m[2], m[6], m[10])
  // 不要按连续下标（m[4],m[5],m[6]）取 up：那是第 1 列，不是行。
  const float tx = m[12], ty = m[13], tz = m[14];
  const Vec3 eye{-(m[0] * tx + m[4] * ty + m[8] * tz),
                 -(m[1] * tx + m[5] * ty + m[9] * tz),
                 -(m[2] * tx + m[6] * ty + m[10] * tz)};
  const Vec3 fwd{-m[2], -m[6], -m[10]};
  const Vec3 up{m[1], m[5], m[9]};  // 真实 up：view 的第二行（含 roll/pitch）
  if (length(fwd) < 1e-6f || length(up) < 1e-6f) return false;

  CameraSnapshot cam{};
  cam.desc.kind = ProjectionKind::Perspective;
  cam.desc.fov_y_degrees = fov_y_degrees;
  cam.desc.near_plane = near_plane;
  cam.desc.far_plane = far_plane;
  cam.desc.viewport = {viewport_width, viewport_height};
  cam.pose.position = eye;
  cam.pose.target = eye + fwd;
  cam.pose.up = up;
  *out = cam;
  return true;
}

// ---------------------------------------------------------------- 通道实现

namespace {

class SkyPass final : public ISkyPass {
 public:
  explicit SkyPass(device::IRenderDevice& device) : device_(device) {}

  Status prepare(const SkyPassDesc& desc) override {
    if (desc.cube == nullptr) {
      return Status::Invalid("SkyPass::prepare: cube 为空(必须先建好六面立方体贴图)");
    }
    if (desc.target_shape.samples == 0) {
      return Status::Invalid("SkyPass::prepare: target_shape.samples 必须 >= 1");
    }
    if (!sampler_is_usable_for_sky(desc.sampler)) {
      return Status::Invalid(
          "SkyPass::prepare: 天空盒要求 Linear 采样 + ClampToEdge 寻址 + 不做比较采样");
    }
    for (u32 i = 0; i < resources::kCubeFaceCount; ++i) {
      if (!desc.cube->face_uploaded(static_cast<resources::CubeFace>(i))) {
        return Status::Unsupported("SkyPass::prepare: 立方体贴图第 " + std::to_string(i) +
                                   " 面尚未上传(采样结果会是未定义内容)");
      }
    }

    // 幂等:同形状 + 同贴图 → 不重建管线/采样器。
    const bool same_shape = shape_equal(desc_.target_shape, desc.target_shape);
    if (prepared_ && same_shape && desc_.cube == desc.cube && sampler_ != nullptr) {
      desc_.cube = desc.cube;
      return Status::Ok_();
    }

    if (sampler_ == nullptr) {
      auto s = device_.create_sampler(desc.sampler);
      if (!s.ok()) return s.status();
      sampler_ = std::move(s.value());
    }

    resources::PipelineDesc pd;
    pd.vertexLayout = fullscreen_triangle_layout();
    {
      resources::ShaderModule m;
      m.stage = resources::ShaderStage::Vertex;
      m.spirv = reinterpret_cast<const std::uint8_t*>(shaders::kSkyVS);
      m.size_bytes = shaders::kSkyVSSize;
      m.entry_point = magicblocks::resources::reflect::entry_point_name_for_symbol("kSkyVS");
      pd.stages.push_back(m);
    }
    {
      resources::ShaderModule m;
      m.stage = resources::ShaderStage::Fragment;
      m.spirv = reinterpret_cast<const std::uint8_t*>(shaders::kSkyFS);
      m.size_bytes = shaders::kSkyFSSize;
      m.entry_point = magicblocks::resources::reflect::entry_point_name_for_symbol("kSkyFS");
      pd.stages.push_back(m);
    }
    // 天空不是"半透明的背景":整体覆盖,不混合。
    pd.blend.enabled = false;
    // **不写深度**:天空永远不遮挡之后的几何,所以绝不能留下深度值。
    pd.depth.depthWrite = false;
    // **要不要做深度测试,取决于这条 pass 有没有深度附件**,不能写死。
    //
    // 这里曾经写死 depthTest = false,理由是"天空整体覆盖,不需要测试"。那条理由
    // 只在**无深度**的 pass 里成立;而 SceneRenderer 的交换链是带深度附件的
    // (swapchain_has_depth_ 为真时每张图都有 D16 深度图),后端在
    // submit_device_frame 里做管线/pass 兼容性检查时会要求:
    //   管线带深度附件 ⇒ 必须启用深度测试
    // 于是天空盒管线被拒绝绑定:
    //   提交命令列表失败(pbr): submit_device_frame: 第 N 条命令 (bind_pipeline):
    //     管线不带深度测试,但当前 pass 有深度附件
    // 症状是"一选天空盒画面就整帧提交失败、fps 变 --",而日志里那句话和天空盒
    // 看起来毫无关系。天空盒是**第一个**被绑定的管线,所以首当其冲。
    //
    // 语义上"测试但从不写入"是正确的:天空在所有几何**之前**画,此时深度缓冲
    // 全是清好的远值,测试必然通过(天空完整覆盖);而 depthWrite=false 保证它
    // 不会把深度写脏、挡住后面真正要画的模型。
    pd.depth.depthTest = desc.target_shape.has_depth;
    pd.depth.depthWrite = false;
    // 测试函数用 LessOrEqual,与 PBR/立方体管线同口径(避免清值恰好等于远平面时
    // 被 Less 判掉,导致天空在深度清成 1.0 的像素上完全不出现)。
    pd.depth.depthOp = resources::CompareOp::LessOrEqual;
    // 全屏三角形在 Vulkan 的 +y 朝下 NDC 里是顺时针,剔除关掉以免依赖朝向。
    pd.raster.cull = resources::CullMode::None;
    pd.primitive = resources::PrimitiveType::TriangleList;
    pd.samples = desc.target_shape.samples;
    // 【关键】管线必须在**与目标 pass 相同的附件形状**下创建。
    //
    // depthTest/depthWrite 只控制"测试和写不写",不决定**管线有没有深度附件**;
    // 决定这件事的是 pd.attachment.has_depth。少了这一句,天空盒管线被建在
    // "无深度"的默认形状上,而被录进一条**带深度附件**的 pass 里 ——
    // submit_device_frame 的兼容性检查会直接拒绝:
    //   "管线不带深度附件,但当前 pass 有深度附件"
    // 症状是"选了天空盒整个画面停住不刷新"(每帧提交都失败),但日志里看不出
    // 和天空盒有关。上面 samples 单独赋值也是同一个坑的另一半:形状的每一项
    // 都要原样透传,不能只挑一个字段。
    pd.attachment.color_format = desc.target_shape.color_format;
    pd.attachment.has_depth = desc.target_shape.has_depth;
    pd.attachment.samples = desc.target_shape.samples;
    // 深度格式不在 SkyTargetShape 里(天空盒不关心深度**比较**,只关心附件在不在),
    // 用 PipelineDesc::attachment 的默认 D16_UNORM —— 与 SceneRenderer 建交换链
    // 深度图用的格式一致。
    // push constant:现在**只有 fragment 阶段**需要。
    //
    //   fragment +0 64B  inv_proj_rot
    //   vertex      ——  完全不用
    //
    // 历史（两次都栽在"以为 VS 要推点什么"）：
    //   · GLSL 时代 VS 读 gl_VertexIndex 内建,不碰推送常量,这里一句
    //     `push_constants(VS|FS, 0, 64, inv_proj_rot.m)` 把矩阵推到偏移 0 也没事。
    //   · 迁到 Slang 后规则 I 一度让 VS 读推送常量里的 vertexIndex,于是那 4 字节
    //     读到的是矩阵第一行的低 32 位;而且 push 逐 draw 只有一个值,拓扑上就错。
    //   · 现在规则 I 的载体改成了顶点属性,VS 的产物里**一个 push 块都没有**,
    //     所以范围只声明 fragment。若仍声明 VS|FS 两段而只推 fragment,验证层会报
    //     "offset (0), size (64) which is missing stageFlags from the overlapping
    //      VkPushConstantRange"。
    //
    // 【t34 B:迁到 UBO】上面整段的历史仍然成立(它解释的是"为什么 VS 不要块"),
    // 只是现在连 fragment 也不走 push constant 了 —— 块改由 shader 的
    // `[[vk::binding(1,0)]] ConstantBuffer<...>` 声明,槽位表直出反射。
    // push_constant_bytes 归零是**结论**:产物里已经没有一个 push 块,
    // 留个没人推的 64 只会让 VUID-vkCmdPushConstants-offset-01795 那一族继续有落脚点
    // (本项实际撞过:迁了 shader 没迁这里 → 01795 ×2 → 08114 崩)。
    pd.push_constant_bytes = 0;
    pd.sampled_texture_slots = 1;  // 旧槽位模型:slot 0 = 立方体贴图
    // 新槽位模型要同时表达"binding 0 是立方体贴图、binding 1 是 UBO"。
    // sampled_texture_slots 表达不了 UBO,所以这里必须以 descriptorSlots 为准。
    {
      auto slots = resources::reflect::make_descriptor_slots(
          resources::reflect::EntryKey{"sky", "skyFS", "fragment"});
      if (!slots.ok()) {
        return Status::Invalid("SkyPass::prepare: 反射产出描述符槽位失败(sky/skyFS/fragment): " +
                               slots.status().message);
      }
      pd.descriptorSlots = slots.take();
      pd.sampled_texture_slots = 0;  // 与 descriptorSlots 互斥
      // 逐项对账:引擎绑定时用的 binding 号(0=立方体贴图 / kSkyUboBinding=UBO)
      // 必须与 shader 声明一致。两边都"自洽"但彼此错位时,画面是"天空盒采样到
      // 一块被当成 Cube 解释的 UBO"——不崩、不报,只是颜色全错。
      const resources::DescriptorSlot* cube_slot =
          resources::find_descriptor_slot_in_set(pd.descriptorSlots, 0, 0);
      const resources::DescriptorSlot* ubo_slot =
          resources::find_descriptor_slot_in_set(pd.descriptorSlots, 0, kSkyUboBinding);
      if (cube_slot == nullptr || cube_slot->kind != resources::DescriptorKind::Cube) {
        return Status::Invalid("SkyPass::prepare: 反射里 binding 0 不是立方体贴图槽位");
      }
      if (ubo_slot == nullptr || ubo_slot->kind != resources::DescriptorKind::UniformBuffer) {
        return Status::Invalid("SkyPass::prepare: 反射里 binding " +
                               std::to_string(kSkyUboBinding) + " 不是 uniform buffer 槽位");
      }
      sky_ubo_bytes_ = ubo_slot->uniform_block_bytes;
    }
    // 块大小必须是 64(一个 mat4)。这不是"记一个数字",而是把
    // "C++ 侧要写的字节数"与"shader 声明的块大小"绑在一起:改了 shader 却忘了
    // 改这里的写入量,就会写出不足或越界,而后者是踩内存。
    if (sky_ubo_bytes_ != sizeof(float) * 16) {
      return Status::Invalid("SkyPass::prepare: skyFS 的 UBO 块大小是 " +
                             std::to_string(sky_ubo_bytes_) + " 字节,期望 64(一个 mat4)");
    }
    // UBO 容器:每帧原地覆写,容量按反射块大小开。
    //
    // 与顶点缓冲踩过的是**同一个坑**:L1 的分页分配器不会自己触发 VMA,
    // create_buffer 只登记描述,真正要落到页里得先 reserve_pages 预取整页。
    // 漏了这一步,prepare 直接失败并报"当前页无空位",而报错读起来像内存不足 ——
    // 实际是没预取。桶是 Uniform(与 Vertex 分开算)。
    {
      auto* alloc = device_.memory_allocator();
      if (alloc == nullptr) {
        return Status::InitFailed(
            "SkyPass::prepare: 设备没有内存分配器(无法预取 Uniform 页)");
      }
      const Status rs = alloc->reserve_pages(resources::MemoryKind::Uniform, 1);
      if (!rs.ok()) return rs;
      resources::BufferDesc bd;
      bd.size = sky_ubo_bytes_;
      bd.usage = resources::BufferUsage::Uniform;
      auto b = device_.create_buffer(bd);
      if (!b.ok()) return b.status();
      ubo_ = std::move(b.value());
    }
    // 按目标形状建管线(pass 的深度附件存在性是形状的一部分,见 sky.h 的说明)。
    auto p = device_.create_pipeline(pd);
    if (!p.ok()) return p.status();
    pipeline_ = std::move(p.value());

    // 索引顶点缓冲:内容必须是 0,1,2。
    //
    // 这不是填充物 —— 规则 I 把 gl_VertexIndex 喂成了顶点属性,这三个值就是
    // 全屏三角形三个顶点的序号。写全零(旧版本)会让 B/C 顶点塌到 A 上,
    // 三角形零面积、天空一片空白,而且验证层不会报任何错。
    if (!placeholder_vertex_buffer_) {
      resources::BufferDesc vbd;
      vbd.size = kIndexVertexStride * kFullscreenTriangleVertices;
      vbd.usage = resources::BufferUsage::Vertex;
      auto vb = device_.create_buffer(vbd);
      if (!vb.ok()) return vb.status();
      const std::uint32_t indices[kFullscreenTriangleVertices] = {0u, 1u, 2u};
      // L1 分页分配器的硬契约:upload() 走 Staging 桶,而 allocate() **不会**
      // 自己触发 VMA —— 调用方必须先 reserve_pages 预取整页。漏了这一步,
      // upload 会返回 "当前页无空位 —— 请先 reserve_pages() 预取整页",
      // 表现为 SkyPass::prepare 直接失败、所有 Sky.* 像素用例全红。
      {
        auto* alloc = device_.memory_allocator();
        if (alloc == nullptr) {
          return Status::InitFailed("SkyPass::prepare: 设备没有内存分配器(无法预取 Staging 页)");
        }
        const Status rs = alloc->reserve_pages(resources::MemoryKind::Staging, 1);
        if (!rs.ok()) return rs;
      }
      const Status us = vb.value()->upload(indices, sizeof(indices));
      if (!us.ok()) return us;
      vb.value()->flush_pending();
      placeholder_vertex_buffer_ = std::move(vb.value());
    }

    desc_ = desc;
    if (sampler_ != nullptr) desc_.sampler = sampler_->desc();
    prepared_ = true;
    return Status::Ok_();
  }

  Status record(resources::ICommandList& cmd, const CameraSnapshot& camera,
                const SkyRecordOptions& options) override {
    if (!prepared_ || pipeline_ == nullptr) {
      return Status::Invalid("SkyPass::record: 先 prepare()(管线/贴图尚未就绪)");
    }
    if (desc_.cube == nullptr) {
      return Status::Invalid("SkyPass::record: 没有立方体贴图,拒绝录制(不退化成纯色清屏)");
    }
    Mat4 inv_proj_rot;
    if (!make_sky_view_rotation_inverse(camera, &inv_proj_rot)) {
      return Status::Invalid(
          "SkyPass::record: 当前相机的视图/投影不可逆(检查 up 与视线是否共线、near/far)");
    }

    SkyRecordStats st;
    std::memcpy(st.inv_proj_rot, inv_proj_rot.m, sizeof(st.inv_proj_rot));

    if (options.clear_color || options.clear_depth) {
      resources::RenderPassDesc rp;
      rp.target = current_target_;  // 由 set_target()/begin 由调用方给的命令列表决定
      rp.clear_color = options.clear_color;
      std::memcpy(rp.clear_color_rgba, options.clear_color_rgba, sizeof(rp.clear_color_rgba));
      rp.clear_depth = options.clear_depth;
      rp.clear_depth_value = options.clear_depth_value;
      rp.area_x = options.area_x;
      rp.area_y = options.area_y;
      rp.area_width = options.area_width;
      rp.area_height = options.area_height;
      if (rp.target == nullptr) {
        return Status::Invalid(
            "SkyPass::record: 需要开 pass 但没给目标(先 set_target(),或把 clear_color/clear_depth "
            "都设为 false 与场景共用 pass)");
      }
      const Status s = cmd.begin_pass(rp);
      if (!s.ok()) return s;
      st.passes = 1;
    }

    Status s = cmd.bind_pipeline(pipeline_.get(), pipeline_->hash());
    if (!s.ok()) return s;
    ++st.pipeline_binds;

    // 立方体贴图绑到 binding 0。
    //
    // 【t34 B】原先用 bind_sampled_texture(id, sampler, 0)。那条路走的是
    // 旧槽位模型（sampled_texture_slots），只认 Texture2D。本管线现在改用
    // descriptorSlots 才能同时表达"binding 0 是 Cube、binding 1 是 UBO"，
    // 而 descriptorSlots 上必须用 bind_sampled_cube —— 契约明确写着
    // "声明的是 Texture2D 槽位却绑立方体(或反之)→ InvalidArgument"，
    // 因为在 Cube 槽位上绑 2D 纹理不是"看着不对"而是未定义行为。
    s = cmd.bind_sampled_cube(desc_.cube->id(), sampler_->id(), 0);
    if (!s.ok()) return s;
    ++st.texture_binds;

    // 逆投影矩阵写进 UBO，然后绑到 binding kSkyUboBinding。
    //
    // 【t34 B】原先这里是 `cmd.push_constants(kStageFragment, 0, 64, ...)`。
    // 改成 UBO 后写入点没变（仍是每帧一次、draw 之前），搬的只是载体。
    //
    // 每帧一次是本项能安全用 UBO 的**前提**：bind_uniform_buffer 写的是
    // 当前 in-flight 帧那一份描述符集，同一帧内所有 draw 共享它。若这个块是
    // 逐 draw 变化的，后一次写入会静默盖掉前一次（不报错、只是画面错）。
    // SkyPass 每次 record 只发一次 draw，故 1 帧 1 次写入，安全。
    //
    // upload + flush_pending 走的是 L1 的分页分配器（与上面顶点缓冲同一套），
    // 绝不对这块缓冲做"自己算偏移"的事。
    {
      const Status us = ubo_->upload(inv_proj_rot.m, sky_ubo_bytes_);
      if (!us.ok()) return us;
      ubo_->flush_pending();
      s = cmd.bind_uniform_buffer(ubo_->id(), kSkyUboBinding);
      if (!s.ok()) return s;
      ++st.push_constant_sets;
    }

    // 顶点序号是**真数据**，必须绑那条 0,1,2 的 uint32 流：
    // gl_VertexIndex 现在就是这个属性（见 fullscreen_triangle_layout）。
    if (placeholder_vertex_buffer_ != nullptr) {
      s = cmd.bind_vertex_buffer(placeholder_vertex_buffer_->id(), 0, 0);
      if (!s.ok()) return s;
    }

    resources::DrawArgs da;
    da.vertex_count = kFullscreenTriangleVertices;
    da.instance_count = 1;
    s = cmd.draw(da);
    if (!s.ok()) return s;
    ++st.draws;

    stats_ = st;
    return Status::Ok_();
  }

  Status set_downscale(u32 level) override {
    if (level != 0) {
      return Status::Unsupported("SkyPass::set_downscale: 本轮只支持 0(全分辨率),得到 " +
                                 std::to_string(level));
    }
    return Status::Ok_();
  }

  void set_target(device::IRenderTarget* target) override { current_target_ = target; }

  const SkyPassDesc& desc() const override { return desc_; }
  const SkyRecordStats& stats() const override { return stats_; }
  void reset_stats() override { stats_ = SkyRecordStats{}; }

 private:
  device::IRenderDevice& device_;
  SkyPassDesc desc_{};
  std::unique_ptr<resources::IPipeline> pipeline_;
  std::unique_ptr<resources::ISampler> sampler_;
  std::unique_ptr<resources::IBuffer> placeholder_vertex_buffer_;
  // t34 B：被迁走的那个 mat4 现在住这里（Uniform 用途，每帧原地覆写）。
  std::unique_ptr<resources::IBuffer> ubo_;
  u32 sky_ubo_bytes_ = 0;
  device::IRenderTarget* current_target_ = nullptr;
  SkyRecordStats stats_{};
  bool prepared_ = false;
};

}  // namespace

std::unique_ptr<ISkyPass> create_sky_pass(device::IRenderDevice& device) {
  return std::make_unique<SkyPass>(device);
}

}  // namespace magicblocks::primitives
