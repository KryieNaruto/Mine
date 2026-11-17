// MagicBlocks —— MSAA 像素级回归用例的共用工具（**只给测试用**）
//
// ============================ 为什么需要这个文件 ============================
//
// 2026-11-11 的根因定位（docs/superpowers/specs/2026-11-11-magicblocks-msaa-root-cause.md）
// 指出：MSAA 在 L1/L3 的"接线"是通的，但**用户能看到的那条路径上没有入口**，
// 于是"开了 MSAA 没效果"。此后本仓的纪律是：
//
//   1) **像素才是判据**：不看 caps、不看日志、不看"msaa_samples()==4"这类间接证据，
//      只看「同样的几何，4x 的边沿过渡像素必须显著多于 1x」。
//   2) **缺能力是 FAIL，不是 SKIP**：设备不支持某采样数 → 用例失败并打印原因，
//      绝不 GTEST_SKIP（全仓纪律见 MagicBlocks/docs/ARCHITECTURE.md）。
//   3) **每个用例都要能自己说明怎么坏的**：失败信息里必须带 1x/4x 的边沿计数差值、
//      覆盖率、非背景像素数 —— 只报一条 "4x 不比 1x 平滑" 等于没诊断。
//
// ============================ 这里有什么 ============================
//
//   - 几何生成：斜三角（最适合测 AA 的形状）、扁平立方体实例
//   - 像素统计：唯一颜色数、覆盖率、**几何覆盖率**（与着色/混合/裁剪全部无关）
//   - 诊断文本：一行把 1x 与 Nx 的全部指标摊开
//   - 像素转储：失败时把两张图落盘，方便人肉看（MB_MSAA_DUMP_DIR）
//
// 本头**不 include 任何 Vk* 类型**（G3 门控），只用 L2 公共面。
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "magicblocks/device/types.h"
#include "magicblocks/primitives/batch.h"
#include "magicblocks/primitives/mesh.h"
#include "magicblocks/primitives/painter.h"
#include "magicblocks/resources/pipeline.h"
#include "magicblocks/resources/shader_reflection.h"  // entry_point_name_for_symbol

namespace mbp = magicblocks::primitives;
namespace mbres = ::magicblocks::resources;

