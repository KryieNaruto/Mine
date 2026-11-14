// MagicBlocks —— L1 命名槽位表(DescriptorSlot)扩展的验收用例
//
// ============================================================================
// 这份用例守什么
// ============================================================================
//
// resources/descriptor.h 把"一条管线需要哪些采样纹理"从一个**数字**
// (sampled_texture_slots)提升成一张**槽位表**(binding + 种类 + 阶段)。
// PBR/IBL 需要 1 个立方体(天空盒)+ 2 个立方体(辐照度/预滤波)+ 1 张 2D
// 查找表(BRDF LUT),x1 那套单 binding 纹理数组表达不了 —— 它们的采样器
// 需求不同(cube 要 CUBE_COMPATIBLE 位)。
//
// 增量扩展的风险不在于"新东西不работает",而在于**老东西被悄悄改坏**:
//   * sampled_texture_slots 那条通路的 binding/dstArrayElement 映射一旦挪位,
//     天空盒立刻黑屏(而且不报错);
//   * 两套模型同时声明时如果不拒绝,布局与写入会按两套规则解释同一个 set;
//   * 槽位种类与实绑资源不一致时,驱动只会给出未定义采样结果(花屏)。
// 所以下面每一组都同时钉住"新行为正确"与"旧行为逐字节不变"。
//
// 纯软件态(无 Vulkan)覆盖参数校验与命令流记录;设备态(有 Vulkan)覆盖
// 真实的 set layout / binding 映射 / 回放。两者同口径,不靠猜测。
#include <gtest/gtest.h>
#include "magicblocks/resources/shader_reflection.h"

#include <cstdint>
#include <cstdio>
#include <memory>
#include <string>
#include <vector>

#include "magicblocks/device/render_device.h"
#include "magicblocks/device/render_target.h"
#include "magicblocks/resources/command.h"
#include "magicblocks/resources/descriptor.h"
#include "magicblocks/resources/handles.h"
#include "magicblocks/resources/pipeline.h"
#include "magicblocks/resources/texture.h"

#include "backend/vulkan/vulkan_command.h"
#include "backend/vulkan/vulkan_render_device.h"
#include "backend/vulkan/vulkan_pipeline.h"

#include "magicblocks_shaders.h"

namespace mb = magicblocks;
namespace res = magicblocks::resources;
namespace backend = magicblocks::backend;

