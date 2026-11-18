// MagicBlocks —— MSAA 抗锯齿接线测试
//
// ============================ 为什么需要这个文件 ============================
//
// MSAA 在本引擎里曾经是"上层 API 齐了、底层断了两处"的状态：
//
//   断点 A：`vulkan_draw.cpp` 的 VkPipelineMultisampleStateCreateInfo 把
//           `rasterizationSamples` 硬编码成 VK_SAMPLE_COUNT_1_BIT。
//           于是即使 PipelineDesc.samples=4、render pass 的附件也是 4 采样，
//           管线仍按 1 采样光栅化 → framebuffer 采样数不匹配。
//
//   断点 B：全仓没有 `pResolveAttachments`。多重采样颜色渲染完之后不会被
//           resolve 成单采样图像，读回拿到的是未定义内容。
//
// 再加上更上游还有一道墙：`OffscreenTarget::init()` 曾经直接
// `if (desc_.samples != 1) return Unsupported("L0 只支持 samples=1")`，
// 目标图像永远只建 1 个采样点 —— 后面再怎么改都白改。
//
// 这三处都改完之后，**唯一能证明"真的接上了"的东西就是像素本身**：
// 同样的几何、同样的相机，samples=1 出的是硬阶梯边沿，
// samples=4 的边沿上必须出现大量"中间色"过渡像素。
//
// 所以本文件的核心用例是 `Msaa.EdgesActuallySmooth`：
// 它统计"既不是前景色、也不是背景色"的过渡像素数，断言 4x 显著多于 1x。
// 这条断言对实现细节不敏感（不锁具体颜色、不锁具体数值），
// 只锁"边沿确实被抗锯齿了"这一件事。
#include <gtest/gtest.h>
#include "magicblocks/resources/cpu_vertex_structs.h"
#include "magicblocks/resources/shader_reflection.h"

#include <array>
#include <cmath>
#include <cstdint>
#include <memory>
#include <set>
#include <vector>

#include "magicblocks/device/render_device.h"
#include "magicblocks/resources/buffer.h"
#include "magicblocks/resources/command.h"
#include "magicblocks/resources/pipeline.h"
#include "magicblocks_shaders.h"

namespace dev = magicblocks::device;
namespace res = magicblocks::resources;

namespace {

constexpr dev::u32 kW = 96;
constexpr dev::u32 kH = 96;

// 清屏色与前景色刻意选得"三点都对得很开"，这样"在两者之间"的像素
// 只可能是抗锯齿产生的混合色，不会与量化误差混淆。
// ⚠️ 前景色必须与 shaders/pixel_regression.frag 实际输出**逐通道对齐**：
//    那边写的是 vec4(1.0, 0.0, 0.0, 1.0) —— 纯**红**，不是白。
//    这条曾经写成白色，导致每 2451 个纯红前景像素全被误判成"过渡像素"，
//    1x 与 4x 的统计因此完全失去判别力（1x 反而"过渡"更多）。
constexpr float kClearR = 0.0f;
constexpr float kClearG = 0.0f;
constexpr float kClearB = 0.0f;
constexpr float kFgR = 1.0f;
constexpr float kFgG = 0.0f;
constexpr float kFgB = 0.0f;

dev::Result<std::unique_ptr<dev::IRenderDevice>> make_device() {
  dev::DeviceDesc d;
  d.app_name = "MagicBlocks MSAA";
  return dev::create_render_device(d);
}

// 一个斜放的三角形：三条边**全部**不与像素网格对齐。
// 这是关键 —— 轴对齐的边在 1 采样下也会"看起来是直的"，
// 只有斜边才能让硬阶梯 / 抗锯齿的差别显形。
struct PosVertex {
  float x = 0.0f;
  float y = 0.0f;
};

// PosVertex 的字段台账（t52-D3/D6 的 CPU 那一半）。
// 与 reflection 里 pixelRegressionVS 的顶点流（location 0 = float2 inNdc）对账。
constexpr res::reflect::CpuVertexField kPosVertexFields[] = {
    {"inNdc", 0u, 8u, false},
};

constexpr std::array<PosVertex, 3> kSlantedTriangle = {{
    {-0.82f, -0.74f},
    {0.61f, -0.31f},
    {-0.42f, 0.87f},
}};

res::PipelineDesc msaa_pipeline_desc(dev::u32 samples) {
  res::PipelineDesc d;

  // 顶点布局来自 reflection + kPosVertexFields 对账（t52-D6），不再手抄
  // location/format/offset/stride。
  {
    const auto binding = res::reflect::cpu_vertex_binding<PosVertex>(
        "msaa_test::PosVertex", kPosVertexFields, 0);
    auto lay = res::reflect::single_stream_layout(
        res::reflect::EntryKey{"debug", "pixelRegressionVS", "vertex"}, binding);
    if (!lay.ok()) {
      std::fprintf(stderr, "[msaa] 顶点布局对账失败: %s\n", lay.status().message.c_str());
      std::abort();
    }
    d.vertexLayout = lay.value();
  }

  {
    res::ShaderModule m;
    m.stage = res::ShaderStage::Vertex;
    m.spirv = reinterpret_cast<const std::uint8_t*>(magicblocks::shaders::kPixelRegressionVS);
    m.size_bytes = magicblocks::shaders::kPixelRegressionVSSize;
    m.entry_point = magicblocks::resources::reflect::entry_point_name_for_symbol("kPixelRegressionVS");
    d.stages.push_back(m);
  }
  {
    res::ShaderModule m;
    m.stage = res::ShaderStage::Fragment;
    m.spirv = reinterpret_cast<const std::uint8_t*>(magicblocks::shaders::kPixelRegressionFS);
    m.size_bytes = magicblocks::shaders::kPixelRegressionFSSize;
    m.entry_point = magicblocks::resources::reflect::entry_point_name_for_symbol("kPixelRegressionFS");
    d.stages.push_back(m);
  }

  d.blend.enabled = false;
  d.depth.depthTest = false;
  d.depth.depthWrite = false;
  d.raster.cull = res::CullMode::None;
  d.samples = samples;
  d.primitive = res::PrimitiveType::TriangleList;
  d.push_constant_bytes = 0;
  return d;
}

// 用给定采样数渲染一次，返回整张 RGBA8 像素。
dev::Result<std::vector<std::uint8_t>> render_slanted(dev::IRenderDevice& device,
                                                     dev::u32 samples) {
  {
    res::IMemoryAllocator* alloc = device.memory_allocator();
    for (res::MemoryKind kind :
         {res::MemoryKind::Vertex, res::MemoryKind::Staging,
                               res::MemoryKind::Uniform}) {
      dev::Status s = alloc->reserve_pages(kind, 2);
      if (!s.ok()) return s;
    }
  }

  dev::TargetDesc td;
  td.kind = dev::TargetDesc::Kind::Offscreen;
  td.extent = {kW, kH};
  td.with_depth = false;
  td.format = dev::Format::RGBA8_UNORM;
  td.samples = samples;
  auto tgt_r = device.create_offscreen_target(td);
  if (!tgt_r.ok()) return tgt_r.status();

  dev::IRenderTarget* target = tgt_r.value().get();

  res::BufferDesc vbd;
  vbd.size = kSlantedTriangle.size() * sizeof(PosVertex);
  vbd.usage = res::BufferUsage::Vertex;
  auto vb_r = device.create_buffer(vbd);
  if (!vb_r.ok()) return vb_r.status();
  res::IBuffer* vb = vb_r.value().get();
  if (!vb->upload(kSlantedTriangle.data(), vbd.size).ok()) {
    return dev::Status::InitFailed("MSAA 测试: upload 失败");
  }
  // upload() 只入队；不 flush 就是全零缓冲 = 三角形退化 = 空图（且不报错）。
  vb->flush_pending();

  auto pl_r = device.create_pipeline(msaa_pipeline_desc(samples));
  if (!pl_r.ok()) return pl_r.status();
  res::IPipeline* pipeline = pl_r.value().get();

  auto cmd_r = device.create_command_list();
  if (!cmd_r.ok()) return cmd_r.status();
  res::ICommandList* cmd = cmd_r.value().get();

  res::RenderPassDesc rp;
  rp.target = target;
  rp.clear_color = true;
  rp.clear_color_rgba[0] = kClearR;
  rp.clear_color_rgba[1] = kClearG;
  rp.clear_color_rgba[2] = kClearB;
  rp.clear_color_rgba[3] = 1.0f;
  rp.clear_depth = false;
  if (!cmd->begin_pass(rp).ok()) return dev::Status::InitFailed("MSAA 测试: begin_pass 失败");

  res::Viewport vp;
  vp.width = static_cast<float>(kW);
  vp.height = static_cast<float>(kH);
  vp.min_depth = 0.0f;
  vp.max_depth = 1.0f;
  cmd->set_viewport(vp);

  res::ScissorRect sr;
  sr.width = kW;
  sr.height = kH;
  cmd->set_scissor(sr);

  cmd->bind_pipeline(pipeline, 0x4D534141u + samples);
  cmd->bind_vertex_buffer(vb->id(), 0, 0);

  res::DrawArgs da;
  da.vertex_count = static_cast<dev::u32>(kSlantedTriangle.size());
  da.instance_count = 1;
  if (!cmd->draw(da).ok()) return dev::Status::InitFailed("MSAA 测试: draw 失败");
  if (!cmd->end_pass().ok()) return dev::Status::InitFailed("MSAA 测试: end_pass 失败");

  dev::Status sub = device.submit_command_list(*cmd);
  if (!sub.ok()) return sub;

  std::vector<std::uint8_t> px(static_cast<std::size_t>(kW) * kH * 4u, 0);
  dev::Status rb = target->readback_rgba8(px.data(), px.size());
  if (!rb.ok()) return rb;
  return px;
}

bool is_near(std::uint8_t v, float target) {
  const int t = static_cast<int>(target * 255.0f + 0.5f);
  return std::abs(static_cast<int>(v) - t) <= 4;
}

// "过渡像素" = 既不是纯背景（清屏色）也不是纯前景（纯白）的像素。
// 硬阶梯边沿（1 采样）只有这两种像素；MSAA 在边沿半覆盖的地方会混出中间色。
std::size_t count_transition_pixels(const std::vector<std::uint8_t>& px) {
  std::size_t n = 0;
  for (std::size_t i = 0; i + 3 < px.size(); i += 4) {
    const std::uint8_t r = px[i + 0];
    const std::uint8_t g = px[i + 1];
    const std::uint8_t b = px[i + 2];
    const bool is_bg = is_near(r, kClearR) && is_near(g, kClearG) && is_near(b, kClearB);
    const bool is_fg = is_near(r, kFgR) && is_near(g, kFgG) && is_near(b, kFgB);
    if (!is_bg && !is_fg) ++n;
  }
  return n;
}

// 唯一颜色数：MSAA 生效时中间色变多，这个数会明显上涨。
std::size_t count_unique_colors(const std::vector<std::uint8_t>& px) {
  std::set<std::uint32_t> seen;
  for (std::size_t i = 0; i + 3 < px.size(); i += 4) {
    const std::uint32_t c = (static_cast<std::uint32_t>(px[i + 0]) << 16) |
                            (static_cast<std::uint32_t>(px[i + 1]) << 8) |
                            static_cast<std::uint32_t>(px[i + 2]);
    seen.insert(c);
  }
  return seen.size();
}

bool has_msaa_in_caps(const dev::DeviceCaps& caps, dev::u32 level) {
  for (dev::u32 lvl : caps.supported_msaa_levels) {
    if (lvl == level) return true;
  }
  return false;
}

// 设备是否支持任意一个 >1 的采样数（决定交换链测试该请求几采样）。
bool any_msaa_supported(const dev::DeviceCaps& caps) {
  for (dev::u32 lvl : caps.supported_msaa_levels) {
    if (lvl > 1) return true;
  }
  return false;
}

// caps 里最大的 >1 采样等级（没有则返回 1）。
// 用例"选一个 1x 之外的档位来对照"时用它：设备支持 4x 就 4x，支持 8x 就 8x。
dev::u32 best_msaa_in_caps(const dev::DeviceCaps& caps) {
  dev::u32 best = 1;
  for (dev::u32 lvl : caps.supported_msaa_levels) {
    if (lvl > 1 && lvl > best) best = lvl;
  }
  return best;
}

}  // namespace

