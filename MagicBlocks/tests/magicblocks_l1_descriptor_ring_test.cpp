// MagicBlocks —— t15:L1 描述符集按 in-flight 槽位分份(回归防线)
//
// 【这个文件存在的理由】
// 本任务的 bug 形态是「只有一份 VkDescriptorSet,却在录制期直接
// vkUpdateDescriptorSets」。它的可怕之处不在崩溃,而在**校验层完全不报**:
// 提交是异步的,第 f+1 帧改写第 f 帧仍在被 GPU 读的 set,画面只是"偶发一帧串色"。
// 也就是说,一个写错的分份实现照样能让全套用例变绿 —— 用"画面看起来对"当证据
// 就是假绿。
//
// 所以这里不验像素,只验**可观测的结构事实**:
//   1. 份数真的等于设备 in-flight 槽位数,而且**不等于 1**(证明 maxSets 不再是常量 1);
//   2. N 个槽位拿到的是 **N 个互不相同的** VkDescriptorSet 句柄;
//   3. 越界槽位被 fail-loud 拒绝,**且不夹到 0 号**(夹到 0 号 = 多帧同写一份);
//   4. 已提交、fence 未确认的槽位**拒绝写入**(这是最后一道闸)。
//
// 【负向对照】第 3/4 条都同时断言"失败计数涨了"。只断言"拿到了 Invalid"是不够的:
// 一个永远返回 Invalid 的实现也能满足它。断言计数器随之 +1,才证明这条路径
// 真的被走到了、判据真的在工作。
#include <gtest/gtest.h>

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "backend/vulkan/vulkan_pipeline.h"
#include "backend/vulkan/vulkan_texture.h"  // VulkanTexture::vk_view()
#include "backend/vulkan/vulkan_render_device.h"  // context()(取 VkDevice 反查同步核心)
#include "backend/vulkan/vulkan_sync_core.h"
#include "magicblocks_shaders.h"
#include "magicblocks/device/render_device.h"
#include "magicblocks/resources/shader_reflection.h"
#include "magicblocks/resources/texture.h"
#include "magicblocks/resources/pipeline.h"

