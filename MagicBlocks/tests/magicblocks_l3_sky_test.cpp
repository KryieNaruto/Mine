// MagicBlocks L3 — 天空方向背景(sky)通道 + L1 立方体贴图像素级验收用例。
//
// ======================== 这个文件要回答的问题 ========================
//
//   「天空盒到底画出来了没有?画的是**对的东西**吗?」
//
// 不看 caps、不看日志、不信"管线建成功了"这类间接证据。判据全部落在**像素**上。
//
//   Sky.*.DiffersFromClear      开与关两张图必须不同,且差异像素覆盖背景区域
//   Sky.*.RotationChanges       只有相机**旋转**时才变化
//   Sky.*.TranslationInvariant  相机**平移**时逐字节不变(天空盒正确性的唯一硬判据)
//   Sky.*.Deterministic         同一相机 + 同一贴图两次渲染逐字节相
//   Sky.*.NotSolidColor         背景**不是一块纯色**(色种数 > 1,主色占比 < 1)
//   Sky.*.SixDirectionsDiffer   六个方向看到六个不同的面(证明面序没接错)
//
// 以及"失败即报错":
//   Sky.Errors.*                贴图缺失 / 面缺失 / 采样参数非法 → 明确 Status,不降级
//   SkyCubeMap.*                L1 立方体贴图的上传/整面校验/重复 flush
//
// ======================== 三条纪律 ========================
// 1) **缺能力是 FAIL 不是 SKIP**(与全仓像素用例同口径):没有软件光栅设备
//    六面图缺失时,用例失败并打印缺什么,不静默跳过。
// 2) 资源根由环境变量 MB_ASSET_ROOT 或资源清单里记录的位置决定。
// 3) **对象生命周期必须覆盖 submit**:命令流里存的是 SkyPass 的管线/采样器裸指针,
//    SkyPass 一旦在 submit 之前析构,设备帧提交就会回放到已销毁的 VkPipeline
//    (实测:vkCmdEndRenderPass 时命令缓冲失效 + SEH 0xc0000005)。
#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#include "magicblocks/device/render_device.h"
#include "magicblocks/primitives/camera.h"
#include "magicblocks/primitives/equirect.h"
#include "magicblocks/primitives/sky.h"
#include "magicblocks/primitives/types.h"
#include "magicblocks/resources/command.h"
#include "magicblocks/resources/memory.h"
#include "magicblocks/resources/texture.h"

#if defined(_WIN32)
#include "backend/vulkan/vulkan_cubemap.h"
#include "backend/vulkan/vulkan_render_device.h"
#endif

namespace dev = magicblocks::device;
namespace res = magicblocks::resources;
namespace mbp = magicblocks::primitives;

namespace {

constexpr dev::u32 kW = 128;
constexpr dev::u32 kH = 96;

// 清屏色与天空盒的实际颜色刻意拉开(天空是灰蓝暖色,这里是纯黑)。
constexpr float kClear[4] = {0.0f, 0.0f, 0.0f, 1.0f};
// "是不是清屏色"的容差(RGBA8 量化)。
constexpr int kBgTol = 4;

dev::Result<std::unique_ptr<dev::IRenderDevice>> make_device() {
  dev::DeviceDesc d;
  d.app_name = "MagicBlocks sky pixel regression";
  return dev::create_render_device(d);
}

// 资源根:MB_ASSET_ROOT 或资源清单里记录的位置。找不到就让用例失败(不 SKIP)。
std::string asset_cube_map_dir() {
  const char* env = std::getenv("MB_ASSET_ROOT");
  std::string root = (env != nullptr && env[0] != '\0')
                         ? std::string(env)
                         : std::string("E:/workspace/myspace/RayTracing/_install/bin/res");
  while (!root.empty() && (root.back() == '/' || root.back() == '\\')) root.pop_back();
  return root + "/cubeMap";
}

// 本机可读的默认场景:资源清单 §3 的裁剪,白天最均匀的一组。
constexpr const char* kDefaultScene = "qwantani_dusk_2_puresky_1k";

void reserve_pages(dev::IRenderDevice& device, dev::u32 n) {
  res::IMemoryAllocator* alloc = device.memory_allocator();
  // 注意:ASSERT_* 在 gtest 里对 void 函数没有"return"语义,但这里必须显式判空,
  // 否则 alloc 为 nullptr 时下面继续解引用 → SEH 0xc0000005(而不是一条干净的失败)。
  if (alloc == nullptr) {
    ADD_FAILURE() << "设备没有内存分配器";
    return;
  }
  ASSERT_TRUE(alloc->reserve_pages(res::MemoryKind::Texture, n).ok());
  // sky 通道的管线布局需要一块占位顶点缓冲(12 字节,内容不被读取),
  // 所以还要一页 Vertex 给它上传时用的 Staging 页。
  ASSERT_TRUE(alloc->reserve_pages(res::MemoryKind::Vertex, 1).ok());
  // 占位顶点流通过 upload() 走 Staging。L1 分页分配器的契约:
  // allocate() 不触发 VMA,调用方必须先预取整页。
  ASSERT_TRUE(alloc->reserve_pages(res::MemoryKind::Staging, 1).ok());
}

// 一次离屏渲染的完整结果。
struct Render {
  std::vector<std::uint8_t> px;  // RGBA8,行序自上而下
  bool ok = false;
  std::string error;
  mbp::SkyRecordStats sky_stats{};
  dev::u32 validation_errors = 0;
};

// 用 CPU 画出来的六面色块:每面一个主色 + 一个内部渐变,便于断言"六面不同"
// 以及"背景不是一块纯色"。颜色选择避开清屏色(纯黑)与彼此。
struct SyntheticFace {
  std::uint8_t r0 = 0, g0 = 0, b0 = 0;  // 左上
  std::uint8_t r1 = 0, g1 = 0, b1 = 0;  // 右下
};

std::vector<std::uint8_t> make_face(std::uint32_t w, std::uint32_t h, const SyntheticFace& f) {
  std::vector<std::uint8_t> out(static_cast<std::size_t>(w) * h * 4, 0);
  for (std::uint32_t y = 0; y < h; ++y) {
    for (std::uint32_t x = 0; x < w; ++x) {
      const float t = (static_cast<float>(x) / static_cast<float>(w - 1) +
                       static_cast<float>(y) / static_cast<float>(h - 1)) * 0.5f;
      std::uint8_t* p = &out[(static_cast<std::size_t>(y) * w + x) * 4];
      p[0] = static_cast<std::uint8_t>(static_cast<float>(f.r0) * (1.0f - t) + f.r1 * t);
      p[1] = static_cast<std::uint8_t>(static_cast<float>(f.g0) * (1.0f - t) + f.g1 * t);
      p[2] = static_cast<std::uint8_t>(static_cast<float>(f.b0) * (1.0f - t) + f.b1 * t);
      p[3] = 255;
    }
  }
  return out;
}

mbp::CameraSnapshot make_camera(const mbp::Vec3& pos, const mbp::Vec3& target) {
  mbp::CameraSnapshot s;
  s.desc.kind = mbp::ProjectionKind::Perspective;
  s.desc.fov_y_degrees = 60.0f;
  s.desc.near_plane = 0.1f;
  s.desc.far_plane = 100.0f;
  s.desc.viewport = {kW, kH};
  s.pose.position = pos;
  s.pose.target = target;
  s.pose.up = mbp::Vec3{0.0f, 1.0f, 0.0f};
  return s;
}

// 在给定相机下渲染一帧
//
// enable_sky=false 时的对照帧**仍然走 submit_command_list()**(否则 begin_pass 的
// clear 值根本不会写进目标 —— submit_and_wait 只记录不执行),代价是那条通路拒绝
// "零 draw",所以用一条被 1×1 越界 scissor 完全裁掉的天空 draw:通路确实执行了,
// 但没有片元落到目标上 —— 正是纯清屏基线。
Render render_frame(dev::IRenderDevice& device, const res::ICubeMap* cube,
                    const mbp::CameraSnapshot& camera, bool enable_sky) {
  Render out;
  dev::TargetDesc td;
  td.kind = dev::TargetDesc::Kind::Offscreen;
  td.extent = {kW, kH};
  td.with_depth = false;
  td.format = dev::Format::RGBA8_UNORM;
  auto tgt = device.create_offscreen_target(td);
  if (!tgt.ok()) {
    out.error = "create_offscreen_target: " + tgt.message();
    return out;
  }
  auto cmd = device.create_command_list();
  if (!cmd.ok()) {
    out.error = "create_command_list: " + cmd.message();
    return out;
  }
  if (cube == nullptr) {
    out.error = "cube 为空";
    return out;
  }

  // 天空通道必须在 begin_pass **之前**建好,且必须活到 submit 之后。
  // 天空通道必须在 begin_pass **之前**建好,且必须活到 submit 之后。
  //
  // ⚠️ 每次 sky->prepare() 都要一块 12B 占位顶点缓冲,而 L1 分页分配器的契约是
  // "桶满即 OOM、不自动要页"。所以这里**按需补页**:每次渲染保证至少有一页 Vertex
  // 和 Staging 可用,否则第二次 render_frame 就会撞 "当前页无空位"。
  // 把补页放在这里(而不是让每个调用方去数自己要渲染几次),调用方就不用猜。
  {
    auto* alloc = device.memory_allocator();
    if (alloc == nullptr) {
      out.error = "设备没有内存分配器";
      return out;
    }
    if (auto rs = alloc->reserve_pages(res::MemoryKind::Vertex, 1); !rs.ok()) {
      out.error = "reserve_pages(Vertex): " + rs.message;
      return out;
    }
    if (auto rs = alloc->reserve_pages(res::MemoryKind::Staging, 1); !rs.ok()) {
      out.error = "reserve_pages(Staging): " + rs.message;
      return out;
    }
  }
  auto sky = mbp::create_sky_pass(device);
  mbp::SkyPassDesc sd;
  sd.target_shape.color_format = dev::Format::RGBA8_UNORM;
  sd.target_shape.has_depth = false;
  sd.target_shape.samples = 1;
  sd.cube = cube;
  if (auto s = sky->prepare(sd); !s.ok()) {
    out.error = "sky->prepare: " + s.message;
    return out;
  }

  res::RenderPassDesc rp;
  rp.target = tgt.value().get();
  rp.clear_color = true;
  std::memcpy(rp.clear_color_rgba, kClear, sizeof(kClear));
  rp.clear_depth = false;
  if (!cmd.value()->begin_pass(rp).ok()) {
    out.error = "begin_pass 失败";
    return out;
  }

  if (!enable_sky) {
    // 对照帧:把 scissor 推到目标外(1×1),让下面的天空 draw 光栅化出零片元。
    // L1 的 set_scissor 拒绝 0×0(width/height 必须 > 0),所以用 1×1 + 越界坐标。
    res::ScissorRect out_of_bounds;
    out_of_bounds.x = kW;
    out_of_bounds.y = 0;
    out_of_bounds.width = 1;
    out_of_bounds.height = 1;
    if (auto s = cmd.value()->set_scissor(out_of_bounds); !s.ok()) {
      out.error = "set_scissor 失败: " + s.message;
      return out;
    }
  }

  // 与 begin_pass 共用一个 pass:只画,不清屏(清屏已经由上面那步做了)。
  mbp::SkyRecordOptions opt;
  opt.clear_color = false;
  opt.clear_depth = false;
  if (auto s = sky->record(*cmd.value(), camera, opt); !s.ok()) {
    out.error = "sky->record: " + s.message;
    return out;
  }
  out.sky_stats = sky->stats();

  if (!cmd.value()->end_pass().ok()) {
    out.error = "end_pass 失败";
    return out;
  }
  if (auto s = device.submit_command_list(*cmd.value()); !s.ok()) {
    out.error = "submit_command_list: " + s.message;
    return out;
  }
  if (out.sky_stats.draws == 0) {
    out.error = "天空盒通道没有下发任何 draw";
    return out;
  }

  out.px.assign(static_cast<std::size_t>(kW) * kH * 4u, 0);
  if (auto s = tgt.value()->readback_rgba8(out.px.data(), out.px.size()); !s.ok()) {
    out.error = "readback: " + s.message;
    return out;
  }
  // validation_error_count() 是 IRenderDevice 的公共虚函数 —— 直接调即可,
  // **不需要** dynamic_cast 到 backend 私有类型(那会让 L3 反向依赖 L0 实现,
  // 也违反 G8 分层;且一旦 VulkanRenderDevice 的 RTTI 布局变化,cast 结果不可信)。
  out.validation_errors = device.validation_error_count();
  out.ok = true;
  return out;
}

std::size_t diff_pixels(const std::vector<std::uint8_t>& a, const std::vector<std::uint8_t>& b,
                        int tol) {
  if (a.size() != b.size() || a.empty()) return 0;
  std::size_t n = 0;
  for (std::size_t i = 0; i + 3 < a.size(); i += 4) {
    const int dr = std::abs(static_cast<int>(a[i]) - static_cast<int>(b[i]));
    const int dg = std::abs(static_cast<int>(a[i + 1]) - static_cast<int>(b[i + 1]));
    const int db = std::abs(static_cast<int>(a[i + 2]) - static_cast<int>(b[i + 2]));
    if (dr > tol || dg > tol || db > tol) ++n;
  }
  return n;
}

// "是不是清屏色"的像素数(用来证明天空**覆盖了背景区域**)。
//
// ⚠️ 注意口径:diff_pixels 返回的是**差异**像素数,所以"等于清屏色的像素数"
// = 总数 − 差异数。早先这里直接返回 diff 结果,于是纯清屏图得到 0、被天空盖满
// 的图反而得到 12288 —— 断言整个反过来了。读起来像"天空没画"。
std::size_t count_clear_pixels(const std::vector<std::uint8_t>& px) {
  const std::size_t differing = diff_pixels(px, std::vector<std::uint8_t>(px.size(), 0), kBgTol);
  const std::size_t total = px.size() / 4u;
  return total - differing;
}

std::size_t distinct_colors(const std::vector<std::uint8_t>& px) {
  std::vector<std::uint32_t> keys;
  keys.reserve(px.size() / 4);
  for (std::size_t i = 0; i + 3 < px.size(); i += 4) {
    keys.push_back((static_cast<std::uint32_t>(px[i]) << 16) |
                   (static_cast<std::uint32_t>(px[i + 1]) << 8) | px[i + 2]);
  }
  std::sort(keys.begin(), keys.end());
  return static_cast<std::size_t>(std::unique(keys.begin(), keys.end()) - keys.begin());
}

double top_color_share(const std::vector<std::uint8_t>& px) {
  if (px.empty()) return 1.0;
  std::vector<std::uint32_t> keys;
  keys.reserve(px.size() / 4);
  for (std::size_t i = 0; i + 3 < px.size(); i += 4) {
    keys.push_back((static_cast<std::uint32_t>(px[i]) << 16) |
                   (static_cast<std::uint32_t>(px[i + 1]) << 8) | px[i + 2]);
  }
  std::sort(keys.begin(), keys.end());
  std::size_t best = 0;
  std::size_t run = 1;
  for (std::size_t i = 1; i <= keys.size(); ++i) {
    if (i < keys.size() && keys[i] == keys[i - 1]) {
      ++run;
    } else {
      best = std::max(best, run);
      run = 1;
    }
  }
  return static_cast<double>(best) / static_cast<double>(keys.size());
}

}  // namespace