// ================================================================ MSAA

TEST(Msaa, SupportedLevelsFromCaps) {
  // 设备能力必须报出 MSAA 等级，且 1（=关闭）永远在列表里。
  // 没有这条，后面的 --msaa 校验与 target 的采样数校验都无从谈起。
  auto dev_r = make_device();
  if (!dev_r.ok()) {
    ADD_FAILURE() << "需要可用的 Vulkan 设备(本项目不提供软件光栅回退): " << dev_r.message();
    return;
  }
  const dev::DeviceCaps& caps = dev_r.value()->caps();
  ASSERT_FALSE(caps.supported_msaa_levels.empty()) << "supported_msaa_levels 不能为空";
  EXPECT_TRUE(has_msaa_in_caps(caps, 1u)) << "列表必须含 1（无 MSAA）";
}

TEST(Msaa, DefaultIsSingleSample) {
  // 缺省必须是 1 采样：这是"不加 --msaa 时 3 张 golden 逐字节不变"的前提。
  res::PipelineDesc d;
  EXPECT_EQ(d.samples, 1u) << "PipelineDesc.samples 缺省必须是 1";
}

TEST(Msaa, RejectsNonPowerOfTwo) {
  // 非 2 的幂必须在 target 创建阶段就被拒，而不是静默降级。
  auto dev_r = make_device();
  if (!dev_r.ok()) {
    ADD_FAILURE() << "需要可用的 Vulkan 设备(本项目不提供软件光栅回退): " << dev_r.message();
    return;
  }
  dev::IRenderDevice* device = dev_r.value().get();

  dev::TargetDesc td;
  td.kind = dev::TargetDesc::Kind::Offscreen;
  td.extent = {32, 32};
  td.with_depth = false;
  td.samples = 3;  // 非 2 的幂
  auto tgt_r = device->create_offscreen_target(td);
  EXPECT_FALSE(tgt_r.ok()) << "samples=3 应当被拒";
}

TEST(Msaa, RejectsUnsupportedLevel) {
  // caps 里没有的等级必须明确报错，不静默降级成 1。
  auto dev_r = make_device();
  if (!dev_r.ok()) {
    ADD_FAILURE() << "需要可用的 Vulkan 设备(本项目不提供软件光栅回退): " << dev_r.message();
    return;
  }
  dev::IRenderDevice* device = dev_r.value().get();
  const dev::DeviceCaps& caps = device->caps();

  // ⚠️ 2026-11-11：这条用例原先写 `GTEST_SKIP() << "该设备恰好支持 64 采样"`。
  // 那是**倒数第二层**的懒办法：全仓纪律是「缺能力是 FAIL 不是 SKIP」
  // （MagicBlocks/docs/ARCHITECTURE.md），而且靠"挑一个设备不支持的数"来构造
  // 反例，换一台驱动更宽的机器就失去判别力。
  //
  // 现在改成**与设备能力无关**的两段断言：
  //   1) 遍历 caps 里的**每一个**等级：合法的必须被接受（建目标成功）；
  //   2) 遍历一组**结构性非法**的采样数（非 2 的幂 / 超范围 / 非 Vulkan 采样数），
  //      它们在任何设备上都必须被拒 —— 这才是"拒绝逻辑存在"的永久判据。
  // 若设备支持的等级集合是 {1,2,4,8,16}（全支持），第 1 段也照样成立，
  // 不会再有任何"跳过"。

  ASSERT_FALSE(caps.supported_msaa_levels.empty()) << "supported_msaa_levels 不能为空";
  ASSERT_TRUE(has_msaa_in_caps(caps, 1u)) << "supported_msaa_levels 必须含 1";

  // ---- 段 1：caps 里每个等级都必须真的能建出目标 ----
  for (dev::u32 lvl : caps.supported_msaa_levels) {
    dev::TargetDesc td;
    td.kind = dev::TargetDesc::Kind::Offscreen;
    td.extent = {16, 16};
    td.with_depth = false;
    td.samples = lvl;
    auto tgt = device->create_offscreen_target(td);
    EXPECT_TRUE(tgt.ok()) << "caps 报支持 " << lvl << "x，但建离屏目标失败: " << tgt.message()
                          << "\n  caps 与真实能力不一致 = 用户在 UI 上选了它却拿不到 MSAA。";
  }

  // ---- 段 2：结构性非法的采样数必须被拒（任何设备、永远可判）----
  // 3/5/6/7/9/12 不是 2 的幂；0 按 1 处理（合法）；32/64/100 超出 Vulkan 采样数集合。
  const dev::u32 kStructurallyInvalid[] = {3u, 5u, 6u, 7u, 9u, 12u, 32u, 64u, 100u};
  for (dev::u32 bad : kStructurallyInvalid) {
    if (has_msaa_in_caps(caps, bad)) {
      // caps 里居然出现了非法等级 —— 这本身就是要抓的静默降级。
      ADD_FAILURE() << "caps.supported_msaa_levels 里出现了非法采样数 " << bad
                    << "（不是合法的 Vulkan 采样数，to_vk_samples 会把它悄悄变成 1x）";
      continue;
    }
    dev::TargetDesc td;
    td.kind = dev::TargetDesc::Kind::Offscreen;
    td.extent = {32, 32};
    td.with_depth = false;
    td.samples = bad;
    auto tgt_r = device->create_offscreen_target(td);
    EXPECT_FALSE(tgt_r.ok()) << "samples=" << bad
                             << " 不是合法的 Vulkan 采样数，caps 也没报它，却建目标成功了 —— "
                                "拒绝逻辑失效（用户会拿到一张 1x 图却以为开了 " << bad << "x）";
  }
}

