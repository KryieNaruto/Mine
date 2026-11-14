// MagicBlocks —— L1 t2:Shader 抽象(描述 + 创建 + 查询)的验收用例
//
// ============================================================================
// 这份用例守什么
// ============================================================================
//
// 背景:调用方(L2/L3/UI)此前要建一条管线,必须自己拼 VkPipelineLayout /
// VkDescriptorSetLayout / VkPipeline —— 而且历史上**只建了 set layout、从来没分配
// VkDescriptorSet**(vulkan_pipeline.cpp 的 create_descriptor_objects 一带)。
// 症状是"纹理绑不上去、采样出来全黑",校验层只报 set 未绑定。
//
// t2 把这三件套收进 resources::IShaderProgram:描述(ShaderProgramDesc)→
// 创建(create_shader_program)→ 查询(PipelineQuery / ProgramPlan),上层不见 Vk*。
//
// 三条不变量各自对应一次真实事故,所以这里逐条钉死:
//
//   R1 / 创建路径**零** waitidle
//       管线创建与在飞的 N 帧并行是安全的 —— 新管线最早在第 N+1 帧被用上。
//       若为了实现方便在创建路径加一道"等全部帧完成",每换一次材质就整帧卡住。
//       本文件不测"没调用 waitidle"(那是时序否定命题),测的是它的**可观测后果**:
//       建完管线后帧环的 frame_index 没有被推进、槽位仍可 wait —— 说明没有额外的
//       全设备同步点被人塞进来,创建是**旁路**动作。
//
//   R2 / 环数 ∈ {2,3},且**绝不为 1**
//       "只有 1 帧在飞"是这套代码里最贵的隐含假设:一份描述符集被 GPU 读着的时候
//       被 CPU 改写,表现为"偶发一帧串色",不报错、不可复现。所以:
//         * plan_shader_program 对 ring=0/1/4 必须**拒绝**;
//         * 合法描述在设备态建出来的 query().ring_slots 必须等于
//           frame_sync()->in_flight_count(),且 >= 2;
//         * descriptor_ring_writable(slot) 对 slot >= ring_slots 必须为 false
//           (越界写 = 改写别的帧正在用的那一份)。
//
//   R3 / has_depth 恒为 false
//       TargetDesc::with_depth 的默认值是 **true**(device/types.h:135)。
//       目标带深度而管线不带 ⇒ 每条 vkCmdDraw 都是 VUID-vkCmdDraw-renderPass-02684,
//       **而像素断言照样绿**。所以这里是硬拒绝 + 可查询位 + check_target 三处同口径:
//         * validate/plan 见 attachments.has_depth=true → Unsupported;
//         * query().has_depth 必须 false,且要能被断言"没被偷偷置真";
//         * check_target(带深度的目标)必须失败并指出差异是哪一项。
//
//   I1 / 参数值不进管线键
//       IPipeline::hash() 是纯函数,只认结构。push_payload_bytes 变了(材质参数变多)
//       不许换 key —— 换了就是每换一次材质重建一次管线,纯性能退化,肉眼看不见。
//
// 纯软件态(无 Vulkan 设备)覆盖校验/计划/反射构建器/键的纯函数部分;
// 设备态覆盖真实创建的环数、描述符集个数、check_target、以及"创建是旁路动作"。
#include <gtest/gtest.h>

#include <cstdint>
#include <cstdio>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <vector>

#include "magicblocks/device/frame_sync.h"
#include "magicblocks/device/render_device.h"
#include "magicblocks/resources/shader_program.h"
#include "magicblocks/resources/shader_reflection.h"

// 后端私有头:只为取 shader_program_hash(纯函数键,与设备无关)。
// 测试/CLI 可以用后端私有头 —— 公共面(SDK 使用方)不包含它们。
#include "backend/vulkan/vulkan_program.h"
#include "magicblocks_shaders.h"

namespace mb = magicblocks;
namespace dev = magicblocks::device;
namespace res = magicblocks::resources;

namespace {

using res::ShaderProgramDesc;
using res::ShaderStage;

// ---------------------------------------------------------------- 设备前置

dev::DeviceDesc sw_desc() {
  dev::DeviceDesc d;
  d.app_name = "MagicBlocks L1 ShaderProgram Test";
  d.require_software_rasterizer = true;
  return d;
}

bool is_software_name(const std::string& n) {
  return n.find("SwiftShader") != std::string::npos || n.find("llvmpipe") != std::string::npos ||
         n.find("lavapipe") != std::string::npos;
}

// 与 magicblocks_test.cpp 的 require_sw_device 同口径:缺软件光栅 **失败**,
// 不允许回退到物理 GPU 后假装测过。
std::unique_ptr<dev::IRenderDevice> require_sw_device(dev::u32 in_flight = 3) {
  dev::DeviceDesc d = sw_desc();
  d.in_flight_frames = in_flight;
  auto r = dev::create_render_device(d);
  if (!r.ok()) {
    ADD_FAILURE() << "创建设备失败: " << r.message();
    return nullptr;
  }
  std::unique_ptr<dev::IRenderDevice> out = r.take();
  if (!is_software_name(out->caps().device_name)) {
    ADD_FAILURE() << "要求软件光栅设备,实际 deviceName=\"" << out->caps().device_name
                  << "\"(不允许回退物理 GPU)";
    return nullptr;
  }
  return out;
}

// ---------------------------------------------------------------- 描述构造

// l3Scene(VS: 两条顶点流 + 128B push / FS: 无)。这是 L3 场景绘制的最小真实形态。
//
// 顶点流**必须**来自反射:手写 stride/location 是 2026-11-14
// "实例流整体从 4 平移到 8、零报错空图"的成因,validate 也拒绝 reflected=false。
res::DeclaredVertexStreams scene_streams() {
  auto s = res::make_declared_vertex_streams("scene", "l3SceneVS", "vertex");
  if (!s.ok()) {
    std::fprintf(stderr, "[MB][l1_shader_program_test] 反射产出 l3SceneVS 顶点流失败: %s\n",
                 s.status().message.c_str());
    ADD_FAILURE() << "反射产出 l3SceneVS 顶点流失败: " << s.status().message;
    return res::DeclaredVertexStreams{};
  }
  return s.value();
}

ShaderProgramDesc scene_desc() {
  ShaderProgramDesc d;
  d.name = "scene";
  d.entries = {{ShaderStage::Vertex, "l3SceneVS"}, {ShaderStage::Fragment, "l3SceneFS"}};
  d.vertex_streams = scene_streams();
  d.attachments.color_format = dev::Format::RGBA8_UNORM;
  d.attachments.samples = 1;
  d.attachments.has_depth = false;
  return d;
}

// pbr(VS 112B push / FS 7 个采样槽 + 112B push):带描述符集的真实形态。
ShaderProgramDesc pbr_desc() {
  ShaderProgramDesc d;
  d.name = "pbr";
  d.entries = {{ShaderStage::Vertex, "pbrSceneVS"}, {ShaderStage::Fragment, "pbrSceneFS"}};
  d.vertex_streams = res::make_declared_vertex_streams("pbr", "pbrSceneVS", "vertex").value();
  // ★ 必须是**整条管线**的表(所有入口的并集),不是单入口的表。
  //   pbr 的 7 个采样槽全在 FS,但 layout 要覆盖管线的全部阶段 —— 而且这条
  //   照抄单入口的写法正是 07988/07991 那族 VUID 的温床(见 make_declared_descriptors 注释)。
  auto slots = res::make_declared_descriptors("pbr", d.entries);
  if (slots.ok()) d.descriptors = slots.value();
  d.descriptors_ring = res::RingMode::PerFrame;
  d.attachments.color_format = dev::Format::RGBA8_UNORM;
  d.attachments.samples = 1;
  d.attachments.has_depth = false;
  return d;
}

ShaderProgramDesc ui_desc() {
  ShaderProgramDesc d;
  d.name = "overlay";
  d.entries = {{ShaderStage::Vertex, "uiOverlayVS"}, {ShaderStage::Fragment, "uiOverlayFS"}};
  d.vertex_streams = res::make_declared_vertex_streams("overlay", "uiOverlayVS", "vertex").value();
  // uiOverlayVS 的 UI 实例数据走 SSBO(binding 0 / STORAGE_BUFFER)。不声明它,
  // vkCreateGraphicsPipelines 照样返回成功,只有校验层报 07988、画面上 UI 是空的。
  auto slots = res::make_declared_descriptors("overlay", d.entries);
  if (slots.ok()) d.descriptors = slots.value();
  d.descriptors_ring = res::RingMode::PerFrame;
  d.blend.enabled = true;
  d.blend.src_color = res::BlendFactor::SrcAlpha;
  d.blend.dst_color = res::BlendFactor::OneMinusSrcAlpha;
  d.attachments.color_format = dev::Format::RGBA8_UNORM;
  d.attachments.samples = 1;
  d.attachments.has_depth = false;
  return d;
}

}  // namespace