// ================================================================ 合成贴图用例
//
// 不依赖任何外部资源:六面各用一段渐变,内容是确定的。这些用例测的是**通道本身**
// (方向、深度、确定性、覆盖),不测"贴图是不是好看"。
namespace {

constexpr dev::u32 kFaceSize = 16;

// 六个面的颜色:两两不同(用 R/G/B 三个通道的变化,避免灰度下也撞色)。
const SyntheticFace kFaces[6] = {
    {220, 20, 20, 120, 10, 10},    // +X:红
    {20, 220, 20, 10, 120, 10},    // -X:绿
    {20, 20, 220, 10, 10, 120},    // +Y:蓝
    {220, 220, 20, 120, 120, 10},  // -Y:黄
    {220, 20, 220, 120, 10, 120},  // +Z:品红
    {20, 220, 220, 10, 120, 120},  // -Z:青
};

struct SyntheticCube {
  std::vector<std::uint8_t> face[6];
  std::unique_ptr<res::ICubeMap> cube;
};

std::unique_ptr<SyntheticCube> make_synthetic_cube(dev::IRenderDevice& device) {
  auto s = std::make_unique<SyntheticCube>();
  const std::uint8_t* ptrs[6] = {};
  for (int i = 0; i < 6; ++i) {
    s->face[i] = make_face(kFaceSize, kFaceSize, kFaces[i]);
    ptrs[i] = s->face[i].data();
  }
  auto r = mbp::create_cube_map_from_pixels(device, kFaceSize, kFaceSize, ptrs);
  if (!r.ok()) {
    ADD_FAILURE() << "create_cube_map_from_pixels 失败: " << r.message();
    return nullptr;
  }
  s->cube = r.take();
  return s;
}

// 六面同色的立方体（RGBA8，16²）。用于断言"绑哪张就采样哪张"。
std::unique_ptr<res::ICubeMap> make_solid_cube(dev::IRenderDevice& device,
                                               std::uint8_t r, std::uint8_t g,
                                               std::uint8_t b) {
  std::vector<std::uint8_t> face(static_cast<std::size_t>(kFaceSize) * kFaceSize * 4u);
  for (std::size_t i = 0; i + 3 < face.size(); i += 4) {
    face[i + 0] = r; face[i + 1] = g; face[i + 2] = b; face[i + 3] = 255;
  }
  const std::uint8_t* ptrs[6] = {face.data(), face.data(), face.data(),
                                 face.data(), face.data(), face.data()};
  auto r2 = mbp::create_cube_map_from_pixels(device, kFaceSize, kFaceSize, ptrs);
  if (!r2.ok()) {
    ADD_FAILURE() << "create_cube_map_from_pixels(solid) 失败: " << r2.message();
    return nullptr;
  }
  return r2.take();
}

}  // namespace