namespace {

using res::DescriptorKind;
using res::DescriptorSlot;

// 顶点布局 —— 必须由**反射**产出，不能手写。
//
// 历史：这里曾手写"一个全屏三角形的极简布局"——binding 0 / stride 12 /
// Location 0 = Float3，注释理由是"本文件不关心几何，只要能建出管线"。
// 那句"不关心"是错的：布局是管线契约的一部分，而 kSkyVS 在规则 I 落地后
// 要求 Location 0 = **uint**（gl_VertexIndex 的注入式载体，栈式 8 字节）。
// 手写 Float3 之后，三条设备态用例全部命中
//   VUID-VkGraphicsPipelineCreateInfo-Input-08733
//   "format (VK_FORMAT_R32G32B32_SFLOAT) at Location 0 does not match
//    [Input variable, Location 0, "v.gl_VertexIndex"] type of (uint32)"
// 而且它们**照样 PASSED**——验证层报错不影响断言，是典型的假绿。
//
// 关不关心几何和能不能瞎写布局是两件事：布局只有一个真值源，就是反射。
res::VertexLayout triangle_layout() {
  auto layout = mb::resources::reflect::make_vertex_layout(
      mb::resources::reflect::EntryKey{"sky", "skyVS", "vertex"});
  if (!layout.ok()) {
    std::fprintf(stderr,
                 "[MB][l1_descriptor_test] 反射产出 skyVS 顶点布局失败: %s\n",
                 layout.status().message.c_str());
    return res::VertexLayout{};
  }
  return layout.value();
}

res::ShaderModule vertex_module() {
  res::ShaderModule m;
  m.stage = res::ShaderStage::Vertex;
  m.spirv = reinterpret_cast<const std::uint8_t*>(magicblocks::shaders::kSkyVS);
  m.size_bytes = magicblocks::shaders::kSkyVSSize;
  m.entry_point = mb::resources::reflect::entry_point_name_for_symbol("kSkyVS");
  return m;
}

res::ShaderModule fragment_module() {
  res::ShaderModule m;
  m.stage = res::ShaderStage::Fragment;
  m.spirv = reinterpret_cast<const std::uint8_t*>(magicblocks::shaders::kSkyFS);
  m.size_bytes = magicblocks::shaders::kSkyFSSize;
  m.entry_point = mb::resources::reflect::entry_point_name_for_symbol("kSkyFS");
  return m;
}

// 带一张命名槽位表的管线描述(纯软件态可用)。
//
// push_constant_bytes 取**两个阶段反射尺寸的较大值**,而不是随手写个 16。
// 规则 I 落地后 skyVS 的 push 块归零(顶点索引改走注入顶点属性),只剩 skyFS 的
// inv_proj_rot(64B);这里的两个模块本来就是 skyVS+skyFS,所以取值必须跟反射走。
// 写死数字的老写法正是"push 契约靠人记"的那个病根,这里顺手改成从反射算。
res::PipelineDesc named_desc(std::vector<DescriptorSlot> slots) {
  res::PipelineDesc d;
  d.vertexLayout = triangle_layout();
  d.stages.push_back(vertex_module());
  d.stages.push_back(fragment_module());
  d.blend.enabled = false;
  d.depth.depthTest = false;
  d.depth.depthWrite = false;
  d.raster.cull = res::CullMode::None;
  std::uint32_t push = 0;
  for (const res::ShaderModule& m : d.stages) {
    auto pc = mb::resources::reflect::find_push_constants_by_entry(m.entry_point);
    if (!pc.ok() || pc.value()->size_bytes <= push) continue;
    push = pc.value()->size_bytes;
  }
  d.push_constant_bytes = push;
  d.descriptorSlots = std::move(slots);
  return d;
}

// 老通路(x1)的管线描述:单 binding 纹理数组。
res::PipelineDesc legacy_desc(std::uint32_t slots) {
  res::PipelineDesc d = named_desc({});
  d.sampled_texture_slots = slots;
  return d;
}

DescriptorSlot slot(std::uint32_t binding, DescriptorKind kind, std::uint32_t stage_mask) {
  DescriptorSlot s;
  s.binding = binding;
  s.kind = kind;
  s.stage_mask = stage_mask;
  return s;
}

constexpr std::uint32_t kVert = res::kDescriptorStageVertex;
constexpr std::uint32_t kFrag = res::kDescriptorStageFragment;

}  // namespace

// ============================================================================
// 一、槽位表校验(纯逻辑,零依赖)
// ============================================================================

TEST(DescriptorSlots, EmptyTableIsValid) {
  std::string why;
  EXPECT_TRUE(res::validate_descriptor_slots({}, &why)) << why;
  EXPECT_TRUE(why.empty());
}

TEST(DescriptorSlots, PbrIblTableIsValid) {
  // 本轮 PBR/IBL 的真实形状:天空盒 cube + 辐照度 cube + 预滤波 cube + BRDF LUT。
  const std::vector<DescriptorSlot> slots = {
      slot(0, DescriptorKind::Cube, kFrag),
      slot(1, DescriptorKind::Cube, kFrag),
      slot(2, DescriptorKind::Cube, kFrag),
      slot(3, DescriptorKind::Texture2D, kFrag),
  };
  std::string why;
  EXPECT_TRUE(res::validate_descriptor_slots(slots, &why)) << why;
}

TEST(DescriptorSlots, DuplicateBindingRejected) {
  const std::vector<DescriptorSlot> slots = {
      slot(0, DescriptorKind::Cube, kFrag),
      slot(0, DescriptorKind::Texture2D, kFrag),
  };
  std::string why;
  EXPECT_FALSE(res::validate_descriptor_slots(slots, &why));
  EXPECT_NE(why.find("重复"), std::string::npos) << "错误原因必须点名 binding 重复,得到:" << why;
}