// ============================================================================
// 1. 描述校验:每条拒绝都必须是**明确原因**
// ============================================================================
//
// D8「不降级」:非法描述绝不静默变成一条"差不多能用"的管线。

TEST(L1ShaderProgramValidate, AcceptsReflectedSceneDesc) {
  ShaderProgramDesc d = scene_desc();
  ASSERT_TRUE(res::validate_shader_program_desc(d).ok())
      << res::validate_shader_program_desc(d).message;
  EXPECT_FALSE(d.compute());
  EXPECT_EQ(d.declared_texture_slots(), 0u) << "l3Scene 不声明采样纹理";
}

TEST(L1ShaderProgramValidate, RejectsEmptyAndDuplicateStages) {
  ShaderProgramDesc d = scene_desc();
  d.entries.clear();
  dev::Status s = res::validate_shader_program_desc(d);
  EXPECT_FALSE(s.ok());
  EXPECT_EQ(s.code, dev::StatusCode::InvalidArgument) << s.message;

  // 同阶段登记两次:后一条会覆盖前一条,建出来的管线少一个阶段 —— 必须拒绝。
  ShaderProgramDesc dup = scene_desc();
  dup.entries = {{ShaderStage::Vertex, "l3SceneVS"}, {ShaderStage::Vertex, "l3SceneTexturedVS"}};
  dev::Status s2 = res::validate_shader_program_desc(dup);
  EXPECT_FALSE(s2.ok());
  EXPECT_NE(s2.message.find("重复"), std::string::npos) << s2.message;
}

TEST(L1ShaderProgramValidate, RejectsMainOrEmptyEntryPoint) {
  // Slang 多入口模块的 OpEntryPoint 叫 l3SceneVS 这种名字。传 "main" 会被校验层
  // 判 VUID-VkPipelineShaderStageCreateInfo-pName-00707,而错误在管线创建时才炸。
  ShaderProgramDesc d = scene_desc();
  d.entries[0].entry_point = "main";
  dev::Status s = res::validate_shader_program_desc(d);
  EXPECT_FALSE(s.ok());
  EXPECT_NE(s.message.find("main"), std::string::npos) << s.message;
  EXPECT_NE(s.message.find("00707"), std::string::npos) << "错误信息要指向真实 VUID: " << s.message;

  ShaderProgramDesc e = scene_desc();
  e.entries[1].entry_point.clear();
  dev::Status s2 = res::validate_shader_program_desc(e);
  EXPECT_FALSE(s2.ok());
  EXPECT_NE(s2.message.find("入口名为空"), std::string::npos) << s2.message;
}

TEST(L1ShaderProgramValidate, RejectsEntryNotInReflection) {
  ShaderProgramDesc d = scene_desc();
  d.entries[0].entry_point = "noSuchEntryVS";
  dev::Status s = res::validate_shader_program_desc(d);
  EXPECT_FALSE(s.ok());
  EXPECT_NE(s.message.find("noSuchEntryVS"), std::string::npos) << s.message;
}

TEST(L1ShaderProgramValidate, RejectsComputeMixedWithGraphics) {
  ShaderProgramDesc d = scene_desc();
  d.entries.push_back({ShaderStage::Compute, "l3SceneFS"});  // 借一个存在的名字
  dev::Status s = res::validate_shader_program_desc(d);
  EXPECT_FALSE(s.ok());
  EXPECT_NE(s.message.find("compute"), std::string::npos) << s.message;
}

TEST(L1ShaderProgramValidate, RejectsHandWrittenVertexStreams) {
  // 手写布局是那条"实例流整体从 4 平移到 8"事故的成因。reflected=false ⇒ 拒绝。
  ShaderProgramDesc d = scene_desc();
  d.vertex_streams.reflected = false;
  dev::Status s = res::validate_shader_program_desc(d);
  EXPECT_FALSE(s.ok());
  EXPECT_NE(s.message.find("反射"), std::string::npos) << s.message;
}

TEST(L1ShaderProgramValidate, RejectsNonZeroDescriptorSet) {
  // L1 只建 set=0。出现别的 set 说明按多集合写了描述 —— 明确报错,不静默塞进 set0。
  ShaderProgramDesc d = scene_desc();
  res::DescriptorSlot s0{};
  s0.set = 1;
  s0.binding = 0;
  s0.kind = res::DescriptorKind::Texture2D;
  s0.stage_mask = res::kDescriptorStageFragment;
  d.descriptors = {s0};
  dev::Status st = res::validate_shader_program_desc(d);
  EXPECT_FALSE(st.ok());
  EXPECT_EQ(st.code, dev::StatusCode::Unsupported) << st.message;
  EXPECT_NE(st.message.find("set=1"), std::string::npos) << st.message;
}

TEST(L1ShaderProgramValidate, RejectsHalfFilledParameterBlock) {
  // 半填状态:调用方以为宣告了参数块,后端按 has_parameter_buffer=false 不建 ——
  // 症状是"参数读了但没生效"。
  //
  // ★ 判据只有 stride_bytes。ParameterBlockDesc::stage_mask 的默认值是
  //   kDescriptorStageFragment,所以**没有**声明参数块的描述身上它也非 0 ——
  //   把 stage_mask 当半填证据会让每一条正常描述都被拒。
  ShaderProgramDesc d = scene_desc();
  d.has_parameter_buffer = false;
  d.parameter_buffer.stride_bytes = 64;
  dev::Status half = res::validate_shader_program_desc(d);
  EXPECT_FALSE(half.ok());
  EXPECT_NE(half.message.find("stride_bytes"), std::string::npos) << half.message;

  // 默认构造(没碰过 parameter_buffer)必须是合法的。
  ShaderProgramDesc untouched = scene_desc();
  EXPECT_TRUE(res::validate_shader_program_desc(untouched).ok())
      << res::validate_shader_program_desc(untouched).message;
  EXPECT_NE(untouched.parameter_buffer.stage_mask, 0u) << "默认 stage_mask 非 0 是既有契约";

  // 声明了但 stride 为 0 / 非 4 倍数 / 没有阶段能读 → 都要拒。
  ShaderProgramDesc z = scene_desc();
  z.has_parameter_buffer = true;
  z.parameter_buffer.stride_bytes = 0;
  EXPECT_FALSE(res::validate_shader_program_desc(z).ok());

  ShaderProgramDesc n4 = scene_desc();
  n4.has_parameter_buffer = true;
  n4.parameter_buffer.stride_bytes = 62;
  EXPECT_FALSE(res::validate_shader_program_desc(n4).ok());

  ShaderProgramDesc nomask = scene_desc();
  nomask.has_parameter_buffer = true;
  nomask.parameter_buffer.stride_bytes = 64;
  nomask.parameter_buffer.stage_mask = 0;
  EXPECT_FALSE(res::validate_shader_program_desc(nomask).ok());

  // 合法形态:stride 是 4 的倍数且有阶段位。
  ShaderProgramDesc good = scene_desc();
  good.has_parameter_buffer = true;
  good.parameter_buffer.stride_bytes = 64;
  good.parameter_buffer.stage_mask = res::kDescriptorStageFragment;
  EXPECT_TRUE(res::validate_shader_program_desc(good).ok())
      << res::validate_shader_program_desc(good).message;
}

TEST(L1ShaderProgramValidate, RejectsPushPayloadNotMultipleOfFour) {
  ShaderProgramDesc d = scene_desc();
  d.push_payload_bytes = 130;
  dev::Status s = res::validate_shader_program_desc(d);
  EXPECT_FALSE(s.ok());
  EXPECT_NE(s.message.find("4 的倍数"), std::string::npos) << s.message;
}