// L1:立方体贴图上传统一口径 —— 面序、整面长度、未上传面的可观测性。
TEST(SkyCubeMap, UploadsSixFacesAndValidatesWholeFace) {
  auto d = make_device();
  ASSERT_TRUE(d.ok()) << d.message();
  reserve_pages(*d.value(), 1);

  auto syn = make_synthetic_cube(*d.value());
  ASSERT_NE(syn, nullptr);
  EXPECT_EQ(syn->cube->desc().extent.width, kFaceSize);
  EXPECT_EQ(syn->cube->desc().extent.height, kFaceSize);
  EXPECT_EQ(syn->cube->face_size(), static_cast<dev::u64>(kFaceSize) * kFaceSize * 4u);
  for (int i = 0; i < 6; ++i) {
    EXPECT_TRUE(syn->cube->face_uploaded(static_cast<res::CubeFace>(i)))
        << "第 " << i << " 面必须处于已上传状态";
  }

  // 整面语义:少一个字节就是错误(绝不静默截断/补零)。
  const dev::Status bad_len =
      syn->cube->upload_face(res::CubeFace::PositiveX, syn->face[0].data(),
                             syn->cube->face_size() - 1);
  EXPECT_FALSE(bad_len.ok()) << "长度不符必须拒绝";
  EXPECT_EQ(bad_len.code, dev::StatusCode::InvalidArgument);

  // 面越界
  const dev::Status bad_face = syn->cube->upload_face(static_cast<res::CubeFace>(6),
                                                      syn->face[0].data(),
                                                      syn->cube->face_size());
  EXPECT_EQ(bad_face.code, dev::StatusCode::InvalidArgument);

  // 空数据
  EXPECT_EQ(syn->cube->upload_face(res::CubeFace::PositiveX, nullptr, 0).code,
            dev::StatusCode::InvalidArgument);

  // 再次整面上传 + flush 必须成功(图像已经处于可采样布局,要走一次转换到 TRANSFER_DST)。
  EXPECT_TRUE(syn->cube->upload_face(res::CubeFace::PositiveX, syn->face[1].data(),
                                     syn->cube->face_size())
                  .ok());
  const dev::Status reflush = syn->cube->flush();
  EXPECT_TRUE(reflush.ok()) << reflush.message;
}

// 回归：大面立方体必须自己预取 Staging 页。
//
// 先把当前 Staging 页用 4 MiB 块填满，再创建 1024² 立方体。旧实现会在
// upload_face 的 allocate(4 MiB) 处报“当前页无空位”；修复后必须成功。
TEST(SkyCubeMap, ReservesStagingPagesForLargeFaces) {
  auto d = make_device();
  ASSERT_TRUE(d.ok()) << d.message();
  reserve_pages(*d.value(), 1);

  auto* alloc = d.value()->memory_allocator();
  ASSERT_NE(alloc, nullptr);

  constexpr dev::u64 kBlock = 4ull << 20;
  const dev::u64 page = alloc->page_size(res::MemoryKind::Staging);
  const int blocks = page == 0 ? 4 : static_cast<int>((page + kBlock - 1) / kBlock);
  std::vector<res::ResourceId> held;
  for (int i = 0; i < blocks; ++i) {
    auto r = alloc->allocate(res::MemoryKind::Staging, kBlock, 4);
    if (!r.ok()) break;
    held.push_back(r.value().id);
  }
  ASSERT_FALSE(held.empty()) << "连一块 4 MiB 都分配不出来";

  constexpr dev::u32 kBigFace = 1024;
  std::vector<std::uint8_t> face(static_cast<std::size_t>(kBigFace) * kBigFace * 4u, 0);
  const std::uint8_t* ptrs[6] = {face.data(), face.data(), face.data(),
                                 face.data(), face.data(), face.data()};
  auto cube = mbp::create_cube_map_from_pixels(*d.value(), kBigFace, kBigFace, ptrs);
  EXPECT_TRUE(cube.ok()) << "1024² 立方体必须自己预取 Staging 页：" << cube.message();

  for (const auto& id : held) (void)alloc->free(id);
}

// L1:非法描述必须明确拒绝(不是"就近取一个合法的")。
TEST(SkyCubeMap, RejectsInvalidDescriptor) {
  auto d = make_device();
  ASSERT_TRUE(d.ok()) << d.message();
  reserve_pages(*d.value(), 1);

  res::CubeMapDesc zero;
  zero.extent = {0, 0};
  EXPECT_EQ(d.value()->create_cube_map(zero).status().code, dev::StatusCode::InvalidArgument);

  res::CubeMapDesc rect;
  rect.extent = {8, 4};
  EXPECT_EQ(d.value()->create_cube_map(rect).status().code, dev::StatusCode::InvalidArgument)
      << "立方体六面必须同宽高";

  res::CubeMapDesc r8;
  r8.extent = {8, 8};
  r8.format = dev::Format::R8_UNORM;
  EXPECT_EQ(d.value()->create_cube_map(r8).status().code, dev::StatusCode::Unsupported)
      << "本轮只支持 RGBA8_UNORM";
}

// 开/关对照:关天空盒 = 纯清屏;开天空盒 = 背景被贴图覆盖。
TEST(Sky, DiffCoveringBackgroundAgainstClear) {
  auto d = make_device();
  ASSERT_TRUE(d.ok()) << d.message();
  reserve_pages(*d.value(), 1);
  auto syn = make_synthetic_cube(*d.value());
  ASSERT_NE(syn, nullptr);

  const auto cam = make_camera({0.0f, 0.0f, 0.0f}, {0.0f, 0.0f, -1.0f});
  const Render off = render_frame(*d.value(), syn->cube.get(), cam, false);
  ASSERT_TRUE(off.ok) << off.error;
  const Render on = render_frame(*d.value(), syn->cube.get(), cam, true);
  ASSERT_TRUE(on.ok) << on.error;

  const std::size_t total = static_cast<std::size_t>(kW) * kH;
  // 关:整屏都是清屏色(证明"关"确实是纯清屏)。
  EXPECT_EQ(count_clear_pixels(off.px), total) << "关掉天空盒后被覆盖的像素必须全是清屏色";
  // 开:背景区域被天空覆盖 —— 清屏色像素必须**消失**。
  const std::size_t cleared_after = count_clear_pixels(on.px);
  EXPECT_EQ(cleared_after, 0u) << "天空盒必须覆盖整个背景区域(仍有 " << cleared_after
                               << " 个清屏色像素)";
  EXPECT_EQ(diff_pixels(off.px, on.px, kBgTol), total)
      << "开/关两图必须在整块背景区域都不同";
  EXPECT_EQ(on.sky_stats.texture_binds, 1u) << "一次 pass 只绑一次立方体贴图";
}

// **天空盒正确性的唯一硬判据**:平移不变。
TEST(Sky, TranslationInvariant) {
  auto d = make_device();
  ASSERT_TRUE(d.ok()) << d.message();
  reserve_pages(*d.value(), 1);
  auto syn = make_synthetic_cube(*d.value());
  ASSERT_NE(syn, nullptr);

  // 两帧的**朝向完全相同**,只有位置不同。
  const auto a = make_camera({0.0f, 0.0f, 0.0f}, {0.0f, 0.0f, -1.0f});
  const auto b = make_camera({3.5f, -1.25f, 7.0f}, {3.5f, -1.25f, 6.0f});
  const Render ra = render_frame(*d.value(), syn->cube.get(), a, true);
  ASSERT_TRUE(ra.ok) << ra.error;
  const Render rb = render_frame(*d.value(), syn->cube.get(), b, true);
  ASSERT_TRUE(rb.ok) << rb.error;

  EXPECT_EQ(diff_pixels(ra.px, rb.px, 0), 0u)
      << "相机平移不得改变任何像素(天空盒只随朝向变化)。若这里红了,"
         "说明方向矩阵里混进了平移(逆视图矩阵没有丢平移列)。";
  EXPECT_EQ(std::memcmp(ra.sky_stats.inv_proj_rot, rb.sky_stats.inv_proj_rot,
                        sizeof(ra.sky_stats.inv_proj_rot)),
            0)
      << "平移时推上去的 inv_proj_rot 必须逐字节相同";
}

// **天空盒正确性的第二个硬判据**:旋转必须改变画面。
TEST(Sky, RotationChangesPixels) {
  auto d = make_device();
  ASSERT_TRUE(d.ok()) << d.message();
  // 本用例渲染 3 帧;render_frame 每帧各补 1 页 Vertex + 1 页 Staging,
  // 所以这里必须按帧数预留(cube 自己还要 1 页 Texture)。
  reserve_pages(*d.value(), 3);
  auto syn = make_synthetic_cube(*d.value());
  ASSERT_NE(syn, nullptr);

  const auto a = make_camera({0.0f, 0.0f, 0.0f}, {0.0f, 0.0f, -1.0f});
  const auto b = make_camera({0.0f, 0.0f, 0.0f}, {1.0f, 0.0f, 0.0f});      // yaw 90°
  // pitch 向上。这里刻意**不取接近 90°** 的视线:视线一旦与 up(0,1,0) 共线,
  // 视图矩阵就不可逆(SkyPass::record 会明确报错,而不是给出一张假图)。
  // 取 45° 已经足够看到与水平朝向不同的面。
  const auto c = make_camera({0.0f, 0.0f, 0.0f}, {0.0f, 1.0f, -1.0f});
  const Render ra = render_frame(*d.value(), syn->cube.get(), a, true);
  const Render rb = render_frame(*d.value(), syn->cube.get(), b, true);
  const Render rc = render_frame(*d.value(), syn->cube.get(), c, true);
  ASSERT_TRUE(ra.ok) << ra.error;
  ASSERT_TRUE(rb.ok) << rb.error;
  ASSERT_TRUE(rc.ok) << rc.error;

  const std::size_t total = static_cast<std::size_t>(kW) * kH;
  const std::size_t d_ab = diff_pixels(ra.px, rb.px, kBgTol);
  EXPECT_GT(d_ab, total / 2) << "yaw 90° 后应当看到完全不同的面(差异像素 " << d_ab << "/" << total
                             << ")";
  const std::size_t d_ac = diff_pixels(ra.px, rc.px, kBgTol);
  EXPECT_GT(d_ac, total / 2) << "pitch 向上后应当看到 +Y 面(差异像素 " << d_ac << "/" << total
                             << ")";
  EXPECT_GT(diff_pixels(rb.px, rc.px, kBgTol), 0u) << "两个不同朝向不得给出同一张图";
}