TEST(DescriptorSlots, BindingAboveLimitRejected) {
  std::string why;
  EXPECT_FALSE(res::validate_descriptor_slots(
      {slot(res::kMaxDescriptorSlotsPerSet, DescriptorKind::Cube, kFrag)}, &why));
  EXPECT_FALSE(why.empty());

  // 边界:正好 kMax-1 是合法的(上限是"小于"而不是"小于等于")。
  EXPECT_TRUE(res::validate_descriptor_slots(
      {slot(res::kMaxDescriptorSlotsPerSet - 1, DescriptorKind::Cube, kFrag)}, &why))
      << "binding 恰好等于上限-1 时应当合法:" << why;
}

TEST(DescriptorSlots, ZeroStageMaskRejected) {
  std::string why;
  EXPECT_FALSE(
      res::validate_descriptor_slots({slot(0, DescriptorKind::Cube, 0)}, &why));
  EXPECT_NE(why.find("stage"), std::string::npos) << "错误原因要点名 stage_mask,得到:" << why;
}

TEST(DescriptorSlots, IllegalKindRejected) {
  DescriptorSlot bad = slot(0, DescriptorKind::Texture2D, kFrag);
  bad.kind = static_cast<DescriptorKind>(7);  // static_cast 出来的野值
  std::string why;
  EXPECT_FALSE(res::validate_descriptor_slots({bad}, &why));
  EXPECT_NE(why.find("kind"), std::string::npos) << "错误原因要点名 kind,得到:" << why;
}

TEST(DescriptorSlots, FindIsByBindingNotIndex) {
  // 这张表刻意**不是**稠密的:binding 取 7 与 3,索引 0/1 都查不到东西。
  // 这是命名槽位表与 x1 数组的根本区别,任何"按下标找"的实现都会在这里挂。
  const std::vector<DescriptorSlot> slots = {
      slot(7, DescriptorKind::Cube, kFrag),
      slot(3, DescriptorKind::Texture2D, kVert | kFrag),
  };
  const DescriptorSlot* a = res::find_descriptor_slot(slots, 7);
  ASSERT_NE(a, nullptr);
  EXPECT_EQ(a->kind, DescriptorKind::Cube);

  const DescriptorSlot* b = res::find_descriptor_slot(slots, 3);
  ASSERT_NE(b, nullptr);
  EXPECT_EQ(b->kind, DescriptorKind::Texture2D);
  EXPECT_EQ(b->stage_mask, kVert | kFrag);

  EXPECT_EQ(res::find_descriptor_slot(slots, 0), nullptr);
  EXPECT_EQ(res::find_descriptor_slot(slots, 1), nullptr);
}

TEST(DescriptorSlots, SlotEqualityComparesAllThreeFields) {
  const DescriptorSlot base = slot(1, DescriptorKind::Cube, kFrag);
  EXPECT_EQ(base, slot(1, DescriptorKind::Cube, kFrag));
  EXPECT_NE(base, slot(2, DescriptorKind::Cube, kFrag));
  EXPECT_NE(base, slot(1, DescriptorKind::Texture2D, kFrag));
  EXPECT_NE(base, slot(1, DescriptorKind::Cube, kVert));

  // ★ set 也必须参与比较。加了字段却没人测它参与比较，等于没加：
  //   `{set=0,binding=0}` 与 `{set=1,binding=0}` 指向**两个不同资源**，
  //   一旦被判等，任何去重/缓存逻辑都会把后者吞掉。
  DescriptorSlot s0 = slot(1, DescriptorKind::Cube, kFrag);
  DescriptorSlot s1 = slot(1, DescriptorKind::Cube, kFrag);
  s1.set = 1;
  EXPECT_NE(s0, s1) << "set 不同必须判不等，否则 set0/set1 的同号 binding 会被判等";
  EXPECT_FALSE(s0 == s1);
  s1.set = 0;
  EXPECT_EQ(s0, s1) << "set 相同、其余全同，必须判等";
}

// ============================================================================
// set 轴：查找必须带 set（find_descriptor_slot / _in_set）
// ============================================================================