// ---------------------------------------------------------------------------
// R3:带深度一律 Unsupported
// ---------------------------------------------------------------------------
//
// ★ 这里必须**显式**写 has_depth = true,而不是靠"忘了关默认值"。
//   TargetDesc::with_depth 默认 true(device/types.h:135),而 AttachmentShape 在
//   pipeline.h 里默认 false —— 两者默认值相反,正是这条用例存在的理由。
TEST(L1ShaderProgramRejectsDepth, HasDepthIsUnsupportedAndMessageExplainsWhy) {
  ShaderProgramDesc d = scene_desc();
  d.attachments.has_depth = true;
  dev::Status s = res::validate_shader_program_desc(d);
  ASSERT_FALSE(s.ok()) << "带深度的描述必须被拒 —— 否则 vkCmdDraw 全是 renderPass-02684";
  EXPECT_EQ(s.code, dev::StatusCode::Unsupported);
  EXPECT_NE(s.message.find("02684"), std::string::npos)
      << "错误信息要指出后果(像素断言照样绿的静默丢弃): " << s.message;

  // 计划路径同口径(不能"validate 拒了但 plan 放行")。
  dev::DeviceCaps caps{};
  auto p = res::plan_shader_program(d, caps);
  EXPECT_FALSE(p.ok());
  EXPECT_EQ(p.status().code, dev::StatusCode::Unsupported);
}

TEST(L1ShaderProgramRejectsDepth, HasDepthFalseWithFillDepthFormatIsStillAccepted) {
  // 不带深度附件时,深度**格式**只是个未被使用的字段(设备帧提交按 has_depth 决定
  // 是否建深度图)。不该因为调用方顺手填了一个深度格式就被拒 —— 那会让人以为
  // "必须填 Unknown",而真正的判据是 has_depth。
  ShaderProgramDesc d = scene_desc();
  d.attachments.has_depth = false;
  d.attachments.depth_format = dev::Format::D32_SFLOAT;
  EXPECT_TRUE(res::validate_shader_program_desc(d).ok())
      << res::validate_shader_program_desc(d).message;
}

TEST(L1ShaderProgramRejectsDepth, RejectsZeroOrNonPowerOfTwoSamples) {
  ShaderProgramDesc d = scene_desc();
  d.attachments.samples = 0;
  EXPECT_EQ(res::validate_shader_program_desc(d).code, dev::StatusCode::Unsupported);

  d.attachments.samples = 3;  // 非 2 的幂
  EXPECT_EQ(res::validate_shader_program_desc(d).code, dev::StatusCode::Unsupported);

  d.attachments.samples = 4;  // 合法档位
  EXPECT_TRUE(res::validate_shader_program_desc(d).ok());
}

TEST(L1ShaderProgramRejectsDepth, RejectsUnknownColorFormat) {
  ShaderProgramDesc d = scene_desc();
  d.attachments.color_format = dev::Format::Unknown;
  dev::Status s = res::validate_shader_program_desc(d);
  EXPECT_FALSE(s.ok());
  EXPECT_NE(s.message.find("color_format"), std::string::npos) << s.message;
}

// ============================================================================
// 2. 计划:纯函数预测(建管线之前就能问)
// ============================================================================

TEST(L1ShaderProgramPlan, SceneHasNoDescriptorSetAndReflectedPush) {
  dev::DeviceCaps caps{};
  auto p = res::plan_shader_program(scene_desc(), caps);
  ASSERT_TRUE(p.ok()) << p.status().message;
  const res::ProgramPlan& plan = p.value();

  EXPECT_FALSE(plan.compute);
  EXPECT_EQ(plan.texture_slots, 0u);
  EXPECT_EQ(plan.descriptor_set_count, 0u) << "l3Scene 不声明采样槽 ⇒ 不建描述符集";
  // push 声明取各入口反射块的最大值:l3SceneVS=128 / l3SceneFS=0 ⇒ 128。
  EXPECT_EQ(plan.push_declared_bytes, 128u);
  EXPECT_EQ(plan.push_stage_mask, res::kDescriptorStageVertex)
      << "只有真的声明了非空 push 块的阶段才该有那一位(否则 01795)";
  EXPECT_EQ(plan.push_payload_bytes, 0u);
}

TEST(L1ShaderProgramPlan, PbrHasOneSetWithExpandedSlots) {
  dev::DeviceCaps caps{};
  auto p = res::plan_shader_program(pbr_desc(), caps);
  ASSERT_TRUE(p.ok()) << p.status().message;
  const res::ProgramPlan& plan = p.value();

  // pbrSceneFS 有 3 条绑定:辐照度 / 预滤波数组(count=5) / BRDF LUT。
  // 数组长度记在 DescriptorSlot::count 里,**不**展开成多个 binding ——
  // 展开会让 binding=1 的 descriptorCount 变回 1(VUID-...-layout-07991)。
  EXPECT_EQ(plan.texture_slots, 3u);
  EXPECT_EQ(plan.descriptor_set_count, 1u);
  // VS 与 FS 都声明 112B push ⇒ 声明 112B,阶段位是 V|F。
  EXPECT_EQ(plan.push_declared_bytes, 112u);
  EXPECT_EQ(plan.push_stage_mask, res::kDescriptorStageVertex | res::kDescriptorStageFragment);
}

// ---------------------------------------------------------------------------
// R2:环数 ∈ {2,3},绝不为 1
// ---------------------------------------------------------------------------
TEST(L1ShaderProgramPlan, RingSlotsAreTwoOrThreeAndNeverOne) {
  dev::DeviceCaps caps{};
  for (dev::u32 ring : {2u, 3u}) {
    auto p = res::plan_shader_program(pbr_desc(), caps, ring);
    ASSERT_TRUE(p.ok()) << "ring=" << ring << ": " << p.status().message;
    EXPECT_EQ(p.value().ring_slots, ring);
    EXPECT_GE(p.value().ring_slots, 2u) << "环数绝不能是 1(那是 I2 要防的隐含假设)";
  }
}

TEST(L1ShaderProgramPlan, RejectsInvalidRingSlots) {
  dev::DeviceCaps caps{};
  for (dev::u32 ring : {0u, 1u, 4u, 8u}) {
    auto p = res::plan_shader_program(scene_desc(), caps, ring);
    ASSERT_FALSE(p.ok()) << "ring=" << ring << " 应当被拒(0=设备未就绪,1=伪静态,>3=超契约)";
    EXPECT_EQ(p.status().code, dev::StatusCode::InvalidArgument) << p.status().message;
    EXPECT_NE(p.status().message.find(std::to_string(ring)), std::string::npos)
        << "错误信息要指出具体数值: " << p.status().message;
  }
}

TEST(L1ShaderProgramPlan, DefaultRingSlotsMatchesDeviceDescDefault) {
  // 两参数版用的默认值必须与 DeviceDesc 的默认 in_flight_frames 同源(3),
  // 且**不**是 1 —— 它不是"只有一帧在飞"的退路。
  EXPECT_EQ(res::default_program_ring_slots(), dev::DeviceDesc{}.in_flight_frames);
  EXPECT_EQ(res::default_program_ring_slots(), 3u);
  EXPECT_NE(res::default_program_ring_slots(), 1u);

  dev::DeviceCaps caps{};
  auto p = res::plan_shader_program(scene_desc(), caps);
  ASSERT_TRUE(p.ok()) << p.status().message;
  EXPECT_EQ(p.value().ring_slots, res::default_program_ring_slots());
}

TEST(L1ShaderProgramPlan, ParameterRingFollowsRingSlots) {
  ShaderProgramDesc d = scene_desc();
  d.has_parameter_buffer = true;
  d.parameter_buffer.stride_bytes = 64;
  d.parameter_buffer.stage_mask = res::kDescriptorStageFragment;

  dev::DeviceCaps caps{};
  for (dev::u32 ring : {2u, 3u}) {
    auto p = res::plan_shader_program(d, caps, ring);
    ASSERT_TRUE(p.ok()) << p.status().message;
    EXPECT_EQ(p.value().parameter_stride_bytes, 64u);
    // 参数块也是周期性资源:几组 in-flight 就有几段,不能是 1 段复用(见 I2)。
    EXPECT_EQ(p.value().parameter_ring_slots, ring);
    EXPECT_GE(p.value().parameter_ring_slots, 2u);
  }
}

TEST(L1ShaderProgramPlan, RejectsSamplesNotSupportedByDevice) {
  dev::DeviceCaps caps{};
  caps.supported_msaa_levels = {1, 2, 4};
  ShaderProgramDesc d = scene_desc();
  d.attachments.samples = 8;
  auto p = res::plan_shader_program(d, caps);
  ASSERT_FALSE(p.ok());
  EXPECT_EQ(p.status().code, dev::StatusCode::Unsupported) << p.status().message;

  d.attachments.samples = 4;
  EXPECT_TRUE(res::plan_shader_program(d, caps).ok());
}