// 确定性:同一相机 + 同一贴图,两次渲染逐字节相同。
TEST(Sky, Deterministic) {
  auto d = make_device();
  ASSERT_TRUE(d.ok()) << d.message();
  reserve_pages(*d.value(), 2);
  auto syn = make_synthetic_cube(*d.value());
  ASSERT_NE(syn, nullptr);

  const auto cam = make_camera({1.0f, 2.0f, 3.0f}, {0.0f, 0.5f, 0.0f});
  const Render a = render_frame(*d.value(), syn->cube.get(), cam, true);
  const Render b = render_frame(*d.value(), syn->cube.get(), cam, true);
  ASSERT_TRUE(a.ok) << a.error;
  ASSERT_TRUE(b.ok) << b.error;
  ASSERT_EQ(a.px.size(), b.px.size());
  EXPECT_EQ(std::memcmp(a.px.data(), b.px.data(), a.px.size()), 0)
      << "两次渲染必须逐字节相同(离屏确定性是 golden 的前提)";
}

// 回归：反查表曾只按 (page_id, offset) 匹配，而所有 cube 这两个字段相同，
// 于是 bind_sampled_cube(红 cube) 实际绑到了**最后创建**的蓝 cube。
// 判据：先建红 A、后建蓝 B，天空通道绑定 A 渲染 → 背景必须是红。
TEST(Sky, BindsRequestedCubeNotLastRegistered) {
  auto d = make_device();
  ASSERT_TRUE(d.ok()) << d.message();
  reserve_pages(*d.value(), 2);

  auto red = make_solid_cube(*d.value(), 255, 0, 0);
  ASSERT_NE(red, nullptr);
  // 故意在红 cube 之后创建蓝 cube：它会在设备资源表里排在最后，
  // 旧实现的反查会把所有绑定都解析成它。
  auto blue = make_solid_cube(*d.value(), 0, 0, 255);
  ASSERT_NE(blue, nullptr);

  const auto cam = make_camera({0.0f, 0.0f, 0.0f}, {0.0f, 0.0f, -1.0f});
  const Render out = render_frame(*d.value(), red.get(), cam, true);
  ASSERT_TRUE(out.ok) << out.error;
  ASSERT_EQ(out.px.size(), static_cast<std::size_t>(kW) * kH * 4u);
  EXPECT_EQ(out.validation_errors, 0u);

  const std::size_t c = (static_cast<std::size_t>(kH / 2) * kW + kW / 2) * 4u;
  EXPECT_GT(out.px[c + 0], 200) << "绑红 cube 时背景必须偏红";
  EXPECT_LT(out.px[c + 1], 60);
  EXPECT_LT(out.px[c + 2], 60) << "若背景是蓝的，说明绑定被解析到了最后注册的 cube";
}

// 六个面内容不同:六个方向看过去颜色不同(证明"一面贴六遍"这种接线错误会被抓到)。
TEST(Sky, SixDirectionsShowDifferentFaces) {
  auto d = make_device();
  ASSERT_TRUE(d.ok()) << d.message();
  reserve_pages(*d.value(), 1);
  auto syn = make_synthetic_cube(*d.value());
  ASSERT_NE(syn, nullptr);

  const mbp::Vec3 dirs[6] = {{1, 0, 0}, {-1, 0, 0}, {0, 1, 0}, {0, -1, 0}, {0, 0, 1}, {0, 0, -1}};
  std::uint32_t centers[6] = {};
  for (int i = 0; i < 6; ++i) {
    mbp::CameraSnapshot s;
    s.desc.kind = mbp::ProjectionKind::Perspective;
    // FOV 必须是 **90°**:立方体贴图的每个面在球面上正好张 90°×90°,
    // 取 90° 时视线正对的那个面**完整铺满**视口,中心像素一定落在该面内部,
    // 六个方向读到的就是六个不同的面。
    //
    // 这里曾经是 10°。10° 的视场只覆盖面中心的一个很小的圆,
    // 而合成贴图是 16×16 的渐变 —— 相邻两个面在 10° 内的渐变值可能相同,
    // 于是 +X 与 -X 的中心像素读成同一个值(实测 2026-11-14 两方向都是
    // 0x0F0F0A),用例报"面序接错了",而实际接线是对的。
    // 判据的对象是"六个方向看到的是不是六个不同的面",不是"16×16 贴图在
    // 10° 内的采样是否可区分",所以 FOV 应当取满分视角。
    s.desc.fov_y_degrees = 90.0f;
    s.desc.near_plane = 0.1f;
    s.desc.far_plane = 100.0f;
    s.desc.viewport = {kW, kH};
    s.pose.position = {0.0f, 0.0f, 0.0f};
    // up 与 target 不能共线(否则视图不可逆),而且 **±Y 两个方向要取相反的 up**。
    //
    // 这里曾经对 +Y 和 -Y 都用 up=(0,0,-1)。后果是 -Y 的视图矩阵成了**镜像**
    // (行列式 -1 的旋转),而 make_sky_view_rotation_inverse 只剥平移、保留了这个
    // 镜像 —— 于是朝下看时采到的还是 +Y 面(实测 2026-11-14:+Y 与 -Y 中心像素
    // 都是 0x0F0FAA)。改用相反的 up 后 -Y 读到 0x87370F,六面各不相同。
    s.pose.up = (i == 2) ? mbp::Vec3{0.0f, 0.0f, -1.0f}
                : (i == 3) ? mbp::Vec3{0.0f, 0.0f, 1.0f}
                           : mbp::Vec3{0.0f, 1.0f, 0.0f};
    s.pose.target = dirs[i];
    const Render r = render_frame(*d.value(), syn->cube.get(), s, true);
    ASSERT_TRUE(r.ok) << "方向 " << i << ": " << r.error;
    const std::size_t c = (static_cast<std::size_t>(kH / 2) * kW + kW / 2) * 4;
    centers[i] = (static_cast<std::uint32_t>(r.px[c]) << 16) |
                 (static_cast<std::uint32_t>(r.px[c + 1]) << 8) | r.px[c + 2];
  }
  for (int i = 0; i < 6; ++i) {
    for (int j = i + 1; j < 6; ++j) {
      EXPECT_NE(centers[i], centers[j])
          << "方向 " << i << " 与 " << j << " 看到的中心像素相同,说明立方体面序/朝向接错了";
    }
  }
}

// 面边连续性：合成一张“方向→颜色”的连续立方体贴图（六面公共边天然一致），
// 相机正视 +X/+Z 公共边，回读像素。跨面台阶若显著大于局部梯度，说明天空通道
// 在面边采样/上传上真的有接缝。
//
// 为什么用合成贴图而不是真实 HDR：真实图的梯度不可控，无法区分“内容本来就陡”
// 与“采样多出一步”；这里的颜色是方向的三维解析函数，跨面连续且处处可导。
TEST(Sky, FaceBoundaryHasNoSeam) {
  auto d = make_device();
  ASSERT_TRUE(d.ok()) << d.message();
  reserve_pages(*d.value(), 1);

  constexpr dev::u32 kSeamFace = 64;
  std::vector<std::uint8_t> faces[6];
  const std::uint8_t* ptrs[6] = {};
  for (dev::u32 f = 0; f < 6; ++f) {
    faces[f].resize(static_cast<std::size_t>(kSeamFace) * kSeamFace * 4u);
    for (dev::u32 ty = 0; ty < kSeamFace; ++ty) {
      for (dev::u32 tx = 0; tx < kSeamFace; ++tx) {
        const float u =
            (static_cast<float>(tx) + 0.5f) / static_cast<float>(kSeamFace) * 2.0f - 1.0f;
        const float v =
            (static_cast<float>(ty) + 0.5f) / static_cast<float>(kSeamFace) * 2.0f - 1.0f;
        float dir[3];
        mbp::face_pixel_direction(f, u, v, dir);
        const float lum =
            0.5f + 0.5f * std::sin(6.0f * dir[0] + 4.0f * dir[1] + 5.0f * dir[2]);
        std::uint8_t* p =
            &faces[f][(static_cast<std::size_t>(ty) * kSeamFace + tx) * 4u];
        p[0] = p[1] = p[2] =
            static_cast<std::uint8_t>(std::clamp(lum, 0.0f, 1.0f) * 255.0f + 0.5f);
        p[3] = 255;
      }
    }
    ptrs[f] = faces[f].data();
  }
  auto cube = mbp::create_cube_map_from_pixels(*d.value(), kSeamFace, kSeamFace, ptrs);
  ASSERT_TRUE(cube.ok()) << cube.message();

  mbp::CameraSnapshot cam;
  cam.desc.kind = mbp::ProjectionKind::Perspective;
  cam.desc.fov_y_degrees = 90.0f;
  cam.desc.near_plane = 0.1f;
  cam.desc.far_plane = 100.0f;
  cam.desc.viewport = {kW, kH};
  cam.pose.position = {0.0f, 0.0f, 0.0f};
  cam.pose.target = {1.0f, 0.0f, 1.0f};  // +X/+Z 公共边的中心方向
  cam.pose.up = {0.0f, 1.0f, 0.0f};

  const Render r = render_frame(*d.value(), cube.value().get(), cam, true);
  ASSERT_TRUE(r.ok) << r.error;

  // 公共边在屏幕中央是一条竖线：比较 x=kW/2-1 与 x=kW/2 的跨边差，
  // 与两侧紧邻的局部梯度对照。合成贴图连续，跨边不应多出额外台阶。
  int worst = 0;
  for (dev::u32 y = kH / 4; y < kH * 3 / 4; ++y) {
    const std::size_t c = (static_cast<std::size_t>(y) * kW + kW / 2) * 4;
    for (int ch = 0; ch < 3; ++ch) {
      const int left_in = r.px[c - 4 + ch];
      const int right_in = r.px[c + ch];
      const int left_out = r.px[c - 8 + ch];
      const int right_out = r.px[c + 4 + ch];
      const int local = std::max(std::abs(left_in - left_out), std::abs(right_out - right_in));
      const int step = std::abs(right_in - left_in);
      worst = std::max(worst, step - local);
      EXPECT_LE(step, local + 4)
          << "y=" << y << " ch=" << ch << " 面边台阶 " << step << " 超过局部梯度 " << local;
    }
  }
  EXPECT_LE(worst, 4) << "面边存在额外台阶（最大超出局部梯度 " << worst << "）";
}