TEST(DescriptorSlots, FindInSetDistinguishesSameBindingAcrossSets) {
  // set0.b0 是 Cube、set1.b0 是 Texture2D —— 同号不同资源。
  // 只按 binding 查会随机命中先出现的那个，于是调用方拿错 kind 去比对：
  // 要么误报"声明为 Cube 但绑的是 Texture2D"，要么放过一个真错的绑定。
  DescriptorSlot a = slot(0, DescriptorKind::Cube, kFrag);
  DescriptorSlot b = slot(0, DescriptorKind::Texture2D, kFrag);
  b.set = 1;
  const std::vector<DescriptorSlot> slots = {a, b};

  EXPECT_EQ(res::find_descriptor_slot_in_set(slots, 0, 0)->kind, DescriptorKind::Cube);
  EXPECT_EQ(res::find_descriptor_slot_in_set(slots, 1, 0)->kind, DescriptorKind::Texture2D);
  // 不存在的 set 号 → 查不到，绝不能"退回 set0"。
  EXPECT_EQ(res::find_descriptor_slot_in_set(slots, 2, 0), nullptr);
}

TEST(DescriptorSlots, LegacyFindAssertsWhenTableHasNonZeroSet) {
  // 断言而不是静默转发 set=0：转发等于给未来埋一个必然踩的坑。
  DescriptorSlot a = slot(0, DescriptorKind::Cube, kFrag);
  DescriptorSlot b = slot(0, DescriptorKind::Texture2D, kFrag);
  b.set = 1;

  std::string why;
  const DescriptorSlot* got = res::find_descriptor_slot({a, b}, 0, &why);
  EXPECT_EQ(got, nullptr) << "表含多 set 时，单参数查找必须失败而不是返回某个 set0 槽位";
  EXPECT_NE(why.find("set"), std::string::npos) << "错误信息要点明是 set 的问题,得到:" << why;
  EXPECT_NE(why.find("find_descriptor_slot_in_set"), std::string::npos)
      << "错误信息要给出正确用法,得到:" << why;

  // 全表 set0 时照常工作 —— 今天所有调用点都落在这一支。
  const std::vector<DescriptorSlot> only0 = {slot(3, DescriptorKind::Cube, kFrag)};
  EXPECT_NE(res::find_descriptor_slot(only0, 3), nullptr);
  EXPECT_EQ(res::find_descriptor_slot(only0, 4), nullptr);
}

TEST(DescriptorSlots, ValidateAllowsSameBindingNumberInDifferentSets) {
  // ★ 语义变更：去重粒度从 binding 变成 (set,binding)。
  // 同号不同 set 合法；同 set 内同号才是打架。
  DescriptorSlot a = slot(0, DescriptorKind::Cube, kFrag);
  DescriptorSlot b = slot(0, DescriptorKind::Texture2D, kFrag);
  b.set = 1;
  std::string why;
  EXPECT_TRUE(res::validate_descriptor_slots({a, b}, &why))
      << "set0.b0 与 set1.b0 是两个不同资源，不应算重复,得到:" << why;

  // 同 set 内重复仍然必须拒绝，并且错误里要指明是哪个 set。
  DescriptorSlot dup = slot(0, DescriptorKind::Cube, kFrag);
  dup.set = 1;
  EXPECT_FALSE(res::validate_descriptor_slots({a, b, dup}, &why));
  EXPECT_NE(why.find("set 1"), std::string::npos) << "错误要点明是哪个 set 重复,得到:" << why;
}

// ============================================================================
// 二、PipelineDesc 两条通路的互斥与计数口径
// ============================================================================

TEST(DescriptorSlots, PipelineDescCountsBothModels) {
  res::PipelineDesc legacy = legacy_desc(3);
  EXPECT_TRUE(legacy.uses_legacy_texture_slots());
  EXPECT_EQ(legacy.declared_texture_slots(), 3u);

  res::PipelineDesc named =
      named_desc({slot(0, DescriptorKind::Cube, kFrag), slot(5, DescriptorKind::Texture2D, kFrag)});
  EXPECT_FALSE(named.uses_legacy_texture_slots());
  EXPECT_EQ(named.declared_texture_slots(), 2u);

  // 两条都不声明 → 0(不建描述符集,既有默认)。
  res::PipelineDesc none = legacy_desc(0);
  EXPECT_FALSE(none.uses_legacy_texture_slots());
  EXPECT_EQ(none.declared_texture_slots(), 0u);
}