TEST(L1ShaderProgramPlan, RejectsPushOverDeviceLimit) {
  // 移动端下限是 128B。要声明的量超过设备上限 ⇒ Unsupported,不许截断。
  dev::DeviceCaps caps{};
  caps.max_push_constant_size = 128;
  ShaderProgramDesc d = scene_desc();
  d.push_payload_bytes = 256;  // 合法(4 的倍数),但超过上限
  auto p = res::plan_shader_program(d, caps);
  ASSERT_FALSE(p.ok());
  EXPECT_EQ(p.status().code, dev::StatusCode::Unsupported) << p.status().message;
  EXPECT_NE(p.status().message.find("256"), std::string::npos) << p.status().message;
}

TEST(L1ShaderProgramPlan, PlanEqualityIsFieldByField) {
  // ProgramPlan 的 == 是"预测 vs 实现"对账的判据,漏一个字段就等于漏一条不变量。
  dev::DeviceCaps caps{};
  auto a = res::plan_shader_program(pbr_desc(), caps, 3);
  auto b = res::plan_shader_program(pbr_desc(), caps, 3);
  auto c = res::plan_shader_program(pbr_desc(), caps, 2);
  ASSERT_TRUE(a.ok() && b.ok() && c.ok());
  EXPECT_TRUE(a.value() == b.value()) << "同输入必须同计划";
  EXPECT_TRUE(a.value() != c.value()) << "环数不同必须被判为不同计划";

  res::ProgramPlan m = a.value();
  m.push_stage_mask = 0;
  EXPECT_TRUE(m != a.value()) << "push_stage_mask 参与比较";

  res::ProgramPlan m2 = a.value();
  m2.ring_slots = m2.ring_slots == 2u ? 3u : 2u;
  EXPECT_TRUE(m2 != a.value()) << "ring_slots 参与比较(预测与实现最关键的一项)";

  // pbr 描述没有参数块 ⇒ parameter_stride/ring 全 0。这一项也要能被区分出来。
  EXPECT_EQ(a.value().parameter_ring_slots, 0u)
      << "没声明参数块时 parameter_ring_slots 必须是 0,不能是 ring_slots";
  res::ProgramPlan m3 = a.value();
  m3.parameter_ring_slots = 2;
  EXPECT_TRUE(m3 != a.value()) << "parameter_ring_slots 参与比较";
}

// ============================================================================
// 3. 契约构建器:形状只能来自反射
// ============================================================================

TEST(L1ShaderProgramReflection, VertexStreamsComeFromReflection) {
  auto s = res::make_declared_vertex_streams("scene", "l3SceneVS", "vertex");
  ASSERT_TRUE(s.ok()) << s.status().message;
  EXPECT_TRUE(s.value().reflected);
  EXPECT_FALSE(s.value().source_entry.empty());
  EXPECT_NE(s.value().source_entry.find("l3SceneVS"), std::string::npos)
      << "来源要能指回入口: " << s.value().source_entry;

  // 两条流:流 0 逐顶点 stride 48,流 1 逐实例 stride 112。
  // 这两个数字被"实例流整体从 4 平移到 8"事故验证过 —— 只要 shader 没改就不许变。
  const res::VertexLayout& layout = s.value().layout;
  ASSERT_EQ(layout.bindings.size(), 2u);
  EXPECT_EQ(layout.bindings[0].stride, 48u);
  EXPECT_FALSE(layout.bindings[0].instanced);
  EXPECT_EQ(layout.bindings[1].stride, 112u);
  EXPECT_TRUE(layout.bindings[1].instanced);
  EXPECT_FALSE(layout.attributes.empty());
}

TEST(L1ShaderProgramReflection, ArrayBindingsKeepCountInsteadOfExpanding) {
  // ★ 数组绑定**不能**展开成多个独立 binding。
  //
  //   shader 声明 `TextureCube uPrefiltered[5] @ binding=1`;Vulkan 要求
  //   layout 里 binding=1 的 descriptorCount >= 5(否则 07991)。把它摊成
  //   binding 1..5 各 count=1,看起来"binding 号对上了",但 binding=1 只剩
  //   1 个元素 —— 校验层照样报 07991,而建管线照样返回成功。
  //   症状:采样 uPrefiltered[1..4] 得到垃圾值,画面只是暗了一点。
  auto d = res::make_declared_descriptors("pbr", "pbrSceneFS", "fragment");
  ASSERT_TRUE(d.ok()) << d.status().message;
  const std::vector<res::DescriptorSlot>& slots = d.value();

  // 3 条绑定 = 3 个槽位(不是 7):辐照度 / 预滤波数组 / BRDF LUT。
  ASSERT_EQ(slots.size(), 3u) << "一种 kind 一个槽位,数组长度记在 count 里";

  const res::DescriptorSlot* irradiance = nullptr;
  const res::DescriptorSlot* prefiltered = nullptr;
  const res::DescriptorSlot* lut = nullptr;
  for (const res::DescriptorSlot& s : slots) {
    EXPECT_EQ(s.set, 0u);
    EXPECT_EQ(s.stage_mask, res::kDescriptorStageFragment)
        << "pbrSceneFS 的采样只在 fragment 阶段可见";
    EXPECT_GE(s.count, 1u) << "count 至少 1";
    if (s.binding == 0) irradiance = &s;
    if (s.binding == 1) prefiltered = &s;
    if (s.binding == 6) lut = &s;
  }
  ASSERT_NE(irradiance, nullptr) << "binding 0(辐照度)缺失";
  ASSERT_NE(prefiltered, nullptr) << "binding 1(预滤波数组)缺失";
  ASSERT_NE(lut, nullptr) << "binding 6(BRDF LUT)缺失";

  EXPECT_EQ(irradiance->count, 1u);
  EXPECT_EQ(irradiance->kind, res::DescriptorKind::Cube);
  // ★ 这一条就是 07991 的护栏:数组长度必须是 5。
  EXPECT_EQ(prefiltered->count, 5u) << "uPrefiltered[5] 的数组长度必须原样保留";
  EXPECT_EQ(prefiltered->kind, res::DescriptorKind::Cube)
      << "5 级 roughness 是 5 张独立 cube map(ICubeMap 的 mipLevels 写死 1)";
  EXPECT_EQ(lut->count, 1u);
  EXPECT_EQ(lut->kind, res::DescriptorKind::Texture2D) << "BRDF LUT 是 2D 查找表,不是立方体";

  // 与 plan 的条目数一致(同一份真源,不许两处各算一遍)。
  dev::DeviceCaps caps{};
  auto p = res::plan_shader_program(pbr_desc(), caps, 3);
  ASSERT_TRUE(p.ok()) << p.status().message;
  EXPECT_EQ(p.value().texture_slots, static_cast<dev::u32>(slots.size()));
}

