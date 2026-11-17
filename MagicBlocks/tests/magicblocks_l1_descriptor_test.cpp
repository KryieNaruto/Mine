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

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <string>
#include <vector>

#include "magicblocks/device/render_device.h"
#include "magicblocks/device/render_target.h"
#include "magicblocks/primitives/batch.h"
#include "magicblocks/primitives/mesh.h"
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
namespace dev = magicblocks::device;
namespace mbp = magicblocks::primitives;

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

// skyFS 在 .slang 里**声明了**的两个槽位,值是反射的事实,不是这里编的:
//   set=0 binding=1  skyFSpc        UNIFORM_BUFFER  block_bytes=64  stage=Frag
//   set=0 binding=0  skyFSuSkyCube  Cube            count=1         stage=Frag
//   (见 shaders/generated/magicblocks_shader_reflection.h 的 kSkyFSBindings)
//
// 【为什么这个常量必须存在 —— t40 守卫就是这么抓出来的】
// 上面原先把 `push_constant_bytes` 改成从反射取,却把**描述符槽位**留着让人
// 在用例里手写 `{Cube b0, Texture2D b3}`。于是这条管线声明了 skyFS 的字节码,
// 却对 skyFS 真有的两个槽位只写了一个(还写了一个它没有的 b3)。
// 以前没人报:反射兜底会悄悄把 b1 补进 layout,校验层不报 07988,而命令层按
// 调用方那份表判,**b1 永远不会被绑** —— 正是"TheSky 的 inv_proj_rot 读全 0"。
// t40 的 A ⊋ B 守卫把这件事变成了 `create_pipeline` 返回 Invalid。
//
// 现在改法跟 `push_constant_bytes` 那一段同一个口径:**从反射取**。
// 用例仍可在这条基线上按需增删(它自己声明的 b3 是"调用方多声明"的方向,
// 不触发守卫)。
res::PipelineDesc sky_fs_desc() {
  res::PipelineDesc d = named_desc({});
  auto slots = mb::resources::reflect::make_descriptor_slots(
      mb::resources::reflect::EntryKey{"sky", "skyFS", "fragment"});
  if (slots.ok()) {
    d.descriptorSlots = slots.take();
  } else {
    // 反射失败说明产物/表坏了,不是本用例要考的事;留空让建管线处如实报错。
    std::fprintf(stderr, "[MB][l1_descriptor_test] 反射给不出 skyFS 的槽位表: %s\n",
                 slots.status().message.c_str());
  }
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
  // upload() 只入队;不 flush 的话 VkImage 停在 UNDEFINED。本文件只绑定不绘制,
  // 所以以前这里漏了 flush 也不会红 —— 正是「测试绿、功能坏」。补上以对齐真实用法。
  const res::Status f = t.value()->flush();
  if (!f.ok()) {
    ADD_FAILURE() << "flush: " << f.message;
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
  // 与 2D 同理:upload_face 只入队,GPU 拷贝与布局转换都在 flush() 里(见
  // vulkan_cubemap.cpp 文件头注释「一次 flush 转整图」)。这里以前同样漏了。
  const res::Status f = c.value()->flush();
  if (!f.ok()) {
    ADD_FAILURE() << "cube flush: " << f.message;
    return nullptr;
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

  // 从 skyFS 的**真实**槽位表出发(b0 Cube + b1 UBO),再**加**一条稀疏 binding 3。
  //
  // 为什么要从真实表出发而不是自己拼 {Cube b0, Texture2D b3}:
  // 这条管线的字节码就是 skyVS+skyFS,它真有的槽位是 b0/b1。自己拼一张只有 b0/b3
  // 的表,等于"布局按反射建了 b1、调用方却说我没有 b1" —— t40 的守卫会(正确地)
  // 拒掉它。用例要考的是"按 binding 号建布局、不是按下标",那条 b3 保留即可;
  // b1 是这条管线的事实,不该为了凑用例删掉。
  auto pd = sky_fs_desc();
  pd.descriptorSlots.push_back(slot(3, DescriptorKind::Texture2D, kFrag));
  auto pr = d->create_pipeline(pd);
  ASSERT_TRUE(pr.ok()) << pr.message();
  res::IPipeline* p = pr.value().get();

  // 声明了槽位 → **恰好 1 个** set(裁定 X1:不做多集)。
  EXPECT_EQ(p->descriptor_set_count(), 1u);
  EXPECT_EQ(p->declared_texture_slots(), 3u)
      << "skyFS 真实 2 槽 + 本用例加的 1 槽";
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
  const res::DescriptorSlot* s1 = vp->descriptor_slot(1);
  ASSERT_NE(s1, nullptr);
  EXPECT_EQ(s1->kind, DescriptorKind::UniformBuffer) << "skyFS 的 b1 是 skyFSpc";
  const res::DescriptorSlot* s3 = vp->descriptor_slot(3);
  ASSERT_NE(s3, nullptr);
  EXPECT_EQ(s3->kind, DescriptorKind::Texture2D);
  EXPECT_EQ(vp->descriptor_slot(2), nullptr) << "没声明的 binding 必须查不到";
}

TEST(DescriptorSlots, NamedBindSucceedsOnDevice) {
  auto d = require_sw_device();
  if (!d) return;

  // 同 NamedTableCreatesOneDescriptorSetOnDevice:从 skyFS 的真实表出发 + 加 b3。
  auto pd = sky_fs_desc();
  pd.descriptorSlots.push_back(slot(3, DescriptorKind::Texture2D, kFrag));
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

// ============================================================================
// 四、纹理上传契约:upload 之后**必须**能提交,否则 2D 纹理的 VkImage
//     永远停在 UNDEFINED,第一次被采样就是 VUID-vkCmdDraw-None-09600
// ============================================================================
//
// 为什么这一节必须"真的画一帧",而不是像上面那样只提交命令流:
//   上面两条 OnDevice 用例 bind 完就 submit,**一条 draw 都没有**。09600 是
//   "绘制时采样了一张布局不是 SHADER_READ_ONLY_OPTIMAL 的图" —— 没有 draw 就
//   不可能触发。缺陷因此躲过了整套描述符用例:测试绿,功能坏。
//
// 这也是 t25 的核心教训:断言的**作用域**要和缺陷的**触发点**对齐。绑描述符
// 只证明了"描述符集里写了这张图的视图",没证明"这张图的内容已经到位"。
//
// 用的 shader 是 l3SceneTextured(VS 与 FS 都采样 uStampTex):采样发生在
// **顶点阶段**,一个 4x4 的 quad 就能让每个顶点都命中,整帧不会因为"没覆盖到
// 采样点"而侥幸不报错。

namespace {

// l3SceneTextured 的管线描述:顶点布局从**反射**取,不手写。
//
// 本文件开头记过一次教训:手写"只要能建出管线"的极简布局,会让三条设备态用例
// 命中 VUID-...-Input-08733 并且照样 PASSED。这里不再重蹈。
res::PipelineDesc textured_pipeline_desc() {
  res::PipelineDesc d;
  auto layout = mb::resources::reflect::make_vertex_layout(
      mb::resources::reflect::EntryKey{"scene", "l3SceneTexturedVS", "vertex"});
  if (!layout.ok()) {
    ADD_FAILURE() << "反射产出 l3SceneTexturedVS 顶点布局失败: " << layout.status().message;
    return d;
  }
  d.vertexLayout = layout.value();

  res::ShaderModule vs;
  vs.stage = res::ShaderStage::Vertex;
  vs.spirv = reinterpret_cast<const std::uint8_t*>(magicblocks::shaders::kL3SceneTexturedVS);
  vs.size_bytes = magicblocks::shaders::kL3SceneTexturedVSSize;
  vs.entry_point = mb::resources::reflect::entry_point_name_for_symbol("kL3SceneTexturedVS");
  d.stages.push_back(vs);

  res::ShaderModule fs;
  fs.stage = res::ShaderStage::Fragment;
  fs.spirv = reinterpret_cast<const std::uint8_t*>(magicblocks::shaders::kL3SceneTexturedFS);
  fs.size_bytes = magicblocks::shaders::kL3SceneTexturedFSSize;
  fs.entry_point = mb::resources::reflect::entry_point_name_for_symbol("kL3SceneTexturedFS");
  d.stages.push_back(fs);

  d.blend.enabled = false;
  d.depth.depthTest = false;
  d.depth.depthWrite = false;
  d.raster.cull = res::CullMode::None;
  // push 尺寸同样从反射算(两个阶段取较大者),不写死 128。
  std::uint32_t push = 0;
  for (const res::ShaderModule& m : d.stages) {
    auto pc = mb::resources::reflect::find_push_constants_by_entry(m.entry_point);
    if (!pc.ok() || pc.value()->size_bytes <= push) continue;
    push = pc.value()->size_bytes;
  }
  d.push_constant_bytes = push;
  // t34 B：l3SceneTexturedVSpc 已从 push constant 迁到 **binding 1** 的 128B UBO，
  // 而 binding 0 留给 uStampTex。所以这里的槽位表必须能同时表达"b0 纹理 + b1 UBO"，
  // 手写单条 `{b0 Texture2D}` 会让 UBO 在 layout 里根本不存在 → 绑不上。
  //
  // 直接取反射（与 l3_cli / fsk_cli / sketch_session 同一口径），不再手写：
  // make_descriptor_slots 会把该入口声明的全部 binding 都产出来。
  // 说明：`bind_uniform_buffer` 的闸门读 `desc().descriptorSlots` 原始声明
  // （vulkan_command.cpp:1110），所以这张表就是绑定能否成立的前提。
  {
    auto slots = mb::resources::reflect::make_descriptor_slots(
        mb::resources::reflect::EntryKey{"scene", "l3SceneTexturedVS", "vertex"});
    if (!slots.ok()) {
      ADD_FAILURE() << "反射产出 l3SceneTexturedVS 描述符槽位失败: "
                    << slots.status().message;
      return d;
    }
    d.descriptorSlots = slots.value();
    d.sampled_texture_slots = 0;  // 与 descriptorSlots 互斥
  }
  return d;
}

constexpr res::u32 kDrawSide = 16;

// t34 B：l3SceneTexturedVSpc 是 set 0 / **binding 1** 的 UNIFORM_BUFFER（128B），
// binding 0 留给 uStampTex。数字来源：
// shaders/generated/magicblocks_shader_reflection.h 的 kL3SceneTexturedVSBindings。
constexpr res::u32 kTexturedUboBinding = 1;

// 一次"上传 → 绑定 → 真的画"的完整帧。
//
// submit_flush=false 时**故意不调 flush()** —— 那是变异体(对照组),用来证明
// 本用例真的能抓到"忘记提交"这个缺陷,而不是恒绿。
struct DrawFrame {
  bool ok = false;
  std::string error;
  dev::u32 validation_errors = 0;
  std::vector<std::uint8_t> px;
};

DrawFrame draw_textured_frame(dev::IRenderDevice& device, bool submit_flush) {
  DrawFrame out;
  auto* alloc = device.memory_allocator();
  if (alloc == nullptr) {
    out.error = "设备没有内存分配器";
    return out;
  }
  for (res::MemoryKind kind :
       {res::MemoryKind::Vertex, res::MemoryKind::Index, res::MemoryKind::Texture,
        res::MemoryKind::Staging}) {
    if (auto s = alloc->reserve_pages(kind, 2); !s.ok()) {
      out.error = "reserve_pages 失败: " + s.message;
      return out;
    }
  }

  // ---- 1) 2D 纹理:upload() 之后按契约 flush() 提交 ----
  res::TextureDesc td;
  td.extent = {kDrawSide, kDrawSide};
  td.format = dev::Format::RGBA8_UNORM;
  auto tex = device.create_texture(td);
  if (!tex.ok()) {
    out.error = "create_texture: " + tex.message();
    return out;
  }
  // 全白:片元里 base = vColor.rgb * stampR,白贴图让颜色只由实例基色决定,
  // 于是"贴图没到位"不会掩盖成"颜色算错",两个故障点可以分开判。
  const std::vector<std::uint8_t> white(static_cast<std::size_t>(kDrawSide) * kDrawSide * 4u, 0xFF);
  if (auto s = tex.value()->upload(white.data(), white.size()); !s.ok()) {
    out.error = "texture upload: " + s.message;
    return out;
  }
  if (submit_flush) {
    if (auto s = tex.value()->flush(); !s.ok()) {
      out.error = "texture flush: " + s.message;
      return out;
    }
  }

  auto sm = device.create_sampler(linear_sampler());
  if (!sm.ok()) {
    out.error = "create_sampler: " + sm.message();
    return out;
  }
  res::ISampler* smp = sm.value().get();

  // ---- 2) 几何:一个 4x4 的 quad(顶点流 0,MeshVert 48B) ----
  // 顶点流 0 直接复用 mbp::Vertex —— 它本身就是"48 字节 + 与反射逐条对齐"的
  // 那个真值源(mesh.h 里有 static_assert,偏移见其文件头注释:
  // position 0 / normal 16 / color 32 / uv 36)。
  //
  // 这里**不要**再手写一个"看起来一样"的结构体:第一次写的时候我漏算了
  // normal 后的 4 字节填充,static_assert 立刻炸出来 —— 而这正是本项目
  // 反复踩过的"手写布局与反射分叉"那一类错误。用现成类型把它从根上去掉。
  static_assert(sizeof(mbp::Vertex) == 48, "顶点流 0 的 stride 必须与反射一致");
  const float h = 0.8f;
  auto mk = [](float x, float y, float u, float v) {
    mbp::Vertex vt;
    vt.position[0] = x;
    vt.position[1] = y;
    vt.position[2] = 0.0f;
    vt.normal[0] = 0.0f;
    vt.normal[1] = 0.0f;
    vt.normal[2] = 1.0f;
    vt.color[0] = 255;
    vt.color[1] = 255;
    vt.color[2] = 255;
    vt.color[3] = 255;
    vt.uv[0] = u;
    vt.uv[1] = v;
    return vt;
  };
  const mbp::Vertex verts[4] = {
      mk(-h, -h, 0.0f, 0.0f),
      mk(h, -h, 1.0f, 0.0f),
      mk(h, h, 1.0f, 1.0f),
      mk(-h, h, 0.0f, 1.0f),
  };
  const std::uint32_t idx[6] = {0, 1, 2, 0, 2, 3};

  res::BufferDesc vbd;
  vbd.size = sizeof(verts);
  vbd.usage = res::BufferUsage::Vertex;
  auto vb = device.create_buffer(vbd);
  if (!vb.ok()) {
    out.error = "create_buffer(vertex): " + vb.message();
    return out;
  }
  if (auto s = vb.value()->upload(verts, sizeof(verts)); !s.ok()) {
    out.error = "vertex upload: " + s.message;
    return out;
  }
  vb.value()->flush_pending();

  res::BufferDesc ibd;
  ibd.size = sizeof(idx);
  ibd.usage = res::BufferUsage::Index;
  auto ib = device.create_buffer(ibd);
  if (!ib.ok()) {
    out.error = "create_buffer(index): " + ib.message();
    return out;
  }
  if (auto s = ib.value()->upload(idx, sizeof(idx)); !s.ok()) {
    out.error = "index upload: " + s.message;
    return out;
  }
  ib.value()->flush_pending();

  // ---- 3) 实例数据:恒等模型矩阵 + 纯红基色 ----
  mbp::InstanceAttribs inst{};
  inst.model[0] = 1.0f;
  inst.model[5] = 1.0f;
  inst.model[10] = 1.0f;
  inst.model[15] = 1.0f;
  inst.base_color[0] = 1.0f;
  inst.base_color[1] = 0.0f;
  inst.base_color[2] = 0.0f;
  inst.base_color[3] = 1.0f;
  inst.roughness = 1.0f;

  res::BufferDesc ib2d;
  ib2d.size = sizeof(inst);
  ib2d.usage = res::BufferUsage::Vertex;
  auto inb = device.create_buffer(ib2d);
  if (!inb.ok()) {
    out.error = "create_buffer(instance): " + inb.message();
    return out;
  }
  if (auto s = inb.value()->upload(&inst, sizeof(inst)); !s.ok()) {
    out.error = "instance upload: " + s.message;
    return out;
  }
  inb.value()->flush_pending();

  // ---- 4) 管线 + 目标 ----
  auto pr = device.create_pipeline(textured_pipeline_desc());
  if (!pr.ok()) {
    out.error = "create_pipeline: " + pr.message();
    return out;
  }
  res::IPipeline* pipe = pr.value().get();

  dev::TargetDesc tgd;
  tgd.kind = dev::TargetDesc::Kind::Offscreen;
  tgd.extent = {kDrawSide, kDrawSide};
  tgd.with_depth = false;
  tgd.format = dev::Format::RGBA8_UNORM;
  auto tgt = device.create_offscreen_target(tgd);
  if (!tgt.ok()) {
    out.error = "create_offscreen_target: " + tgt.message();
    return out;
  }

  auto cl = device.create_command_list();
  if (!cl.ok()) {
    out.error = "create_command_list: " + cl.message();
    return out;
  }
  res::ICommandList* cmd = cl.value().get();

  // 句柄 → 对象的登记是公共面之外的一步(见上文 OnDevice 用例的说明)。
  auto* vcl = dynamic_cast<backend::VulkanCommandList*>(cmd);
  if (vcl == nullptr) {
    out.error = "拿不到 VulkanCommandList";
    return out;
  }
  if (auto s = vcl->remember_texture_sampler(tex.value()->id(), tex.value().get(), smp->id(), smp);
      !s.ok()) {
    out.error = "remember_texture_sampler: " + s.message;
    return out;
  }

  res::RenderPassDesc rp;
  rp.target = tgt.value().get();
  rp.clear_color = true;
  rp.clear_color_rgba[0] = 0.0f;
  rp.clear_color_rgba[1] = 1.0f;  // 清成纯绿:画上去的红必须能把它盖掉
  rp.clear_color_rgba[2] = 0.0f;
  rp.clear_color_rgba[3] = 1.0f;
  rp.clear_depth = false;
  if (auto s = cmd->begin_pass(rp); !s.ok()) {
    out.error = "begin_pass: " + s.message;
    return out;
  }

  if (auto s = cmd->bind_pipeline(pipe, pipe->hash()); !s.ok()) {
    out.error = "bind_pipeline: " + s.message;
    return out;
  }

  res::Viewport vpw;
  vpw.width = static_cast<float>(kDrawSide);
  vpw.height = static_cast<float>(kDrawSide);
  cmd->set_viewport(vpw);
  res::ScissorRect scr;
  scr.width = kDrawSide;
  scr.height = kDrawSide;
  cmd->set_scissor(scr);

  // ★ 被测的那一步:把 2D 纹理绑到命名表里的 Texture2D 槽(binding 0)。
  if (auto s = cmd->bind_sampled_texture_at(tex.value()->id(), smp->id(), 0); !s.ok()) {
    out.error = "bind_sampled_texture_at: " + s.message;
    return out;
  }

  struct PC {
    float view_proj[16];
    float normal_matrix[16];
  } pc{};
  pc.view_proj[0] = 1.0f;
  pc.view_proj[5] = 1.0f;
  pc.view_proj[10] = 1.0f;
  pc.view_proj[15] = 1.0f;
  pc.normal_matrix[0] = 1.0f;
  pc.normal_matrix[5] = 1.0f;
  pc.normal_matrix[10] = 1.0f;
  pc.normal_matrix[15] = 1.0f;
  // t34 B：每帧相机常量从 push constant 迁到 **binding 1** 的 128B UBO
  // （std140 = 128，C++ sizeof(PC) = 128，两边一致）。原来的 push_constants
  // 在管线没有 push 块时 stage_mask 返回 0，被 vulkan_command.cpp:466 拒掉。
  //
  // 每帧一次：本函数一次录制只发一个 draw，写一次共享给该 draw，安全。
  // 缓冲由函数作用域持有 —— submit 在第 984 行、本函数返回之前发生。
  std::unique_ptr<res::IBuffer> ubo_owner;
  {
    if (auto s = alloc->reserve_pages(res::MemoryKind::Uniform, 1); !s.ok()) {
      out.error = "reserve_pages(Uniform): " + s.message;
      return out;
    }
    res::BufferDesc ubd;
    ubd.size = sizeof(pc);
    ubd.usage = res::BufferUsage::Uniform;
    auto ub = device.create_buffer(ubd);
    if (!ub.ok()) {
      out.error = "create_buffer(ubo): " + ub.message();
      return out;
    }
    ubo_owner = std::move(ub.value());
    if (auto s = ubo_owner->upload(&pc, sizeof(pc)); !s.ok()) {
      out.error = "ubo upload: " + s.message;
      return out;
    }
    ubo_owner->flush_pending();  // upload 只是入队
    if (auto s = cmd->bind_uniform_buffer(ubo_owner->id(), kTexturedUboBinding); !s.ok()) {
      out.error = "bind_uniform_buffer: " + s.message;
      return out;
    }
  }

  if (auto s = cmd->bind_vertex_buffer(vb.value()->id(), 0); !s.ok()) {
    out.error = "bind_vertex_buffer(0): " + s.message;
    return out;
  }
  if (auto s = cmd->bind_vertex_buffer(inb.value()->id(), 1); !s.ok()) {
    out.error = "bind_vertex_buffer(1): " + s.message;
    return out;
  }
  if (auto s = cmd->bind_index_buffer(ib.value()->id(), res::IndexFormat::UInt32); !s.ok()) {
    out.error = "bind_index_buffer: " + s.message;
    return out;
  }

  // ★ 真的画。没有这一步,09600 永远不会触发(见本节开头的说明)。
  res::DrawArgs da;
  da.index_count = 6;
  da.instance_count = 1;
  if (auto s = cmd->draw_indexed(da); !s.ok()) {
    out.error = "draw_indexed: " + s.message;
    return out;
  }

  if (auto s = cmd->end_pass(); !s.ok()) {
    out.error = "end_pass: " + s.message;
    return out;
  }
  if (auto s = device.submit_command_list(*cmd); !s.ok()) {
    out.error = "submit_command_list: " + s.message;
    return out;
  }

  out.px.assign(static_cast<std::size_t>(kDrawSide) * kDrawSide * 4u, 0);
  if (auto s = tgt.value()->readback_rgba8(out.px.data(), out.px.size()); !s.ok()) {
    out.error = "readback: " + s.message;
    return out;
  }
  out.validation_errors = device.validation_error_count();
  out.ok = true;
  return out;
}

}  // namespace

// 上传并提交之后,2D 纹理被绑进描述符、真的画一帧 —— 必须零验证层错误,
// 且贴图内容(纯红 = 基色,贴图是纯白)真的落到了目标上。
TEST(DescriptorSlots, FlushedTextureDrawsWithoutLayoutError) {
  auto d = require_sw_device();
  if (!d) return;

  const DrawFrame f = draw_textured_frame(*d, /*submit_flush=*/true);
  ASSERT_TRUE(f.ok) << f.error;
  // 零验证层错误就是"VkImage 在绘制时已经不是 UNDEFINED"的直接证据:
  // 缺 flush 时这里会是 1(以及一条 VUID-vkCmdDraw-None-09600)。
  EXPECT_EQ(f.validation_errors, 0u)
      << "2D 纹理没被提交就参与了采样(upload 之后必须 flush)";

  // 像素断言:quad 覆盖整张 16x16,贴图纯白 × 基色纯红 → 中心必须是**红**的。
  //
  // 阈值说明:不是 255。l3_scene_textured.frag 的 lit = base*(diffuse+fill)
  // + spec + emissive,法线 (0,0,1) 下 diffuse≈0.87、fill=0.15,粗糙度 1.0 时
  // spec 很小,实测 R≈184。这里要判的是"红压过绿/蓝"这个**色彩关系",
  // 不是精确亮度 —— 精确亮度属于像素 golden 用例的事(scene/光照一改就会漂)。
  // 所以判据取:R 显著高于 G/B,且明显高于清屏绿(R=0)那一侧。
  const std::size_t c = (static_cast<std::size_t>(kDrawSide / 2) * kDrawSide + kDrawSide / 2) * 4u;
  EXPECT_GT(f.px[c + 0], 120) << "中心像素 R 太低:贴图/基色没有真的参与着色";
  EXPECT_GT(f.px[c + 0], f.px[c + 1] + 60) << "R 没有显著高于 G:很可能还是清屏绿(quad 没画上去)";
  EXPECT_GT(f.px[c + 0], f.px[c + 2] + 60) << "R 没有显著高于 B";
}

// 阴性对照(变异体):**故意不 flush** 时必须能被抓到。
//
// 这条用例的作用不是"再验证一次缺陷",而是证明上面那条不是恒真断言 ——
// 一个永远为 0 的计数和一个真的守住契约的计数,在这里必须给出不同的结果。
// t24 的教训:只报"== 0"分不出"防线有效"和"断言写错"。
//
// ⚠️ 这条用例**故意**产出一条 VUID-vkCmdDraw-None-09600。
// 统计 [vk-ERROR] 总数时要把它算进去(它是有意制造的,不是回归)。
TEST(DescriptorSlots, UnflushedTextureDrawRaisesLayoutError) {
  auto d = require_sw_device();
  if (!d) return;

  const DrawFrame f = draw_textured_frame(*d, /*submit_flush=*/false);
  ASSERT_TRUE(f.ok) << f.error;
  EXPECT_GE(f.validation_errors, 1u)
      << "不 flush 竟然没有验证层错误 —— 上一条用例的 ==0 断言可能就是恒真的";
}

// ============================================================================
// t26:uniform buffer 通道
// ============================================================================
//
// 守的是什么(用户裁定 #3):**只允许频繁更改的数据用 push constant,参数类禁止**。
// 参数类常数(view_proj / normal_matrix / lighting)要搬走,而搬走的目的地是 UBO。
//
// 这一组用例的存在理由,是"通道存在 ≠ 验证过":
//   - 反射能把 UBO 报成 descriptor_type=6      —— 只证明元数据
//   - layout 能建出来且 vkCreateGraphicsPipelines 成功 —— 只证明**没被校验层拒绝**
//   - 真的写进一块 buffer,再让着色器把它读出来,像素值与写入值一致 —— 这才叫通了
//
// 所以下面每一组都是"写到 GPU、读回来、逐通道比对",不是"调用返回 Ok"。
// 三条阴性对照各自单独跑、单独留原始输出:
//   A) 完全不绑 UBO                → 期望像素不等于写入值(数据真的来自 UBO)
//   B) 把 descriptorType 写成 SSBO → 期望校验层报错(类型必须匹配)
//   C) range 小于着色器块大小      → 期望硬失败,并带上两个数字
//
// 为什么用 ubo_probe 而不是现有管线:这一轮只打通**通道**,迁移管线会同时改动
// 用户可见行为,两件事混在一起时分不清"通道坏了"还是"迁移坏了"。
namespace {

// 与 shaders/ubo_probe.vert|frag 的 `ProbeParams` 逐字节对应(std140):
//   base_color  @0   16B
//   tint_offset @16  16B
// 合计 32B —— 与反射出的块大小相等(下面 static_assert 用它交叉核对反射)。
struct UboProbeParams {
  float base_color[4];
  float tint_offset[4];
};
static_assert(sizeof(UboProbeParams) == 32, "ProbeParams 必须与 std140 块 32B 一致");

constexpr res::u32 kUboProbeSide = 16;

// 探针管线:顶点布局从反射取(不手写),descriptorSlots 从反射取。
//
// ★ descriptorSlots **必须**来自 make_descriptor_slots 而不是手写一条
//   {0, 0, UniformBuffer} —— 手写就等于绕过了"L1 反射是否接受 UBO"这个
//   本轮要验证的关键环节,用例会在被测代码坏掉时照样绿。
res::PipelineDesc ubo_probe_pipeline_desc(std::string* why) {
  res::PipelineDesc d;
  auto layout = mb::resources::reflect::make_vertex_layout(
      mb::resources::reflect::EntryKey{"ubo_probe", "uboProbeVS", "vertex"});
  if (!layout.ok()) {
    *why = "反射产出 uboProbeVS 顶点布局失败: " + layout.status().message;
    return d;
  }
  d.vertexLayout = layout.value();

  res::ShaderModule vs;
  vs.stage = res::ShaderStage::Vertex;
  vs.spirv = reinterpret_cast<const std::uint8_t*>(magicblocks::shaders::kUboProbeVS);
  vs.size_bytes = magicblocks::shaders::kUboProbeVSSize;
  vs.entry_point = mb::resources::reflect::entry_point_name_for_symbol("kUboProbeVS");
  d.stages.push_back(vs);

  res::ShaderModule fs;
  fs.stage = res::ShaderStage::Fragment;
  fs.spirv = reinterpret_cast<const std::uint8_t*>(magicblocks::shaders::kUboProbeFS);
  fs.size_bytes = magicblocks::shaders::kUboProbeFSSize;
  fs.entry_point = mb::resources::reflect::entry_point_name_for_symbol("kUboProbeFS");
  d.stages.push_back(fs);

  d.blend.enabled = false;
  d.depth.depthTest = false;
  d.depth.depthWrite = false;
  d.raster.cull = res::CullMode::None;

  // 探针**没有 push constant**:块是 UBO。这里显式取反射值(应为 0)而不是写死 0,
  // 这样"哪天有人给探针加了 push 块"会在这里露出来。
  std::uint32_t push = 0;
  for (const res::ShaderModule& m : d.stages) {
    auto pc = mb::resources::reflect::find_push_constants_by_entry(m.entry_point);
    if (!pc.ok()) continue;
    if (pc.value()->size_bytes > push) push = pc.value()->size_bytes;
  }
  d.push_constant_bytes = push;

  // ★ 被测环节 1:L1 反射是否接受 UBO 并产出 UniformBuffer 槽位。
  auto slots = mb::resources::reflect::make_descriptor_slots(
      mb::resources::reflect::EntryKey{"ubo_probe", "uboProbeFS", "fragment"});
  if (!slots.ok()) {
    *why = "make_descriptor_slots(uboProbeFS) 失败: " + slots.status().message;
    return d;
  }
  d.descriptorSlots = slots.value();
  return d;
}

struct UboFrame {
  bool ok = false;
  std::string error;
  dev::u32 validation_errors = 0;
  std::uint32_t ubo_elements_in_layout = 0;
  std::uint32_t ubo_block_bytes = 0;
  std::vector<std::uint8_t> px;
};

// 一次完整的"写参数 → 绑 UBO → 画 → 读回"。
struct UboRunOptions {
  bool write_storage_type_instead = false;  // 阴性对照 B:把 descriptorType 写成 STORAGE_BUFFER
  std::uint32_t shader_block_bytes = 0;     // 阴性对照 C:0 = 用反射值
  // 写进 UBO 的 base_color(阴性对照 A 用它换数据,验证像素跟着变)。
  float base_color[4] = {0.25f, 0.50f, 0.75f, 1.0f};
};

UboFrame draw_ubo_probe_frame(dev::IRenderDevice& device, const UboRunOptions& opt) {
  UboFrame out;
  auto* alloc = device.memory_allocator();
  if (alloc == nullptr) {
    out.error = "设备没有内存分配器";
    return out;
  }
  for (res::MemoryKind kind : {res::MemoryKind::Vertex, res::MemoryKind::Staging,
                               res::MemoryKind::Uniform}) {
    if (auto s = alloc->reserve_pages(kind, 2); !s.ok()) {
      out.error = "reserve_pages 失败: " + s.message;
      return out;
    }
  }

  // ---- 1) 管线 ----
  std::string why;
  res::PipelineDesc pd = ubo_probe_pipeline_desc(&why);
  if (!why.empty()) {
    out.error = why;
    return out;
  }
  // 反射真的产出了 UniformBuffer 槽位吗?(被测环节 1 的可断言形态)
  for (const res::DescriptorSlot& s : pd.descriptorSlots) {
    if (s.kind == res::DescriptorKind::UniformBuffer) {
      ++out.ubo_elements_in_layout;
      out.ubo_block_bytes = s.uniform_block_bytes;
    }
  }
  // 对照 C:把管线声明里的块大小改大。必须改**描述符槽位本体**,
  // 不能只改 out.ubo_block_bytes —— 那只是回报给断言的副本,后端根本读不到,
  // 于是 bind_uniform_buffer 会照常成功,用例变成"验了个寂寞"。
  if (opt.shader_block_bytes != 0) {
    for (res::DescriptorSlot& s : pd.descriptorSlots) {
      if (s.kind == res::DescriptorKind::UniformBuffer) {
        s.uniform_block_bytes = opt.shader_block_bytes;
        out.ubo_block_bytes = s.uniform_block_bytes;
      }
    }
  }

  auto pr = device.create_pipeline(pd);
  if (!pr.ok()) {
    out.error = "create_pipeline: " + pr.message();
    return out;
  }
  res::IPipeline* pipe = pr.value().get();
  if (opt.write_storage_type_instead) {
    auto* vp = dynamic_cast<backend::VulkanPipeline*>(pipe);
    if (vp == nullptr) {
      out.error = "拿不到 VulkanPipeline,无法注入对照 B";
      return out;
    }
    vp->set_uniform_write_uses_storage_type_for_test(true);
  }

  // ---- 2) 顶点:全屏 quad(两个三角形),裁剪空间,无变换 ----
  // position 只有 xy,ubo 的 tint_offset 在 VS 里加在 xy 上(测试里给 0,几何不偏)。
  const float quad[] = {
      -1.0f, -1.0f, 1.0f, -1.0f, 1.0f, 1.0f, -1.0f, -1.0f, 1.0f, 1.0f, -1.0f, 1.0f,
  };
  res::BufferDesc vbd;
  vbd.size = sizeof(quad);
  vbd.usage = res::BufferUsage::Vertex;
  auto vb = device.create_buffer(vbd);
  if (!vb.ok()) {
    out.error = "create_buffer(vertex): " + vb.message();
    return out;
  }
  if (auto s = vb.value()->upload(quad, sizeof(quad)); !s.ok()) {
    out.error = "vertex upload: " + s.message;
    return out;
  }
  vb.value()->flush_pending();

  // ---- 3) uniform buffer:写入**可辨识**的参数值 ----
  //
  // 三个通道取三个互不相等的值(默认 0.25 / 0.50 / 0.75),任何一个读错通道都会
  // 把某个分量推到另一个通道的数上,断言能指出错在哪。alpha 取 1.0。
  // 值来自 opt.base_color —— 阴性对照 A 靠换它来证明像素确实跟着 UBO 数据走。
  // tint_offset 取 0 —— 几何不能偏,否则"颜色对但位置错"会掩盖颜色断言。
  UboProbeParams params{};
  params.base_color[0] = opt.base_color[0];
  params.base_color[1] = opt.base_color[1];
  params.base_color[2] = opt.base_color[2];
  params.base_color[3] = opt.base_color[3];
  params.tint_offset[0] = 0.0f;
  params.tint_offset[1] = 0.0f;
  params.tint_offset[2] = 0.0f;
  params.tint_offset[3] = 0.0f;

  res::BufferDesc ubd;
  ubd.size = sizeof(params);
  ubd.usage = res::BufferUsage::Uniform;
  auto ubo = device.create_buffer(ubd);
  if (!ubo.ok()) {
    out.error = "create_buffer(uniform): " + ubo.message();
    return out;
  }
  if (auto s = ubo.value()->upload(&params, sizeof(params)); !s.ok()) {
    out.error = "uniform upload: " + s.message;
    return out;
  }
  ubo.value()->flush_pending();

  dev::TargetDesc tgd;
  tgd.kind = dev::TargetDesc::Kind::Offscreen;
  tgd.extent = {kUboProbeSide, kUboProbeSide};
  tgd.with_depth = false;
  tgd.format = dev::Format::RGBA8_UNORM;
  auto tgt = device.create_offscreen_target(tgd);
  if (!tgt.ok()) {
    out.error = "create_offscreen_target: " + tgt.message();
    return out;
  }

  auto cl = device.create_command_list();
  if (!cl.ok()) {
    out.error = "create_command_list: " + cl.message();
    return out;
  }
  res::ICommandList* cmd = cl.value().get();

  res::RenderPassDesc rp;
  rp.target = tgt.value().get();
  rp.clear_color = true;
  // 清成纯黑:探针的输出里没有任何通道是 0,所以"读到黑"必然等于"没读到 UBO"。
  rp.clear_color_rgba[0] = 0.0f;
  rp.clear_color_rgba[1] = 0.0f;
  rp.clear_color_rgba[2] = 0.0f;
  rp.clear_color_rgba[3] = 1.0f;
  rp.clear_depth = false;
  if (auto s = cmd->begin_pass(rp); !s.ok()) {
    out.error = "begin_pass: " + s.message;
    return out;
  }
  if (auto s = cmd->bind_pipeline(pipe, pipe->hash()); !s.ok()) {
    out.error = "bind_pipeline: " + s.message;
    return out;
  }

  res::Viewport vpw;
  vpw.width = static_cast<float>(kUboProbeSide);
  vpw.height = static_cast<float>(kUboProbeSide);
  cmd->set_viewport(vpw);
  res::ScissorRect scr;
  scr.width = kUboProbeSide;
  scr.height = kUboProbeSide;
  cmd->set_scissor(scr);

  // ★ 被测的那一步:把 uniform buffer 绑到 binding 0。
  {
    const res::Status bs = cmd->bind_uniform_buffer(ubo.value()->id(), 0);
    if (!bs.ok()) {
      out.error = "bind_uniform_buffer: " + bs.message;
      return out;
    }
  }

  if (auto s = cmd->bind_vertex_buffer(vb.value()->id(), 0); !s.ok()) {
    out.error = "bind_vertex_buffer: " + s.message;
    return out;
  }
  res::DrawArgs da;
  da.vertex_count = 6;
  da.instance_count = 1;
  if (auto s = cmd->draw(da); !s.ok()) {
    out.error = "draw: " + s.message;
    return out;
  }
  if (auto s = cmd->end_pass(); !s.ok()) {
    out.error = "end_pass: " + s.message;
    return out;
  }
  if (auto s = device.submit_command_list(*cmd); !s.ok()) {
    out.error = "submit_command_list: " + s.message;
    out.validation_errors = device.validation_error_count();
    return out;
  }

  out.validation_errors = device.validation_error_count();
  out.px.assign(static_cast<std::size_t>(kUboProbeSide) * kUboProbeSide * 4u, 0);
  if (auto s = tgt.value()->readback_rgba8(out.px.data(), out.px.size()); !s.ok()) {
    out.error = "readback: " + s.message;
    return out;
  }
  out.ok = true;
  return out;
}

// 中心像素(探针全屏 quad,整张目标都是同一颜色)。
std::size_t ubo_probe_center_offset() {
  return (static_cast<std::size_t>(kUboProbeSide / 2) * kUboProbeSide + kUboProbeSide / 2) * 4u;
}

}  // namespace

// ---- 被测环节 1(L1 反射):UBO 必须被接受并产出 UniformBuffer 槽位 ----
//
// 这条不需要设备:它验的是 make_descriptor_slots 接受 descriptor_type=6。
// 返回 Unsupported 就说明 L1 的描述符模型又退回去了。
TEST(DescriptorSlots, ReflectionAcceptsUniformBufferSlot) {
  auto slots = mb::resources::reflect::make_descriptor_slots(
      mb::resources::reflect::EntryKey{"ubo_probe", "uboProbeFS", "fragment"});
  ASSERT_TRUE(slots.ok()) << "make_descriptor_slots 拒绝了 UBO: " << slots.status().message;
  ASSERT_EQ(slots.value().size(), 1u) << "ubo_probe 只有一个 UBO 绑定";
  const res::DescriptorSlot& s = slots.value()[0];
  EXPECT_EQ(s.set, 0u);
  EXPECT_EQ(s.binding, 0u);
  EXPECT_EQ(s.kind, res::DescriptorKind::UniformBuffer);
  EXPECT_EQ(s.count, 1u);
  // 块大小必须真的从反射带来:ProbeParams 是两个 vec4 = 32B。
  // 0 表示"反射没填",而 0 会让后端跳过 range 下限校验 —— 那样这道防线就是空的。
  EXPECT_EQ(s.uniform_block_bytes, 32u)
      << "反射没把 UBO 块大小带出来,后端的 range 下限校验会静默失效";
}

// ---- 被测环节 2(端到端):参数经 UBO 到达 GPU,像素值等于写入值 ----
//
// 这是本任务**唯一**能证明"通道真的通了"的用例。判据是像素,不是返回码。
TEST(DescriptorSlots, UniformBufferReachesGpu) {
  auto d = require_sw_device();
  if (!d) return;

  const UboFrame f = draw_ubo_probe_frame(*d, UboRunOptions{});
  ASSERT_TRUE(f.ok) << f.error;

  // 反射确实产出了 UniformBuffer 槽位(否则下面全绿也说明不了问题)。
  EXPECT_EQ(f.ubo_elements_in_layout, 1u) << "管线描述里没有 UniformBuffer 槽位";
  EXPECT_EQ(f.ubo_block_bytes, 32u) << "块大小不是 32B";

  EXPECT_EQ(f.validation_errors, 0u) << "UBO 绑定路径上有校验层错误";

  // ★ 核心断言:写入 (0.25, 0.50, 0.75) → 读到 (64, 128, 191) ±1。
  //   RGBA8_UNORM 的量化是 round(v * 255):0.25→63.75→64 / 0.50→127.5→128 /
  //   0.75→191.25→191。±1 是留给舍入方式差异的,不是留给"差不多"的。
  const std::size_t c = ubo_probe_center_offset();
  EXPECT_NEAR(static_cast<int>(f.px[c + 0]), 64, 1) << "R 通道与写入的 base_color.x=0.25 不符";
  EXPECT_NEAR(static_cast<int>(f.px[c + 1]), 128, 1) << "G 通道与写入的 base_color.y=0.50 不符";
  EXPECT_NEAR(static_cast<int>(f.px[c + 2]), 191, 1) << "B 通道与写入的 base_color.z=0.75 不符";
  EXPECT_EQ(static_cast<int>(f.px[c + 3]), 255);

  // 三个通道互不相等 —— 这条防的是"写了个近似的灰度断言":如果实现把三个分量
  // 读成同一个值,上面三条 EXPECT_NEAR 必然有两条同时失败,但这里能更直接地指出病因。
  EXPECT_NE(f.px[c + 0], f.px[c + 1]);
  EXPECT_NE(f.px[c + 1], f.px[c + 2]);
}

// ---- 阴性对照 A:换一份 UBO 内容,像素必须跟着变 ----
//
// 原计划是"完全不绑 UBO,像素应回落到清屏色"。实测这条路走不通:
// 管线静态使用 set0 却从未绑定时,校验层报 VUID-vkCmdDraw-None-08600,
// 引擎重放侧因此不下发这次 draw,随后 submit_device_frame 的失败路径
// **提前 return 并跳过 core->end_frame()**(frame_index_ 不推进、槽位 fence
// 停在未定义状态)。等 draw_ubo_probe_frame 的局部对象析构时进程直接
// 0xC0000005 崩掉(实测崩在析构阶段,不在断言里)。
// 这是引擎既有缺陷,**不属于 t26**(UBO 通道)的范围,已单独记录待修。
//
// 于是换一个同样有判别力、但不踩那条缺陷的对照:**只改 UBO 里的数据**,
// 其余(管线/绑定/几何)全部不动。如果像素跟着数据变,说明那个颜色
// 确实是从 UBO 读出来的,而不是着色器常量折叠或别处的固定值;
// 若读到的仍是 (64,128,191),就说明数据根本没经 UBO 到达 GPU。
TEST(DescriptorSlots, DifferentUboDataChangesPixels) {
  auto d = require_sw_device();
  if (!d) return;

  const std::size_t c = ubo_probe_center_offset();

  // 第一帧:基准数据 (0.25, 0.50, 0.75) —— 与 UniformBufferReachesGpu 同值。
  const UboFrame base = draw_ubo_probe_frame(*d, UboRunOptions{});
  ASSERT_TRUE(base.ok) << "基准帧失败: " << base.error;
  ASSERT_GT(base.px.size(), c + 2);
  const int r0 = base.px[c + 0], g0 = base.px[c + 1], b0 = base.px[c + 2];

  // 第二帧:把 base_color 换成 (0.75, 0.50, 0.25) —— 红蓝对调。
  UboRunOptions opt2;
  opt2.base_color[0] = 0.75f;
  opt2.base_color[1] = 0.50f;
  opt2.base_color[2] = 0.25f;
  opt2.base_color[3] = 1.00f;
  const UboFrame alt = draw_ubo_probe_frame(*d, opt2);
  ASSERT_TRUE(alt.ok) << "换数据帧失败: " << alt.error;
  ASSERT_GT(alt.px.size(), c + 2);
  const int r1 = alt.px[c + 0], g1 = alt.px[c + 1], b1 = alt.px[c + 2];

  // 判据:红/蓝必须跟着数据换过去(±1 的量化余量),
  // 而绿不变 —— 三条合起来才说明"读的是 UBO 里的分量",不是整体偏移。
  // RGBA8_UNORM 量化是 round(v*255):0.75→191.25→191 / 0.50→127.5→128 / 0.25→63.75→64。
  EXPECT_NEAR(r1, 191, 1) << "换数据后 R 没变成 0.75 对应的 191,UBO 数据可能没到 GPU";
  EXPECT_NEAR(g1, 128, 1) << "换数据后 G 应保持 0.50 对应的 128";
  EXPECT_NEAR(b1, 64, 1) << "换数据后 B 没变成 0.25 对应的 64";
  EXPECT_NE(r0, r1) << "两帧 R 相同 —— 像素没跟着 UBO 数据变,这条对照失去判别力";
  EXPECT_NE(b0, b1) << "两帧 B 相同 —— 像素没跟着 UBO 数据变";
  EXPECT_EQ(g0, g1) << "G 不该变(两帧都是 0.50);变了说明读错了分量";
}

// ---- 阴性对照 B:把 descriptorType 写成 STORAGE_BUFFER ----
//
// 证明"类型必须匹配"这道约束真的在起作用:同一个 buffer、同一个 binding,
// 只把 VkWriteDescriptorSet::descriptorType 改错,行为必须变化。
//
// 判据取 validation_errors >= 1 **或** 像素不等于期望 —— 为什么允许"或":
// 校验层报不报取决于驱动实现,而像素错不错取决于驱动怎么解释类型不匹配。
// 两者都不发生时,"类型匹配"这条约束在本机上就没有可观测证据 —— 那时
// 这条用例会红,并且我要在报告里如实说"这个注入点不敏感",而不是含糊过去。
TEST(DescriptorSlots, WrongDescriptorTypeIsObservable) {
  auto d = require_sw_device();
  if (!d) return;

  UboRunOptions opt;
  opt.write_storage_type_instead = true;
  const UboFrame f = draw_ubo_probe_frame(*d, opt);
  ASSERT_TRUE(f.ok) << "对照 B 连帧都没跑完: " << f.error;

  const std::size_t c = ubo_probe_center_offset();
  const bool pixels_wrong = static_cast<int>(f.px[c + 0]) != 64 ||
                            static_cast<int>(f.px[c + 1]) != 128 ||
                            static_cast<int>(f.px[c + 2]) != 191;
  const bool validation_complained = f.validation_errors >= 1;
  EXPECT_TRUE(validation_complained || pixels_wrong)
      << "把 UBO 的 descriptorType 写成 STORAGE_BUFFER 之后,校验层不报、像素也对 —— "
         "这个注入点在本机不敏感,不能拿它当防线证据";
}

// ---- 阴性对照 C:range 小于着色器块大小 ----
//
// 这条验的是后端 write_uniform_buffer 的**硬校验**而不是驱动行为:
// 描述符 range < 着色器块时,着色器读越界部分是未定义值,而 Vulkan 不保证报错。
// 所以必须在写描述符之前 fail-loud,并且错误信息带上两个数字(实测 range vs 块大小)。
//
// 走的是公共命令面(bind_uniform_buffer),不是内部函数 —— 不然验的是"内部函数
// 有校验",不是"这条通道防住了"。
TEST(DescriptorSlots, ShaderBlockLargerThanBufferIsRejected) {
  auto d = require_sw_device();
  if (!d) return;

  // 32B 的 buffer,而告诉后端"着色器块是 64B"。二者必然冲突。
  UboRunOptions opt;
  opt.shader_block_bytes = 64;
  const UboFrame f = draw_ubo_probe_frame(*d, opt);
  // 帧跑不完是**期望**行为:bind_uniform_buffer 必须在这里返回错误。
  ASSERT_FALSE(f.ok) << "range(32) < 块大小(64) 竟然绑成功了 —— range 下限校验没生效";
  EXPECT_NE(f.error.find("64"), std::string::npos)
      << "错误信息里没有块大小 64,不像那条定位准确的校验: " << f.error;
  EXPECT_NE(f.error.find("32"), std::string::npos)
      << "错误信息里没有实际 range 32: " << f.error;
}