TEST(Msaa, EdgesActuallySmooth) {
  // ★ 核心用例：唯一能证明 MSAA 真的接上了的测试。
  //
  // 同一个斜三角形，分别用 samples=1 与 samples=4 各渲染一次，
  // 统计"过渡像素"（既非纯背景也非纯前景）：
  //   - 1 采样：每个像素要么整块盖住（纯白）要么没盖住（纯黑），过渡像素≈0
  //   - 4 采样：边沿像素按 4 个采样点的覆盖率混色，过渡像素显著更多
  // 断点 A（光栅化采样数）或断点 B（resolve 附件）任何一处没接上，这条都会失败。
  auto dev_r = make_device();
  if (!dev_r.ok()) {
    ADD_FAILURE() << "需要可用的 Vulkan 设备(本项目不提供软件光栅回退): " << dev_r.message();
    return;
  }
  dev::IRenderDevice* device = dev_r.value().get();

  // 2026-11-11：原来是 `GTEST_SKIP() << "该设备不支持 4x"`。
  // 全仓纪律是「缺能力是 FAIL 不是 SKIP」，而且"设备没有我需要的采样数"
  // 恰恰是要在 CI 上立刻响的部署问题 —— 跳过等于永远不知道。
  const dev::u32 msaa = any_msaa_supported(device->caps())
                            ? (has_msaa_in_caps(device->caps(), 4u) ? 4u
                                                                    : best_msaa_in_caps(device->caps()))
                            : 1u;
  ASSERT_GT(msaa, 1u)
      << "设备 caps.supported_msaa_levels 里没有任何 >1 的等级 —— MSAA 无从判别。"
         "按纪律这是 FAIL（不是 SKIP）：请检查设备能力探测 / 显卡驱动部署。";

  auto px1 = render_slanted(*device, 1);
  ASSERT_TRUE(px1.ok()) << "samples=1 渲染失败: " << px1.message();

  auto px4 = render_slanted(*device, msaa);
  ASSERT_TRUE(px4.ok()) << "samples=" << msaa << " 渲染失败: " << px4.message();
  ASSERT_EQ(px4.value().size(), px1.value().size());

  const std::size_t t1 = count_transition_pixels(px1.value());
  const std::size_t t4 = count_transition_pixels(px4.value());
  const std::size_t u1 = count_unique_colors(px1.value());
  const std::size_t u4 = count_unique_colors(px4.value());

  // 判据刻意**只用相对关系**，不设绝对下界。
  //
  // 为什么不写 `EXPECT_LT(t1, 8)`：某些驱动可能对 1 采样路径
  // 也开着隐式 AA/走样抑制，那会让 t1 不是 0 而是几十。一旦把 t1 钉在绝对数字上，
  // 这条测试就变成了"驱动实现指纹"，换驱动就红，而我们真正关心的从来不是
  // "1x 恰好有多少过渡像素"，而是"4x 比 1x 明显更平滑"这个**关系**。
  //
  // 同理下面也不断言具体颜色值 —— MSAA 的采样点位置由驱动决定，不可移植。

  // ★ 核心断言：4x 的过渡像素必须是 1x 的 4 倍以上。
  // 断点没接上时（rasterizationSamples 仍硬编码 1、或缺 pResolveAttachments、
  // 或目标仍是单采样），t4 会与 t1 基本持平，这条立刻失败。
  // 4 倍这个阈值取得比理论值保守：真实 MSAA 在斜边上通常是 3~10 倍。
  EXPECT_GT(t4, t1 * 4)
      << "MSAA 没有生效：samples=1 过渡像素 " << t1 << "，samples=4 过渡像素 " << t4
      << "（要求 4x > 4×1x）。若两者接近，说明 rasterizationSamples 仍是硬编码 1"
         "（断点 A），或 resolve 附件没接上（断点 B），或目标图像仍是单采样。";

  // 第二重独立证据：唯一颜色数。1 采样只有清晰前景/背景两色，
  // 4 采样会沿边沿摊出一整片中间灰。这条与"过渡像素数"口径不同，
  // 两个都过才说明是真的抗锯齿，而不是某处数值抖动。
  EXPECT_GT(u4, u1) << "samples=4 的唯一颜色数（" << u4 << "）应当多于 1 采样（" << u1 << "）";
}

// ================================================== 交换链路径（真机生效的那条）
//
// 上面所有的 Msaa.* 用例都只走**离屏**路径。离屏全绿并不代表用户能看到抗锯齿：
// 真机上画面走的是交换链（VkSwapchainKHR + acquire/present），那是一套独立的
// 图像、独立的 render pass 生命周期（必须交回 PRESENT_SRC_KHR）。
//
// 这里补上交换链路径的三件事实：
//   1) current_target() 返回的是刚 acquire 到的那张，不是硬编码的第 0 张；
//   2) MS 图是**每张交换链图一张**，不是所有视图共用一张；
//   3) 每张 MS 图都占一个分页分配器页，且页号互不相同（G4：零裸分配）。
//
// 为了让 backend 之外的代码不出现 Vk 类型名（G3 门），全部通过
// vulkan_swapchain.h 里的 std::size_t / std::uint64_t / bool 探针断言。

#if defined(_WIN32)

#include <windows.h>

#include "backend/vulkan/vulkan_render_device.h"
#include "backend/vulkan/vulkan_swapchain.h"
#include "backend/vulkan/vulkan_allocator.h"  // t52 D1：total_page_bytes() 的字节口径

namespace backend = magicblocks::backend;

namespace {

struct MsaaTestWindow {
  HWND hwnd = nullptr;
  HINSTANCE inst = nullptr;
  ~MsaaTestWindow() {
    if (hwnd) DestroyWindow(hwnd);
  }
};

MsaaTestWindow make_msaa_test_window() {
  MsaaTestWindow w;
  w.inst = GetModuleHandleW(nullptr);
  WNDCLASSEXW wc{};
  wc.cbSize = sizeof(wc);
  wc.style = CS_OWNDC;
  wc.lpfnWndProc = DefWindowProcW;
  wc.hInstance = w.inst;
  wc.lpszClassName = L"MagicBlocksMsaaSwapchainTest";
  RegisterClassExW(&wc);
  w.hwnd = CreateWindowExW(0, wc.lpszClassName, L"mb-msaa", WS_OVERLAPPEDWINDOW, 0, 0, 320, 240,
                           nullptr, nullptr, w.inst, nullptr);
  return w;
}

dev::NativeSurface msaa_test_surface(const MsaaTestWindow& w) {
  dev::NativeSurface s;
  s.kind = dev::NativeSurface::Kind::Win32;
  s.a = static_cast<void*>(w.hwnd);
  s.b = reinterpret_cast<std::uintptr_t>(w.inst);
  return s;
}

}  // namespace

// ---------------------------------------------------------------- 用例
//
// 用**交换链图数量**推 MS 图数量。断言口径是"相等"，不是"大于 0"：
// 共用一张 MS 图时 msaa_image_count() == 1，而 swapchain_image_count() >= 2，
// 数量断言立刻变红。这就是这条用例的判别力所在。
TEST(MsaaSwapchain, PerImageMsaaBuffers) {
  auto dev_r = make_device();
  if (!dev_r.ok()) {
    ADD_FAILURE() << "需要可用的 Vulkan 设备(本项目不提供软件光栅回退): " << dev_r.message();
    return;
  }
  dev::IRenderDevice* device = dev_r.value().get();
  // 2026-11-11：这里原来是 `GTEST_SKIP() << "该驱动不支持 4x"`。
  // 全仓纪律是「缺能力是 FAIL 不是 SKIP」—— 而且"设备不支持 4x"在软件光栅上
  // 是部署出了问题，必须在 CI 上响，不能静默跳过。
  const dev::u32 msaa = best_msaa_in_caps(device->caps());
  ASSERT_GT(msaa, 1u)
      << "设备不支持任何 >1 的采样数，交换链 per-image MSAA 无从验证。"
         "按纪律这是 FAIL（不是 SKIP）。";

  auto w = make_msaa_test_window();
  ASSERT_TRUE(w.hwnd != nullptr) << "创建隐藏 HWND 失败";
  const dev::NativeSurface s = msaa_test_surface(w);

  auto* vkdev = dynamic_cast<backend::VulkanRenderDevice*>(device);
  if (vkdev == nullptr) {
    ADD_FAILURE() << "需要 VulkanRenderDevice 才能创建带 MSAA 的交换链";
    return;
  }

  auto sc = vkdev->create_swapchain_with_msaa(s, dev::Extent2D{320, 240}, msaa);
  ASSERT_TRUE(sc.ok()) << "创建带 " << msaa << "x 的交换链失败: " << sc.message();
  auto* chain = dynamic_cast<backend::VulkanSwapchain*>(sc.value().get());
  ASSERT_TRUE(chain != nullptr);

  // 设备侧若退回 1x，就没 MS 图可查 —— 但这**不是**"环境不支持"，而是
  // 「请求了 MSAA 却静默退回」，正是用户报的"开了没效果"。所以是 FAIL 不是 SKIP。
  ASSERT_EQ(chain->msaa_samples(), msaa)
      << "请求 " << msaa << "x，交换链实际生效 " << chain->msaa_samples()
      << "x —— MSAA 被静默退回，用户看到的就是「开了 MSAA 没效果」。";

  const std::size_t img_n = chain->swapchain_image_count();
  ASSERT_GE(img_n, 2u) << "交换链至少要 2 张图，否则'每张一张 MS 图'无从区分";

  // ★ 核心断言 1：MS 图数量 == 交换链图数量。
  // 共用一张时这里是 1 != img_n，立刻红。
  EXPECT_EQ(chain->msaa_image_count(), img_n)
      << "MS 图数量（" << chain->msaa_image_count() << "）必须等于交换链图数量（" << img_n
      << "）。不等说明所有视图共用了同一张 MS 缓冲 —— in-flight 帧之间会互相踩，"
         "真机上表现为'一个不生效、多个出鬼影'。";

  // ★ 核心断言 2：句柄互不相同（不能有"分配了 N 个槽位但都指向同一张图"）。
  EXPECT_TRUE(chain->msaa_images_are_distinct())
      << "MS 图句柄出现重复或为 null：每张交换链图必须持有自己的 VkImage";

  // ★ 核心断言 3：每个 MS 图都有独立的分页分配器页，且无重复、无 0xFFFFFFFF。
  // 页号重复意味着两块显存被同一个 id 管着，release 一次就双释放。
  EXPECT_TRUE(chain->msaa_pages_are_distinct())
      << "MS 图的分页页号出现重复或未分配（G4：每张图都要走分页分配器）";
}