TEST(L1ShaderProgramReflection, PipelineDescriptorsMergeEveryEntry) {
  // 一条管线的 layout 必须覆盖**所有**阶段用到的绑定。单入口的表只回答一半:
  //   pbr      → 7 个采样槽全在 FS,VS 一个都没有;
  //   overlay  → SSBO 只在 VS,FS 一个都没有。
  // 拿单入口的表去建 layout,校验层报 07988 而建管线照样"成功"。
  const std::vector<res::ShaderEntry> pbr_entries = {
      {res::ShaderStage::Vertex, "pbrSceneVS"}, {res::ShaderStage::Fragment, "pbrSceneFS"}};
  auto pbr = res::make_declared_descriptors("pbr", pbr_entries);
  ASSERT_TRUE(pbr.ok()) << pbr.status().message;
  // 3 条:binding 0(辐照度 Cube[1])、1(预滤波 Cube[5])、6(BRDF LUT Texture2D[1])。
  ASSERT_EQ(pbr.value().size(), 3u);
  std::map<dev::u32, res::DescriptorSlot> pbr_by_binding;
  for (const res::DescriptorSlot& s : pbr.value()) {
    pbr_by_binding[s.binding] = s;
    EXPECT_EQ(s.stage_mask, res::kDescriptorStageFragment);
  }
  EXPECT_EQ(pbr_by_binding.count(0u), 1u);
  EXPECT_EQ(pbr_by_binding.count(1u), 1u);
  EXPECT_EQ(pbr_by_binding.count(6u), 1u);
  EXPECT_EQ(pbr_by_binding[1u].count, 5u) << "数组长度 5 必须保留(07991 的护栏)";
  EXPECT_EQ(pbr_by_binding[1u].kind, res::DescriptorKind::Cube);
  EXPECT_EQ(pbr_by_binding[6u].kind, res::DescriptorKind::Texture2D)
      << "BRDF LUT 是 2D 查找表,不是立方体";

  const std::vector<res::ShaderEntry> ov_entries = {
      {res::ShaderStage::Vertex, "uiOverlayVS"}, {res::ShaderStage::Fragment, "uiOverlayFS"}};
  auto ov = res::make_declared_descriptors("overlay", ov_entries);
  ASSERT_TRUE(ov.ok()) << ov.status().message;
  ASSERT_EQ(ov.value().size(), 1u);
  EXPECT_EQ(ov.value()[0].kind, res::DescriptorKind::StorageBuffer);
  EXPECT_EQ(ov.value()[0].binding, 0u);
  EXPECT_EQ(ov.value()[0].stage_mask, res::kDescriptorStageVertex);

  // 没有描述符的管线:两个入口都空 → 空表(合法形态,不是错误)。
  const std::vector<res::ShaderEntry> scene_entries = {
      {res::ShaderStage::Vertex, "l3SceneVS"}, {res::ShaderStage::Fragment, "l3SceneFS"}};
  auto sc = res::make_declared_descriptors("scene", scene_entries);
  ASSERT_TRUE(sc.ok()) << sc.status().message;
  EXPECT_TRUE(sc.value().empty());

  // 空 entries → 空表(validate 会另行拒绝"没有阶段的程序")。
  EXPECT_TRUE(res::make_declared_descriptors("pbr", std::vector<res::ShaderEntry>{}).ok());
}

TEST(L1ShaderProgramReflection, MergeTakesStageMaskUnionAcrossEntries) {
  // 同一 (set,binding) 被两个阶段声明时:种类必须一致,stage_mask 取并集。
  // 取交或取"后到来的那个"都会让另一阶段读到未声明绑定。
  auto fs = res::make_declared_descriptors("pbr", "pbrSceneFS", "fragment");
  ASSERT_TRUE(fs.ok()) << fs.status().message;
  const res::DescriptorSlot first = fs.value()[0];
  EXPECT_EQ(first.stage_mask, res::kDescriptorStageFragment);

  // 合并单入口表时,同一条绑定不会被重复计入(去重粒度 = (set,binding))。
  auto merged = res::make_declared_descriptors(
      "pbr", std::vector<res::ShaderEntry>{{res::ShaderStage::Fragment, "pbrSceneFS"}});
  ASSERT_TRUE(merged.ok()) << merged.status().message;
  EXPECT_EQ(merged.value().size(), fs.value().size())
      << "只有一个入口时,合并结果必须与单入口结果逐项等价";
}

TEST(L1ShaderProgramReflection, DescriptorsRejectUnknownEntry) {
  auto d = res::make_declared_descriptors("nope", "nopeFS", "fragment");
  EXPECT_FALSE(d.ok()) << "查不到的入口必须失败,不许返回空表";
}

TEST(L1ShaderProgramReflection, MakeShaderModuleForEntryIsSameSourceTriple) {
  // 符号 → 反射条目 → (SPIR-V, 字节数, OpEntryPoint 名) 三者同源。
  // 分开手抄是 pName-00707 的经典成因。
  res::ShaderModule m = res::make_shader_module_for_entry(
      "kL3SceneVS", ::magicblocks::shaders::kL3SceneVS,
      sizeof(::magicblocks::shaders::kL3SceneVS) / sizeof(std::uint32_t));
  EXPECT_NE(m.spirv, nullptr);
  EXPECT_GT(m.size_bytes, 0u);
  EXPECT_EQ(m.size_bytes % 4u, 0u) << "SPIR-V 必须是 4 字节对齐的字序列";
  EXPECT_EQ(m.size_bytes, sizeof(::magicblocks::shaders::kL3SceneVS))
      << "长度必须由字数据出来,不能手写";
  ASSERT_NE(m.entry_point, nullptr);
  EXPECT_STREQ(m.entry_point, "l3SceneVS");
  EXPECT_TRUE(m.stage == ShaderStage::Vertex);
  EXPECT_TRUE(m.valid());

  // 反射表自己也要说同一个名字(两条通路不许分叉)。
  const char* by_symbol = res::reflect::entry_point_name_for_symbol("kL3SceneVS");
  ASSERT_NE(by_symbol, nullptr);
  EXPECT_STREQ(by_symbol, m.entry_point);

  // 未登记的符号:返回空模块,**不**退回 "main"、也不返回随便一个。
  res::ShaderModule none = res::make_shader_module_for_entry(
      "kNotASymbol", ::magicblocks::shaders::kL3SceneVS, 4);
  EXPECT_EQ(none.spirv, nullptr);
  EXPECT_EQ(none.entry_point, nullptr);
  EXPECT_FALSE(none.valid());

  // 符号对、字节码空:同样失败(不许建一份指向空数据的模块)。
  EXPECT_EQ(res::make_shader_module_for_entry("kL3SceneVS", nullptr, 0).entry_point, nullptr);
  EXPECT_EQ(res::make_shader_module_for_entry(nullptr, ::magicblocks::shaders::kL3SceneVS, 4).spirv,
            nullptr);

  // 阶段也必须由反射表给出,不能按"不是 vertex 就是 fragment"猜。
  res::ShaderModule fs = res::make_shader_module_for_entry(
      "kPbrSceneFS", ::magicblocks::shaders::kPbrSceneFS,
      sizeof(::magicblocks::shaders::kPbrSceneFS) / sizeof(std::uint32_t));
  ASSERT_NE(fs.entry_point, nullptr);
  EXPECT_STREQ(fs.entry_point, "pbrSceneFS");
  EXPECT_TRUE(fs.stage == ShaderStage::Fragment);
}

// ============================================================================
// 4. I1:参数值不进管线键
// ============================================================================

TEST(L1ShaderProgramKey, PayloadChangeDoesNotChangeKey) {
  // 材质参数变多 / 相机矩阵改了 ⇒ push_payload_bytes 变 ⇒ **不许**换管线。
  // 换了就是每换一次材质重建一次管线:画面完全正常,只有管线切换次数暴涨。
  dev::DeviceCaps caps{};
  ShaderProgramDesc a = scene_desc();
  ShaderProgramDesc b = scene_desc();

  a.push_payload_bytes = 64;   // 只推 view_proj
  b.push_payload_bytes = 128;  // 推 view_proj + normal_matrix
  auto pa = res::plan_shader_program(a, caps, 3);
  auto pb = res::plan_shader_program(b, caps, 3);
  ASSERT_TRUE(pa.ok() && pb.ok());

  // 声明值不变(反射 max 已是 128,payload<=128 时不扩张)。
  EXPECT_EQ(pa.value().push_declared_bytes, pb.value().push_declared_bytes);

  const dev::u64 ka = magicblocks::backend::shader_program_hash(a, pa.value());
  const dev::u64 kb = magicblocks::backend::shader_program_hash(b, pb.value());
  ASSERT_NE(ka, 0u) << "翻译失败会返回 0;拿到 0 必须当失败处理";
  EXPECT_EQ(ka, kb) << "payload 变化改动了管线键 —— I1 被破坏(每换材质就重建管线)";

  // 名字也不进键(它只用于日志)。
  ShaderProgramDesc c = a;
  c.name = "scene-renamed";
  EXPECT_EQ(magicblocks::backend::shader_program_hash(c, pa.value()), ka);
}

TEST(L1ShaderProgramKey, StructuralChangeChangesKey) {
  dev::DeviceCaps caps{};
  ShaderProgramDesc base = scene_desc();
  auto p = res::plan_shader_program(base, caps, 3);
  ASSERT_TRUE(p.ok());
  const dev::u64 k0 = magicblocks::backend::shader_program_hash(base, p.value());
  ASSERT_NE(k0, 0u);

  // 混合状态是固定功能状态 ⇒ 必须进键。
  ShaderProgramDesc blended = base;
  blended.blend.enabled = true;
  EXPECT_NE(magicblocks::backend::shader_program_hash(blended, p.value()), k0)
      << "混合开关变了却键没变 —— 两条不同管线被当成同一条";

  // 采样数(R3 的真实生效采样数)⇒ 必须进键。
  ShaderProgramDesc msaa = base;
  msaa.attachments.samples = 4;
  EXPECT_NE(magicblocks::backend::shader_program_hash(msaa, p.value()), k0)
      << "采样数变了却键没变 —— 多采样管线会被 MSAA 目标误用";

  // 颜色格式 ⇒ 必须进键。
  ShaderProgramDesc bgra = base;
  bgra.attachments.color_format = dev::Format::BGRA8_UNORM;
  EXPECT_NE(magicblocks::backend::shader_program_hash(bgra, p.value()), k0);

  // 没带深度的管线:has_depth=false 与 base 相同 ⇒ 键相同(证明上面的差异不是噪声)。
  EXPECT_EQ(magicblocks::backend::shader_program_hash(scene_desc(), p.value()), k0);
}