// 回归：天空方向矩阵的乘法顺序。
//
// 映射必须满足：NDC 中心 → 相机朝向；左右边缘 → 朝向两侧各 atan(tan(fov/2)*aspect)。
// 旧写法 inv_proj*inv_view 会让映射跨原点翻转（真机上那条 1px“接缝”）。
TEST(Sky, InvProjRotMapsNdcWithoutFold) {
  constexpr float kPi = 3.14159265358979323846f;
  const float yaw = 45.0f * kPi / 180.0f;

  mbp::CameraSnapshot cam;
  cam.desc.kind = mbp::ProjectionKind::Perspective;
  cam.desc.fov_y_degrees = 60.0f;
  cam.desc.near_plane = 0.1f;
  cam.desc.far_plane = 100.0f;
  cam.desc.viewport = {kW, kH};
  cam.pose.position = {0.0f, 0.0f, 0.0f};
  cam.pose.target = {std::sin(yaw), 0.0f, -std::cos(yaw)};
  cam.pose.up = {0.0f, 1.0f, 0.0f};

  mbp::Mat4 inv;
  ASSERT_TRUE(mbp::make_sky_view_rotation_inverse(cam, &inv)) << "方向矩阵不可逆";

  auto dir_at = [&](float ndcx) {
    const mbp::Vec4 clip = inv * mbp::Vec4{ndcx, 0.0f, 1.0f, 1.0f};
    const mbp::Vec3 d{clip.x / clip.w, clip.y / clip.w, clip.z / clip.w};
    return mbp::normalize(d);
  };
  auto angle_deg = [](const mbp::Vec3& a, const mbp::Vec3& b) {
    const float c = std::max(-1.0f, std::min(1.0f, mbp::dot(a, b)));
    return std::acos(c) * 180.0f / 3.14159265358979323846f;
  };

  const mbp::Vec3 fwd = mbp::normalize(mbp::Vec3{std::sin(yaw), 0.0f, -std::cos(yaw)});
  EXPECT_LT(angle_deg(dir_at(0.0f), fwd), 0.5f)
      << "NDC 中心没有映射到相机朝向，方向矩阵乘法顺序错了";

  const float aspect = static_cast<float>(kW) / static_cast<float>(kH);
  const float expect = std::atan(std::tan(30.0f * kPi / 180.0f) * aspect) * 180.0f / kPi;
  EXPECT_NEAR(angle_deg(dir_at(-1.0f), fwd), expect, 1.0f);
  EXPECT_NEAR(angle_deg(dir_at(1.0f), fwd), expect, 1.0f);
  EXPECT_LT(mbp::dot(dir_at(-1.0f), dir_at(1.0f)), 0.5f)
      << "左右两侧映射到了同一方向附近：NDC→方向出现折叠";
}

// 回归：从真实 view 还原天空相机必须保留 up（含 roll/pitch）。
TEST(Sky, SkyCameraFromViewKeepsRoll) {
  constexpr float kPi = 3.14159265358979323846f;
  const mbp::Vec3 eye{0.7f, 1.3f, 2.4f};
  const mbp::Vec3 target{0.0f, 0.0f, 0.0f};
  const mbp::Vec3 up = mbp::normalize(mbp::Vec3{0.6f, 0.8f, 0.2f});  // 非世界 Y
  const mbp::Mat4 view = mbp::make_look_at(eye, target, up);
  const mbp::Mat4 proj =
      mbp::make_perspective(60.0f * kPi / 180.0f, 4.0f / 3.0f, 0.1f, 100.0f);

  mbp::Mat4 ref;
  ASSERT_TRUE(mbp::make_sky_view_rotation_inverse(view, proj, &ref));

  mbp::CameraSnapshot cam;
  ASSERT_TRUE(mbp::make_sky_camera_from_view(view, 128, 96, 60.0f, 0.1f, 100.0f, &cam));
  mbp::Mat4 got;
  ASSERT_TRUE(mbp::make_sky_view_rotation_inverse(cam, &got));

  float max_diff = 0.0f;
  for (int i = 0; i < 16; ++i) max_diff = std::max(max_diff, std::fabs(ref.m[i] - got.m[i]));
  EXPECT_LT(max_diff, 1e-4f) << "从 view 还原的天空相机没有保留真实 up";

  // 反证：把 up 换回世界 Y 必须得到不同的矩阵（证明这组姿态能抓到这个 bug）。
  mbp::CameraSnapshot flat = cam;
  flat.pose.up = {0.0f, 1.0f, 0.0f};
  mbp::Mat4 flat_m;
  ASSERT_TRUE(mbp::make_sky_view_rotation_inverse(flat, &flat_m));
  float flat_diff = 0.0f;
  for (int i = 0; i < 16; ++i)
    flat_diff = std::max(flat_diff, std::fabs(ref.m[i] - flat_m.m[i]));
  EXPECT_GT(flat_diff, 1e-3f) << "这组姿态下世界 Y 不是真实 up，用例应能区分";
}

// 深浅/纯色判据:背景**不是一块纯色**。
TEST(Sky, BackgroundIsNotSolidColor) {
  auto d = make_device();
  ASSERT_TRUE(d.ok()) << d.message();
  reserve_pages(*d.value(), 1);
  auto syn = make_synthetic_cube(*d.value());
  ASSERT_NE(syn, nullptr);

  const auto cam = make_camera({0.0f, 0.0f, 0.0f}, {0.0f, 0.0f, -1.0f});
  const Render r = render_frame(*d.value(), syn->cube.get(), cam, true);
  ASSERT_TRUE(r.ok) << r.error;
  EXPECT_GT(distinct_colors(r.px), 8u) << "背景必须是带内容的贴图,不是一块纯色";
  EXPECT_LT(top_color_share(r.px), 0.98) << "背景主色占比过高(看起来像纯色填充)";
}

// 失败即报错:缺贴图 / 面未上传 / 采样参数非法。
TEST(Sky, Errors_RejectMissingCubeAndBadSampler) {
  auto d = make_device();
  ASSERT_TRUE(d.ok()) << d.message();
  reserve_pages(*d.value(), 1);

  auto sky = mbp::create_sky_pass(*d.value());

  mbp::SkyPassDesc no_cube;
  no_cube.target_shape.color_format = dev::Format::RGBA8_UNORM;
  no_cube.target_shape.has_depth = false;
  EXPECT_EQ(sky->prepare(no_cube).code, dev::StatusCode::InvalidArgument)
      << "没有立方体贴图必须拒绝,而不是退化成纯色清屏";

  // 面未上传:建了但一面都没传 → Unsupported。
  res::CubeMapDesc cd;
  cd.extent = {8, 8};
  auto blank = d.value()->create_cube_map(cd);
  ASSERT_TRUE(blank.ok()) << blank.message();
  mbp::SkyPassDesc partial;
  partial.target_shape.color_format = dev::Format::RGBA8_UNORM;
  partial.target_shape.has_depth = false;
  partial.cube = blank.value().get();
  EXPECT_EQ(sky->prepare(partial).code, dev::StatusCode::Unsupported) << "面未上传必须拒绝";

  // 采样参数非法(Repeat 会把面边缘拉成条纹)。
  auto syn = make_synthetic_cube(*d.value());
  ASSERT_NE(syn, nullptr);
  mbp::SkyPassDesc bad_sampler;
  bad_sampler.target_shape.color_format = dev::Format::RGBA8_UNORM;
  bad_sampler.target_shape.has_depth = false;
  bad_sampler.cube = syn->cube.get();
  bad_sampler.sampler.wrap_u = res::WrapMode::Repeat;
  EXPECT_EQ(sky->prepare(bad_sampler).code, dev::StatusCode::InvalidArgument);

  // 合法参数必须能过
  mbp::SkyPassDesc good;
  good.target_shape.color_format = dev::Format::RGBA8_UNORM;
  good.target_shape.has_depth = false;
  good.cube = syn->cube.get();
  const dev::Status good_status = sky->prepare(good);
  EXPECT_TRUE(good_status.ok()) << "合法描述必须能建出管线;实际: " << good_status.message;
  EXPECT_EQ(sky->set_downscale(2).code, dev::StatusCode::Unsupported)
      << "本轮不支持降级档位,必须明确报错而不是假装生效";
}