// 重建交换链后 MS 图必须按新图数重新分配，且**旧的全部释放**。
//
// 判别力：destroy_msaa_images() 若只释放了第 0 页（比如漏写循环、或沿用旧的
// 单张 msaa_page_），那么两次重建后分页分配器的 vma_free_count 跟不上
// vma_alloc_count —— 本断言立刻红。这是"每张一张、每张都 release"的显式回归。
TEST(MsaaSwapchain, MsaaPagesReleasedOnRebuild) {
  auto dev_r = make_device();
  if (!dev_r.ok()) {
    ADD_FAILURE() << "需要可用的 Vulkan 设备(本项目不提供软件光栅回退): " << dev_r.message();
    return;
  }
  dev::IRenderDevice* device = dev_r.value().get();
  // 2026-11-11：原来是 `GTEST_SKIP() << "该驱动不支持 4x"`。缺能力是 FAIL 不是 SKIP。
  const dev::u32 msaa = best_msaa_in_caps(device->caps());
  ASSERT_GT(msaa, 1u) << "设备不支持任何 >1 的采样数，MS 图分页计数无从验证。按纪律这是 FAIL。";

  auto w = make_msaa_test_window();
  ASSERT_TRUE(w.hwnd != nullptr) << "创建隐藏 HWND 失败";
  const dev::NativeSurface s = msaa_test_surface(w);

  auto* vkdev = dynamic_cast<backend::VulkanRenderDevice*>(device);
  if (vkdev == nullptr) {
    ADD_FAILURE() << "需要 VulkanRenderDevice";
    return;
  }

  auto sc = vkdev->create_swapchain_with_msaa(s, dev::Extent2D{320, 240}, msaa);
  ASSERT_TRUE(sc.ok()) << "创建带 " << msaa << "x 的交换链失败: " << sc.message();
  auto* chain = dynamic_cast<backend::VulkanSwapchain*>(sc.value().get());
  ASSERT_TRUE(chain != nullptr);
  ASSERT_EQ(chain->msaa_samples(), msaa)
      << "请求 " << msaa << "x 但交换链退回 " << chain->msaa_samples()
      << "x —— 静默退回就是用户看到的「开了没效果」。按纪律这是 FAIL。";
  const auto* alloc0 = vkdev->allocator_impl();
  ASSERT_TRUE(alloc0 != nullptr);

  const std::uint64_t img_n = chain->swapchain_image_count();

  // 重建两次；每次重建都会 destroy 旧的 N 张 MS 图、再新建 N 张。
  // 泄漏的话(只 release 一张)，每次重建都会在分配器里留下一个**活**页，
  // 活页数会随重建次数单调增长。
  const res::AllocatorStats s_before = alloc0->stats();
  for (int k = 0; k < 2; ++k) {
    const dev::Status rs = chain->rebuild(dev::Extent2D{static_cast<dev::u32>(320 + k * 16), 240});
    ASSERT_TRUE(rs.ok()) << "第 " << k << " 次 rebuild 失败: " << rs.message;
    const res::AllocatorStats d = alloc0->stats();
    // 每次重建后 MS 图仍是 img_n 张，所以活页数必须回到 s_before 那条基线，
    // 不能随 k 累积。
    EXPECT_EQ(d.page_count, s_before.page_count)
        << "第 " << k << " 次 rebuild 后活页数从 " << s_before.page_count << " 变成 "
        << d.page_count << " —— 上一轮 MS 图的页没还干净（只 release 了部分或漏 release）。"
           "每张 MS 图都必须 vkDestroyImage + release_image_page 成对调用。";
  }

  // 重建后 msaa_samples_ 会被 destroy_msaa_images() 重置为 1，再按 requested_msaa_ 重建，
  // 所以这里应仍等于请求的 msaa、图数仍是 N、且依然互异。
  // 2026-11-17(t52 D10)：原为硬编码 `4u`，与上面 :562/:579 用变量 msaa 的口径不一致，
  // 设备最佳档位不是 4x 时会假红。改用变量。
  EXPECT_EQ(chain->msaa_samples(), msaa) << "rebuild 后 MSAA 被降级了";
  EXPECT_EQ(chain->swapchain_image_count(), img_n) << "rebuild 后交换链图数变了";
  EXPECT_EQ(chain->msaa_image_count(), img_n)
      << "rebuild 后 MS 图数量未按新图数重新分配";
  EXPECT_TRUE(chain->msaa_images_are_distinct()) << "rebuild 后 MS 图句柄出现重复";
  EXPECT_TRUE(chain->msaa_pages_are_distinct()) << "rebuild 后 MS 图页号出现重复";

  // ★ 决定性断言：活页数与 MS 图数量严格一致。
  // 注意**不能**用 vma_alloc_count == vma_free_count 判泄漏 —— 这台机器上
  // MSAA 交换链建好之后两者是 2 vs 0，本来就不配平；交换链每张图还有自己
  // 未释放的页，那是生命周期的正常状态，不是本测试要抓的 bug。
  // 判据改成 page_count：destroy 漏 release 时页不会退回，活页数只增不减。
  const res::AllocatorStats stats = alloc0->stats();
  EXPECT_EQ(stats.page_count, img_n)
      << "活页数（" << stats.page_count << "）与交换链 MS 图数量（" << img_n
      << "）不一致 —— 泄漏的页还在分配器里挂着。";
}