namespace mb_msaa {

using u32 = std::uint32_t;
using u64 = std::uint64_t;

// ---------------------------------------------------------------- 采样数工具

// DeviceCaps 里最大的 >1 采样等级（没有就返回 1 = 设备不支持任何 MSAA）。
//
// 用例拿它当"要验证的等级"：设备支持 4x 就验 4x，支持 8x 就验 8x。
// 一格都不支持时由调用方 FAIL（不是 SKIP）。
inline u32 best_msaa_level(const std::vector<u32>& caps) {
  u32 best = 1;
  for (u32 lvl : caps) {
    if (lvl > 1 && lvl > best) best = lvl;
  }
  return best;
}

// 2 的幂检查（target 的 samples 必须满足）。
inline bool is_pow2(u32 v) { return v != 0 && (v & (v - 1)) == 0; }

// ---------------------------------------------------------------- 顶点 / 几何

// NDC 空间的 2D 位置顶点。配套 shaders/pixel_regression.vert(.frag)：
// 顶点着色器只做 `gl_Position = vec4(inNdc, 0, 1)`，片元只输出纯红。
//
// ⚠️ 纯红是硬契约：色块着色 + 自发光会掩盖 MSAA 的过渡色，
//    片元必须是**单一常量色**且无混合（blend.enabled=false）。
struct NdcVertex {
  float x = 0.0f;
  float y = 0.0f;
};

// NdcVertex 的字段台账（t52-D3/D6 的 CPU 那一半）。
// 与 reflection 里 pixelRegressionVS 的顶点流（location 0 = float2 inNdc）对账。
inline constexpr mbres::reflect::CpuVertexField kTestNdcVertexFields[] = {
    {"inNdc", 0u, 8u, false},
};

// 一条斜边横穿整个视口的三角形。
//
// 为什么不用轴对齐矩形：轴对齐边在 1 采样下也会落在整像素边界上，
// 「有锯齿」与「没锯齿」看起来一样，用例失去判别力。
// 三条边全部不与像素网格对齐，才是 MSAA 的照妖镜。
inline std::vector<NdcVertex> slanted_triangle_ndc() {
  return {
      {-0.82f, -0.74f},
      {0.61f, -0.31f},
      {-0.42f, 0.87f},
  };
}

// 铺满整个视口的两个三角形（用来测"整帧覆盖率必须 100%"，
// 以及"4x 的边沿不会把内部像素吃掉"）。
inline std::vector<NdcVertex> fullscreen_quad_ndc() {
  return {
      {-1.0f, -1.0f}, {1.0f, -1.0f}, {1.0f, 1.0f},
      {-1.0f, -1.0f}, {1.0f, 1.0f},  {-1.0f, 1.0f},
  };
}

// 扁平立方体（y 方向压到 0.05）的实例属性：世界空间的 XY 是斜的，
// 投影到屏幕后**每一条边都是斜的**，正好把 1x/4x 的差别放大。
//
// 相机取正对 -Z（俯视），世界 XY 直接映到屏幕 XY，不需要考虑行长宽比之外的畸变。
inline mbp::InstanceAttribs flat_cube_instance() {
  mbp::InstanceAttribs a{};
  for (int i = 0; i < 16; ++i) a.model[i] = 0.0f;
  // 2026-11-11（t6）：之前 s=1.2 而 view_proj 只把 ±1.6 的世界范围映到屏幕，
  // 于是立方体只盖住视口约 27% 的一小块（屏幕中心），覆盖率 0.006 直接没过
  // "场景画出来了吗" 的 1% 门槛。改成 2.6 让它在两个方向上铺满大半屏,
  // 四条斜边都落在像素中间 —— 这才是测 AA 需要的形状。
  const float s = 2.6f;    // 世界尺度（view_proj 的 NDC 缩放是 1/1.6）
  // 列主序：model[0]=X 缩放, model[5]=Y 缩放, model[10]=Z 缩放。
  // y 不再压扁 —— 压扁后在世界里只有 0.13 高，投影到屏幕只剩 3 像素,
  // 场景等于没画出来（这正是 t6 之前 "覆盖率 0.006" 的真实原因）。
  // 绕 Z 轴旋转 30° —— **这是判定 MSAA 是否有效的关键**。
  //
  // 2026-11-11 实测：不旋转时，立方体在正交投影下是**轴对齐矩形**，四条边严格
  // 落在整像素边界上，4x 与 1x 的覆盖率完全相同（differing=0），会被误读成
  // "MSAA 没生效"。MSAA 只能平滑**亚像素覆盖**的斜边 —— 轴对齐边在两种采样下
  // 都是"整像素覆盖/整像素不覆盖"，本来就没有可混合的过渡像素。
  // 旋转 30° 后每条边都穿过像素中部，4x 的覆盖率才会与 1x 拉开。
  const float c = 0.8660254f;  // cos30
  const float sn = 0.5f;       // sin30
  a.model[0] = c * s;
  a.model[1] = sn * s;
  a.model[4] = -sn * s;
  a.model[5] = c * s;
  a.model[10] = s * 0.5f;  // Z 缩放（相机深度方向）
  a.model[12] = 0.0f;
  a.model[13] = 0.0f;
  a.model[14] = 0.0f;
  a.model[15] = 1.0f;
  // base_color = 纯白：l3_scene.frag 输出 lit * alpha，白基色让输出稳定、好判色。
  a.base_color[0] = 1.0f;
  a.base_color[1] = 1.0f;
  a.base_color[2] = 1.0f;
  a.base_color[3] = 1.0f;
  a.roughness = 0.55f;
  a.metallic = 0.0f;
  return a;
}

// ---------------------------------------------------------------- 管线描述（逐项对齐 l3_cli）

// 与 src/l3_cli/main.cpp 的 scene_pipeline_desc() 逐字段一致（布局、光照、混合、深度）。
// 复制而来而不是复用：l3_cli 是**可执行程序**的内部函数，测试不能反依赖它。
// 两处一旦分叉，表现是"测试绿了、CLI 出图不对"，所以下面每个偏移都按 batch.h 写死。
// 取一条管线里各阶段 push 块尺寸的最大者。
//
// 为什么要"最大者"：Vulkan 的 push constant range 是**按管线**声明的，
// 一个 offset 区间同时作用于它覆盖的所有阶段；而反射给出的 push 契约是**按入口**
// 的（l3SceneVS=128 / l3SceneFS=0 这种合法）。取最大值是这个模型下唯一正确的选择。
// 具体实现复用产品侧同一份 reflect::max_push_constant_bytes —— 测试自己再写一遍
// 就等于造第二个真值，而"两个真值漂移"正是这次事故的病根。
inline u32 max_push_constant_bytes(const mbres::PipelineDesc& d) {
  auto push = mbres::reflect::max_push_constant_bytes(d.stages.data(),
                                                      static_cast<u32>(d.stages.size()));
  if (!push.ok()) {
    std::fprintf(stderr, "[msaa] 反射算不出 push constant 尺寸: %s\n",
                 push.status().message.c_str());
    std::abort();
  }
  return push.value();
}


inline mbres::PipelineDesc l3_scene_pipeline_desc(u32 samples, const unsigned char* vs,
                                                      std::size_t vs_size,
                                                      const unsigned char* fs,
                                                      std::size_t fs_size,
                                                      bool cull_back = true) {
  namespace res = ::magicblocks::resources;
  // 入口名从反射表按 symbol 反查（symbol 同时决定了字节码与入口名，天然同源）。
  // 传裸指针+大小的 helper 拿不到 symbol，只能在**本文件内**按已知的 shader 认定：
  // 这个 helper 只服务 l3_scene 那一对，写死 symbol 是安全的；换成别的 shader
  // 必须同时改这里，而改名会立刻在反射表里查不到 → 建管线 fail-loud。
  const char* vs_symbol = "kL3SceneVS";
  const char* fs_symbol = "kL3SceneFS";
  mbres::PipelineDesc d;
  // 顶点布局必须由**反射**给出，不能手写 location / offset。
  //
  // 事故记录：这里曾经手写 attr(0..3) + attr(4..10)，把逐实例流的起点写死在
  // location 4。Slang 的多参数顶点入口会按「累计基准 + 声明值」重排 location，
  // l3SceneVS 实际落在 0..3 与 8..14（中间 4..7 是重排留下的空档），于是
  // 手写的 4..10 让驱动把 inBaseColor 塞进 inModel0 的位置，模型矩阵读到颜色，
  // 顶点全部投影到屏幕外 —— 而 Vulkan 校验层一声不响，只在 vkCreateGraphicsPipelines
  // 上打了 16 条 "not consumed by vertex shader"。现在按入口三元组取契约，
  // location / offset / format / stride 全部来自工具反射的 SPIR-V。
  //
  // 注意三元组的 entry 要的是 OpEntryPoint 名（"l3SceneVS"），不是 C++ 数组名
  // （"kL3SceneVS"）；两者靠 entry_point_name_for_symbol 转换，别手搓去掉 k。
  const char* vs_entry = mbres::reflect::entry_point_name_for_symbol(vs_symbol);
  if (vs_entry == nullptr) {
    std::fprintf(stderr, "[msaa] 反射表里查不到 symbol %s 的入口名\n", vs_symbol);
    std::abort();
  }
  auto lo = mbres::reflect::make_vertex_layout(
      mbres::reflect::EntryKey{"scene", vs_entry, "vertex"});
  if (!lo.ok()) {
    std::fprintf(stderr, "[msaa] make_vertex_layout 失败: %s\n", lo.message().c_str());
    std::abort();
  }
  d.vertexLayout = lo.value();

  mbres::ShaderModule v;
  v.stage = mbres::ShaderStage::Vertex;
  v.spirv = vs;
  v.size_bytes = vs_size;
  v.entry_point = mbres::reflect::entry_point_name_for_symbol(vs_symbol);
  d.stages.push_back(v);
  mbres::ShaderModule f;
  f.stage = mbres::ShaderStage::Fragment;
  f.spirv = fs;
  f.size_bytes = fs_size;
  f.entry_point = mbres::reflect::entry_point_name_for_symbol(fs_symbol);
  d.stages.push_back(f);

  d.blend.enabled = true;
  d.blend.src_color = mbres::BlendFactor::One;
  d.blend.dst_color = mbres::BlendFactor::OneMinusSrcAlpha;
  d.blend.src_alpha = mbres::BlendFactor::One;
  d.blend.dst_alpha = mbres::BlendFactor::OneMinusSrcAlpha;
  d.depth.depthTest = true;
  d.depth.depthWrite = true;
  d.depth.depthOp = mbres::CompareOp::LessOrEqual;
  d.raster.cull = cull_back ? mbres::CullMode::Back : mbres::CullMode::None;
  d.samples = samples > 1 ? samples : 1u;
  d.primitive = mbres::PrimitiveType::TriangleList;
  // push 尺寸必须来自反射，不能手写：管线布局只允许**一份** push range，它要同时
  // 覆盖该管线所有阶段的 push 块，而各入口声明的块大小可以不同（见 CONVENTIONS
  // 第四节：入口级契约）。所以取各阶段反射尺寸的**最大者**，与 l3_cli /
  // block_render / stack_render 里的 scene_pipeline_desc 保持同一口径。
  // 规则 I 落地后 l3SceneFS 的 push 块归零（原先是顶点索引增量），
  // 取最大值会自动跟着变，不会像写死 128 那样静默错值。
  d.push_constant_bytes = max_push_constant_bytes(d);
  // 描述符槽位来自反射（t34 B：l3SceneVSpc 是 binding 0 的 128B UBO
  // {mat4 view_proj, mat4 normal_matrix}，push_size 已归零）。
  //
  // `ICommandList::bind_uniform_buffer` 的闸门读 `desc().descriptorSlots`
  // 原始声明（vulkan_command.cpp:1110），不读管线内部合并后的表 ——
  // 不在这里声明就绑不上，报"当前管线没有声明命名槽位表"。
  // 与 stroke_ribbon_pipeline_desc 同一口径，不另造真值。
  {
    auto slots = mbres::reflect::make_descriptor_slots(
        mbres::reflect::EntryKey{"scene", vs_entry, "vertex"});
    if (!slots.ok()) {
      std::fprintf(stderr, "[msaa] 反射产出 %s 描述符槽位失败: %s\n", vs_entry,
                   slots.status().message.c_str());
      std::abort();
    }
    d.descriptorSlots = slots.take();
    d.sampled_texture_slots = 0;
  }
  return d;
}

// stroke_ribbon 管线：屏幕空间、预乘 alpha、无深度、双面。
// 与 l3_cli 的 stroke_pipeline_desc() 逐字段一致。
inline mbres::PipelineDesc stroke_ribbon_pipeline_desc(u32 samples, const unsigned char* vs,
                                                           std::size_t vs_size,
                                                           const unsigned char* fs,
                                                           std::size_t fs_size) {
  namespace res = ::magicblocks::resources;
  mbres::PipelineDesc d;
  // 顶点布局来自 reflection + StrokeVertex 的字段台账（t52-D6），不再手抄。
  {
    const auto binding = mbres::reflect::cpu_vertex_binding<mbp::StrokeVertex>(
        "primitives::StrokeVertex", mbp::kStrokeVertexFields, 0);
    auto bound = mbres::reflect::bind_cpu_vertex_stream(
        mbres::reflect::EntryKey{"overlay", "strokeRibbonVS", "vertex"}, binding);
    if (!bound.ok()) {
      std::fprintf(stderr, "[msaa] stroke_ribbon 顶点布局对账失败: %s\n",
                   bound.status().message.c_str());
      std::abort();
    }
    mbres::VertexInputBinding vb;
    vb.binding = bound.value().binding;
    vb.stride = bound.value().stride;
    vb.instanced = bound.value().instanced;
    d.vertexLayout.bindings.push_back(vb);
    d.vertexLayout.attributes = bound.value().attributes;
    d.vertexLayout.reflected = true;
  }
  mbres::ShaderModule v;
  v.stage = mbres::ShaderStage::Vertex;
  v.spirv = vs;
  v.size_bytes = vs_size;
  // 本 helper 只服务 stroke_ribbon 那一对 shader，symbol 写死是安全的；
  // 换 shader 忘改会在反射表里查不到 → build_graphics fail-loud。
  v.entry_point = mbres::reflect::entry_point_name_for_symbol("kStrokeRibbonVS");
  d.stages.push_back(v);
  mbres::ShaderModule f;
  f.stage = mbres::ShaderStage::Fragment;
  f.spirv = fs;
  f.size_bytes = fs_size;
  f.entry_point = mbres::reflect::entry_point_name_for_symbol("kStrokeRibbonFS");
  d.stages.push_back(f);

  d.blend.enabled = true;
  d.blend.src_color = mbres::BlendFactor::One;
  d.blend.dst_color = mbres::BlendFactor::OneMinusSrcAlpha;
  d.blend.src_alpha = mbres::BlendFactor::One;
  d.blend.dst_alpha = mbres::BlendFactor::OneMinusSrcAlpha;
  d.depth.depthTest = false;
  d.depth.depthWrite = false;
  d.raster.cull = mbres::CullMode::None;
  d.samples = samples > 1 ? samples : 1u;
  d.primitive = mbres::PrimitiveType::TriangleList;
  // 描述符槽位来自反射（t34 B：strokeRibbonVSpc 是 binding 0 的 16B UBO）。
  //
  // `ICommandList::bind_uniform_buffer` 的闸门读 `desc().descriptorSlots`
  // 原始声明（vulkan_command.cpp:1110），不读管线内部合并后的表 ——
  // 不在这里声明就绑不上，报"当前管线没有声明命名槽位表"。
  {
    auto slots = mbres::reflect::make_descriptor_slots(
        mbres::reflect::EntryKey{"overlay", "strokeRibbonVS", "vertex"});
    if (!slots.ok()) {
      std::fprintf(stderr, "[msaa] 反射产出 strokeRibbonVS 描述符槽位失败: %s\n",
                   slots.status().message.c_str());
      std::abort();
    }
    d.descriptorSlots = slots.take();
    d.sampled_texture_slots = 0;
  }
  return d;
}

// 纯色填充管线（自造，**不属于**既有三条管线；L1 层用例用它把
// "边沿 AA 是否生效"与 L3 的光照/混合/深度全部解耦）。
inline mbres::PipelineDesc solid_ndc_pipeline_desc(u32 samples, const unsigned char* vs,
                                                       std::size_t vs_size,
                                                       const unsigned char* fs,
                                                       std::size_t fs_size,
                                                       mbres::Format color_format =
                                                           mbres::Format::RGBA8_UNORM) {
  namespace res = ::magicblocks::resources;
  mbres::PipelineDesc d;
  // 顶点布局来自 reflection（pixelRegressionVS 的顶点流）+ NdcVertex 的字段台账
  // （t52-D6），不再手抄 stride/format/offset。
  {
    const auto binding = mbres::reflect::cpu_vertex_binding<NdcVertex>(
        "msaa_test::NdcVertex", kTestNdcVertexFields, 0);
    auto bound = mbres::reflect::bind_cpu_vertex_stream(
        mbres::reflect::EntryKey{"debug", "pixelRegressionVS", "vertex"}, binding);
    if (!bound.ok()) {
      std::fprintf(stderr, "[msaa] solid_ndc 顶点布局对账失败: %s\n",
                   bound.status().message.c_str());
      std::abort();
    }
    mbres::VertexInputBinding vb;
    vb.binding = bound.value().binding;
    vb.stride = bound.value().stride;
    vb.instanced = bound.value().instanced;
    d.vertexLayout.bindings.push_back(vb);
    d.vertexLayout.attributes = bound.value().attributes;
    d.vertexLayout.reflected = true;
  }
  mbres::ShaderModule v;
  v.stage = mbres::ShaderStage::Vertex;
  v.spirv = vs;
  v.size_bytes = vs_size;
  // 本 helper 只服务 pixel_regression 那一对 shader（几何按顶点属性现算的全屏图元）。
  v.entry_point = mbres::reflect::entry_point_name_for_symbol("kPixelRegressionVS");
  d.stages.push_back(v);
  mbres::ShaderModule f;
  f.stage = mbres::ShaderStage::Fragment;
  f.spirv = fs;
  f.size_bytes = fs_size;
  f.entry_point = mbres::reflect::entry_point_name_for_symbol("kPixelRegressionFS");
  d.stages.push_back(f);
  d.blend.enabled = false;
  d.depth.depthTest = false;
  d.depth.depthWrite = false;
  d.raster.cull = mbres::CullMode::None;
  d.samples = samples > 1 ? samples : 1u;
  d.primitive = mbres::PrimitiveType::TriangleList;
  // pixel_regression 这一对入口没有 push 块（顶点的 NDC 全部来自顶点属性），
  // 但仍然按反射取值而不是写死 0：口径一致，且哪天块变了会自己跟上。
  d.push_constant_bytes = max_push_constant_bytes(d);
  // 颜色附件格式必须与**实际要画进去的那张图**逐位一致。
  //
  // 漏掉这一项时 d.attachment.color_format 停在默认的 RGBA8_UNORM，而交换链
  // 在多数 Windows 驱动上给的是 BGRA8_UNORM，于是验证层每次 vkCmdDraw 都报：
  //   "pColorAttachments[0].format (VK_FORMAT_B8G8R8A8_UNORM) !=
  //    pAttachments[0].format (VK_FORMAT_R8G8B8A8_UNORM)"
  //   VUID-vkCmdDraw-renderPass-02684
  // 这类错误**不产生断言失败**（图仍然画得出来，只是通道顺序反了），所以
  // 用例会 PASSED 却每帧带 ERROR —— 必须由 vk-ERROR == 0 的门控兜住。
  d.attachment.color_format = color_format;
  return d;
}

// ---------------------------------------------------------------- 斜边的 CPU 参考几何
//
// 「几何覆盖率」是本用例族**最硬的判据**：它完全不看颜色。
//
//   每个像素 4x4 子采样点，点在三角形内 → 该点在理想光栅下会被覆盖。
//   真实 MSAA-Nx 的覆盖率应当落在两个数之间：
//     miss = 全部子点都在三角形外的像素数（1 采样光栅在这种像素上可能盖到一点）
//     hit  = 全部子点都在三角形内的像素数
//   于是：hit ≤ 覆盖率 ≤ hit + miss。
//
// 为什么这条比"过渡像素数"更可靠：
//   - 1x 光栅的像素中心命中规则会让覆盖率出现**系统性偏差**（视三角形走向而定，
//     可以是偏大也可以是偏小），单看"1x vs 4x 谁多"会误判；
//   - 理想 Nx 覆盖率的偏差只来自 4x4 子点与驱动的真实采样位置不同（约 1% 量级），
//     与「1x 规则光栅」的偏差不是一个数量级。
struct CoverageBand {
  std::size_t hit_full = 0;   // 全部子点在内部
  std::size_t miss_full = 0;  // 全部子点在外部
  std::size_t partial = 0;    // 部分子点在内部
};

struct Vec2f {
  float x = 0.0f;
  float y = 0.0f;
};

inline float tri_edge(const Vec2f& a, const Vec2f& b, float px, float py) {
  return (b.x - a.x) * (py - a.y) - (b.y - a.y) * (px - a.x);
}

// NDC（y 向上）→ 像素中心（y 向下，原点左上），与 readback_rgba8 的行序契约一致。
inline Vec2f ndc_to_pixel_center(const NdcVertex& v, u32 w, u32 h) {
  return Vec2f{(v.x + 1.0f) * 0.5f * static_cast<float>(w),
               (1.0f - v.y) * 0.5f * static_cast<float>(h)};
}

// 4x4 子采样格的中心偏移（[0.125, 0.375, 0.625, 0.875] 的相对位置）。
inline const float* sub_sample_offsets() {
  static const float kOff[4] = {0.125f, 0.375f, 0.625f, 0.875f};
  return kOff;
}

inline CoverageBand compute_coverage_band(const std::vector<NdcVertex>& tri_ndc, u32 w, u32 h) {
  CoverageBand band;
  if (tri_ndc.size() < 3) return band;
  const Vec2f p0 = ndc_to_pixel_center(tri_ndc[0], w, h);
  const Vec2f p1 = ndc_to_pixel_center(tri_ndc[1], w, h);
  const Vec2f p2 = ndc_to_pixel_center(tri_ndc[2], w, h);
  const float* off = sub_sample_offsets();
  for (u32 y = 0; y < h; ++y) {
    for (u32 x = 0; x < w; ++x) {
      int inside = 0;
      for (int sy = 0; sy < 4; ++sy) {
        for (int sx = 0; sx < 4; ++sx) {
          const float px = static_cast<float>(x) + off[sx];
          const float py = static_cast<float>(y) + off[sy];
          const float e0 = tri_edge(p0, p1, px, py);
          const float e1 = tri_edge(p1, p2, px, py);
          const float e2 = tri_edge(p2, p0, px, py);
          const bool all_pos = e0 >= 0.0f && e1 >= 0.0f && e2 >= 0.0f;
          const bool all_neg = e0 <= 0.0f && e1 <= 0.0f && e2 <= 0.0f;
          if (all_pos || all_neg) ++inside;
        }
      }
      if (inside == 16) {
        ++band.hit_full;
      } else if (inside == 0) {
        ++band.miss_full;
      } else {
        ++band.partial;
      }
    }
  }
  return band;
}

// ---------------------------------------------------------------- 像素统计
//
// 「覆盖率」= 非背景像素数 / 总像素数。
//
// 判据口径：**只看"是不是背景色"**（每个通道与清屏色相差 > tol）。
// 不要求"是不是前景色"，因为 L3 的光照会让同一个三角形出现很多亮度，
// 但它们**全都不是背景色**；这样统计口径对光照完全免疫。

inline bool px_is_background(const std::uint8_t* p, float br, float bg, float bb, int tol) {
  const int tr = static_cast<int>(br * 255.0f + 0.5f);
  const int tg = static_cast<int>(bg * 255.0f + 0.5f);
  const int tb = static_cast<int>(bb * 255.0f + 0.5f);
  return std::abs(static_cast<int>(p[0]) - tr) <= tol &&
         std::abs(static_cast<int>(p[1]) - tg) <= tol &&
         std::abs(static_cast<int>(p[2]) - tb) <= tol;
}

// 覆盖率按"像素被覆盖了多少"的连续口径算：
//   完全背景 = 0，非背景 = 1。1x 时每个像素非 0 即 1；4x 时边沿像素的
//   混合值仍然是非背景，所以覆盖率分母一致、只反映"哪些像素被碰到了"。
inline double coverage_ratio(const std::vector<std::uint8_t>& px, float br, float bg, float bb,
                             int tol) {
  if (px.empty()) return 0.0;
  std::size_t covered = 0;
  for (std::size_t i = 0; i + 3 < px.size(); i += 4) {
    if (!px_is_background(&px[i], br, bg, bb, tol)) ++covered;
  }
  return static_cast<double>(covered) / static_cast<double>(px.size() / 4u);
}

inline std::size_t count_unique_colors(const std::vector<std::uint8_t>& px) {
  std::vector<std::uint32_t> seen;
  seen.reserve(px.size() / 4u);
  for (std::size_t i = 0; i + 3 < px.size(); i += 4) {
    seen.push_back((static_cast<std::uint32_t>(px[i]) << 16) |
                   (static_cast<std::uint32_t>(px[i + 1]) << 8) |
                   static_cast<std::uint32_t>(px[i + 2]));
  }
  std::sort(seen.begin(), seen.end());
  seen.erase(std::unique(seen.begin(), seen.end()), seen.end());
  return seen.size();
}

// 两张图逐字节是否相同（"MSAA 到底有没有改变像素"的最直接证据）。
inline bool identical_pixels(const std::vector<std::uint8_t>& a,
                             const std::vector<std::uint8_t>& b) {
  return a == b;
}

inline std::size_t differing_pixel_count(const std::vector<std::uint8_t>& a,
                                         const std::vector<std::uint8_t>& b) {
  if (a.size() != b.size()) return static_cast<std::size_t>(-1);
  std::size_t n = 0;
  for (std::size_t i = 0; i + 3 < a.size(); i += 4) {
    if (a[i] != b[i] || a[i + 1] != b[i + 1] || a[i + 2] != b[i + 2]) ++n;
  }
  return n;
}

// ---------------------------------------------------------------- 诊断文本

// 一行把 1x 与 Nx 的全部指标摊开。失败时由调用方塞进断言消息。
inline std::string describe_pair(const char* what, u32 base_samples, u32 msaa_samples,
                                 double cov_base, double cov_msaa, std::size_t uniq_base,
                                 std::size_t uniq_msaa, std::size_t differing) {
  char buf[768];
  std::snprintf(buf, sizeof(buf),
                "\n  [%s] 像素诊断（真实设备 + 真实提交 + 真实读回）\n"
                "    覆盖率:   %ux=%.4f  %ux=%.4f   (%.4f - %.4f = %+.4f)\n"
                "    唯一色数: %ux=%zu    %ux=%zu    (%+lld)\n"
                "    差异像素: %zu / 总像素（两档输出是否逐字节相同: %s）\n"
                "    判据: MSAA 必须让边沿出现过渡色 —— 唯一色数↑ 且 覆盖率↑ 且 输出不同。",
                what, static_cast<unsigned>(base_samples), cov_base,
                static_cast<unsigned>(msaa_samples), cov_msaa, cov_msaa, cov_base,
                cov_msaa - cov_base, static_cast<unsigned>(base_samples), uniq_base,
                static_cast<unsigned>(msaa_samples), uniq_msaa,
                static_cast<long long>(uniq_msaa) - static_cast<long long>(uniq_base), differing,
                differing == 0 ? "是（MSAA 完全没生效！）" : "否");
  return std::string(buf);
}

// ---------------------------------------------------------------- 失败时转储 PNG
//
// 设了 MB_MSAA_DUMP_DIR 就把 1x/Nx 两张图写成 .bmp（不依赖 image_io，测试不引入额外依赖），
// 方便失败时用画图软件人肉对比。设置环境变量即可，默认不写盘。

inline bool dump_bmp(const std::string& path, const std::vector<std::uint8_t>& rgba, u32 w, u32 h) {
  std::FILE* f = std::fopen(path.c_str(), "wb");
  if (f == nullptr) return false;
  const std::uint32_t row = (w * 4u);
  const std::uint32_t image_size = row * h;
  const std::uint32_t file_size = 54u + image_size;
  std::uint8_t header[54] = {0};
  header[0] = 'B';
  header[1] = 'M';
  std::memcpy(&header[2], &file_size, 4);
  const std::uint32_t off = 54;
  std::memcpy(&header[10], &off, 4);
  const std::uint32_t dib = 40;
  std::memcpy(&header[14], &dib, 4);
  std::memcpy(&header[18], &w, 4);
  std::memcpy(&header[22], &h, 4);
  const std::uint16_t planes = 1;
  std::memcpy(&header[26], &planes, 2);
  const std::uint16_t bpp = 32;
  std::memcpy(&header[28], &bpp, 2);
  std::memcpy(&header[34], &image_size, 4);
  std::fwrite(header, 1, sizeof(header), f);
  // BMP 行序自下而上；RGBA→BGRA。
  for (std::int32_t y = static_cast<std::int32_t>(h) - 1; y >= 0; --y) {
    for (u32 x = 0; x < w; ++x) {
      const std::size_t i = (static_cast<std::size_t>(y) * w + x) * 4u;
      std::uint8_t bgra[4] = {rgba[i + 2], rgba[i + 1], rgba[i + 0], rgba[i + 3]};
      std::fwrite(bgra, 1, 4, f);
    }
  }
  std::fclose(f);
  return true;
}

// 若设置了 MB_MSAA_DUMP_DIR，把一对图写盘并返回写到的目录（否则返回空串）。
inline std::string maybe_dump(const char* tag, const std::vector<std::uint8_t>& base,
                              const std::vector<std::uint8_t>& msaa, u32 w, u32 h) {
  const char* dir = std::getenv("MB_MSAA_DUMP_DIR");
  if (dir == nullptr || dir[0] == '\0') return std::string();
  const std::string d(dir);
  std::string out = d + "/" + tag + "_1x.bmp";
  dump_bmp(out, base, w, h);
  out = d + "/" + tag + "_msaa.bmp";
  dump_bmp(out, msaa, w, h);
  char buf[512];
  std::snprintf(buf, sizeof(buf), "\n    已转储: %s\\%s_1x.bmp 与 %s_msaa.bmp", dir, tag, tag);
  return std::string(buf);
}

}  // namespace mb_msaa