TEST(L1ShaderProgramKey, HashReturnsZeroForUntranslatableDesc) {
  // 入口查不到 ⇒ 翻译失败 ⇒ 0。调用方必须当失败处理(不许把 0 当成合法键)。
  //
  // 这里刻意**手工构造** plan 而不走 plan_shader_program:那条路径会先拒掉非法描述,
  // 于是永远走不到"翻译失败"这一支,也就钉不住 shader_program_hash 的失败契约。
  ShaderProgramDesc d = scene_desc();
  d.entries[0].entry_point = "ghostEntryVS";
  res::ProgramPlan plan{};
  plan.ring_slots = 3;
  const dev::u64 k = magicblocks::backend::shader_program_hash(d, plan);
  EXPECT_EQ(k, 0u) << "翻译不出来的描述必须给出 0,不能给出一个看起来合法的键";
}

// ============================================================================
// 5. L1 公共面:没有后端接管时不降级
// ============================================================================

TEST(L1ShaderProgramCreate, RejectsInvalidDescBeforeReachingBackend) {
  auto d = require_sw_device();
  ASSERT_TRUE(d);

  // 带深度:必须在**任何**后端动作之前就被拒(R3)。
  ShaderProgramDesc depth = scene_desc();
  depth.attachments.has_depth = true;
  auto r = res::create_shader_program(*d, depth);
  ASSERT_FALSE(r.ok());
  EXPECT_EQ(r.status().code, dev::StatusCode::Unsupported) << r.status().message;

  // 入口写成 main(公共入口也要拦,不能等后端建 SPIR-V 时才炸)。
  ShaderProgramDesc main_entry = scene_desc();
  main_entry.entries[0].entry_point = "main";
  auto r2 = res::create_shader_program(*d, main_entry);
  ASSERT_FALSE(r2.ok());
  EXPECT_EQ(r2.status().code, dev::StatusCode::InvalidArgument) << r2.status().message;
}

// ============================================================================
// 6. 设备态:真实建出来的是什么
// ============================================================================

TEST(L1ShaderProgramDevice, SceneProgramBuildsWithoutDescriptorSet) {
  auto d = require_sw_device(3);
  ASSERT_TRUE(d);

  auto r = res::create_shader_program(*d, scene_desc());
  ASSERT_TRUE(r.ok()) << r.status().message;
  const res::IShaderProgram& p = *r.value();

  ASSERT_NE(p.pipeline(), nullptr) << "命令面要的是 IPipeline*(bind_pipeline)";
  EXPECT_EQ(p.pipeline_key(), p.pipeline()->hash());
  EXPECT_FALSE(p.query().compute);
  EXPECT_EQ(p.query().descriptor_set_count, 0u) << "不声明采样槽就不该建描述符集";
  EXPECT_FALSE(p.query().has_parameter_buffer);
  EXPECT_EQ(p.query().push_declared_bytes, 128u);
  EXPECT_EQ(p.query().push_stage_mask, res::kDescriptorStageVertex);

  // 描述符组不存在 ⇒ 任何槽位都不可写(不是"可写但没地方写")。
  for (dev::u32 slot = 0; slot < 4; ++slot) {
    EXPECT_FALSE(p.descriptor_ring_writable(slot));
  }
}

TEST(L1ShaderProgramDevice, PbrProgramBuildsDescriptorRingMatchingInFlight) {
  auto d = require_sw_device(3);
  ASSERT_TRUE(d);
  const dev::u32 in_flight = d->frame_sync()->in_flight_count();
  ASSERT_GE(in_flight, 2u);

  auto r = res::create_shader_program(*d, pbr_desc());
  ASSERT_TRUE(r.ok()) << r.status().message;
  const res::IShaderProgram& p = *r.value();

  EXPECT_EQ(p.query().descriptor_set_count, 1u);
  EXPECT_EQ(p.query().texture_slots.size(), 3u)
      << "3 条绑定(数组长度记在 count 里,不展开成多个 binding)";
  EXPECT_EQ(p.query().ring_slots, in_flight)
      << "环数必须等于设备 in-flight 槽位数(同一个真源),不能自己另立一个数";
  EXPECT_GE(p.query().ring_slots, 2u) << "环数绝不能是 1";

  // 环内每槽可写,越界不可写(越界写 = 改动别的帧正在用的那一份)。
  for (dev::u32 slot = 0; slot < in_flight; ++slot) {
    EXPECT_TRUE(p.descriptor_ring_writable(slot)) << "slot=" << slot;
  }
  EXPECT_FALSE(p.descriptor_ring_writable(in_flight));
  EXPECT_FALSE(p.descriptor_ring_writable(in_flight + 1));

  // 预测与实现不许分叉:query 报出来的应该就是 plan 预测的那一套。
  EXPECT_EQ(p.query().ring_slots, p.plan().ring_slots);
  EXPECT_EQ(p.query().descriptor_set_count, p.plan().descriptor_set_count);
  EXPECT_EQ(p.query().texture_slots.size(), static_cast<std::size_t>(p.plan().texture_slots));
  EXPECT_EQ(p.query().push_declared_bytes, p.plan().push_declared_bytes);
  EXPECT_EQ(p.query().push_stage_mask, p.plan().push_stage_mask);
  EXPECT_EQ(p.query().parameter_stride_bytes, p.plan().parameter_stride_bytes);
  EXPECT_EQ(p.query().parameter_ring_slots, p.plan().parameter_ring_slots);
  EXPECT_EQ(p.pipeline()->push_constant_bytes(), p.plan().push_declared_bytes)
      << "IPipeline 报告的 push range 必须是**声明值**(payload 变化不许改变它,见 I1)";
}

TEST(L1ShaderProgramDevice, RingSlotsTrackDeviceInFlightTwo) {
  // R2 的另一半:in_flight_frames=2 时环必须真的变成 2,不许写死 3、更不许是 1。
  auto d = require_sw_device(2);
  ASSERT_TRUE(d);
  ASSERT_EQ(d->frame_sync()->in_flight_count(), 2u);

  auto r = res::create_shader_program(*d, pbr_desc());
  ASSERT_TRUE(r.ok()) << r.status().message;
  EXPECT_EQ(r.value()->query().ring_slots, 2u);
  EXPECT_TRUE(r.value()->descriptor_ring_writable(1));
  EXPECT_FALSE(r.value()->descriptor_ring_writable(2));
}

TEST(L1ShaderProgramDevice, StaticDescriptorRingIsNeverWritable) {
  // RingMode::Static = 启动期写一次的只读布局。它不是"环数=1",而是**没有环**:
  // 任何槽位都不可写,这样上层不会隔一帧改写一份被 GPU 读着的只读常量。
  ShaderProgramDesc d = pbr_desc();
  d.descriptors_ring = res::RingMode::Static;
  auto dev_ = require_sw_device(3);
  ASSERT_TRUE(dev_);

  auto r = res::create_shader_program(*dev_, d);
  ASSERT_TRUE(r.ok()) << r.status().message;
  for (dev::u32 slot = 0; slot < 4; ++slot) {
    EXPECT_FALSE(r.value()->descriptor_ring_writable(slot)) << "slot=" << slot;
  }
  EXPECT_GE(r.value()->query().ring_slots, 2u) << "静态布局也只是不可写,环数仍是设备的 in-flight 数";
}

TEST(L1ShaderProgramDevice, QueryReportsShapeTruthfully) {
  auto d = require_sw_device(3);
  ASSERT_TRUE(d);

  auto r = res::create_shader_program(*d, scene_desc());
  ASSERT_TRUE(r.ok()) << r.status().message;
  const res::PipelineQuery& q = r.value()->query();

  EXPECT_EQ(q.name, "scene");
  EXPECT_EQ(q.color_format, dev::Format::RGBA8_UNORM);
  EXPECT_EQ(q.samples, 1u);
  EXPECT_FALSE(q.has_depth) << "R3:查询位必须如实报告\"没有深度\"";
  EXPECT_NE(q.hash, 0u);
  EXPECT_EQ(q.hash, r.value()->pipeline_key());
}