// ============================================================================
// t52 D1 —— 交换链**整对象**重建时显存必须回到基线
// ============================================================================
//
// 上面的 MsaaPagesReleasedOnRebuild 走的是 chain->rebuild()（同一个对象里换图），
// 覆盖的是 destroy_swapchain()/create_swapchain_objects() 那一对。真机上触发的
// 是**另一条**路径：surfaceChanged / applyMsaa / applyRenderScale 都会走
//   detachSurface() → nativeSurfaceCreated → SceneRenderer::attach_surface()
// 于是旧 VulkanSwapchain **整个析构**、新对象重新建。用户报的 4.7 GB 显存增长
// 就发生在反复转屏/切前后台时 —— 那正是这条路径被反复走。
//
// 判据用分页分配器的**活页数与字节数**（不是累计 alloc/free）：
//   · page_count    —— 活页数，泄漏时随循环次数单调增长；
//   · bytes_in_use  —— 活字节总和，抓"页还在但子块已释放"之外的另一类漏（例如
//                      只 vkDestroyImage 没 release_image_page，或反之）。
// 两者都必须回到第 0 轮之后的基线。
//
// 判别力：把 ~VulkanSwapchain 里的 destroy_depth_images() 或
// destroy_msaa_images() 任一行删掉，本用例立刻红。
TEST(MsaaSwapchain, WholeObjectRecreateReleasesVram) {
  auto dev_r = make_device();
  if (!dev_r.ok()) {
    ADD_FAILURE() << "需要可用的 Vulkan 设备(本项目不提供软件光栅回退): " << dev_r.message();
    return;
  }
  dev::IRenderDevice* device = dev_r.value().get();
  const dev::u32 msaa = best_msaa_in_caps(device->caps());
  ASSERT_GT(msaa, 1u) << "设备不支持任何 >1 的采样数，本用例无从验证。按纪律这是 FAIL。";

  auto* vkdev = dynamic_cast<backend::VulkanRenderDevice*>(device);
  if (vkdev == nullptr) {
    ADD_FAILURE() << "需要 VulkanRenderDevice 才能创建交换链";
    return;
  }
  const auto* alloc = vkdev->allocator_impl();
  ASSERT_TRUE(alloc != nullptr);

  auto w = make_msaa_test_window();
  ASSERT_TRUE(w.hwnd != nullptr) << "创建隐藏 HWND 失败";
  const dev::NativeSurface s = msaa_test_surface(w);

  // 第一轮：确认"建链 → 析构"这一对本身是配平的。
  std::uint64_t img_n = 0;
  {
    auto sc = vkdev->create_swapchain_with_msaa(s, dev::Extent2D{320, 240}, msaa);
    ASSERT_TRUE(sc.ok()) << "创建带 " << msaa << "x 的交换链失败: " << sc.message();
    auto* chain = dynamic_cast<backend::VulkanSwapchain*>(sc.value().get());
    ASSERT_TRUE(chain != nullptr);
    ASSERT_EQ(chain->msaa_samples(), msaa) << "请求 " << msaa << "x 却退回了 "
                                           << chain->msaa_samples() << "x";
    img_n = chain->swapchain_image_count();
    ASSERT_GE(img_n, 2u);
    const res::AllocatorStats st = alloc->stats();
    EXPECT_GT(st.page_count, 0u) << "建链后一个页都没分配 —— 前提不成立";
  }
  // 上面那个作用域结束时交换链已析构 —— 析构必须把它占的页全部还回去。
  //
  // 判据只用 page_count，不用 bytes_in_use：交换链的图走的是
  // allocate_image_page 那条独立通道，页记进 page_count 与 resident_page_bytes，
  // **不**进 bytes_in_use（后者是五个 MemoryKind 桶里子块的字节总和，只覆盖
  // buffer 类分配）。拿 bytes_in_use 判交换链泄漏会永远读到 0，那是空断言。
  {
    const res::AllocatorStats st = alloc->stats();
    EXPECT_EQ(st.page_count, 0u)
        << "交换链析构后仍挂着 " << st.page_count << " 个活页 —— "
           "~VulkanSwapchain 必须成对 vkDestroyImage + release_image_page";
  }

  // 反复整对象重建（真机 surfaceChanged/applyMsaa 的等价动作）。
  //
  // 每一轮都在**上一次的对象已经析构之后**再建，所以每轮结束时活页数必须
  // 回到 0。若某处漏 release，轮数越多挂得越多，下面的断言会给出确切差值。
  constexpr int kRounds = 4;
  for (int k = 0; k < kRounds; ++k) {
    auto sc = vkdev->create_swapchain_with_msaa(s, dev::Extent2D{320, 240}, msaa);
    ASSERT_TRUE(sc.ok()) << "第 " << k << " 轮建链失败: " << sc.message();
    auto* chain = dynamic_cast<backend::VulkanSwapchain*>(sc.value().get());
    ASSERT_TRUE(chain != nullptr);
    // 建好之后必须真的分配了页（否则"回到 0"是空断言）。
    const res::AllocatorStats during = alloc->stats();
    EXPECT_GT(during.page_count, 0u)
        << "第 " << k << " 轮建链后一个页都没分配 —— 前提不成立，本用例没有判别力";
  }
  const res::AllocatorStats after = alloc->stats();
  EXPECT_EQ(after.page_count, 0u)
      << "反复整对象重建 " << kRounds << " 轮后仍挂着 " << after.page_count
      << " 个活页 —— 每次 attach_surface 都会丢一块显存（用户报的 4.7 GB 就是这个）";
  // 累计口径：每个活页最终都要配一次退回。这里只断言"配平"，不断言具体次数
  // （页的切分策略属于分配器内部，不该被测试写死）。
  EXPECT_EQ(after.vma_alloc_count, after.vma_free_count)
      << "VMA 大页申请 " << after.vma_alloc_count << " 次、退回 " << after.vma_free_count
      << " 次 —— 不配平说明有页永久留在 VMA 里";
}

// ============================================================================
// t52 P0'/D1 —— 任何时刻只允许有**一条**交换链活着
// ============================================================================
//
// 【为什么上面的 WholeObjectRecreateReleasesVram 抓不到真机的 D1】
//
// 它每一轮都在作用域结束时**主动析构**交换链，于是测的是"析构函数里页放得干不干净"。
// 那条断言一直是绿的 —— P0 就是拿它当"D1 已修"的证据。可真机上照样涨到 4.6 GB。
//
// 原因：真机上旧交换链**根本没有被析构**。
//   EngineSurfaceView.surfaceChanged() 里有一句
//       if (renderThread != null) { Log.e(...); return }   // 跳过 detachSurface
//   于是 surfaceCreated 建的第 1 条交换链还被渲染线程用着，surfaceChanged 又建了
//   第 2 条，两条同时活着；第 1 条的 native_window_ 随 surface 失效之后，
//   present_current() 拿它去 vkQueuePresentKHR 就是空指针（D13 的 SIGSEGV）。
//
// 所以真正要断言的是**并发存活条数**，不是"析构时放得干不干净"。
// 这条断言与"谁在什么时候建链"解耦：只要某条路建了新的却没销毁旧的，它就红。
//
// 判别力（变异验证见本批交付文档 §红绿证据）：
//   · 把某轮建链后的对象 `release()`（不析构）→ 活页数与存活条数双双超 1，立刻红；
//   · 把 ~VulkanSwapchain 的 destroy_msaa_images() 注掉 → 页数超基线，立刻红。
TEST(MsaaSwapchain, OnlyOneSwapchainAliveAtATime) {
  auto dev_r = make_device();
  if (!dev_r.ok()) {
    ADD_FAILURE() << "需要可用的 Vulkan 设备(本项目不提供软件光栅回退): " << dev_r.message();
    return;
  }
  dev::IRenderDevice* device = dev_r.value().get();
  const dev::u32 msaa = best_msaa_in_caps(device->caps());
  ASSERT_GT(msaa, 1u) << "设备不支持任何 >1 的采样数，本用例无从验证。按纪律这是 FAIL。";

  auto* vkdev = dynamic_cast<backend::VulkanRenderDevice*>(device);
  if (vkdev == nullptr) {
    ADD_FAILURE() << "需要 VulkanRenderDevice 才能创建交换链";
    return;
  }
  const auto* alloc = vkdev->allocator_impl();
  ASSERT_TRUE(alloc != nullptr);
  auto w = make_msaa_test_window();
  ASSERT_TRUE(w.hwnd != nullptr) << "创建隐藏 HWND 失败";
  const dev::NativeSurface s = msaa_test_surface(w);

  // 【别在这里断言"起点必须是 0"】
  //
  // 第一版就是这么写的，结果全量跑时假红：存活计数是进程级的，
  // 同进程里前面的用例（以及设备层自己可能缓存的一条）都会抬高这个数。
  // 拿绝对值当起点，等于让本用例替别人背锅。
  // 正确做法见下面 live_at_entry —— 只断言**增量**。

  // 【为什么每轮要换一个新的 HWND】
  //
  // 同一个 native window 上同时挂两条交换链是非法的：Vulkan 会直接回
  // VK_ERROR_NATIVE_WINDOW_IN_USE_KHR。真机上之所以能"建出第二条"，是因为
  // surfaceChanged 给的是**新 surface**——旧的随 SurfaceView 重建已经失效。
  // 所以这里每轮新建一个窗口来复刻那个时序：旧窗口失效、新窗口建立。
  //
  // 这样断言才有意义：如果实现只建不销毁，存活条数会一路累积；
  // 而在正确实现里，旧的必须在新一轮开始前被销毁，存活数恒为 1。
  std::unique_ptr<dev::ISwapchain> current;
  int max_live = 0;
  std::uint64_t pages_one_chain = 0;   // 第 0 轮量出来的一条链的页数
  // 【为什么用相对基线而不是绝对 0】
  //
  // 存活计数是**进程级**的。前面的用例（WholeObjectRecreateReleasesVram 等）
  // 跑完时若有任何一条没析构干净，或者设备层自己缓存了一条，本用例就会在
  // "起点非 0"上直接红 —— 而那与本用例要证明的事（本轮重建有没有先拆后建）
  // 毫无关系。全量跑时确实撞上了这一幕。
  //
  // 所以基线取"进入本用例的那一刻"，之后只断言**增量**：
  //   · 建新链之前，存活数必须回到基线（说明旧的被拆了）；
  //   · 建完之后，存活数必须是基线 + 1（说明只多了一条）。
  // 这样无论前面留下什么，本用例只对自己负责。
  const int live_at_entry = backend::VulkanSwapchain::live_swapchain_count();
  const res::AllocatorStats base = alloc->stats();
  constexpr int kRounds = 5;
  for (int k = 0; k < kRounds; ++k) {
    // 每轮一个独立窗口 = 一次新的 surfaceCreated。
    auto* hwnd = CreateWindowExW(0, L"MagicBlocksMsaaSwapchainTest", L"mb-msaa-k",
                                 WS_OVERLAPPEDWINDOW, 0, 0, 320, 240, nullptr, nullptr,
                                 w.inst, nullptr);
    ASSERT_TRUE(hwnd != nullptr) << "第 " << k << " 轮建窗口失败";
    dev::NativeSurface sk = s;
    sk.a = static_cast<void*>(hwnd);

    // ★★ 决定性断言：**先拆后建**。
    //
    // 真机 D1/D13 的根因就是这个顺序反了：surfaceChanged 在 renderThread != null
    // 时直接 return，既不 detach 旧的、又去建新的，于是
    //   ① 旧链的整条图集合（颜色 + MS + 深度）一直挂着 → GL mtrack 涨到 GB 级；
    //   ② 新链覆盖掉 swapchain_ 之后，旧链唯一的持有者变成"没人"，
    //      它失效的 native_window_ 一旦被 present_current() 用到就是空指针 SIGSEGV。
    //
    // 所以断言的落点不是"跑完之后剩几条"，而是**建新链的那一刻旧的还在不在**。
    // 先 reset 再建 —— 本用例显式按正确顺序写，再用存活数证明它确实是这个顺序。
    current.reset();
    EXPECT_EQ(backend::VulkanSwapchain::live_swapchain_count(), live_at_entry)
        << "第 " << k << " 轮建新链之前，存活数没回到基线（基线 " << live_at_entry
        << "，当前 " << backend::VulkanSwapchain::live_swapchain_count()
        << "）—— 旧链未被销毁，这正是 D1：它的颜色图/MS 图/深度图永远不会被释放";

    auto sc = vkdev->create_swapchain_with_msaa(sk, dev::Extent2D{320, 240}, msaa);
    if (!sc.ok()) {
      DestroyWindow(hwnd);
      ASSERT_TRUE(false) << "第 " << k << " 轮建链失败: " << sc.message();
    }
    current = sc.take();
    // 新链已经建好，旧窗口可以销毁了。
    DestroyWindow(hwnd);

    const int live = backend::VulkanSwapchain::live_swapchain_count();
    if (live > max_live) max_live = live;

    // ★ 决定性断言①：换掉旧的之后，只该比基线多一条。
    EXPECT_EQ(live, live_at_entry + 1)
        << "第 " << k << " 轮建成后存活交换链 = " << live << "（应为基线 " << live_at_entry
        << " + 1）。多出来的那条就是 D1：旧链没被销毁，"
           "它的颜色图 + MS 图 + 深度图全部悬空，在真机上表现为 GL mtrack 一路涨到 GB 级；"
           "而它失效的 native_window_ 一旦被 present_current() 取用就是 D13 的空指针崩溃。";

    // 页数必须始终等于"一条链"的量，不随轮数累积。
    // 基准取第 0 轮的实测值，而不是写死一个数字：页的切分策略属于分配器内部，
    // 换驱动/换档位都会变，写死会让用例在别的机器上假红。
    const res::AllocatorStats st = alloc->stats();
    if (k == 0) {
      pages_one_chain = st.page_count - base.page_count;
      ASSERT_GT(pages_one_chain, 0u)
          << "建成一条交换链后一个页都没分到 —— 前提不成立，本用例没有判别力";
    }
    EXPECT_EQ(st.page_count, base.page_count + pages_one_chain)
        << "第 " << k << " 轮后活页数 " << st.page_count << " ≠ 基线 " << base.page_count
        << " + 一条链 " << pages_one_chain << " —— 页随轮数累积，说明旧链的图没释放";
  }

  EXPECT_LE(max_live, live_at_entry + 1)
      << "全程峰值存活 " << max_live << " 条交换链，应为 ≤ " << live_at_entry + 1;

  // 收尾：放掉最后一条，所有页必须回到基线。
  current.reset();
  const res::AllocatorStats end = alloc->stats();
  EXPECT_EQ(backend::VulkanSwapchain::live_swapchain_count(), live_at_entry)
      << "全部释放后存活数没回到基线（基线 " << live_at_entry << "，当前 "
      << backend::VulkanSwapchain::live_swapchain_count() << "）";
  EXPECT_EQ(end.page_count, base.page_count)
      << "全部释放后活页数 " << end.page_count << " 没回到基线 " << base.page_count
      << " —— 有链的析构没把页还回去";
  EXPECT_EQ(end.vma_alloc_count - end.vma_free_count,
            base.vma_alloc_count - base.vma_free_count)
      << "VMA 未退回的大页数量相对基线变了（" << (end.vma_alloc_count - end.vma_free_count)
      << " vs 基线 " << (base.vma_alloc_count - base.vma_free_count)
      << "）—— 说明有页永久留在 VMA 里";
}