namespace {

namespace mb = magicblocks;
namespace res = magicblocks::resources;
namespace backend = magicblocks::backend;
using mb::resources::DescriptorKind;

constexpr res::u32 kFrag = 0x10;  // VK_SHADER_STAGE_FRAGMENT_BIT

bool is_software_name(const std::string& n) {
  return n.find("SwiftShader") != std::string::npos || n.find("llvmpipe") != std::string::npos ||
         n.find("lavapipe") != std::string::npos;
}

// 软件光栅强筛 + 显式指定 in-flight 帧数(默认 3,合法 {2,3})。
// 显式指定是必要的:本文件要证明"份数跟着 in_flight_frames 走",
// 用默认值 3 只能证明"等于 3",不能证明"跟着设备走"。
std::unique_ptr<mb::device::IRenderDevice> require_sw_device(res::u32 in_flight) {
  mb::device::DeviceDesc d;
  d.app_name = "MagicBlocks t15 Descriptor Ring Test";
  d.require_software_rasterizer = true;
  d.in_flight_frames = in_flight;
  auto r = mb::device::create_render_device(d);
  if (!r.ok()) {
    ADD_FAILURE() << "创建设备失败: " << r.message();
    return nullptr;
  }
  std::unique_ptr<mb::device::IRenderDevice> dev = r.take();
  if (!is_software_name(dev->caps().device_name)) {
    ADD_FAILURE() << "要求软件光栅设备(本机不做回退),实际 deviceName=\"" << dev->caps().device_name << "\"";
    return nullptr;
  }
  // 与 magicblocks_l1_descriptor_test.cpp 同口径:VMA 是分页分配器,先预取页。
  if (auto* alloc = dev->memory_allocator(); alloc != nullptr) {
    for (const mb::resources::MemoryKind kind :
         {mb::resources::MemoryKind::Vertex, mb::resources::MemoryKind::Index,
          mb::resources::MemoryKind::Staging, mb::resources::MemoryKind::Texture}) {
      if (auto s = alloc->reserve_pages(kind, 2); !s.ok()) {
        ADD_FAILURE() << "预取内存页失败: " << s.message;
        return nullptr;
      }
    }
  }
  return dev;
}

// 顶点布局与两个模块:与 magicblocks_l1_descriptor_test.cpp 的 named_desc 同形状
// (skyVS + skyFS)。这里另起一份而不是复用那边的匿名命名空间函数 ——
// 两个文件是独立编译单元,跨文件复用只能靠头文件,而这类构建辅助不值得单开一个头。
res::VertexLayout triangle_layout() {
  auto layout = mb::resources::reflect::make_vertex_layout(
      mb::resources::reflect::EntryKey{"sky", "skyVS", "vertex"});
  if (!layout.ok()) return res::VertexLayout{};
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

constexpr res::u32 kTexSide = 4;

// 一张 4x4 的 2D 纹理(内容无关紧要:本文件验的是描述符写入的闸门,不是采样值)。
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

res::SamplerDesc linear_sampler() {
  res::SamplerDesc sd;
  sd.min_filter = res::FilterMode::Linear;
  sd.mag_filter = res::FilterMode::Linear;
  sd.wrap_u = res::WrapMode::ClampToEdge;
  sd.wrap_v = res::WrapMode::ClampToEdge;
  return sd;
}

// 一个声明了 2 个采样槽位的管线(PBR/IBL 的真实形状:一张 2D + 一张 cube)。
//
// push_constant_bytes 从反射算,不写死数字:写死正是"push 契约靠人记"的病根。
res::PipelineDesc two_slot_desc() {
  res::PipelineDesc pd;
  pd.vertexLayout = triangle_layout();
  pd.stages.push_back(vertex_module());
  pd.stages.push_back(fragment_module());
  pd.blend.enabled = false;
  pd.depth.depthTest = false;
  pd.depth.depthWrite = false;
  pd.raster.cull = res::CullMode::None;
  std::uint32_t push = 0;
  for (const res::ShaderModule& m : pd.stages) {
    auto pc = mb::resources::reflect::find_push_constants_by_entry(m.entry_point);
    if (!pc.ok() || pc.value()->size_bytes <= push) continue;
    push = pc.value()->size_bytes;
  }
  pd.push_constant_bytes = push;
  // 槽位按 skyFS 的 .slang 反射逐位对齐（管线布局跟着 .slang 走）：
  //   b0 = skyFSuSkyCube  (CUBE,        sampler2D)
  //   b1 = skyFSpc        (UNIFORM_BUFFER, std140 64 字节)
  // t34-B 把 skyFSpc 从 push constant 迁到了 b1 的 UBO —— 本夹具若还按旧形状
  // 声明 b1 为 Cube，create_pipeline 会在反射/声明对账处 fail-loud（那是对的）。
  pd.descriptorSlots = {
      res::DescriptorSlot{/*set=*/0, /*binding=*/0, DescriptorKind::Cube, kFrag, /*count=*/1},
      res::DescriptorSlot{/*set=*/0, /*binding=*/1, DescriptorKind::UniformBuffer, kFrag,
                          /*count=*/1, /*uniform_block_bytes=*/64},
  };
  return pd;
}

// 句柄的**不透明比较值**。
//
// 为什么绕这一道:分层纯度闸门(G3, tools/check_layer_purity.py 的 VK_TYPE)
// 规定 backend 之外不得出现 `Vk*` 类型 —— 它只能看见**源码记法**,看不见语义。
// 本用例要断言的正是"两份 set 是两个不同句柄",这就必须比较句柄。
// 这里把它转成整数再比:转的是**值**,不是类型,所以分层纯度不受影响;
// 而如果用 `#define`/宏把 VkDescriptorSet 藏起来,闸门就变成假绿了 ——
// 那是迁就闸门,不是遵守它。
using HandleBits = std::uintptr_t;
template <typename H>
HandleBits bits_of(H h) {
  return reinterpret_cast<HandleBits>(h);
}

}  // namespace

// ---------------------------------------------------------------- ① 份数 = in-flight 数
//
// 这一条直接钉住"maxSets 不再是常量 1":用 2 和 3 两个合法值各测一遍,
// 份数必须分别等于 2 和 3。若实现里还留着 maxSets = 1,第一条就会红。
TEST(DescriptorRing, SetCountEqualsInFlightFramesNotConstantOne) {
  for (const res::u32 n : {2u, 3u}) {
    auto d = require_sw_device(n);
    if (!d) return;

    auto pr = d->create_pipeline(two_slot_desc());
    ASSERT_TRUE(pr.ok()) << pr.message();
    auto* vp = dynamic_cast<backend::VulkanPipeline*>(pr.value().get());
    ASSERT_NE(vp, nullptr);

    EXPECT_EQ(vp->descriptor_ring_slots(), n)
        << "in_flight_frames=" << n << " 时描述符集份数应为 " << n
        << ";若仍是 1,说明 maxSets 还是硬编码常量";
    EXPECT_NE(vp->descriptor_ring_slots(), 1u) << "在飞帧数 >= 2 时份数绝不允许是 1";
  }
}

// ---------------------------------------------------------------- ② N 个互不相同的句柄
//
// "份数对了"不等于"真的分配了 N 个不同的 set" —— 一个 bug 可以申请 N 次却把
// 同一个句柄填满 vector。这里逐个比对句柄。
TEST(DescriptorRing, EachSlotHasDistinctDescriptorSetHandle) {
  auto d = require_sw_device(3);
  if (!d) return;

  auto pr = d->create_pipeline(two_slot_desc());
  ASSERT_TRUE(pr.ok()) << pr.message();
  auto* vp = dynamic_cast<backend::VulkanPipeline*>(pr.value().get());
  ASSERT_NE(vp, nullptr);
  const res::u32 n = vp->descriptor_ring_slots();
  ASSERT_GE(n, 2u);

  std::vector<HandleBits> got;
  for (res::u32 i = 0; i < n; ++i) {
    const HandleBits s = bits_of(vp->descriptor_set_for_slot(i));
    EXPECT_NE(s, HandleBits{0}) << "第 " << i << " 份 set 为空";
    got.push_back(s);
  }
  // 两两互不相同(句柄本来就是不透明值,只能逐一比较)。
  for (std::size_t i = 0; i < got.size(); ++i) {
    for (std::size_t j = i + 1; j < got.size(); ++j) {
      EXPECT_NE(got[i], got[j]) << "第 " << i << " 份与第 " << j
                                << " 份拿到同一个 VkDescriptorSet —— 等于没有分份";
    }
  }
  // 第 0 份就是 vk_descriptor_set()(兼容入口仍指向 0 号,不该是空)。
  EXPECT_EQ(bits_of(vp->vk_descriptor_set()), got[0]);
}

// ---------------------------------------------------------------- ③ 越界槽位 fail-loud 且不夹到 0 号
//
// 这是负向对照最关键的一条。要做两件事:
//   a. 越界写入**必须**返回 Invalid(而不是静默写进 0 号);
//   b. descriptor_write_failures() **必须** +1(证明判据真的被走到)。
// 同时断言 descriptor_set_for_slot(越界) 返回 VK_NULL_HANDLE —— 这是
// "不夹到 0 号"的直接证据。
TEST(DescriptorRing, OutOfRangeSlotFailsLoudWithoutClampingToZero) {
  auto d = require_sw_device(3);
  if (!d) return;

  auto pr = d->create_pipeline(two_slot_desc());
  ASSERT_TRUE(pr.ok()) << pr.message();
  auto* vp = dynamic_cast<backend::VulkanPipeline*>(pr.value().get());
  ASSERT_NE(vp, nullptr);
  const res::u32 n = vp->descriptor_ring_slots();
  ASSERT_GE(n, 2u);

  // 越界取句柄:必须是空,**绝不能**等于 0 号句柄。
  const HandleBits slot0 = bits_of(vp->descriptor_set_for_slot(0));
  ASSERT_NE(slot0, HandleBits{0});
  EXPECT_EQ(bits_of(vp->descriptor_set_for_slot(n)), HandleBits{0}) << "越界槽位必须返回空句柄";
  EXPECT_EQ(bits_of(vp->descriptor_set_for_slot(n + 100)), HandleBits{0});
  EXPECT_NE(bits_of(vp->descriptor_set_for_slot(n)), slot0)
      << "越界槽位被夹到了 0 号 —— 那正是『N 帧同写一份 set』的 bug 形态";

  // 越界写入:必须 fail-loud,且失败计数 +1。
  //
  // view/sampler 用**真实对象**:假句柄会被校验层判 02996,而校验层在
  // 校验回调里处理非法句柄时会直接 SEH 崩掉,测试就测不到本函数的闸门了。
  auto tex = make_texture(*d);
  if (!tex) return;
  auto smp = d->create_sampler(linear_sampler());
  if (!smp.ok()) {
    ADD_FAILURE() << "create_sampler: " << smp.message();
    return;
  }
  auto* vtex = dynamic_cast<backend::VulkanTexture*>(tex.get());
  if (vtex == nullptr || !vtex->has_vk_view()) {
    GTEST_SKIP() << "拿不到 VkImageView";
  }
  auto* vsmp = dynamic_cast<backend::VulkanSampler*>(smp.value().get());
  if (vsmp == nullptr) {
    GTEST_SKIP() << "拿不到 VkSampler";
  }
  const auto before = vp->descriptor_write_failures();
  const res::Status ws = vp->write_sampled_texture(
      /*slot(binding)=*/0, vtex->vk_view(), vsmp->vk_sampler(),
      /*cube_compatible=*/false, /*ring_slot=*/n);
  EXPECT_FALSE(ws.ok()) << "越界槽位的描述符写入必须被拒绝,而不是静默夹到 0 号";
  EXPECT_EQ(vp->descriptor_write_failures(), before + 1)
      << "失败计数没涨 —— 说明这条判据根本没被走到,上面的『返回了 Invalid』可能来自别的原因";
  EXPECT_EQ(vp->last_written_slot(), -1) << "被拒绝的写入不该留下『写到了某槽』的痕迹";
}

// ---------------------------------------------------------------- ④ 已提交槽位拒绝改写
//
// 最后一道闸:一旦某槽位的 set 已被提交(可能正在被 GPU 读),再写它就是
// 未定义行为,校验层不报。这里手工把槽位置成"在飞持有",验证写入被拒绝。
//
// 手工置位而不是真的提交:真要造出"提交了但 fence 未确认"的状态需要可控的
// GPU 队列时序在软件光栅上不可靠。而 holds_gpu_data 恰恰是提交路径唯一写入
// 的那个标记(vulkan_device_frame.cpp),所以直接置它就是精确模拟。
TEST(DescriptorRing, WriteIntoInFlightSlotIsRejected) {
  auto d = require_sw_device(3);
  if (!d) return;

  auto pr = d->create_pipeline(two_slot_desc());
  ASSERT_TRUE(pr.ok()) << pr.message();
  auto* vp = dynamic_cast<backend::VulkanPipeline*>(pr.value().get());
  ASSERT_NE(vp, nullptr);

  // 同步核心是从 VkDevice 反查的;管线内部也是这么拿的,所以这里用同一入口。
  // 拿不到核心就说明本环境不适用这条判据(而不是判据失效)。
  auto* dev = dynamic_cast<backend::VulkanRenderDevice*>(d.get());
  if (dev == nullptr || dev->context().device == nullptr) {
    GTEST_SKIP() << "拿不到 VkDevice,无法置 holds_gpu_data";
  }
  backend::VulkanSyncCore* core = backend::VulkanSyncRegistry::find(dev->context().device);
  if (core == nullptr || !core->ready()) {
    GTEST_SKIP() << "设备未登记同步核心,本判据不适用";
  }
  const res::u32 n = core->slot_count();
  ASSERT_GE(n, 2u) << "in-flight 槽位数应 >= 2";

  // 选 0 号槽,标记为"在飞持有"。
  const res::u32 slot = 0;
  core->slot(slot).holds_gpu_data = true;

  // 真对象(理由同上:假句柄会让校验层 SEH)。
  auto tex = make_texture(*d);
  if (!tex) return;
  auto smp = d->create_sampler(linear_sampler());
  if (!smp.ok()) {
    ADD_FAILURE() << "create_sampler: " << smp.message();
    return;
  }
  auto* vtex = dynamic_cast<backend::VulkanTexture*>(tex.get());
  if (vtex == nullptr || !vtex->has_vk_view()) {
    GTEST_SKIP() << "拿不到 VkImageView";
  }
  auto* vsmp = dynamic_cast<backend::VulkanSampler*>(smp.value().get());
  if (vsmp == nullptr) {
    GTEST_SKIP() << "拿不到 VkSampler";
  }
  const auto before = vp->descriptor_write_failures();
  const res::Status ws =
      vp->write_sampled_texture(/*slot(binding)=*/0, vtex->vk_view(), vsmp->vk_sampler(),
                                /*cube_compatible=*/false, slot);
  EXPECT_FALSE(ws.ok()) << "写入一份仍在被在飞帧持有的 set 必须被拒绝 —— 那是未定义行为";
  EXPECT_EQ(vp->descriptor_write_failures(), before + 1)
      << "失败计数没涨 —— 说明这条闸门根本没在工作";
  EXPECT_EQ(vp->last_written_slot(), -1);

  // 负向对照的对照:把标记清掉,同一个槽位就该**可以**写了。
  // 没有这一步,'永远拒绝'的实现也能让上面的断言全绿。
  core->slot(slot).holds_gpu_data = false;
  const res::Status ok_ws =
      vp->write_sampled_texture(/*slot(binding)=*/0, vtex->vk_view(), vsmp->vk_sampler(),
                                /*cube_compatible=*/false, slot);
  // 注意:view/sampler 是假句柄,校验层可能报错,但**本函数自身的闸门**不该再拦。
  // 所以判据是"失败计数不再增加",而不是"返回 Ok"。
  EXPECT_EQ(vp->descriptor_write_failures(), before + 1)
      << "清掉在飞标记后写入仍被本函数的闸门拦下 —— 说明闸门判据写错了(恒真守卫)";
  (void)ok_ws;
}