TEST(L1ShaderProgramDevice, MsaaProgramFollowsRealSampleCount) {
  // R3 的"采样数跟随真实生效值":请求 4x 时管线必须按 4x 建,
  // 否则 vkCmdDraw 进 4x pass 又是静默丢弃。
  auto d = require_sw_device(3);
  ASSERT_TRUE(d);
  const std::vector<dev::u32>& levels = d->caps().supported_msaa_levels;
  if (std::find(levels.begin(), levels.end(), 4u) == levels.end()) {
    // 设备不支持 4x:这也必须**明确拒绝**,而不是悄悄按 1x 建。
    ShaderProgramDesc d4 = scene_desc();
    d4.attachments.samples = 4;
    auto bad = res::create_shader_program(*d, d4);
    EXPECT_FALSE(bad.ok()) << "设备不支持 4x 却建成功了 —— 会在录制时被静默丢弃";
    return;
  }
  ShaderProgramDesc d4 = scene_desc();
  d4.attachments.samples = 4;
  auto r = res::create_shader_program(*d, d4);
  ASSERT_TRUE(r.ok()) << r.status().message;
  EXPECT_EQ(r.value()->query().samples, 4u);
  EXPECT_EQ(r.value()->pipeline()->desc().samples, 4u);
  EXPECT_NE(r.value()->pipeline_key(),
            res::create_shader_program(*d, scene_desc()).value()->pipeline_key())
      << "1x 与 4x 必须是两条不同的管线";
}

// ---------------------------------------------------------------------------
// check_target:三处(目标 / pass / 管线)同口径
// ---------------------------------------------------------------------------
TEST(L1ShaderProgramDevice, CheckTargetRejectsDepthMismatch) {
  auto d = require_sw_device(3);
  ASSERT_TRUE(d);
  auto r = res::create_shader_program(*d, scene_desc());
  ASSERT_TRUE(r.ok()) << r.status().message;

  res::AttachmentShape with_depth = scene_desc().attachments;
  with_depth.has_depth = true;
  dev::Status s = r.value()->check_target(with_depth);
  EXPECT_FALSE(s.ok()) << "管线不带深度却要录进带深度的目标 —— 每条 draw 都会 02684";
  EXPECT_NE(s.message.find("深度"), std::string::npos) << s.message;
  EXPECT_NE(s.message.find("02684"), std::string::npos) << "要把后果说清楚: " << s.message;

  // 匹配时不报错。
  EXPECT_TRUE(r.value()->check_target(scene_desc().attachments).ok());
}

TEST(L1ShaderProgramDevice, CheckTargetRejectsFormatAndSampleMismatch) {
  auto d = require_sw_device(3);
  ASSERT_TRUE(d);
  auto r = res::create_shader_program(*d, scene_desc());
  ASSERT_TRUE(r.ok()) << r.status().message;

  res::AttachmentShape bgra = scene_desc().attachments;
  bgra.color_format = dev::Format::BGRA8_UNORM;
  dev::Status s1 = r.value()->check_target(bgra);
  EXPECT_FALSE(s1.ok());
  EXPECT_NE(s1.message.find("颜色格式"), std::string::npos) << s1.message;

  res::AttachmentShape msaa = scene_desc().attachments;
  msaa.samples = 2;
  dev::Status s2 = r.value()->check_target(msaa);
  EXPECT_FALSE(s2.ok());
  EXPECT_NE(s2.message.find("采样数"), std::string::npos) << s2.message;
}

// ============================================================================
// 7. R1:创建是**旁路**动作,不引入全设备同步点
// ============================================================================
//
// 否定命题("没调用 waitidle")没法直接断言,能断言的是它的可观测后果:
// 建管线前后,帧环状态**一点没动** —— frame_index 没被推进、还没用过的槽依然可 wait。
// 如果谁为了省事在创建路径塞一道"等全部帧完成",这里会在 frame_index 上立刻露出来。
TEST(L1ShaderProgramDevice, CreationDoesNotAdvanceFrameRingOrWaitSlots) {
  auto d = require_sw_device(3);
  ASSERT_TRUE(d);
  auto* fs = d->frame_sync();
  ASSERT_NE(fs, nullptr);

  const dev::u64 before_index = fs->frame_index();
  const dev::u32 n = fs->in_flight_count();

  auto r = res::create_shader_program(*d, pbr_desc());
  ASSERT_TRUE(r.ok()) << r.status().message;

  EXPECT_EQ(fs->frame_index(), before_index)
      << "创建管线推进了帧索引 —— 说明它被塞进了帧路径,而不是旁路";

  // 所有槽位仍然可以立刻 wait 通过(说明没有人替调用方"等一遍全部帧")。
  for (dev::u32 slot = 0; slot < n; ++slot) {
    dev::Status s = fs->wait_slot(slot);
    EXPECT_TRUE(s.ok()) << "slot=" << slot << ": " << s.message;
  }

  // 之后再建一条,帧环依旧不动。
  auto r2 = res::create_shader_program(*d, scene_desc());
  ASSERT_TRUE(r2.ok()) << r2.status().message;
  EXPECT_EQ(fs->frame_index(), before_index);
}

TEST(L1ShaderProgramDevice, RepeatedCreationKeepsShapeStable) {
  // 同一份描述建两次:环数/描述符集数/键必须完全一致 —— 否则"换一次材质建一次"
  // 会累积出两条看起来一样、实际不同的管线。
  auto d = require_sw_device(3);
  ASSERT_TRUE(d);
  auto a = res::create_shader_program(*d, pbr_desc());
  auto b = res::create_shader_program(*d, pbr_desc());
  ASSERT_TRUE(a.ok() && b.ok()) << a.message() << " / " << b.message();

  EXPECT_EQ(a.value()->pipeline_key(), b.value()->pipeline_key());
  EXPECT_EQ(a.value()->query().ring_slots, b.value()->query().ring_slots);
  EXPECT_EQ(a.value()->query().descriptor_set_count, b.value()->query().descriptor_set_count);
  EXPECT_EQ(a.value()->query().texture_slots.size(), b.value()->query().texture_slots.size());
  EXPECT_TRUE(a.value()->plan() == b.value()->plan());
}

TEST(L1ShaderProgramDevice, UiOverlayProgramBuildsWithBlend) {
  // UI 叠加层是真实的消费方:带 alpha 混合、无深度、**有 1 个 SSBO 槽**。
  auto d = require_sw_device(3);
  ASSERT_TRUE(d);
  auto r = res::create_shader_program(*d, ui_desc());
  ASSERT_TRUE(r.ok()) << r.status().message;
  EXPECT_TRUE(r.value()->pipeline()->desc().blend.enabled);
  EXPECT_FALSE(r.value()->query().has_depth);

  // uiOverlayVS 的 SSBO 必须真的进了 layout。以前这里断言的是"0 个集合",
  // 而在那条 desc 根本没有声明描述符的前提下它也照样绿 —— 断言的是一个
  // **空的输入**,不是"这条管线不需要描述符集"。
  ASSERT_EQ(r.value()->query().descriptor_set_count, 1u);
  ASSERT_EQ(r.value()->query().texture_slots.size(), 1u);
  EXPECT_EQ(r.value()->query().texture_slots[0].binding, 0u);
  EXPECT_EQ(r.value()->query().texture_slots[0].kind, res::DescriptorKind::StorageBuffer);
  EXPECT_EQ(r.value()->query().texture_slots[0].stage_mask, res::kDescriptorStageVertex)
      << "SSBO 只在 VS 可见;给成 V|F 等于替 shader 多声明一份可见性";

  // 有描述符的管线,环内槽位可写、越界不可写(R2)。
  EXPECT_TRUE(r.value()->descriptor_ring_writable(0));
  EXPECT_FALSE(r.value()->descriptor_ring_writable(r.value()->query().ring_slots));
}

TEST(L1ShaderProgramDevice, NoDescriptorProgramReportsZeroSets) {
  // 与上一条成对存在:确认"0 个描述符集"这个结论以前是被**验证过**的,
  // 而不是因为 desc 里根本没声明描述符才碰巧成立。
  auto d = require_sw_device(3);
  ASSERT_TRUE(d);
  auto r = res::create_shader_program(*d, scene_desc());
  ASSERT_TRUE(r.ok()) << r.status().message;
  EXPECT_EQ(r.value()->query().descriptor_set_count, 0u);
  EXPECT_TRUE(r.value()->query().texture_slots.empty());
  EXPECT_FALSE(r.value()->descriptor_ring_writable(0))
      << "没有描述符集的管线不该报告任何可写槽位";
}