TEST(DescriptorSlots, PipelineValidateRejectsBothModelsAtOnce) {
  res::PipelineDesc d =
      named_desc({slot(0, DescriptorKind::Cube, kFrag)});
  d.sampled_texture_slots = 1;  // 两套语义同时声明
  const res::Status s = backend::VulkanPipeline::validate(d, 128, 0);
  ASSERT_FALSE(s.ok()) << "两套描述符模型同时非空必须被拒,而不是静默择一";
  EXPECT_NE(s.message.find("descriptorSlots"), std::string::npos) << s.message;
}

TEST(DescriptorSlots, PipelineValidateRejectsBadTable) {
  const res::Status s = backend::VulkanPipeline::validate(
      named_desc({slot(0, DescriptorKind::Cube, kFrag), slot(0, DescriptorKind::Cube, kFrag)}), 128,
      0);
  ASSERT_FALSE(s.ok());
  EXPECT_NE(s.message.find("descriptorSlots"), std::string::npos) << s.message;
}

TEST(DescriptorSlots, PipelineValidateAcceptsNamedTable) {
  const res::Status s = backend::VulkanPipeline::validate(
      named_desc({slot(0, DescriptorKind::Cube, kFrag),
                  slot(1, DescriptorKind::Texture2D, kFrag)}),
      128, 0);
  EXPECT_TRUE(s.ok()) << s.message;
}

TEST(DescriptorSlots, SoftPipelineExposesDeclaredCount) {
  // 纯软件态:不建任何 Vk 对象,但"声明了几个槽"必须算得出来 ——
  // 录制期的越界校验全靠它。
  backend::VulkanPipeline legacy(legacy_desc(2));
  ASSERT_TRUE(legacy.init().ok());
  EXPECT_EQ(legacy.declared_texture_slots(), 2u);
  EXPECT_EQ(legacy.descriptor_set_count(), 0u) << "纯软件态没有 Vk 描述符集";

  backend::VulkanPipeline named(
      named_desc({slot(4, DescriptorKind::Cube, kFrag), slot(6, DescriptorKind::Texture2D, kFrag)}));
  ASSERT_TRUE(named.init().ok());
  EXPECT_EQ(named.declared_texture_slots(), 2u);
}


// ============================================================================
// 三、设备态:真实描述符集布局 / binding 映射 / 回放
// ============================================================================
//
// 纯软件态只到"校验"为止 —— bind_sampled_* 在无设备时必须报 Unsupported
// (它拿不到 VkImageView,假装成功就是 D8 明禁的掩盖)。所以**成功绑定**这一半
// 只能在真设备上验证,而它恰恰是整套扩展最容易错的地方:
//   * 命名表把 binding 号当成数组下标 → 描述符写进 0 号槽,PBR 采样全黑;
//   * cube 与 2D 走错分支 → sampleCube 拿到一张 2D 视图,采样结果未定义。
// 下面用软件光栅(SwiftShader,绝不回退物理 GPU)真建布局、真写描述符、真提交。