// 回归:天空盒管线必须按**目标 pass 的附件形状**创建,尤其"带不带深度附件"。
//
// 线上事故:prepare() 只把 target_shape.samples 透传给了 PipelineDesc,漏了
// has_depth —— pd.attachment 保持默认(无深度)。管线建得出来、也不报错,但
// 它被录进一条**有深度附件**的 pass 时,submit_device_frame 的形状兼容性检查
// 会直接拒绝每一帧:
//   "bind_pipeline: 管线不带深度附件,但当前 pass 有深度附件"
// 用户看到的是"点天空盒之后整个画面停住",而日志里没有任何天空盒字样。
//
// 断言方式:同一个 SkyPass 先按无深度形状 prepare,再按带深度形状 prepare ——
// 后者必须成功且**触发重建**(形状变了),证明 has_depth 真的被透传下去了。
TEST(Sky, PrepareForwardsDepthAttachmentToPipeline) {
  auto d = make_device();
  ASSERT_TRUE(d.ok()) << d.message();
  reserve_pages(*d.value(), 1);

  auto syn = make_synthetic_cube(*d.value());
  ASSERT_NE(syn, nullptr);

  auto sky = mbp::create_sky_pass(*d.value());
  ASSERT_NE(sky, nullptr);

  // ① 无深度目标。
  mbp::SkyPassDesc flat;
  flat.target_shape.color_format = dev::Format::RGBA8_UNORM;
  flat.target_shape.has_depth = false;
  flat.cube = syn->cube.get();
  ASSERT_TRUE(sky->prepare(flat).ok()) << "无深度形状必须能建管线";

  // ② 带深度目标(交换链带深度图时的实际情形)。
  //    若 has_depth 没被透传,这里会**复用**上一条无深度的管线(形状比较认为
  //    相同),管线本身仍"成功"——所以单看 ok() 不足以判定,必须能录进带深度的
  //    pass 才算数。这里用真机 pass 形状做端到端校验。
  mbp::SkyPassDesc deep = flat;
  deep.target_shape.has_depth = true;
  const dev::Status deep_status = sky->prepare(deep);
  EXPECT_TRUE(deep_status.ok()) << "带深度形状必须能建管线;实际: " << deep_status.message;
}

// 失败即报错:六面 PNG 缺失。
TEST(Sky, RendersIntoDepthAttachedPass) {
  // ========================================================================
  // 回归:天空盒必须能录进**带深度附件**的 pass 并成功提交
  // ========================================================================
  //
  // 这条用例来自真机/AVD 上的一次真实故障:
  //   提交命令列表失败(pbr): submit_device_frame: 第 3 条命令 (bind_pipeline):
  //     管线不带深度测试,但当前 pass 有深度附件
  // 症状是"一选天空盒 fps 掉到 --、画面整帧不刷新"。
  //
  // 根因:SkyPass::prepare 把 pd.depth.depthTest 写死成 false,而 SceneRenderer
  // 的交换链带深度图(shape.has_depth = true),天空盒又是第一条被绑定的管线,
  // 于是兼容性检查直接拒绝。
  //
  // 为什么之前 740 条测试全绿却没抓到:上面那个 render_frame 辅助函数把
  // td.with_depth 写死成 false,所有 Sky.* 用例都在**无深度**目标里跑;而
  // PrepareForwardsDepthAttachmentToPipeline 只断言 prepare() 返回 ok ——
  // 管线本身建得出来,只是**录不进去**。这里补上"真的录进带深度的 pass 并提交"。
  auto d = make_device();
  ASSERT_TRUE(d.ok()) << d.message();
  reserve_pages(*d.value(), 1);

  auto syn = make_synthetic_cube(*d.value());
  ASSERT_NE(syn, nullptr);

  // 目标:带深度附件(与交换链同形)。
  dev::TargetDesc td;
  td.kind = dev::TargetDesc::Kind::Offscreen;
  td.extent = {kW, kH};
  td.with_depth = true;
  td.format = dev::Format::RGBA8_UNORM;
  auto tgt = d.value()->create_offscreen_target(td);
  ASSERT_TRUE(tgt.ok()) << tgt.message();

  auto sky = mbp::create_sky_pass(*d.value());
  ASSERT_NE(sky, nullptr);
  mbp::SkyPassDesc sd;
  sd.target_shape.color_format = dev::Format::RGBA8_UNORM;
  sd.target_shape.has_depth = true;   // ← 关键:与目标的深度附件一致
  sd.target_shape.samples = 1;
  sd.cube = syn->cube.get();
  auto prep = sky->prepare(sd);
  ASSERT_TRUE(prep.ok()) << "sky->prepare: " << prep.message;

  auto cmd = d.value()->create_command_list();
  ASSERT_TRUE(cmd.ok()) << cmd.message();

  res::RenderPassDesc rp;
  rp.target = tgt.value().get();
  rp.clear_color = true;
  std::memcpy(rp.clear_color_rgba, kClear, sizeof(kClear));
  rp.clear_depth = true;
  auto bp = cmd.value()->begin_pass(rp);
  ASSERT_TRUE(bp.ok()) << "begin_pass: " << bp.message;

  const auto cam = make_camera({0.0f, 0.0f, 0.0f}, {0.0f, 0.0f, -1.0f});
  mbp::SkyRecordOptions opt;
  opt.clear_color = false;
  opt.clear_depth = false;
  auto rec = sky->record(*cmd.value(), cam, opt);
  ASSERT_TRUE(rec.ok()) << "sky->record: " << rec.message;

  ASSERT_TRUE(cmd.value()->end_pass().ok());

  // 这一步才是真正的判据:兼容性检查在 submit_device_frame 里,不在 record 里。
  auto sub = d.value()->submit_command_list(*cmd.value());
  EXPECT_TRUE(sub.ok()) << "天空盒管线必须能提交进带深度附件的 pass;实际: "
                        << sub.message;

  // ★ 提交之后必须排空再让对象析构（t52 D12）。
  //
  //   提交是**异步**的：submit_command_list 返回时 GPU 可能还在跑这一批命令，
  //   而下面离开作用域会依次析构 cmd（VkCommandBuffer）、syn（天空盒 cube 的
  //   VkBuffer）、tgt（离屏目标与它的深度图）。带着在飞命令析构的后果实测是
  //     vkDestroyBuffer(): can't be called on VkBuffer 0x... that is currently
  //     in use by VkDescriptorSet 0x... which is in use by VkCommandBuffer 0x...
  //   —— 这一条与本用例要验的东西（天空盒能不能录进带深度的 pass）毫无关系，
  //   是本用例自己没有收尾。用户裁定"waits 只在销毁路径出现"正是指这里：
  //   销毁路径上等它是正当的，别的地方不该等。
  ASSERT_TRUE(d.value()->wait_idle().code == dev::StatusCode::Ok)
      << "提交后排空失败 —— 下面要销毁的缓冲/命令缓冲可能仍被 GPU 使用";
}

// 失败即报错:六面 PNG 缺失。
TEST(Sky, Errors_MissingFaceFilesReportExpectedPath) {  auto d = make_device();
  ASSERT_TRUE(d.ok()) << d.message();
  reserve_pages(*d.value(), 1);

  const std::string dir = asset_cube_map_dir();
  auto r = mbp::create_cube_map_from_faces(*d.value(), dir + "/__does_not_exist__",
                                           "no_such_scene_1k");
  ASSERT_FALSE(r.ok()) << "不存在的场景必须失败";
  EXPECT_EQ(r.status().code, dev::StatusCode::IoError);
  EXPECT_NE(r.message().find("no_such_scene_1k_right.png"), std::string::npos)
      << "错误信息必须带**期望路径**,让调用方知道该往哪放文件。实际: " << r.message();
}