// ============================================================================
// ★ 核心验收:VUID-VkGraphicsPipelineCreateInfo-layout-07991 必须为 0 条
// ============================================================================
//
// 07991 的原文是
//   "VkDescriptorSetLayoutBinding ... has an array size of 5 in the SPIR-V but
//    VkDescriptorSetLayoutBinding::descriptorCount of 1"
// 它只校验"layout 里报的 descriptorCount 是否 >= SPIR-V 的数组大小"。
//
// 这就是本组用例存在的唯一理由:光断言 query().texture_slots 有 3 条**不够** ——
// 那 3 条的 count 全部为 1 时,布局与 SPIR-V 不符,而
// **vkCreateGraphicsPipelines 依然返回 VK_SUCCESS**,画面只是暗一点。
// 只有验证层的计数能抓住它。所以这里必须读设备的校验层计数,而不是只看返回值。
//
// 计数取自 IRenderDevice::validation_error_count();设备态装置默认
// enable_validation=true(见 sw_desc()),层没起来时下面第一条断言会先红,
// 不会被"层没挂上所以 0 条"骗过去。
TEST(L1ShaderProgramDevice, PbrProgramRaisesZeroLayout07991) {
  auto d = require_sw_device(3);
  ASSERT_TRUE(d);
  ASSERT_TRUE(d->validation_enabled())
      << "校验层没启用 —— 本用例的整个判据就是校验层计数,层没起来时它会假绿";
  const dev::u32 errors_before = d->validation_error_count();

  // 真实 PBR 形态:pbrSceneFS 里有 `uniform samplerCube uPrefiltered[5]`。
  // 反射给出的是一条 binding=1 / count=5 的槽位。
  ShaderProgramDesc desc = pbr_desc();
  ASSERT_EQ(desc.descriptors.size(), 3u) << "前提变了:反射不再给 3 条声明";
  const res::DescriptorSlot* pre = res::find_descriptor_slot_in_set(desc.descriptors, 0, 1);
  ASSERT_NE(pre, nullptr);
  ASSERT_EQ(pre->count, 5u) << "前提变了:uPrefiltered 的数组长度不是 5";

  auto r = res::create_shader_program(*d, desc);
  ASSERT_TRUE(r.ok()) << r.status().message;
  ASSERT_TRUE(d->wait_idle().code == dev::StatusCode::Ok);

  // ① 布局这一侧的事实:数组长度必须原样交给后端,不能变回 1。
  const std::vector<res::DescriptorSlot>& slots = r.value()->query().texture_slots;
  ASSERT_EQ(slots.size(), 3u);
  const res::DescriptorSlot* got = res::find_descriptor_slot_in_set(slots, 0, pre->binding);
  ASSERT_NE(got, nullptr);
  EXPECT_EQ(got->count, 5u)
      << "layout 的 descriptorCount 必须 >= SPIR-V 的数组大小 5;"
         "写成 1 就是 07991,而 vkCreateGraphicsPipelines 不会报错";

  // ② 验证层这一侧的事实:一条 ERROR 都不许多。
  //    这是本次改动**唯一的目标**,也是唯一能证明它修好了的证据。
  const dev::u32 errors_after = d->validation_error_count();
  EXPECT_EQ(errors_after, errors_before)
      << "创建 PBR 管线（uPrefiltered[5]）后校验层新增了 " << (errors_after - errors_before)
      << " 条 ERROR；若其中含 VUID-VkGraphicsPipelineCreateInfo-layout-07991，"
         "说明描述符数组长度没有正确传到 VkDescriptorSetLayoutBinding::descriptorCount";
}

// 与上一条成对:把数组长度故意改回 1,**证明**这条判据真的会红。
//
// 没有这一条,上面那条"计数没涨"可能只是因为设备上根本没跑到那条校验路径 ——
// 一个永远为真的断言和一个真正的回归防线,肉眼分不出来。这里用同一套设备、
// 同一条管线,只把 count 改成 1,计数必须涨。
TEST(L1ShaderProgramDevice, PbrProgramWithCountOneRaisesLayout07991) {
  auto d = require_sw_device(3);
  ASSERT_TRUE(d);
  ASSERT_TRUE(d->validation_enabled());

  // 先跑一遍正确形态,让缓存/管线池等一次性开销落在这里而不是下面。
  {
    auto warm = res::create_shader_program(*d, pbr_desc());
    ASSERT_TRUE(warm.ok()) << warm.status().message;
    ASSERT_TRUE(d->wait_idle().code == dev::StatusCode::Ok);
  }

  ShaderProgramDesc bad = pbr_desc();
  for (res::DescriptorSlot& s : bad.descriptors) {
    if (s.set == 0 && s.binding == 1) s.count = 1;  // 退回"数组被当成标量"
  }
  const dev::u32 before = d->validation_error_count();

  // 管线创建本身**可能成功** —— 这正是 07991 的可怕之处:错误只在验证层里。
  auto r = res::create_shader_program(*d, bad);
  if (r.ok()) {
    ASSERT_TRUE(d->wait_idle().code == dev::StatusCode::Ok);
  }

  EXPECT_GT(d->validation_error_count(), before)
      << "把数组长度改成 1 之后校验层居然一条 ERROR 都没报 —— "
         "说明 07991 这条判据在本环境下探测不到,上面那条‘计数没涨’的断言也就没有意义。"
         "本用例的意义就是证明那条断言真的会红。";
}

// 第三条:复现**修复之前**的展开模型,把"改前会报 07991"这件事变成可执行的证据。
//
// 旧做法是 make_descriptor_slots 把 `uPrefiltered[5]` 展开成 binding 1..5 这 5 条
// 独立槽位、每条 count=1。这里手工造出那个形状(Binding 1..5 各一条 count=1),
// 后端会按 binding 分组建出 descriptorCount=1 的布局 → 与 SPIR-V 的数组大小 5 不符。
//
// 这条用例**期望**校验层报错。它存在的意义是:
//   * 证明展开模型确实是 07991 的成因(不是猜测);
//   * 证明本环境的验证层确实能看见这条 VUID —— 于是第一条用例的"0 条"
//     是真实的 0,而不是"探针坏了"。
TEST(L1ShaderProgramDevice, ExpandedArrayShapeReproducesLayout07991) {
  auto d = require_sw_device(3);
  ASSERT_TRUE(d);
  ASSERT_TRUE(d->validation_enabled());
  {
    auto warm = res::create_shader_program(*d, pbr_desc());
    ASSERT_TRUE(warm.ok()) << warm.status().message;
    ASSERT_TRUE(d->wait_idle().code == dev::StatusCode::Ok);
  }

  // 从正确的表出发,把"数组"拆成 5 条独立标量 binding —— 即旧的展开口径。
  ShaderProgramDesc old_style = pbr_desc();
  std::vector<res::DescriptorSlot> expanded;
  for (const res::DescriptorSlot& slot : old_style.descriptors) {
    if (slot.set == 0 && slot.binding == 1 && slot.count == 5) {
      for (res::u32 i = 0; i < 5; ++i) {
        res::DescriptorSlot one = slot;
        one.binding = slot.binding + i;
        one.count = 1;
        expanded.push_back(one);
      }
      continue;
    }
    expanded.push_back(slot);
  }
  ASSERT_EQ(expanded.size(), 7u) << "旧的展开口径应当是 1 + 5 + 1 = 7 条";
  old_style.descriptors = expanded;

  const dev::u32 before = d->validation_error_count();
  auto r = res::create_shader_program(*d, old_style);
  // 管线创建**照样成功** —— 07991 从来不会让这个调用失败,这正是它的危害。
  ASSERT_TRUE(r.ok()) << "旧形状本身是合法的（只是与 SPIR-V 语义不符）:"
                      << r.status().message;
  ASSERT_TRUE(d->wait_idle().code == dev::StatusCode::Ok);

  EXPECT_GT(d->validation_error_count(), before)
      << "预期的 07991 没有出现:要么后端把 5 条标量 binding 合并回了数组,"
         "要么校验层看不见这条 VUID —— 两种情况下本组另外两条用例的判据都需要重新评估";
}
