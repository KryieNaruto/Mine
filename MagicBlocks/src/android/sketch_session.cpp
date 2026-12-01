// MagicBlocks —— Android 上屏侧的「魔法涂鸦」会话实现
//
// 见 sketch_session.h 的说明。这里是整个 App 里唯一把 L4 涂鸦语义
// 装配到交换链渲染路径上的地方。
#include "sketch_session.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#include "magicblocks/primitives/mesh.h"
#include "magicblocks/resources/descriptor.h"           // find_descriptor_slot_in_set
#include "magicblocks/resources/shader_reflection.h"  // entry_point_name_for_symbol
#include "magicblocks_shaders.h"

namespace magicblocks::android {

namespace {
// 每笔一条实例属性；粗糙度取中间值（哑光塑料感），金属度 0（不是金属）。
constexpr float kStrokeRoughness = 0.55f;

// 实例缓冲**至少**要容纳 2 条。
//
// 为什么不能只分配实际条数：设备帧提交那条路径在单实例时不会绑定实例缓冲
// （见 L3_DELIVERY.md 的坑 F）。而"只有一笔"恰恰是最常见的状态（用户画第一笔）。
// 补齐到 2 条后，实例缓冲恒被绑定，第一笔也不会因为"实例数据没绑上"
// 而画成读越界的垃圾。
constexpr std::size_t kMinInstances = 2;

// 3D 检视时垫在挤出体下面的灰色画布平面。
// 颜色偏中性灰：太亮会盖过笔画对比度，太暗和背景分不开。
//
// 注意这是**顶点色**，最后会被光照乘一次，所以实际屏幕亮度远低于这个值 ——
// 取 0.34 时几乎和深色背景融为一体（看起来像没有平面）。0.62 才是
// "能看清是一块板、又不抢笔画"的水平。
constexpr float kPlaneGray = 0.62f;
// 平面沿 -z 让开一点点：笔画基本贴在 z=0 上，共面会打架（深度精度只有 24 位）。
//
// 【0.004 太小 → z-fighting】挤出面是从画布**垂直长出来**的（沿 +z），它和
// 画布平面在平面附近密集相交。退让量只有 4mm（画布 2.0×1.5 世界单位）时，
// 在 2.6 的相机距离下投影到 24 位深度的差异已经落到量化噪声以下，两者争不出
// 胜负 —— 表现为平面边缘长出**逐帧形状都在变**的尖刺（每帧谁赢是随机的），
// 侧视时尤其明显。实测把灰板关掉，尖刺立刻消失、画面完全静止（像素差 0）。
//
// 0.02 = 画布高度的 1.3%：肉眼仍是一块贴面，但已远在深度精度之上。
constexpr float kPlaneBackOff = 0.02f;

// rebuild 时"缓冲建不出来 → 补页重试"的次数上限。
//
// 分页分配器**不会**自己长页（L1 的 M2/M4 契约：桶里没空块就报错，由调用方
// reserve_pages 预取）。而每次 rebuild 都会新建 3 个缓冲，所以连续作画迟早
// 把页耗尽 —— 那时屏幕上什么都画不出来，状态栏挂着"当前页无空位"。
// 补页重试是正确用法；上限只是防止某个"需求比页还大"的死循环把帧挡住。
constexpr int kPageRetries = 4;

// l3SceneTexturedVS 里视图投影块所在的 binding 号（set 0）。
//
// 与 shaders/l3_scene_textured.vert 的 `layout(std140, binding = 1) uniform` 一致：
// binding 0 被 uStampTex 占用，所以块只能落在 1。这个号**不能**只靠这里的常量
// 自说自话 —— record_draw 里会拿反射对账（见 ensure_ubo_binding_matches_reflection），
// 两边错位时宁可直接失败，也不要"绑到空槽、画面全黑却不报错"。
constexpr res::u32 kUboBinding = 1;

prim::Color4 stroke_color_for_index(std::uint64_t i) {
  // 黄金分割色相：连续几笔颜色互不相同，但**完全确定**（不用随机数、不读时钟）。
  // 与 l3_cli 的 make_sketch_strokes 同一个公式 —— 两处看到的颜色语义一致。
  const float t = static_cast<float>((i % 8) * 0.125f);
  constexpr float kTau = 6.2831853f;
  prim::Color4 c;
  c.r = 0.55f + 0.45f * std::cos(kTau * t);
  c.g = 0.55f + 0.45f * std::cos(kTau * (t + 0.333f));
  c.b = 0.55f + 0.45f * std::cos(kTau * (t + 0.667f));
  c.a = 1.0f;
  return c;
}

}  // namespace

SketchSession::~SketchSession() { release_gpu(); }

bool SketchSession::init(dev::IRenderDevice* device, const featsketch::CanvasParams& params,
                         std::string* err) {
  auto fail = [&](const std::string& m) {
    if (err) *err = m;
    last_error_ = m;
    return false;
  };
  if (device == nullptr) return fail("init: 设备为空");

  // 画布参数必须能被接受；非法值（宽/高非正、奇异变换）在这里就挡住，
  // 不静默夹到合法值 —— 那会让调用方以为自己的参数生效了。
  featsketch::Canvas probe(params);
  if (auto s = probe.set_params(params); !s.ok()) {
    return fail("init: 画布参数非法: " + s.message);
  }
  params_ = params;
  canvas_ = featsketch::Canvas(params_);

  // 相机以调用方随后 set_camera() 送进来的为准；这里先建一个默认透视相机作为
  // 占位，避免"没设相机就 feed"时解引用空指针。
  camera_ = prim::create_camera();
  if (!camera_) return fail("init: 创建相机失败");

  // 上传挤压网格要用到的三种页各预取一页（L1 既定契约：桶不会自动长页）。
  res::IMemoryAllocator* alloc = device->memory_allocator();
  for (res::MemoryKind kind :
       {res::MemoryKind::Vertex, res::MemoryKind::Index, res::MemoryKind::Staging}) {
    if (auto s = alloc->reserve_pages(kind, 2); !s.ok()) {
      return fail("init: 预取内存页失败: " + s.message);
    }
  }

  device_ = device;
  last_error_.clear();
  return true;
}

void SketchSession::set_camera_pose(float qx, float qy, float qz, float qw, float scale, float pan_x,
                                    float pan_y, int viewport_w, int viewport_h) {
  if (!camera_) return;
  if (viewport_w <= 0 || viewport_h <= 0) return;

  // 下面这段与 SceneRenderer::record_into 里的相机构造**逐字对应**
  // （透视 60°、near 0.1 / far 100、中心 = (pan_x, pan_y, 0)）。
  // 两处一旦分叉，触摸求交就与画面错位 —— 所以改这里时必须同步改那边，
  // 反之亦然。抽成公共函数的代价比这个显式重复大（record_into 还要拿 view/proj）。
  //
  // 距离取 0.94：与 SceneRenderer 的 kSketchCameraDist 一致（涂鸦检视时
  // 灰板刚好铺满视口）。这里若还用立方体的 2.6，触摸求交会按远处的相机
  // 世界去算，笔落下的位置会比手指偏一大截。
  const float dist = 0.94f / (scale > 0.05f ? scale : 0.05f);
  const prim::Vec3 orbit_center{pan_x, pan_y, 0.f};

  const float qn = std::sqrt(qx * qx + qy * qy + qz * qz + qw * qw);
  const float iq = qn > 1e-6f ? 1.f / qn : 1.f;
  const float ux = qx * iq, uy = qy * iq, uz = qz * iq, uw = qw * iq;

  const prim::Vec3 up{2.f * (ux * uy - uw * uz), 1.f - 2.f * (ux * ux + uz * uz),
                      2.f * (uy * uz + uw * ux)};
  const prim::Vec3 back{2.f * (ux * uz + uw * uy), 2.f * (uy * uz - uw * ux),
                        1.f - 2.f * (ux * ux + uy * uy)};

  prim::CameraDesc desc;
  desc.kind = prim::ProjectionKind::Perspective;
  desc.fov_y_degrees = 60.0f;
  desc.near_plane = 0.1f;
  desc.far_plane = 100.0f;
  desc.viewport.width = static_cast<prim::u32>(viewport_w);
  desc.viewport.height = static_cast<prim::u32>(viewport_h);
  if (auto s = camera_->set_desc(desc); !s.ok()) {
    last_error_ = "set_camera_pose(desc): " + s.message;
    return;
  }

  prim::CameraPose pose;
  pose.position = {orbit_center.x + dist * back.x, orbit_center.y + dist * back.y,
                   orbit_center.z + dist * back.z};
  pose.target = orbit_center;
  pose.up = up;
  if (auto s = camera_->set_pose(pose); !s.ok()) {
    last_error_ = "set_camera_pose(pose): " + s.message;
    return;
  }
}

bool SketchSession::feed_screen(float px, float py, prim::StrokeEventKind kind) {
  if (!camera_) return false;

  prim::StrokeEvent ev;
  ev.kind = kind;
  ev.pointer_id = 0;
  ev.x = px;
  ev.y = py;
  ev.timestamp_us = 0;  // 不读时钟：本会话不依赖时间轴（涂鸦的几何与时间无关）

  // 笔画模板：每笔一个新颜色（按"下一笔编号"取，确定且无随机数）。
  featsketch::Stroke tmpl;
  tmpl.width = 0.05f;   // 世界单位（画布宽 2.0 → 约占 1/40）
  tmpl.color = stroke_color_for_index(doc_.next_stroke_id());
  tmpl.round_cap = true;
  tmpl.style = featsketch::PathStyle::Ribbon;
  tmpl.max_points = params_.max_points_per_stroke;

  const auto out = canvas_.feed(*camera_, ev, tmpl);
  if (out.kind != featsketch::Canvas::StrokeOutcome::Kind::Committed) return false;

  // 提交进文档。add_stroke 失败（点数不足等）**不**报错 —— 涂鸦里"点一下没画到
  // 任何东西"是正常输入，不是故障；但也不能把无效 id 当成成功。
  //
  // 【必须在入库前拦掉只有 1 个点的笔画】
  //
  // 屏幕上"轻点一下"（input tap / 手指没拖动）会 Committed 一笔、点数 = 1。
  // 而 build_meshes 对 Ribbon 的约束是"至少 2 个采样点"，于是**整个文档**
  // rebuild 失败 —— 不是这一笔画不出来，而是后面所有笔画都不再更新，
  // 画面永远停在上一帧。实测就是"画了几笔只有第一笔出现，状态栏挂着一行
  // Ribbon 需要至少 2 个采样点"。
  //
  // 单点笔画本来也没有可挤出的几何（宽度需要至少两点才能定方向），
  // 直接不收录才是正确语义：它不该污染整份文档。
  if (out.stroke.points.size() < 2) return false;

  const featsketch::StrokeId id = doc_.add_stroke(out.stroke);
  return id.valid();
}

bool SketchSession::push_stroke(const float* points, std::size_t point_count, float width_ratio,
                                const float rgba[4], std::string* err) {
  auto fail = [&](const std::string& m) {
    if (err) *err = m;
    last_error_ = m;
    return false;
  };
  if (points == nullptr) return fail("push_stroke: 折线为空");
  if (point_count < 2) return fail("push_stroke: 点数不足 2");

  // 归一化 (0..1) → 画布局部坐标（与 width/height 同单位）。
  //
  // 画布平面的世界姿态由 CanvasParams::transform 决定，这里**不重复**那套数学，
  // 而是调用 canvas_.local_to_world() —— 屏幕求交（feed_screen）也走同一个
  // 变换，两条写入路径因此必然落在同一个平面上。任何一处手抄矩阵，
  // 都会在改画布姿态时让"手画"和"画布导出"两条路径悄悄错开。
  featsketch::Stroke s;
  s.width = width_ratio * params_.height;
  // 宽度兜底：太小会退化成看不见的细线，太大会糊成一团。
  s.width = std::min(std::max(s.width, params_.height * 0.002f), params_.height * 0.5f);
  s.color = (rgba != nullptr) ? prim::Color4{rgba[0], rgba[1], rgba[2], rgba[3]}
                              : stroke_color_for_index(doc_.next_stroke_id());
  s.round_cap = true;
  s.style = featsketch::PathStyle::Ribbon;
  s.max_points = params_.max_points_per_stroke;

  s.points.reserve(point_count);
  for (std::size_t i = 0; i < point_count; ++i) {
    const float nx = points[i * 2];
    const float ny = points[i * 2 + 1];
    if (!std::isfinite(nx) || !std::isfinite(ny)) return fail("push_stroke: 坐标含 NaN/Inf");
    // 归一化 → 局部：画布局部坐标以**中心**为原点，所以减 0.5。
    // 类型写全 `featsketch::Vec2`：这里曾写成 `pm::Vec2`，而本文件根本没有
    // `pm` 这个别名 —— 属于"名字写错、只因目标 .obj 过期才一直没被编译到"的隐藏错误。
    const featsketch::Vec2 uv{(nx - 0.5f) * params_.width, (ny - 0.5f) * params_.height};

    // 【必须和 feed_screen 一样做最小间距剔除】
    //
    // Ink 每笔交出来的是 70~80 个原始采样点，其中大量点几乎重合（手抖、
    // 压感采样率高于触控采样率、以及"点一下不动"的尾巴）。Ribbon 的宽度
    // 要靠"相邻点差分"定方向，两点重合时方向是 0/0 —— 外轮廓会在那一处
    // 折出一个巨大的自交三角，三角化后屏幕上就是一块横穿画布的**大三角**，
    // 而笔画本身、计数、draw 调用全都正常。
    //
    // feed_screen 一直有这道过滤（Canvas::append_sample），但 push_stroke
    // 是后来加的整条折线入口，绕过了它 —— 于是手画进引擎（feed_screen）
    // 看不出问题，而"2D 画完导出"（push_stroke）必然出现大三角。
    if (!s.points.empty()) {
      const featsketch::Vec2 d = uv - s.points.back();
      const float dist = std::sqrt(d.x * d.x + d.y * d.y);
      if (params_.min_spacing > 0.0f && dist < params_.min_spacing) continue;
    }
    s.points.push_back(uv);
  }

  // build_meshes 要求 Ribbon 至少 2 个采样点，与 feed_screen 同一条约束：
  // 单点笔画没有可挤出的几何，收进来只会让整个文档 rebuild 失败。
  if (s.points.size() < 2) return fail("push_stroke: 有效点数不足 2");

  const featsketch::StrokeId id = doc_.add_stroke(s);
  if (!id.valid()) return fail("push_stroke: 文档拒绝该笔画");
  last_error_.clear();
  return true;
}

bool SketchSession::undo() { return doc_.undo(); }

void SketchSession::clear() {
  doc_.clear();
  release_gpu();
}

void SketchSession::release_gpu() {
  instance_buffer_.reset();
  index_buffer_.reset();
  vertex_buffer_.reset();
  ubo_.reset();
  instances_.clear();
  first_index_.clear();
  index_count_.clear();
  total_index_count_ = 0;
}

bool SketchSession::rebuild(std::string* err) {
  auto fail = [&](const std::string& m) {
    if (err) *err = m;
    last_error_ = m;
    return false;
  };
  if (device_ == nullptr) return fail("rebuild: 会话未初始化");

  build_.thickness = params_.extrude_thickness;
  const featsketch::SketchMeshSet set = featsketch::build_meshes(doc_, build_);
  if (!set.ok()) {
    // 失败必响（D8）：把管线给的原因原样带出去，**保留旧网格**。
    // 用户画了一笔不合法的几何时，画面应该停在上一个能显示的状态，
    // 而不是整屏变空。
    std::string why = "rebuild: 管线报错 " + std::to_string(set.errors.size()) + " 条";
    for (const auto& e : set.errors) {
      why += " [code=" + std::to_string(static_cast<int>(e.code)) + "]" + e.detail;
    }
    return fail(why);
  }

  if (!upload_meshes(set, err)) return false;
  last_error_.clear();
  return true;
}

bool SketchSession::upload_meshes(const featsketch::SketchMeshSet& set, std::string* err) {
  auto fail = [&](const std::string& m) {
    if (err) *err = m;
    last_error_ = m;
    return false;
  };

  // ---- 1) CPU 侧合并：顶点偏移 + 索引平移 ----
  //
  // 为什么要合并：一帧一次 draw（UIG2）。逐笔 bind+draw 在离屏一次性出图里没问题，
  // 但这里是 60fps 常驻循环。合并的代价是每次重建都要重算整份缓冲 ——
  // 一笔的顶点量在千级，够用；真要上千笔应改成"追加缓冲 + 脏区间"。
  std::vector<prim::Vertex> vertices;
  std::vector<std::uint32_t> indices;
  std::vector<prim::InstanceAttribs> instances;
  std::vector<std::uint32_t> first_index;
  std::vector<std::uint32_t> index_count;

  std::size_t total_v = 0;
  std::size_t total_i = 0;
  for (const featsketch::StrokeMesh& sm : set.meshes) {
    total_v += sm.mesh.vertices.size();
    total_i += sm.mesh.indices.size();
  }
  vertices.reserve(total_v);
  indices.reserve(total_i);
  instances.reserve(set.meshes.size());
  first_index.reserve(set.meshes.size());
  index_count.reserve(set.meshes.size());

  for (const featsketch::StrokeMesh& sm : set.meshes) {
    if (sm.mesh.vertices.empty() || sm.mesh.indices.empty()) continue;
    const std::uint32_t base = static_cast<std::uint32_t>(vertices.size());
    vertices.insert(vertices.end(), sm.mesh.vertices.begin(), sm.mesh.vertices.end());

    first_index.push_back(static_cast<std::uint32_t>(indices.size()));
    index_count.push_back(static_cast<std::uint32_t>(sm.mesh.indices.size()));
    for (std::uint32_t idx : sm.mesh.indices) indices.push_back(base + idx);

    // 实例属性：世界矩阵 = 单位阵（网格已在世界坐标里，画布变换在 build 时烘焙）。
    prim::InstanceAttribs ia{};
    ia.model[0] = 1.0f;
    ia.model[5] = 1.0f;
    ia.model[10] = 1.0f;
    ia.model[15] = 1.0f;
    ia.base_color[0] = sm.color.r;
    ia.base_color[1] = sm.color.g;
    ia.base_color[2] = sm.color.b;
    ia.base_color[3] = sm.color.a;
    ia.roughness = kStrokeRoughness;
    ia.metallic = 0.0f;
    instances.push_back(ia);
  }

  if (instances.empty() || vertices.empty() || indices.empty()) {
    // 文档为空：释放 GPU 资源即可（"没有笔画"是合法状态，不是错误）。
    release_gpu();
    return true;
  }

  // ---- 1.5) 垫底的灰色画布平面 ----
  //
  // 用户在 3D 里要看到"画布变成一块灰色平面"，而不只是飘在空中的挤出体：
  // 平面给了挤出体一个参照物，视角一转也能看出厚度是往哪边长的。
  //
  // 四个角点走和笔画**完全相同**的 local_to_world。
  // 索引段插在 0 号位，于是它总是先画，笔画叠在上面。
  //
  // 【绕序】角点必须按矩形环绕（0→1→2→3 逆时针一圈）。曾经排成"左上、右上、
  // 左下、右下"这种 Z 字形，配 (0,1,2)+(0,2,3) 就是两条交叉的三角形 ——
  // 屏幕上是一块蝴蝶结形状的灰板，笔画根部被它切开。
  constexpr bool kDrawGroundPlane = true;
  if (kDrawGroundPlane) {
    const std::uint32_t plane_base = static_cast<std::uint32_t>(vertices.size());
    const float hw = params_.width * 0.5f;
    const float hh = params_.height * 0.5f;
    // 画布法线 = transform 第三列（列主序，第 8/9/10 个元素）。
    prim::Vec3 plane_normal{params_.transform[8], params_.transform[9], params_.transform[10]};
    const float nlen = std::sqrt(plane_normal.x * plane_normal.x +
                                 plane_normal.y * plane_normal.y +
                                 plane_normal.z * plane_normal.z);
    if (nlen > 1e-6f) {
      plane_normal.x /= nlen;
      plane_normal.y /= nlen;
      plane_normal.z /= nlen;
    } else {
      plane_normal = prim::Vec3{0.0f, 0.0f, 1.0f};
    }
    const float corners[4][2] = {{-hw, -hh}, {hw, -hh}, {hw, hh}, {-hw, hh}};
    for (const auto& c : corners) {
      const prim::Vec3 wpos = canvas_.local_to_world(featsketch::Vec2{c[0], c[1]});
      prim::Vertex v{};
      // 沿画布法线往**背后**挪一点点：笔画贴面在 z≈0，共面会打架
      // （24 位深度在斜视时分辨不出）。挪得很少，看不出平面下沉。
      v.position[0] = wpos.x - plane_normal.x * kPlaneBackOff;
      v.position[1] = wpos.y - plane_normal.y * kPlaneBackOff;
      v.position[2] = wpos.z - plane_normal.z * kPlaneBackOff;
      // 法线取画布平面的法线（transform 的第三列归一化），两面亮度一致。
      v.normal[0] = plane_normal.x;
      v.normal[1] = plane_normal.y;
      v.normal[2] = plane_normal.z;
      // 顶点色是 RGBA8（0..255），灰面 = 三个通道同值。
      const auto g = static_cast<std::uint8_t>(kPlaneGray * 255.0f);
      v.color[0] = g;
      v.color[1] = g;
      v.color[2] = g;
      v.color[3] = 255;
      vertices.push_back(v);
    }
    // 角点 0..3 按矩形环绕（左下 → 右下 → 右上 → 左上）。
    // 直接用 (0,1,2) + (0,2,3)：沿对角线 0-2 切开，两条三角形互补且朝向一致。
    std::vector<std::uint32_t> plane_indices;
    plane_indices.push_back(plane_base + 0);
    plane_indices.push_back(plane_base + 1);
    plane_indices.push_back(plane_base + 2);
    plane_indices.push_back(plane_base + 0);
    plane_indices.push_back(plane_base + 2);
    plane_indices.push_back(plane_base + 3);

    // 追加到**末尾**（不插到最前，也不平移任何已有偏移）。
    //
    // 一开始想把平面插到 0 号位"先画它"，代价是要把 indices 和 first_index_
    // 全部平移，两处漏一处就会出现错误的索引切片 —— 屏幕上是笔画被切成
    // 互相交叉的三角形（一块蝴蝶结），而笔画数据、挤出算法全都正常，
    // 极难定位。平面本来就在笔画**后面**（z 方向让开了），深度测试会保证
    // 它先画后画都一样；所以直接追加，零平移、零风险。
    const auto plane_index_count = static_cast<std::uint32_t>(plane_indices.size());
    const auto plane_first_index = static_cast<std::uint32_t>(indices.size());
    indices.insert(indices.end(), plane_indices.begin(), plane_indices.end());
    // 平面排在笔画切片之后，所以它的实例也必须排在后面，与 first_instance 一致。
    first_index.push_back(plane_first_index);
    index_count.push_back(plane_index_count);

    // 实例**追加**到末尾：record_draw 里 first_instance = 切片序号，
    // 所以第 k 个索引切片必须配第 k 个实例。平面是最后一个切片 → 最后一个实例。
    prim::InstanceAttribs pa{};
    pa.model[0] = 1.0f;
    pa.model[5] = 1.0f;
    pa.model[10] = 1.0f;
    pa.model[15] = 1.0f;
    pa.base_color[0] = kPlaneGray;
    pa.base_color[1] = kPlaneGray;
    pa.base_color[2] = kPlaneGray;
    pa.base_color[3] = 1.0f;
    pa.roughness = 0.9f;
    pa.metallic = 0.0f;
    instances.push_back(pa);
  }

  // ---- 2) 上传（必须 flush_pending，否则 Staging 批不提交） ----
  //
  // ⚠️ create_buffer 返回 unique_ptr：必须**持有**它。只存 .get() 的裸指针时，
  // 那个 unique_ptr 在本轮迭代结束就析构了 —— 缓冲被销毁，存下来的指针悬垂，
  // 提交时才报"缓冲不是本设备的 VulkanBuffer"。
  //
  // 【分页分配器不会自己长页】
  //
  // 每次 rebuild 都要**新建**三个缓冲（上一组在赋值时析构），而 L1 的契约是
  // "桶里没有空块就报错，绝不自己向 VMA 要页"（M2/M4）。于是连续画几笔
  // 就会把 init() 里预取的 2 页耗尽，报
  //   "…[桶 Staging];当前页无空位 —— 请先 reserve_pages() 预取整页"
  // 并让整条上屏路径挂掉（fails 暴涨、屏幕上什么都画不出来）。
  //
  // 所以这里在失败后**补页再重试**：按需预取是正确的用法（预取本来就是
  // 调用方的责任），而不是在 init() 里猜一个够用的页数 —— 猜小了迟早复现。
  //
  // ⚠️ 重试必须同时包住 create_buffer **和** upload：两者都从分页分配器切块，
  //    create_buffer 拿 Vertex/Index 桶，upload 另外再拿一块 **Staging** 桶
  //    （见 VulkanBuffer::upload）。只给 create_buffer 加重试时，失败点会
  //    挪到 upload 里，报的仍然是"当前页无空位"——实测就是这样漏掉过一次。
  auto alloc_buffer = [&](const res::BufferDesc& desc, const void* src,
                          std::unique_ptr<res::IBuffer>* out,
                          std::string* why) -> bool {
    auto allocator = device_->memory_allocator();
    for (int attempt = 0; attempt <= kPageRetries; ++attempt) {
      auto r = device_->create_buffer(desc);
      if (!r.ok()) {
        if (r.status().code != dev::StatusCode::OutOfMemory) {
          *why = "创建失败: " + r.status().message;
          return false;
        }
        *why = "创建失败: " + r.status().message;
      } else {
        // 拿到缓冲对象后再切 Staging 块写数据；这一步同样可能没页。
        auto s = r.value()->upload(src, desc.size);
        if (s.ok()) {
          r.value()->flush_pending();
          *out = std::move(r.value());
          return true;
        }
        if (s.code != dev::StatusCode::OutOfMemory) {
          *why = "写入失败: " + s.message;
          return false;
        }
        *why = "写入失败: " + s.message;
      }
      // 三个桶一起补：Staging 负责搬运，Vertex/Index 存正式几何。
      for (res::MemoryKind kind : {res::MemoryKind::Staging, res::MemoryKind::Vertex,
                                   res::MemoryKind::Index}) {
        (void)allocator->reserve_pages(kind, 1);
      }
    }
    return false;
  };

  res::BufferDesc vbd;
  vbd.size = vertices.size() * sizeof(prim::Vertex);
  vbd.usage = res::BufferUsage::Vertex;
  std::unique_ptr<res::IBuffer> vb;
  {
    std::string why;
    if (!alloc_buffer(vbd, vertices.data(), &vb, &why)) {
      return fail("rebuild: 顶点缓冲" + why);
    }
  }

  res::BufferDesc ibd;
  ibd.size = indices.size() * sizeof(std::uint32_t);
  ibd.usage = res::BufferUsage::Index;
  std::unique_ptr<res::IBuffer> ib;
  {
    std::string why;
    if (!alloc_buffer(ibd, indices.data(), &ib, &why)) {
      return fail("rebuild: 索引缓冲" + why);
    }
  }

  // 实例缓冲：补齐到至少 2 条（见 kMinInstances 的说明）。
  const std::size_t inst_capacity = instances.size() < kMinInstances ? kMinInstances
                                                                    : instances.size();
  std::vector<prim::InstanceAttribs> padded(instances);
  padded.resize(inst_capacity);  // 多余的条目保持零值（不会被索引到）

  res::BufferDesc instd;
  instd.size = padded.size() * sizeof(prim::InstanceAttribs);
  instd.usage = res::BufferUsage::Vertex;
  std::unique_ptr<res::IBuffer> inst;
  {
    std::string why;
    if (!alloc_buffer(instd, padded.data(), &inst, &why)) {
      return fail("rebuild: 实例缓冲" + why);
    }
  }

  // ---- 2.5) 视图投影 UBO（t34 B：128B push constant → binding 1 的 UBO）----
  // 与几何同寿命：rebuild 时一起建。Uniform 桶是**设备页**，必须先预取。
  std::unique_ptr<res::IBuffer> ubo;
  {
    auto* alloc = device_->memory_allocator();
    if (alloc == nullptr) return fail("rebuild: 设备没有内存分配器(无法预取 Uniform 页)");
    // 【t52 修显存泄漏】每次 rebuild 都无条件预取 = 每次多一张 64 MiB 设备页，
    // 而 trim() 全仓无人调用、页永不回收。桶里已有页就不再预取。
    if (alloc->page_count(res::MemoryKind::Uniform) == 0) {
      const dev::Status rs = alloc->reserve_pages(res::MemoryKind::Uniform, 1);
      if (!rs.ok()) return fail("rebuild: 预取 Uniform 页失败: " + rs.message);
    }
    res::BufferDesc ubd;
    ubd.size = sizeof(float) * 32;  // view_proj(64) + normal_matrix(64)
    ubd.usage = res::BufferUsage::Uniform;
    auto b = device_->create_buffer(ubd);
    if (!b.ok()) return fail("rebuild: UBO 创建失败: " + b.status().message);
    ubo = std::move(b.value());
  }

  // ---- 3) 换上新几何（旧的在赋值时析构；先等 GPU 跑完由设备侧保证） ----
  release_gpu();
  vertex_buffer_ = std::move(vb);
  index_buffer_ = std::move(ib);
  instance_buffer_ = std::move(inst);
  ubo_ = std::move(ubo);
  instances_ = std::move(instances);
  first_index_ = std::move(first_index);
  index_count_ = std::move(index_count);
  total_index_count_ = static_cast<std::uint32_t>(indices.size());
  return true;
}

bool SketchSession::record_draw(res::ICommandList* cmd, const float view_proj[16],
                                std::uint64_t pipeline_hash, std::string* err) {
  auto fail = [&](const std::string& m) {
    if (err) *err = m;
    last_error_ = m;
    return false;
  };
  if (cmd == nullptr) return fail("record_draw: 命令列表为空");
  // 没有笔画时**不**录任何命令：空文档是合法状态（刚切到涂鸦玩法、或刚清空）。
  if (instances_.empty() || vertex_buffer_ == nullptr || index_buffer_ == nullptr ||
      instance_buffer_ == nullptr) {
    return true;
  }

  // view_proj(64) + normal_matrix(64) = 128B。
  // 无非均匀缩放，法线矩阵取单位阵即可（见 L3 spec §6.2.2）。
  struct ScenePC {
    float view_proj[16];
    float normal_matrix[16];
  } pc{};
  std::memcpy(pc.view_proj, view_proj, sizeof(pc.view_proj));
  pc.normal_matrix[0] = 1.0f;
  pc.normal_matrix[5] = 1.0f;
  pc.normal_matrix[10] = 1.0f;
  pc.normal_matrix[15] = 1.0f;

  // 与反射对账（只做一次）：确认 l3SceneTexturedVS 的 binding 1 确实是一个
  // uniform buffer 槽位、且块大小与 sizeof(ScenePC) 相符。
  //
  // 为什么值得这一步：如果 shader 那边把块挪到别的 binding，这里仍绑 1 的话，
  // 结果是"绑到一个空槽"——不崩、不报错，画面只是全黑/全白。正是这种静默错位
  // 让 t34 B 的迁移拖了这么久才知道到底哪里没接上。
  if (!ubo_binding_checked_) {
    auto slots = res::reflect::make_descriptor_slots(
        res::reflect::EntryKey{"scene", "l3SceneTexturedVS", "vertex"});
    if (!slots.ok()) {
      return fail("record_draw: 反射产出描述符槽位失败(scene/l3SceneTexturedVS/vertex): " +
                  slots.status().message);
    }
    const res::DescriptorSlot* slot =
        res::find_descriptor_slot_in_set(slots.value(), 0, kUboBinding);
    if (slot == nullptr) {
      return fail("record_draw: 反射里 set=0 binding=" + std::to_string(kUboBinding) +
                  " 不存在（视图投影块换了 binding？）");
    }
    if (slot->kind != res::DescriptorKind::UniformBuffer) {
      return fail("record_draw: 反射里 set=0 binding=" + std::to_string(kUboBinding) +
                  " 不是 uniform buffer");
    }
    if (slot->uniform_block_bytes != sizeof(pc)) {
      return fail("record_draw: 反射块大小 " + std::to_string(slot->uniform_block_bytes) +
                  " 与 sizeof(ScenePC)=" + std::to_string(sizeof(pc)) + " 不一致");
    }
    ubo_binding_checked_ = true;
  }

  // 视图投影 + 法线矩阵 → UBO（t34 B：原先是 128B push constant）。
  //
  // 【为什么不能再用 push_constants】l3SceneTexturedVS 的块在 .slang 里已是
  // `layout(std140, binding = 1) uniform`，反射给出的 push_size = 0，管线没有
  // push 块，于是 `push_constant_stage_mask()` 返回 0，
  // `push_constants(stage_mask=0, ...)` 会被 vulkan_command.cpp:466 直接拒掉
  // （"stage_mask 只允许 Vertex|Fragment，得到 0"）。fsk_cli 上已实测复现。
  //
  // 每 record_draw 写一次（不是逐 draw）：所有笔画共用同一份，无逐笔差异。
  if (ubo_ == nullptr) return fail("record_draw: UBO 未创建（rebuild 未成功？）");
  {
    const dev::Status us = ubo_->upload(&pc, sizeof(pc));
    if (!us.ok()) return fail("record_draw: UBO 写入失败: " + us.message);
    ubo_->flush_pending();
    if (auto s = cmd->bind_uniform_buffer(ubo_->id(), kUboBinding); !s.ok()) {
      return fail("record_draw: bind UBO 失败: " + s.message);
    }
  }

  if (auto s = cmd->bind_vertex_buffer(vertex_buffer_->id(), 0, 0); !s.ok()) {
    return fail("record_draw: bind 顶点缓冲失败: " + s.message);
  }
  if (auto s = cmd->bind_vertex_buffer(instance_buffer_->id(), 1, 0); !s.ok()) {
    return fail("record_draw: bind 实例缓冲失败: " + s.message);
  }
  if (auto s = cmd->bind_index_buffer(index_buffer_->id(), res::IndexFormat::UInt32, 0); !s.ok()) {
    return fail("record_draw: bind 索引缓冲失败: " + s.message);
  }
  (void)pipeline_hash;  // 由调用方在 bind_pipeline 时使用，这里只做录制

  // 逐笔画切片：各笔的索引段长度不同，而 draw_indexed 只有一个 index_count，
  // 所以不能"一次画完全部、靠 first_instance 区分"。这里的做法是**只改切片**：
  // 缓冲一次绑好，之后每笔只是 first_index/index_count 不同 ——
  // 没有管线切换、没有缓冲重绑，整帧仍然**只有一次 submit**（UIG2）。
  for (std::size_t i = 0; i < index_count_.size(); ++i) {
    res::DrawArgs da{};
    da.index_count = index_count_[i];
    da.instance_count = 1;
    da.first_index = first_index_[i];
    da.first_instance = static_cast<res::u32>(i);
    if (auto s = cmd->draw_indexed(da); !s.ok()) {
      return fail("record_draw: draw_indexed 失败: " + s.message);
    }
  }
  return true;
}

res::PipelineDesc SketchSession::pipeline_desc(res::u32 samples, bool has_depth) {
  res::PipelineDesc d;

  // 顶点布局**全部来自反射契约**，不再手写 location。
  //
  // 历史（2026-11-14）：这里曾手敲 `attr(4..10, ...)`，数字照 .slang 源码抄。
  // 而 slangc 对多参数 vertex entry point 按"参数累积基址 + 源码声明值"分配
  // location，`l3SceneVS(MeshVert v, InstAttr i /*声明 4..10*/)` 的实例参数
  // 实际落在 **8..14**。引擎挂在 4..10、驱动按 8..14 取 → 实例矩阵读到邻位
  // 垃圾 → 空图，且管线创建成功、验证层不报任何错。
  //
  // stride/offset/format/instanced 与下面绑定的 kL3SceneVS 由同一份生成头给出，
  // 因此不会再与 shader 分叉。
  {
    const res::reflect::EntryKey vs_key{"scene", "l3SceneVS", "vertex"};
    auto layout = res::reflect::make_vertex_layout(vs_key);
    if (!layout.ok()) {
      // fail-loud：布局拿不到就无法建管线，退回手写值等于把错位请回来。
      // 这里没有可返回的失败通道（本函数返回 PipelineDesc，不是 Result），
      // 所以直接 abort 并打原因 —— 静默继续会得到一个"看起来能跑"的空图。
      std::fprintf(stderr,
                   "[MB][SketchSession::pipeline_desc] 反射产出顶点布局失败"
                   "（入口 scene/l3SceneVS/vertex）: %s\n",
                   layout.status().message.c_str());
      std::abort();
    }
    d.vertexLayout = layout.value();
  }

  {
    res::ShaderModule m{};
    m.stage = res::ShaderStage::Vertex;
    m.spirv = reinterpret_cast<const std::uint8_t*>(magicblocks::shaders::kL3SceneVS);
    m.size_bytes = magicblocks::shaders::kL3SceneVSSize;
    m.entry_point = magicblocks::resources::reflect::entry_point_name_for_symbol("kL3SceneVS");
    d.stages.push_back(m);
  }
  {
    res::ShaderModule m{};
    m.stage = res::ShaderStage::Fragment;
    m.spirv = reinterpret_cast<const std::uint8_t*>(magicblocks::shaders::kL3SceneFS);
    m.size_bytes = magicblocks::shaders::kL3SceneFSSize;
    m.entry_point = magicblocks::resources::reflect::entry_point_name_for_symbol("kL3SceneFS");
    d.stages.push_back(m);
  }

  d.blend.enabled = true;
  d.blend.src_color = res::BlendFactor::One;
  d.blend.dst_color = res::BlendFactor::OneMinusSrcAlpha;
  d.blend.src_alpha = res::BlendFactor::One;
  d.blend.dst_alpha = res::BlendFactor::OneMinusSrcAlpha;

  // 描述符槽位**全部来自反射**，不手写 binding。
  //
  // 【为什么必须显式声明】t34 B 之后 l3SceneVSpc 是 binding 0 的 128B UBO。
  // `ICommandList::bind_uniform_buffer` 的闸门读的是
  // `pipeline->desc().descriptorSlots`（vulkan_command.cpp:1110），**不是**管线
  // 内部合并过的 descriptor_slots_ —— 后者会在 init() 里由反射自动补齐，
  // 但前者不会。不声明就绑，报的是"当前管线没有声明命名槽位表"。
  //
  // 反射拿不到就 fail-loud：那说明烘焙产物与源码不同步，猜默认值只会得到
  // 一条"建得出来但绑不上"的管线。
  {
    const res::reflect::EntryKey vs_key{"scene", "l3SceneVS", "vertex"};
    auto slots = res::reflect::make_descriptor_slots(vs_key);
    if (!slots.ok()) {
      std::fprintf(stderr,
                   "[MB][SketchSession::pipeline_desc] 反射产出描述符槽位失败"
                   "（入口 scene/l3SceneVS/vertex）: %s\n",
                   slots.status().message.c_str());
      std::abort();
    }
    d.descriptorSlots = slots.take();
    d.sampled_texture_slots = 0;  // 与 descriptorSlots 互斥
  }

  // 挤出体是**实体**：不测深度就会穿帮（侧壁画在顶盖上面）。但深度开关必须与
  // 目标同口径 —— 目标没有深度附件时开深度，管线与 pass 不兼容，
  // vkCmdDraw 被**静默丢弃**（屏幕只剩清屏色，不报错）。
  d.depth.depthTest = has_depth;
  d.depth.depthWrite = has_depth;
  d.raster.cull = res::CullMode::Back;
  d.samples = samples == 0 ? 1u : samples;
  d.primitive = res::PrimitiveType::TriangleList;
  // push 尺寸由反射算出（取各阶段声明尺寸的最大者），不再手写数字。
  //
  // 规则 I 落地后顶点/实例索引从 push constant 改成注入顶点属性，于是
  // skyVS / fullscreenVS / l3SceneFS / overlay2dFS / strokeRibbonFS 等一批入口的
  // push 块同时归零或变小。写死的 8 / 16 / 128 不会编译报错，校验层也不报
  // （它只查范围是否越界，不查语义），只会在画面上静默错值。
  // 反射拿不到就 fail-loud：那说明烘焙产物与源码不同步，不能猜个默认值继续跑。
  {
    auto push = res::reflect::max_push_constant_bytes(d.stages.data(),
                                                     static_cast<res::u32>(d.stages.size()));
    if (!push.ok()) {
      std::fprintf(stderr, "[MB] 反射算不出 push constant 尺寸: %s\n",
                   push.status().message.c_str());
      std::abort();
    }
    d.push_constant_bytes = push.value();
  }
  return d;
}

std::string SketchSession::status_text() const {
  std::string s = "sketch strokes=" + std::to_string(doc_.stroke_count());
  s += " entities=" + std::to_string(instances_.size());
  s += " indices=" + std::to_string(total_index_count_);
  s += canvas_.drawing() ? " drawing=1" : " drawing=0";
  if (!last_error_.empty()) s += " last_error=" + last_error_;
  return s;
}

}  // namespace magicblocks::android