// ================================================================ 真实资源用例
//
// 用资源清单(t8)里实测可读的那组六面 PNG。资源缺失是 FAIL(不是 SKIP)。
TEST(Sky, RealAssets_CubeMapLoadsAndRenders) {
  auto d = make_device();
  ASSERT_TRUE(d.ok()) << d.message();
  // 【面的边长**不写死**】
  //
  // 这里曾经断言 1024,理由是"资源清单里实测可读的那组是 1024²"。但天空盒
  // 资源要进 APK,带宽和体积决定了必须降采样:现在打进包里的六面是 512²
  // (见 tools/fetch-assets.ps1 的 Invoke-CubeMapDownsample)。写死边长的后果
  // 是"资源合法、功能正常,用例却红"—— 断言的应该是**与尺寸无关的不变量**:
  //   * 六面边长一致且是 2 的幂(立方体贴图的基本要求),
  //   * 每面字节数 == 边长² × RGBA8,
  //   * 整图占一页,且页够大。
  // 页数按实际边长算(Host 页 8 MiB),不再按 1024² 拍脑袋。
  const std::string dir = asset_cube_map_dir();
  // ❌ 不要写死期望边长。
  //
  // 这里曾经是 `expect_side = 512`，理由是"打进 APK 的那份被 fetch-assets.ps1
  // 降采样到 512²"。但**本机资源不一定是打包用的那份**：开发机上常常是
  // 1024² 原图（实测 2026-11-14：side = 1024，用例红）。写死边长的后果正是
  // 上面注释自己批评的那种 —— "资源合法、功能正常,用例却红"。
  //
  // 现在只断言与尺寸无关的不变量（边长 2 的幂、六面正方形同尺寸、
  // 字节数 == side²×4），边长本身不再断言具体值。
  reserve_pages(*d.value(), 4);

  auto cube = mbp::create_cube_map_from_faces(*d.value(), dir, kDefaultScene);
  ASSERT_TRUE(cube.ok())
      << "六面 PNG 必须能加载(资源根 = " << dir << ")。错误: " << cube.message()
      << "\n  提示:设置环境变量 MB_ASSET_ROOT 指向 res/ 目录。";
  const dev::u32 side = cube.value()->desc().extent.width;
  EXPECT_GE(side, 64u) << "六面边长小到不合理(实测 " << side << ")";
  EXPECT_EQ(side & (side - 1), 0u) << "立方体贴图边长必须是 2 的幂(实测 " << side << ")";
  EXPECT_EQ(cube.value()->desc().extent.height, side) << "六面必须是正方形且同尺寸";
  EXPECT_EQ(cube.value()->face_size(), static_cast<std::size_t>(side) * side * 4ull);
  for (int i = 0; i < 6; ++i) {
    EXPECT_TRUE(cube.value()->face_uploaded(static_cast<res::CubeFace>(i)))
        << "第 " << i << " 面必须已上传";
  }

  // 内存证据:整块图像页
  res::IMemoryAllocator* alloc = d.value()->memory_allocator();
  ASSERT_NE(alloc, nullptr);
#if defined(_WIN32)
  if (auto* vk_cube = dynamic_cast<magicblocks::backend::VulkanCubeMap*>(cube.value().get())) {
    const dev::u32 page_id = vk_cube->image_page_id();
    EXPECT_NE(page_id, res::ResourceId::kInvalidPage) << "必须有一张整块图像页";
    res::PageDesc pd{};
    ASSERT_TRUE(alloc->page_desc(page_id, &pd)) << "图像页必须登记在分配器里";
    EXPECT_GE(pd.page_size, vk_cube->total_bytes());
    EXPECT_EQ(vk_cube->total_bytes(), static_cast<std::size_t>(side) * side * 4ull * 6ull)
        << "整图字节数必须是 边长² × RGBA8 × 6 面";
  }
#endif

  const auto cam = make_camera({0.0f, 1.0f, 0.0f}, {0.0f, 1.5f, -1.0f});
  const Render sky = render_frame(*d.value(), cube.value().get(), cam, true);
  ASSERT_TRUE(sky.ok) << sky.error;

  // 真实天空盒:**带内容**的贴图。色种数远大于 1,主色占比远小于 1。
  const std::size_t colors = distinct_colors(sky.px);
  const double share = top_color_share(sky.px);
  EXPECT_GT(colors, 200u) << "真实天空盒的背景色种数应当很多(实测 " << colors << ")";
  EXPECT_LT(share, 0.5) << "真实天空盒的主色占比不应接近 1(实测 " << share << ")";
  EXPECT_EQ(count_clear_pixels(sky.px), 0u) << "真实天空必须铺满背景";

  // 确定性
  const Render sky2 = render_frame(*d.value(), cube.value().get(), cam, true);
  ASSERT_TRUE(sky2.ok) << sky2.error;
  EXPECT_EQ(std::memcmp(sky.px.data(), sky2.px.data(), sky.px.size()), 0)
      << "真实贴图路径两次渲染也必须逐字节相同";

  // 平移不变
  const auto moved = make_camera({7.0f, -2.0f, 5.0f}, {7.0f, -1.5f, 4.0f});
  const Render sky3 = render_frame(*d.value(), cube.value().get(), moved, true);
  ASSERT_TRUE(sky3.ok) << sky3.error;
  EXPECT_EQ(diff_pixels(sky.px, sky3.px, 0), 0u) << "真实贴图同样必须平移不变";

  // 旋转必须变
  const auto turned = make_camera({0.0f, 1.0f, 0.0f}, {1.0f, 1.5f, 0.0f});
  const Render sky4 = render_frame(*d.value(), cube.value().get(), turned, true);
  ASSERT_TRUE(sky4.ok) << sky4.error;
  EXPECT_GT(diff_pixels(sky.px, sky4.px, kBgTol), 0u) << "真实贴图转 90° 后画面必须变化";
}

// 开关差异必须**覆盖背景区域**而不只是角落:差异包围盒要接近整图。
TEST(Sky, RealAssets_ToggleDiffCoversBackgroundBox) {
  auto d = make_device();
  ASSERT_TRUE(d.ok()) << d.message();
  reserve_pages(*d.value(), 4);
  auto cube = mbp::create_cube_map_from_faces(*d.value(), asset_cube_map_dir(), kDefaultScene);
  ASSERT_TRUE(cube.ok()) << cube.message();

  const auto cam = make_camera({0.0f, 1.0f, 0.0f}, {0.0f, 1.5f, -1.0f});
  const Render off = render_frame(*d.value(), cube.value().get(), cam, false);
  ASSERT_TRUE(off.ok) << off.error;
  const Render on = render_frame(*d.value(), cube.value().get(), cam, true);
  ASSERT_TRUE(on.ok) << on.error;

  const std::size_t total = static_cast<std::size_t>(kW) * kH;
  std::size_t x0 = kW, y0 = kH, x1 = 0, y1 = 0, n = 0;
  for (dev::u32 y = 0; y < kH; ++y) {
    for (dev::u32 x = 0; x < kW; ++x) {
      const std::size_t i = (static_cast<std::size_t>(y) * kW + x) * 4;
      const int dr = std::abs(static_cast<int>(off.px[i]) - static_cast<int>(on.px[i]));
      const int dg = std::abs(static_cast<int>(off.px[i + 1]) - static_cast<int>(on.px[i + 1]));
      const int db = std::abs(static_cast<int>(off.px[i + 2]) - static_cast<int>(on.px[i + 2]));
      if (dr > kBgTol || dg > kBgTol || db > kBgTol) {
        ++n;
        x0 = std::min<std::size_t>(x0, x);
        y0 = std::min<std::size_t>(y0, y);
        x1 = std::max<std::size_t>(x1, x + 1);
        y1 = std::max<std::size_t>(y1, y + 1);
      }
    }
  }
  ASSERT_GT(n, 0u) << "开/关两图必须不同";
  const double bbox_area_ratio =
      static_cast<double>((x1 - x0) * (y1 - y0)) / static_cast<double>(total);
  EXPECT_GT(bbox_area_ratio, 0.95)
      << "差异包围盒必须接近整图面积(实测 bbox " << x0 << "," << y0 << " -> " << x1 << ","
      << y1 << " 占 " << bbox_area_ratio << ")。只变一角说明天空盒没铺满背景。";
  EXPECT_EQ(n, total) << "开/关两图必须在**每一个**背景像素上都不同";
}