namespace {

bool is_software_name(const std::string& n) {
  return n.find("SwiftShader") != std::string::npos || n.find("llvmpipe") != std::string::npos ||
         n.find("lavapipe") != std::string::npos;
}

// 软件光栅设备(与 magicblocks_l1_test.cpp 的 require_sw_device 同口径)。
std::unique_ptr<mb::device::IRenderDevice> require_sw_device() {
  mb::device::DeviceDesc d;
  d.app_name = "MagicBlocks L1 Descriptor Test";
  d.require_software_rasterizer = true;
  auto r = mb::device::create_render_device(d);
  if (!r.ok()) {
    ADD_FAILURE() << "创建设备失败: " << r.message();
    return nullptr;
  }
  std::unique_ptr<mb::device::IRenderDevice> dev = r.take();
  if (!is_software_name(dev->caps().device_name)) {
    ADD_FAILURE() << "要求软件光栅设备,实际 deviceName=\"" << dev->caps().device_name << "\"";
    return nullptr;
  }
  // C7:VMA 是**分页**分配器,每类桶要先 reserve_pages() 才能分配子块,
  // 否则 CreateTexture 会报"当前页无空位"。l3_cli 每个子命令开头都做了这一步,
  // 这里原先漏了 —— 表现为本文件两条 OnDevice 用例在 `make_texture` 处直接失败,
  // 而故障信息("内存不足…64 KiB 槽位")读起来像设备问题,其实是没预取。
  if (auto* alloc = dev->memory_allocator(); alloc != nullptr) {
    for (const mb::resources::MemoryKind kind :
         {mb::resources::MemoryKind::Vertex, mb::resources::MemoryKind::Index,
          mb::resources::MemoryKind::Staging, mb::resources::MemoryKind::Texture}) {
      if (auto s = alloc->reserve_pages(kind, 2); !s.ok()) {
        ADD_FAILURE() << "预取内存页(kind=" << static_cast<int>(kind) << ")失败: " << s.message;
        return nullptr;
      }
    }
  }
  return dev;
}

constexpr res::u32 kTexSide = 4;
constexpr res::u32 kCubeSide = 4;

// 一张 4x4 的 2D 纹理(内容无关紧要:本文件验的是绑定通路,不是采样值)。
std::unique_ptr<res::ITexture> make_texture(mb::device::IRenderDevice& d) {
  res::TextureDesc td;
  td.extent = {kTexSide, kTexSide};
  td.format = mb::device::Format::RGBA8_UNORM;
  auto t = d.create_texture(td);
  if (!t.ok()) {
    ADD_FAILURE() << "create_texture: " << t.message();
    return nullptr;
  }
  std::vector<std::uint8_t> px(static_cast<std::size_t>(kTexSide) * kTexSide * 4, 0x80);
  const res::Status u = t.value()->upload(px.data(), px.size());
  if (!u.ok()) {
    ADD_FAILURE() << "upload: " << u.message;
    return nullptr;
  }
  return t.take();
}

// 一个 4x4x6 的立方体贴图。
std::unique_ptr<res::ICubeMap> make_cube(mb::device::IRenderDevice& d) {
  res::CubeMapDesc cd;
  cd.extent = {kCubeSide, kCubeSide};
  cd.format = mb::device::Format::RGBA8_UNORM;
  auto c = d.create_cube_map(cd);
  if (!c.ok()) {
    ADD_FAILURE() << "create_cube_map: " << c.message();
    return nullptr;
  }
  const std::vector<std::uint8_t> px(static_cast<std::size_t>(kCubeSide) * kCubeSide * 4, 0x40);
  for (res::u32 f = 0; f < res::kCubeFaceCount; ++f) {
    const res::Status u = c.value()->upload_face(static_cast<res::CubeFace>(f), px.data(), px.size());
    if (!u.ok()) {
      ADD_FAILURE() << "upload_face(" << f << "): " << u.message;
      return nullptr;
    }
  }
  return c.take();
}

// 线性 + ClampToEdge:cube 与 2D 都用它(本文件不验寻址边界)。
res::SamplerDesc linear_sampler() {
  res::SamplerDesc sd;
  sd.min_filter = res::FilterMode::Linear;
  sd.mag_filter = res::FilterMode::Linear;
  sd.wrap_u = res::WrapMode::ClampToEdge;
  sd.wrap_v = res::WrapMode::ClampToEdge;
  return sd;
}

}  // namespace

TEST(DescriptorSlots, NamedTableCreatesOneDescriptorSetOnDevice) {
  auto d = require_sw_device();
  if (!d) return;

  // 稀疏 binding(0 和 3):既验证"按 binding 号建布局",也验证不是按下标。
  auto pd = named_desc({slot(0, DescriptorKind::Cube, kFrag),
                        slot(3, DescriptorKind::Texture2D, kFrag)});
  auto pr = d->create_pipeline(pd);
  ASSERT_TRUE(pr.ok()) << pr.message();
  res::IPipeline* p = pr.value().get();

  // 声明了槽位 → **恰好 1 个** set(裁定 X1:不做多集)。
  EXPECT_EQ(p->descriptor_set_count(), 1u);
  EXPECT_EQ(p->declared_texture_slots(), 2u);
  EXPECT_EQ(p->sampled_texture_slots(), 0u) << "命名表通路的 sampled_texture_slots 必须为 0";

  auto* vp = dynamic_cast<backend::VulkanPipeline*>(p);
  ASSERT_NE(vp, nullptr);
  EXPECT_TRUE(vp->has_descriptor_set());
  EXPECT_NE(vp->vk_set_layout(), VK_NULL_HANDLE);
  EXPECT_NE(vp->vk_pipeline_layout(), VK_NULL_HANDLE);

  // 槽位种类来自表本身(不是靠句柄猜)。
  const res::DescriptorSlot* s0 = vp->descriptor_slot(0);
  ASSERT_NE(s0, nullptr);
  EXPECT_EQ(s0->kind, DescriptorKind::Cube);
  const res::DescriptorSlot* s3 = vp->descriptor_slot(3);
  ASSERT_NE(s3, nullptr);
  EXPECT_EQ(s3->kind, DescriptorKind::Texture2D);
  EXPECT_EQ(vp->descriptor_slot(1), nullptr) << "没声明的 binding 必须查不到";
}