// current_target() 必须跟随 acquire 到的索引。
//
// 判别力来自两处，**都不依赖驱动是否轮换索引**：
//   A) target_at(0) != target_at(1) —— 两个不同索引必须命中不同的视图对象。
//      实现若把索引忽略掉(永远是 views_[0]、或 target_at 直接转调写死的
//      current_target())，这两个指针必然相等，本断言立刻红。
//   B) current_target() == 刚 acquire 到的 target —— 接线漏了(存了 current_index_
//      但没人读)时，只要某轮 idx != 0 就会红。
//
// 关于环境（2026-11-11 改写）：这条用例过去唯一依赖 GTEST_SKIP ——
// 它只做 acquire→present、**从不向交换链图渲染**，于是图像停在
// VK_IMAGE_LAYOUT_UNDEFINED，present 必然报错、驱动永远重发 0 号图，
// 用例就"跳过"了。那不是环境不轮换，是**测试自己违反了交换链契约**，
// 同时把两条真 bug 一起遮住了：
//   - 交换链图的 finalLayout 从来不是 PRESENT_SRC_KHR（t2 §6.1）；
//   - present 因此永远不生效。
// 现在改成正确地画一帧再 present，并且**任何**非计划内失败都算 FAIL（不再 SKIP）。
TEST(MsaaSwapchain, CurrentTargetFollowsAcquiredImage) {
  auto dev_r = make_device();
  if (!dev_r.ok()) {
    ADD_FAILURE() << "需要可用的 Vulkan 设备(本项目不提供软件光栅回退): " << dev_r.message();
    return;
  }
  dev::IRenderDevice* device = dev_r.value().get();

  auto w = make_msaa_test_window();
  ASSERT_TRUE(w.hwnd != nullptr) << "创建隐藏 HWND 失败";
  const dev::NativeSurface s = msaa_test_surface(w);

  auto* vkdev = dynamic_cast<backend::VulkanRenderDevice*>(device);
  if (vkdev == nullptr) {
    ADD_FAILURE() << "需要 VulkanRenderDevice";
    return;
  }

  auto sc = vkdev->create_swapchain_with_msaa(s, dev::Extent2D{320, 240},
                                              any_msaa_supported(device->caps())
                                                  ? best_msaa_in_caps(device->caps())
                                                  : 1u);
  ASSERT_TRUE(sc.ok()) << "创建交换链失败: " << sc.message();
  auto* chain = dynamic_cast<backend::VulkanSwapchain*>(sc.value().get());
  ASSERT_TRUE(chain != nullptr);

  const std::uint32_t img_n = static_cast<std::uint32_t>(chain->swapchain_image_count());
  ASSERT_GE(img_n, 2u) << "交换链至少要 2 张图，否则'索引 → 目标'的映射无从区分";

  // ---- ★ 核心断言 A：不同索引必须命中不同视图 ----
  dev::IRenderTarget* const t0 = chain->target_at(0);
  dev::IRenderTarget* const t1 = chain->target_at(1);
  ASSERT_NE(t0, nullptr) << "target_at(0) 返回空：索引映射没接上 views_";
  ASSERT_NE(t1, nullptr) << "target_at(1) 返回空：索引映射没接上 views_";
  EXPECT_NE(t0, t1)
      << "target_at(0) 与 target_at(1) 返回同一个对象（" << static_cast<const void*>(t0)
      << "）。索引被忽略掉了 —— 上屏永远拿到第 0 张图，"
         "多帧在飞时画在错的图上（画了但看不见 / 串帧）。";
  // 越界必须返回 nullptr，不能回退到 0 号图。
  EXPECT_EQ(chain->target_at(img_n), nullptr)
      << "target_at(越界) 应当返回 nullptr，否则'索引算错'会被伪装成正常结果";

  // ---- 向交换链图**真的**画一帧（这是 present 能生效的前提）----
  {
    res::IMemoryAllocator* alloc = device->memory_allocator();
    for (res::MemoryKind kind :
         {res::MemoryKind::Vertex, res::MemoryKind::Staging,
                               res::MemoryKind::Uniform}) {
      alloc->reserve_pages(kind, 2);
    }
  }
  constexpr float kTri[6] = {-0.82f, -0.74f, 0.61f, -0.31f, -0.42f, 0.87f};
  res::BufferDesc bd;
  bd.size = sizeof(kTri);
  bd.usage = res::BufferUsage::Vertex;
  auto vb_r = device->create_buffer(bd);
  ASSERT_TRUE(vb_r.ok()) << "创建顶点缓冲失败: " << vb_r.message();
  std::unique_ptr<res::IBuffer> vb = std::move(vb_r.value());
  ASSERT_TRUE(vb->upload(kTri, sizeof(kTri)).ok());
  vb->flush_pending();

  res::PipelineDesc pd;
  // 顶点布局来自 reflection + kPosVertexFields 对账（t52-D6）。
  {
    const auto binding = res::reflect::cpu_vertex_binding<PosVertex>(
        "msaa_test::PosVertex", kPosVertexFields, 0);
    auto lay = res::reflect::single_stream_layout(
        res::reflect::EntryKey{"debug", "pixelRegressionVS", "vertex"}, binding);
    ASSERT_TRUE(lay.ok()) << "顶点布局对账失败: " << lay.status().message;
    pd.vertexLayout = lay.value();
  }
  {
    res::ShaderModule m;
    m.stage = res::ShaderStage::Vertex;
    m.spirv = reinterpret_cast<const std::uint8_t*>(magicblocks::shaders::kPixelRegressionVS);
    m.size_bytes = magicblocks::shaders::kPixelRegressionVSSize;
    m.entry_point = magicblocks::resources::reflect::entry_point_name_for_symbol("kPixelRegressionVS");
    pd.stages.push_back(m);
  }
  {
    res::ShaderModule m;
    m.stage = res::ShaderStage::Fragment;
    m.spirv = reinterpret_cast<const std::uint8_t*>(magicblocks::shaders::kPixelRegressionFS);
    m.size_bytes = magicblocks::shaders::kPixelRegressionFSSize;
    m.entry_point = magicblocks::resources::reflect::entry_point_name_for_symbol("kPixelRegressionFS");
    pd.stages.push_back(m);
  }
  pd.blend.enabled = false;
  pd.depth.depthTest = false;
  pd.depth.depthWrite = false;
  pd.raster.cull = res::CullMode::None;
  // 2026-11-11（t6）：必须按**交换链真实形状**建管线。
  // 交换链图是 BGRA8（surface 自己选的），而 create_pipeline(desc) 派生的形状是
  // RGBA8 → 管线自带 pass 与交换链 pass 的附件格式不同 → 校验层 E-02684
  // （attachment incompatible: B8G8R8A8_UNORM != R8G8B8A8_UNORM）。
  // 以前这条用例因为"从不画"而 SKIP，所以这个形状错误一直没被暴露。
  pd.samples = chain->msaa_samples();
  backend::AttachmentShape sc_shape;
  sc_shape.color_format = chain->format();
  sc_shape.has_depth = false;
  sc_shape.samples = chain->msaa_samples();
  sc_shape.from_swapchain = true;
  pd.push_constant_bytes = 0;
  auto pl_r = vkdev->create_pipeline_for_shape(pd, sc_shape);
  ASSERT_TRUE(pl_r.ok()) << "按交换链形状建管线失败: " << pl_r.message();
  std::unique_ptr<res::IPipeline> pipeline = std::move(pl_r.value());

  // ---- 循环 acquire → 画 → present，校验 current_target() 的接线 ----
  const int rounds = static_cast<int>(img_n) * 3 + 4;
  bool saw_nonzero = false;
  std::set<dev::IRenderTarget*> seen_targets;

  for (int i = 0; i < rounds; ++i) {
    const dev::ISwapchain::ImageResult acq = chain->acquire_next_image();
    ASSERT_EQ(acq.status, dev::ISwapchain::ImageStatus::Ok)
        << "第 " << i << " 轮 acquire 失败: " << acq.message
        << "\n  （不再 SKIP：交换链 acquire 失败在离屏 CI 上是真问题，必须响。）";
    ASSERT_NE(acq.target, nullptr) << "第 " << i << " 轮 acquire 成功却没有 target";

    // ★ 核心断言 B：current_target() 必须与刚才 acquire 返回的是同一个对象。
    EXPECT_EQ(chain->current_target(), acq.target)
        << "第 " << i << " 轮：acquire 返回了 " << static_cast<const void*>(acq.target)
        << "，但 current_target() 返回 " << static_cast<const void*>(chain->current_target())
        << "（current_index=" << chain->current_index()
        << "）。不一致说明 current_target() 没有读 current_index_，"
           "上屏会拿到错的那张图。";

    // 同一索引再问一次 target_at，结果必须与 acquire 一致（间接校验索引语义）。
    EXPECT_EQ(chain->target_at(chain->current_index()), acq.target)
        << "第 " << i << " 轮：target_at(current_index=" << chain->current_index()
        << ") 与 acquire 返回的目标不一致";

    // ★ 核心断言 C：current_image_key() 必须与 current_index() 同口径。
    //
    // 这条界面给"跳过整屏 clear"用（见 SceneRenderer::content_unchanged）：它按
    // 这个 key 分别记住每张图上一帧画了什么。若 key 恒为 0，N 张图共用一份记录，
    // 第 0 张的"画面没变"会被套到第 2 张上 —— 于是第 2 张图残留两帧前的内容被
    // 显示出来。key 越界同理（SceneRenderer 那边会退化成每帧都 clear，只是慢）。
    EXPECT_EQ(chain->current_image_key(), chain->current_index())
        << "第 " << i << " 轮：current_image_key()=" << chain->current_image_key()
        << " 与 current_index()=" << chain->current_index()
        << " 不一致。跳过整屏 clear 会按错的图记状态，画面出现错帧残留。";
    EXPECT_LT(chain->current_image_key(), img_n)
        << "第 " << i << " 轮：current_image_key()=" << chain->current_image_key()
        << " 超出交换链图数 " << img_n;

    // 真的画一帧：不画就没有 PRESENT_SRC_KHR，present 必然失败（这正是旧版 skip 的成因）。
    {
      auto cl = device->create_command_list();
      ASSERT_TRUE(cl.ok());
      res::ICommandList* cmd = cl.value().get();
      res::RenderPassDesc rp;
      rp.target = acq.target;
      rp.clear_color = true;
      rp.clear_depth = false;
      ASSERT_TRUE(cmd->begin_pass(rp).ok()) << "第 " << i << " 轮 begin_pass 失败";
      res::Viewport vp;
      vp.width = 320.0f;
      vp.height = 240.0f;
      vp.max_depth = 1.0f;
      cmd->set_viewport(vp);
      res::ScissorRect sc_rect;
      sc_rect.width = 320;
      sc_rect.height = 240;
      cmd->set_scissor(sc_rect);
      cmd->bind_pipeline(pipeline.get(), 0x4355'5252ull);
      cmd->bind_vertex_buffer(vb->id(), 0, 0);
      res::DrawArgs da;
      da.vertex_count = 3;
      da.instance_count = 1;
      cmd->draw(da);
      cmd->end_pass();
      const dev::Status sub = device->submit_command_list(*cmd);
      ASSERT_TRUE(sub.ok()) << "第 " << i << " 轮提交失败: " << sub.message;
    }

    if (chain->current_index() != 0) saw_nonzero = true;
    seen_targets.insert(acq.target);

    const auto pres = chain->present_current();
    EXPECT_EQ(pres, dev::ISwapchain::ImageStatus::Ok)
        << "第 " << i << " 轮 present 失败（ImageStatus=" << static_cast<int>(pres)
        << "）。\n  背景：交换链图只有在 finalLayout = PRESENT_SRC_KHR 的 render pass 里"
           "被写过后才可 present，而当前所有 pass 的 finalLayout 都是 GENERAL"
           "（AttachmentShape 没有 from_swapchain 字段）。"
           "\n  旧版用例在这里跳过，把这条真 bug 遮了很久。";
  }

  // 非 0 索引分支：真实窗口驱动会轮换索引，无窗口的离屏 surface 不轮换。
  //
  // 曾经这里要求"索引必须出现非 0"，理由是"恒 0 说明 present 没生效"。这个推理
  // 在离屏 CI 上**不成立**：软件光栅在没有真实显示 surface 时始终交回 0 号图，
  // 即使 present 每一轮都成功、布局也正确。把环境特性当缺陷断言，会让这条用例
  // 永远红着，反而掩盖真正的回归。
  //
  // 真正该守的是"present 生效、且每轮拿到的 target 与 current_target 一致" ——
  // 前者由循环里的 EXPECT_EQ(pres, Ok) + 校验层布局检查覆盖，后者由循环里的
  // current_target() 断言覆盖。这里只额外做一条**一致性**检查：索引若不轮换，
  // 用到的 target 数必须恰好是 1（说明确实是同一张图被反复交回），而不是
  // 悄悄换成了别的图却没更新索引。
  if (saw_nonzero) {
    EXPECT_EQ(seen_targets.size(), img_n)
        << "索引确实在轮换，但只用到 " << seen_targets.size() << " 张交换链图，而交换链有 "
        << img_n << " 张";
  } else {
    EXPECT_EQ(seen_targets.size(), 1u)
        << "索引恒为 0 时，每轮必须拿回同一张 target；实测用了 " << seen_targets.size()
        << " 张不同的图 —— 说明索引与 target 的对应关系错了。";
  }
}

// ---------------------------------------------------------------- 裁定六：删掉的那条用例
//
// 【t52 裁定六】用户裁定删除整条 `MsaaSwapchain.UnsupportedLevelRejectedAtSwapchain`。
// 完整依据见 docs/t52-P2-d10-and-ruling6.md，摘要：
//
//   · 该用例 2026-11-11 被改写成"请求结构性非法采样数 3x，要求交换链退回 1x"，
//     而 3x 不是 2 的幂、vkCreateImage 根本不认识它 —— 任何设备都建不出这张 MS 图。
//     也就是说它守的不是"8x 被静默降级"这个真实缺陷，而是"非法值会被拒绝"这个
//     恒真命题。真缺陷（B8G8R8A8_UNORM 对 8x 的静默降级）在 P0 已由 `collect_msaa`
//     改成逐格式询问驱动 sampleCounts 修掉，那部分由 MsaaSwapchain 其余用例覆盖。
//   · 它剩余的分支（2/4/8/16 逐个验退回）与下列用例重叠且与 WSI 约束冲突：
//     一个 HWND 同一时刻只能挂一张交换链，循环里再建必然拿到
//     VK_ERROR_NATIVE_WINDOW_IN_USE_KHR；要"修好"只能每轮单独建/销 surface，
//     而那正是 `MsaaSwapchain.WholeObjectRecreateReleasesVram`（t52 D1）的职责。
//
// **该文件仍然保留、仍在 magicblocks_test 的登记里** —— 删的是这一条用例，不是文件。
// 文件里还有 PerImageMsaaBuffers / MsaaPagesReleasedOnRebuild /
// WholeObjectRecreateReleasesVram / CurrentTargetFollowsAcquiredImage 四条在用。

// ---------------------------------------------------------------- t52 D1：单链账目
//
// 【这条用例要回答的问题，以及为什么前面几条答不了】
//
// 真机实测（2026-11-18 22:36，P0' 包，`adb logcat -b all`）：
//     [swapchain] +ctor 存活=1 累计创建=1        ← 全程只有 1 条链，且它一直活着
//     dumpsys meminfo: GL mtrack = 4,600,332 KB  ← 同时刻进程占了 4.49 GB
// 也就是说"对象没析构"这个方向被实测否掉了。剩下的解释只可能在**一条链内部**：
// 这条链要的内存远超它应该要的。
//
// 而既有三条用例都答不了：
//   · WholeObjectRecreateReleasesVram —— 只在**析构之后**看 page_count 回没回到 0；
//     它对"链活着的时候要了多少"一个字都没说；
//   · OnlyOneSwapchainAliveAtATime —— 只数**条数**，1 条就绿；
//   · PerImageMsaaBuffers / MsaaPagesReleasedOnRebuild —— 只数**张数**与句柄不重复。
// 三者的盲区正好叠在一起：**没有任何一条断言过"一条链占多少字节"**。
//
// 而分配器的账本也天然看不见这件事：交换链的图走 allocate_image_page，
// 它把页记进 page_count，却**不进** bytes_in_use / bytes_reserved 那五个桶
// （见 vulkan_allocator.cpp「图像页不计入桶占用」那段注释）。所以
// `stats().bytes_reserved == 0` 在这里是恒真的空断言，不能拿来当判据。
// 唯一能读到"这条链实付多少字节"的口径就是分配器的页字节总和
// （VulkanPagingAllocator::total_page_bytes()：把每个活页的 req.size 加起来）。
//
// 【判据形式：比值，不是写死的数字】
// 逐张按 bpp × 采样数 × 张数算一个**下限**（不含对齐与 mip，所以真值只会更大），
// 再断言实测页字节不超过这个下限的 kMaxOverhead 倍。
//   · 真机上"单链占 13.5 套"的形态 → 比值远超 4，红；
//   · 交换链析构后没把页还回去、下次建链又叠加 → 比值随轮数线性涨，红；
//   · 干净实现 → 比值 1.x（VMA 对齐余量），绿。
// 不写死绝对字节数：不同驱动的 VkMemoryRequirements 对齐不同，写死就会变成
// "在开发机绿、在真机红"的假证据。
TEST(MsaaSwapchain, SingleChainFootprintStaysWithinShape) {
  auto dev_r = make_device();
  if (!dev_r.ok()) {
    ADD_FAILURE() << "需要可用的 Vulkan 设备(本项目不提供软件光栅回退): " << dev_r.message();
    return;
  }
  dev::IRenderDevice* device = dev_r.value().get();
  const dev::u32 msaa = best_msaa_in_caps(device->caps());
  ASSERT_GT(msaa, 1u) << "设备不支持任何 >1 的采样数，本用例无从验证。按纪律这是 FAIL。";

  auto* vkdev = dynamic_cast<backend::VulkanRenderDevice*>(device);
  if (vkdev == nullptr) {
    ADD_FAILURE() << "需要 VulkanRenderDevice 才能创建交换链";
    return;
  }
  auto* alloc = vkdev->allocator_impl();
  ASSERT_TRUE(alloc != nullptr);
  auto w = make_msaa_test_window();
  ASSERT_TRUE(w.hwnd != nullptr) << "创建隐藏 HWND 失败";
  const dev::NativeSurface s = msaa_test_surface(w);

  constexpr dev::Extent2D kExtent{320, 240};
  // 单链允许多大余量。VMA 对图像的对齐通常是 KB 级，1.x 倍足够；
  // 4 倍是为了给"驱动按 mip/对齐多要一点"留余地，同时远低于真机的 13.5 倍。
  constexpr double kMaxOverhead = 4.0;
  // 环境余量：若这条用例在建链前就被别的资源占了页，那些页不属于本链，
  // 也不该算成"链漏了"。1 MiB 的松弛仍能抓住"每轮叠一套交换链"的形态。
  constexpr std::uint64_t kEnvSlack = 1ull << 20;

  // 基线：建任何链之前分配器里已经有多少活页字节（IBL 等资源）。
  // 后面每一轮都必须回到这个基线附近，否则说明上一轮的页没还干净。
  const std::uint64_t baseline = alloc->total_page_bytes();

  // ---- 第一段：链活着的时候，它要的字节不能超过各自形状的 kMaxOverhead 倍 ----
  {
    auto sc = vkdev->create_swapchain_with_msaa(s, kExtent, msaa, true);
    ASSERT_TRUE(sc.ok()) << "建链失败: " << sc.message();
    auto* chain = dynamic_cast<backend::VulkanSwapchain*>(sc.value().get());
    ASSERT_TRUE(chain != nullptr);
    const std::uint32_t n = static_cast<std::uint32_t>(chain->swapchain_image_count());
    ASSERT_GE(n, 2u);
    const std::uint32_t depth_n = static_cast<std::uint32_t>(chain->depth_image_count());
    ASSERT_EQ(depth_n, n) << "深度图张数必须等于交换链图张数（每张图一份）";
    ASSERT_EQ(chain->msaa_image_count(), n) << "MS 图张数必须等于交换链图张数";

    // 下限：MS 颜色(RGBA8 × samples) + 深度(D16 × samples)，各 n 张。
    // resolve 目标就是交换链图本身（驱动内部分配），不计入本分配器的页。
    const std::uint64_t px = std::uint64_t(kExtent.width) * kExtent.height;
    const std::uint64_t per_image = px * 4ull * msaa + px * 2ull * msaa;
    const double lower_bound = double(per_image) * n;

    // 本链实付的字节 = 现在 − 基线。用差值而不是总量，
    // 这样前面用例留下的任何资源都不会被算到这条链头上。
    const std::uint64_t during = alloc->total_page_bytes();
    ASSERT_GE(during, baseline) << "活页字节不该在链活着的时候减少";
    const double chain_bytes = double(during - baseline);

    const double ratio = chain_bytes / lower_bound;
    std::printf("[D1] %ux%u images=%u samples=%u 形状下限=%.0f B 本链实付=%.0f B 比值=%.2fx\n",
                kExtent.width, kExtent.height, n, unsigned(msaa), lower_bound, chain_bytes,
                ratio);
    EXPECT_LE(ratio, kMaxOverhead)
        << "一条 " << kExtent.width << "x" << kExtent.height << " 的 " << msaa
        << "x MSAA 交换链，按形状算只需要 " << std::uint64_t(lower_bound) << " 字节（含 " << n
        << " 张 MS 图 + " << depth_n << " 张深度图），实付 " << std::uint64_t(chain_bytes)
        << " 字节 —— 是形状下限的 " << ratio
        << " 倍。真机上这个倍数是 13.5（单链 4.49 GB），所以这里必须守住";
  }

  // ---- 第二段：链析构之后，页必须回到基线（每重建一次不能永久丢一套）----
  const std::uint64_t quiet = alloc->total_page_bytes();
  EXPECT_LE(quiet, baseline + kEnvSlack)
      << "交换链析构后活页字节 = " << quiet << "，建链前的基线 = " << baseline
      << " —— 说明这条链的页有一部分没还回去";

  // 再来一轮完整的建/销：上一轮若漏还，这一轮会再叠一套，差值翻倍。
  {
    auto sc2 = vkdev->create_swapchain_with_msaa(s, kExtent, msaa, true);
    ASSERT_TRUE(sc2.ok()) << "第二轮建链失败: " << sc2.message();
  }
  const std::uint64_t quiet2 = alloc->total_page_bytes();
  EXPECT_LE(quiet2, baseline + kEnvSlack)
      << "第二轮建/销之后活页字节 = " << quiet2 << "，基线 = " << baseline
      << " —— 每重建一次就永久多占一套交换链的显存";
  EXPECT_LE(quiet2, quiet + kEnvSlack) << "两轮建/销之后的残留字节不一致（" << quiet << " vs "
                                       << quiet2 << "），说明残留随重建次数增长";
}

#endif  // _WIN32