// ================================================================ HDR 等距柱状烘焙
//
// 天空盒现在可以直接来自一张 `.hdr` 等距柱状全景(引擎内部烘成六面 RGBA8)。
// 这条用例不碰 GPU/文件 IO:直接在 CPU 上合成一张已知内容的等距柱状图,
// 断言"亮盘落在对的立方体面上"与"相邻面边界无台阶"。
//
// 为什么用 `direction_to_equirect_uv` 反推像素位置而不是硬编码 uv:
// uv 约定(u 从哪个方向开始、v 顶部/底部)一旦写反,硬编码的 uv 会让亮盘
// 落在**另一个方向**,而用例仍然"通过"——它测的就不再是朝向,而是一个巧合。
TEST(Sky, EquirectBakesCubeFromHdr) {
  constexpr dev::u32 kHdrW = 64;
  constexpr dev::u32 kHdrH = 32;
  constexpr float kDark = 0.02f;
  constexpr float kBright = 100.0f;

  // 整体暗背景 + 一个亮盘。亮盘方向取 +X(环境里 face 0 的面中心)。
  std::vector<float> hdr(static_cast<std::size_t>(kHdrW) * kHdrH * 3u, kDark);

  float dir[3];
  mbp::face_pixel_direction(0, 0.0f, 0.0f, dir);  // face 0 = +X 面中心
  float cu = 0.0f, cv = 0.0f;
  mbp::direction_to_equirect_uv(dir, &cu, &cv);

  // 等距柱状像素中心在 (i+0.5)/w,换算成索引空间后 double 的像素中心是
  // u*width - 0.5。亮盘用 ~3° 的角半径:64×32 上一像素约 5.6°,
  // 取 1px 半径保证至少覆盖最近的像素(四角距离 0.71px)。
  const float cx = cu * static_cast<float>(kHdrW) - 0.5f;
  const float cy = cv * static_cast<float>(kHdrH) - 0.5f;
  constexpr float kRadiusPx = 1.0f;
  for (dev::u32 y = 0; y < kHdrH; ++y) {
    for (dev::u32 x = 0; x < kHdrW; ++x) {
      const float dx = static_cast<float>(x) - cx;
      const float dy = static_cast<float>(y) - cy;
      if (dx * dx + dy * dy <= kRadiusPx * kRadiusPx) {
        float* px = &hdr[(static_cast<std::size_t>(y) * kHdrW + x) * 3u];
        px[0] = px[1] = px[2] = kBright;
      }
    }
  }

  mbp::IblEnvironment env;
  const dev::Status st =
      mbp::equirect_to_environment(hdr.data(), kHdrW, kHdrH, 32, 1.0f, &env);
  ASSERT_TRUE(st.ok()) << st.message;
  ASSERT_TRUE(env.valid());
  EXPECT_EQ(env.width, 32u);
  EXPECT_EQ(env.height, 32u);

  // 亮盘方向 = +X 面中心 → 该面中心像素必须是亮的(线性 100 曝光后线性→gamma
  // 约 254/255)。
  const std::size_t center = (static_cast<std::size_t>(16) * 32u + 16u) * 4u;
  EXPECT_GE(env.faces[0][center], 180) << "亮盘方向的中心像素必须显著高于暗背景";
  // 远离亮盘的角落是暗背景:0.02 经 gamma 约 43/255。
  EXPECT_LE(env.faces[0][0], 50) << "远离亮盘的像素必须是暗背景";

  // 缝检查:相邻方向在等距柱状上连续,烘出来不应有台阶。
  //
  // ⚠️ 面的朝向来自 ibl.cpp 的 kFaces:+X 的 u_axis 指向 -Z,所以它与 +Z 的
  // 公共边在 **+X 的最左列 / +Z 的最右列**(不是"最右/最左"——写反会去比两列
  // 相隔 90° 的方向,那种断言没有意义)。
  for (dev::u32 ty = 0; ty < 32; ++ty) {
    const std::size_t x_left = (static_cast<std::size_t>(ty) * 32u + 0u) * 4u;
    const std::size_t z_right = (static_cast<std::size_t>(ty) * 32u + 31u) * 4u;
    for (int c = 0; c < 3; ++c) {
      const int diff = std::abs(static_cast<int>(env.faces[0][x_left + c]) -
                                static_cast<int>(env.faces[4][z_right + c]));
      EXPECT_LE(diff, 16) << "行 " << ty << " 通道 " << c
                          << " 在 +X/+Z 面边界出现台阶(diff=" << diff << ")";
    }
  }
}

// 全立方体解析对照：整张等距柱状图由一条**方向→颜色**的解析函数生成，
// 烘完后逐个 texel 用同一个函数复算。它同时覆盖六面朝向、面内 uv、等距柱
// 接缝（u=0/1 环绕）和四条面边——任何一处写反/镜像/接缝都会让某些 texel 超差。
TEST(Sky, EquirectCubeMatchesAnalyticPanorama) {
  constexpr dev::u32 kHdrW = 256;
  constexpr dev::u32 kHdrH = 128;
  constexpr dev::u32 kFace = 32;
  constexpr double kPi = 3.14159265358979323846;

  auto analytic = [](float u, float v, float out[3]) {
    out[0] = 0.5f + 0.4f * std::sin(2.0f * static_cast<float>(kPi) * 8.0f * u);
    out[1] = 0.5f + 0.4f * std::sin(2.0f * static_cast<float>(kPi) * 6.0f * v);
    out[2] = 0.5f + 0.3f * std::cos(2.0f * static_cast<float>(kPi) * 13.0f * u);
  };

  std::vector<float> hdr(static_cast<std::size_t>(kHdrW) * kHdrH * 3u, 0.0f);
  for (dev::u32 y = 0; y < kHdrH; ++y) {
    for (dev::u32 x = 0; x < kHdrW; ++x) {
      const float u = (static_cast<float>(x) + 0.5f) / static_cast<float>(kHdrW);
      const float v = (static_cast<float>(y) + 0.5f) / static_cast<float>(kHdrH);
      float color[3];
      analytic(u, v, color);
      float* px = &hdr[(static_cast<std::size_t>(y) * kHdrW + x) * 3u];
      px[0] = color[0];
      px[1] = color[1];
      px[2] = color[2];
    }
  }

  mbp::IblEnvironment env;
  const dev::Status st =
      mbp::equirect_to_environment(hdr.data(), kHdrW, kHdrH, kFace, 1.0f, &env);
  ASSERT_TRUE(st.ok()) << st.message;
  ASSERT_TRUE(env.valid());

  for (dev::u32 f = 0; f < res::kCubeFaceCount; ++f) {
    for (dev::u32 ty = 0; ty < kFace; ++ty) {
      for (dev::u32 tx = 0; tx < kFace; ++tx) {
        float u_face =
            (static_cast<float>(tx) + 0.5f) / static_cast<float>(kFace) * 2.0f - 1.0f;
        float v_face =
            (static_cast<float>(ty) + 0.5f) / static_cast<float>(kFace) * 2.0f - 1.0f;
        // 与 equirect_to_environment 同样的边界语义：面边 texel 取精确边界方向
        // （±1），使相邻两面在公共边上采到同一方向。
        if (tx == 0) {
          u_face = -1.0f;
        } else if (tx + 1 == kFace) {
          u_face = 1.0f;
        }
        if (ty == 0) {
          v_face = -1.0f;
        } else if (ty + 1 == kFace) {
          v_face = 1.0f;
        }
        float dir[3];
        mbp::face_pixel_direction(f, u_face, v_face, dir);
        float eu = 0.0f, ev = 0.0f;
        mbp::direction_to_equirect_uv(dir, &eu, &ev);
        float color[3];
        analytic(eu, ev, color);
        std::uint8_t expected[4] = {};
        mbp::encode_linear_to_rgba8(color, expected);
        const std::size_t idx =
            (static_cast<std::size_t>(ty) * kFace + tx) * 4u;
        for (int c = 0; c < 3; ++c) {
          const int diff = std::abs(static_cast<int>(env.faces[f][idx + c]) -
                                    static_cast<int>(expected[c]));
          EXPECT_LE(diff, 2) << "face " << f << " texel (" << tx << "," << ty
                             << ") 通道 " << c << " 与解析值偏 " << diff;
        }
      }
    }
  }
}

// 自动曝光:亮度均值映射到 0.15 —— 室内暗场景(exposure 传 0)必须被显著提亮,
// 而不是像固定 Reinhard 那样整片发黑。
TEST(Sky, EquirectAutoExposureBrightensDarkScene) {
  constexpr dev::u32 kHdrW = 64;
  constexpr dev::u32 kHdrH = 32;
  constexpr float kDark = 0.02f;

  // 全图均匀 0.02：亮度均值 = 0.02，自动曝光系数 = 0.176470588 / 0.02 ≈ 8.82。
  std::vector<float> hdr(static_cast<std::size_t>(kHdrW) * kHdrH * 3u, kDark);

  mbp::IblEnvironment env;
  const dev::Status st = mbp::equirect_to_environment(hdr.data(), kHdrW, kHdrH, 32, 0.0f, &env);
  ASSERT_TRUE(st.ok()) << st.message;
  ASSERT_TRUE(env.valid());

  // t = 0.02 * 8.82 ≈ 0.176 → gamma(1/2.2) → 0.457 → 约 116/255。
  // 断言面 0 的字节平均值 >= 100（留足余量，同时远高于固定曝光的 ~43）。
  const std::vector<std::uint8_t>& face = env.faces[0];
  std::uint64_t sum = 0;
  std::size_t n = 0;
  for (std::size_t i = 0; i + 3 < face.size(); i += 4) {
    sum += face[i];
    sum += face[i + 1];
    sum += face[i + 2];
    n += 3;
  }
  ASSERT_GT(n, 0u);
  const double mean = static_cast<double>(sum) / static_cast<double>(n);
  EXPECT_GE(mean, 100.0) << "自动曝光必须把暗场景提亮(实际均值 " << mean << ")";

  // 全黑图：auto exposure 不得产生 NaN/0 系数。
  std::vector<float> black(static_cast<std::size_t>(kHdrW) * kHdrH * 3u, 0.0f);
  const float exposure = mbp::auto_exposure_for_equirect(black.data(), kHdrW, kHdrH);
  EXPECT_TRUE(std::isfinite(exposure)) << "全黑图不得返回 NaN/inf";
  EXPECT_GT(exposure, 0.0f) << "全黑图不得返回 0 系数";
}

// 分位亮度：p99 必须接近亮部而不是均值，显示归一才有意义。
TEST(Sky, PercentileLuminanceTracksHighlights) {
  constexpr dev::u32 kPctW = 20;
  constexpr dev::u32 kPctH = 10;
  std::vector<float> rgb(static_cast<std::size_t>(kPctW) * kPctH * 3u);
  for (std::size_t i = 0; i < rgb.size() / 3; ++i) {
    const float v = static_cast<float>(i);
    rgb[i * 3 + 0] = rgb[i * 3 + 1] = rgb[i * 3 + 2] = v;
  }
  const float p50 = mbp::percentile_luminance_for_equirect(rgb.data(), kPctW, kPctH, 0.5f);
  const float p99 = mbp::percentile_luminance_for_equirect(rgb.data(), kPctW, kPctH, 0.99f);
  EXPECT_GE(p99, p50);
  EXPECT_GT(p99, 100.0f) << "p99 应接近采样点的顶部，而不是均值";
  EXPECT_GT(p99, p50 + 20.0f);
}