TEST(DescriptorSlots, NamedBindSucceedsOnDevice) {
  auto d = require_sw_device();
  if (!d) return;

  auto pd = named_desc({slot(0, DescriptorKind::Cube, kFrag),
                        slot(3, DescriptorKind::Texture2D, kFrag)});
  auto pr = d->create_pipeline(pd);
  ASSERT_TRUE(pr.ok()) << pr.message();
  res::IPipeline* p = pr.value().get();

  std::unique_ptr<res::ICubeMap> cube = make_cube(*d);
  ASSERT_NE(cube, nullptr);
  std::unique_ptr<res::ITexture> tex = make_texture(*d);
  ASSERT_NE(tex, nullptr);
  auto sm = d->create_sampler(linear_sampler());
  ASSERT_TRUE(sm.ok()) << sm.message();
  res::ISampler* smp = sm.value().get();

  mb::device::TargetDesc td;
  td.kind = mb::device::TargetDesc::Kind::Offscreen;
  td.extent = {16, 16};
  td.with_depth = false;
  auto tgt = d->create_offscreen_target(td);
  ASSERT_TRUE(tgt.ok()) << tgt.message();

  auto cl = d->create_command_list();
  ASSERT_TRUE(cl.ok()) << cl.message();
  res::ICommandList* cmd = cl.value().get();

  // 设备对象要先把"句柄 → 对象"登记进命令列表(公共面只有 ResourceId)。
  auto* vcl = dynamic_cast<backend::VulkanCommandList*>(cmd);
  ASSERT_NE(vcl, nullptr);
  ASSERT_TRUE(vcl->remember_cube_map(cube->id(), cube.get()).ok());
  ASSERT_TRUE(vcl->remember_texture_sampler(tex->id(), tex.get(), smp->id(), smp).ok());

  res::RenderPassDesc rp;
  rp.target = tgt.value().get();
  rp.clear_color = true;
  ASSERT_TRUE(cmd->begin_pass(rp).ok());
  ASSERT_TRUE(cmd->bind_pipeline(p, p->hash()).ok());

  const res::Status sc = cmd->bind_sampled_cube(cube->id(), smp->id(), 0);
  EXPECT_TRUE(sc.ok()) << "cube 绑定到 Cube 槽位应当成功: " << sc.message;
  const res::Status st = cmd->bind_sampled_texture_at(tex->id(), smp->id(), 3);
  EXPECT_TRUE(st.ok()) << "2D 纹理绑定到 Texture2D 槽位应当成功: " << st.message;

  // 命令流里各自一条,且 op 不同(cube 走 BindSampledCube,其它走 BindSampledTexture)。
  EXPECT_EQ(vcl->op_count(backend::CommandOp::BindSampledCube), 1u);
  EXPECT_EQ(vcl->op_count(backend::CommandOp::BindSampledTexture), 1u);

  // 种类不匹配的两条必须被拒,而且不会污染已录好的两条。
  EXPECT_FALSE(cmd->bind_sampled_texture_at(tex->id(), smp->id(), 0).ok())
      << "2D 纹理绑到 Cube 槽位必须被拒";
  EXPECT_FALSE(cmd->bind_sampled_cube(cube->id(), smp->id(), 3).ok())
      << "cube 绑到 Texture2D 槽位必须被拒";
  EXPECT_FALSE(cmd->bind_sampled_texture_at(tex->id(), smp->id(), 1).ok())
      << "没声明的 binding 必须被拒";
  EXPECT_EQ(vcl->op_count(backend::CommandOp::BindSampledCube), 1u);
  EXPECT_EQ(vcl->op_count(backend::CommandOp::BindSampledTexture), 1u);

  ASSERT_TRUE(cmd->end_pass().ok());
  const res::Status sub = cmd->submit_and_wait();
  EXPECT_TRUE(sub.ok()) << "提交失败(描述符集/布局不匹配会在这里暴露): " << sub.message;
  EXPECT_EQ(vcl->submit_count(), 1u);
}

TEST(DescriptorSlots, LegacyPathUnchangedOnDevice) {
  auto d = require_sw_device();
  if (!d) return;

  // 老通路:1 个槽、binding=0、数组下标 0。这条路径必须与扩展前逐字节一致。
  auto pr = d->create_pipeline(legacy_desc(1));
  ASSERT_TRUE(pr.ok()) << pr.message();
  res::IPipeline* p = pr.value().get();
  EXPECT_EQ(p->descriptor_set_count(), 1u);
  EXPECT_EQ(p->sampled_texture_slots(), 1u);
  EXPECT_EQ(p->declared_texture_slots(), 1u);

  auto* vp = dynamic_cast<backend::VulkanPipeline*>(p);
  ASSERT_NE(vp, nullptr);
  ASSERT_TRUE(vp->has_descriptor_set());
  // 旧模型下 binding 0 是"合成的 Texture2D 槽"(不是命名表里的一行)。
  const res::DescriptorSlot* s0 = vp->descriptor_slot(0);
  ASSERT_NE(s0, nullptr);
  EXPECT_EQ(s0->kind, DescriptorKind::Texture2D);

  std::unique_ptr<res::ITexture> tex = make_texture(*d);
  ASSERT_NE(tex, nullptr);
  auto sm = d->create_sampler(linear_sampler());
  ASSERT_TRUE(sm.ok()) << sm.message();
  res::ISampler* smp = sm.value().get();

  mb::device::TargetDesc td;
  td.kind = mb::device::TargetDesc::Kind::Offscreen;
  td.extent = {16, 16};
  td.with_depth = false;
  auto tgt = d->create_offscreen_target(td);
  ASSERT_TRUE(tgt.ok()) << tgt.message();

  auto cl = d->create_command_list();
  ASSERT_TRUE(cl.ok()) << cl.message();
  res::ICommandList* cmd = cl.value().get();
  auto* vcl = dynamic_cast<backend::VulkanCommandList*>(cmd);
  ASSERT_NE(vcl, nullptr);
  ASSERT_TRUE(vcl->remember_texture_sampler(tex->id(), tex.get(), smp->id(), smp).ok());

  res::RenderPassDesc rp;
  rp.target = tgt.value().get();
  rp.clear_color = true;
  ASSERT_TRUE(cmd->begin_pass(rp).ok());
  ASSERT_TRUE(cmd->bind_pipeline(p, p->hash()).ok());
  // bind_sampled_texture(slot=0)在旧模型下必须照常成功。
  const res::Status s = cmd->bind_sampled_texture(tex->id(), smp->id(), 0);
  EXPECT_TRUE(s.ok()) << s.message;
  EXPECT_EQ(vcl->op_count(backend::CommandOp::BindSampledTexture), 1u);
  ASSERT_TRUE(cmd->end_pass().ok());
  EXPECT_TRUE(cmd->submit_and_wait().ok());
}

TEST(DescriptorSlots, BothModelsAtOnceIsRejectedOnDevice) {
  auto d = require_sw_device();
  if (!d) return;
  // 设备态也必须拒绝非法组合(不能因为建立了设备就放宽校验)。
  auto pd = named_desc({slot(0, DescriptorKind::Cube, kFrag)});
  pd.sampled_texture_slots = 1;
  auto pr = d->create_pipeline(pd);
  ASSERT_FALSE(pr.ok()) << "两套描述符模型同时声明必须在设备态也被拒";
  EXPECT_NE(pr.message().find("descriptorSlots"), std::string::npos) << pr.message();
}
