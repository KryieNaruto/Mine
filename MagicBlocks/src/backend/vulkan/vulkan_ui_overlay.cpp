// MagicBlocks UI 消费层 —— 帧渲染器桩(IFrameRenderer 的 Vulkan 侧落地)
//
// ⚠ 本文件在 `src/backend/vulkan/` 下,**是 SDK 后端的文件,不是 UI 逻辑**。
// 放这里的唯一原因是 G3 门控:backend 之外禁止出现任何 Vk* 类型。UI 消费层
// (`src/ui/`)因此对 Vulkan 完全无感,符合 spec §2「UI 层只调公共头」。
//
// 它承担的是**桩**的角色:SDK 的 L1 ICommandList / L2 IRenderGraph 还没落地,
// 所以今天的渲染表现为:
//   - 离屏路径(§5.5):把 UI 图元合批后作为**实例化四边形**渲染进离屏 image
//     (无几何着色器,gl_InstanceIndex 驱动),再读回 RGBA8 —— 这是 spec §10
//     验收门 5「HomeScreen + 空 FeatureHost 的离屏截图进 golden」赖以成立的通路;
//   - 主路径(§5.2):录制窗口目标帧时**明确返回 Unsupported**。
//     这是刻意的:主路径要求"场景 + UI 同帧同 image",而在 L1/L2 落地前,
//     UI pass 的附件只可能是离屏 image(没有 acquire/present 通路)。假装成功
//     会让 UI 层的 Presenter 在真设备上静默空转 —— 违反不回退原则。
//
// 替换路径(SDK L1/L2 落地后):
//   1. `record_ui_instances()` 换成 ICommandList::drawInstanced 调用;
//   2. `render_into_device_image()` 改为在调用方给定的 command buffer 内录
//      [Scene pass] + [UI pass(LoadOp::Load)],并转 PRESENT 布局;
//   3. 签名不变,UI 层零改动。
#include "backend/vulkan/vulkan_ui_overlay.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>

#include "backend/vulkan/vulkan_allocator.h"
#include "backend/vulkan/vulkan_pipeline.h"  // to_vk_vertex_format(与 L1 管线同一份映射)
#include "backend/vulkan/vulkan_sync_core.h"  // submit_and_wait_directed(定向等待本次提交)

#include <vector>

#include "magicblocks/resources/shader_reflection.h"  // make_vertex_layout / entry_point_name_for_symbol
#include "magicblocks_shaders.h"
// <windows.h> 的 min/max 宏会把 std::min/std::max 拆坏(C2589)。
// 只在包含 Vulkan 头之后就地解除宏,不改全局编译选项。
#ifdef max
#undef max
#endif
#ifdef min
#undef min
#endif

namespace magicblocks::backend {

using namespace magicblocks::device;

namespace {

// 实例上限:G3 的 UI 顶点上限 8000 → 每实例 4 顶点 → 2048 实例。
// 超限**明确报错**,不静默丢图元(丢图元会让 UI 看起来"随机少一块")。
constexpr std::uint32_t kHardInstanceLimit = 2048;
// 每个实例在 SSBO 中占 2 个 vec4(rect + color)
constexpr std::uint32_t kVec4PerInstance = 2;
constexpr VkDeviceSize kBytesPerInstance = sizeof(float) * 4 * kVec4PerInstance;

// t35:uiOverlayVS 的两个描述符槽位号。
//
// **必须**与 overlay.slang 的声明逐位一致(以反射为准,见 ensure_pipeline 里的
// make_descriptor_slots —— 这两个常量只用来在反射结果里取那两项,不参与布局构建)。
//   b0 = uiOverlayVSkInstances(SSBO,实例数组)
//   b1 = uiOverlayVSpc(UNIFORM_BUFFER,std140 16 字节:float2 viewport + padding)
// t34-B 之前 uiOverlayVSpc 是 push constant(8 字节),迁到 UBO 后变成 16 字节。
constexpr std::uint32_t kOverlayInstanceBinding = 0;
constexpr std::uint32_t kOverlayUboBinding = 1;

// tag 只用于失败时把"是哪个阶段"写进日志。不传就分不清 VS 还是 FS 炸了 ——
// 一次真实的排查里，校验层只说 "spirv-val: Missing OpFunctionEnd"，两个模块
// 各自单独反汇编都是完好的，没有 tag 就只能靠猜。
VkShaderModule make_module(VkDevice dev, const std::uint32_t* code, std::size_t words,
                           const char* tag) {
  VkShaderModuleCreateInfo ci{};
  ci.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
  ci.codeSize = words * sizeof(std::uint32_t);
  ci.pCode = code;
  VkShaderModule m = VK_NULL_HANDLE;
  const VkResult r = vkCreateShaderModule(dev, &ci, nullptr, &m);
  if (r != VK_SUCCESS) {
    // 失败必须落一行可定位的日志：校验层只会说"pCode 不合法"，
    // 而"哪一份、多长、首尾是什么"才是能直接指向根因的三样东西。
    std::fprintf(stderr,
                 "t=%lld [vk][ui_overlay] vkCreateShaderModule(%s) 失败 vkResult=%d words=%zu "
                 "codeSize=%zu\n    head:",
                 static_cast<long long>(std::chrono::duration_cast<std::chrono::microseconds>(
                     std::chrono::steady_clock::now().time_since_epoch()).count()),
                 tag ? tag : "?", static_cast<int>(r), words,
                 static_cast<std::size_t>(ci.codeSize));
    for (std::size_t i = 0; i < 8 && i < words; ++i) std::fprintf(stderr, " %08X", code[i]);
    std::fprintf(stderr, "\n    tail:");
    for (std::size_t i = (words > 8 ? words - 8 : 0); i < words; ++i) {
      std::fprintf(stderr, " %08X", code[i]);
    }
    std::fprintf(stderr, "\n");
    return VK_NULL_HANDLE;
  }
  return m;
}

}  // namespace

// ---------------------------------------------------------------- UiOverlayPass

UiOverlayPass::UiOverlayPass(const VulkanContext& ctx, OffscreenTarget* target)
    : ctx_(ctx), target_(target) {}

UiOverlayPass::~UiOverlayPass() {
  destroy_pipeline();
  if (instance_buffer_) vkDestroyBuffer(ctx_.device, instance_buffer_, nullptr);
  if (instance_chunk_.valid() && ctx_.allocator != nullptr) {
    ctx_.allocator->free(instance_chunk_);
    instance_chunk_ = resources::ResourceId{};
  }
  instance_mapped_ = nullptr;
  // t35:viewport UBO（binding 1）—— 与实例缓冲同样的释放顺序：先销毁缓冲，再还子块。
  if (overlay_ubo_) vkDestroyBuffer(ctx_.device, overlay_ubo_, nullptr);
  overlay_ubo_ = VK_NULL_HANDLE;
  if (overlay_ubo_chunk_.valid() && ctx_.allocator != nullptr) {
    ctx_.allocator->free(overlay_ubo_chunk_);
    overlay_ubo_chunk_ = resources::ResourceId{};
  }
  overlay_ubo_mapped_ = nullptr;
  // 规则 I 的索引载体（见 ensure_index_carrier）。
  if (index_carrier_buffer_) vkDestroyBuffer(ctx_.device, index_carrier_buffer_, nullptr);
  index_carrier_buffer_ = VK_NULL_HANDLE;
  index_carrier_mapped_ = nullptr;
  index_carrier_capacity_ = 0;
  if (index_carrier_chunk_.valid() && ctx_.allocator != nullptr) {
    ctx_.allocator->free(index_carrier_chunk_);
    index_carrier_chunk_ = resources::ResourceId{};
  }
}

std::uint32_t UiOverlayPass::max_instances_hard_limit() { return kHardInstanceLimit; }

std::uint32_t UiOverlayPass::target_samples() const {
  // 目标才是唯一真源。IRenderTarget::samples() 约定 0 表示"未声明"⇒ 按单采样。
  if (!target_) return 1;
  const std::uint32_t n = target_->samples();
  return n == 0 ? 1u : n;
}

VkSampleCountFlagBits UiOverlayPass::to_vk_samples(std::uint32_t n) {
  switch (n) {
    case 1:
      return VK_SAMPLE_COUNT_1_BIT;
    case 2:
      return VK_SAMPLE_COUNT_2_BIT;
    case 4:
      return VK_SAMPLE_COUNT_4_BIT;
    case 8:
      return VK_SAMPLE_COUNT_8_BIT;
    case 16:
      return VK_SAMPLE_COUNT_16_BIT;
    default:
      return static_cast<VkSampleCountFlagBits>(0);
  }
}

Status UiOverlayPass::init() {
  if (!target_) return Status::Invalid("UiOverlayPass: target 为空");
  return ensure_pipeline();
}

// t15:描述符环的槽位数 N —— 取自设备的真源,不新起常量。
//
// 与 VulkanPipeline::resolve_descriptor_ring_slots 同一口径:VulkanContext 里没有
// 设备指针,能给出 N 的唯一真源是该设备登记的 VulkanSyncCore
// (N = 槽位数 = DeviceDesc::in_flight_frames)。解析不到(无核心/未就绪)时返回 1,
// 此时没有异步提交,"1 份"是正确的;`越界槽位由下面 descriptor_set_for_slot 拒绝,
// 而不是夹到 0 号。
std::uint32_t UiOverlayPass::descriptor_ring_slots() const {
  if (ctx_.device == VK_NULL_HANDLE) return 1u;
  VulkanSyncCore* core = VulkanSyncRegistry::find(ctx_.device);
  if (core == nullptr || !core->ready()) return 1u;
  const std::uint32_t n = core->slot_count();
  return n == 0 ? 1u : n;
}

// 本帧录制用哪一份:与场景通道同一个真源(current_slot),不另立规则。
std::uint32_t UiOverlayPass::descriptor_ring_slot_for_current_frame() const {
  if (ctx_.device == VK_NULL_HANDLE) return 0u;
  VulkanSyncCore* core = VulkanSyncRegistry::find(ctx_.device);
  if (core == nullptr || !core->ready()) return 0u;
  return core->current_slot();
}

// 槽位 → 那一份 set。越界返回 VK_NULL_HANDLE(**不**夹到 0 号:
// 夹到 0 号就是"多帧同写一份 set",正是要修的 bug 形态,且它会静默成功)。
VkDescriptorSet UiOverlayPass::descriptor_set_for_slot(std::uint32_t slot) const {
  return slot < desc_sets_.size() ? desc_sets_[slot] : VK_NULL_HANDLE;
}

Status UiOverlayPass::write_overlay_ubo(std::uint32_t ring_slot, const void* data,
                                        std::uint32_t bytes) {
  if (bytes == 0) return Status::Ok_();
  if (overlay_ubo_ == VK_NULL_HANDLE || overlay_ubo_mapped_ == nullptr) {
    return Status::Invalid("UiOverlayPass: viewport UBO 尚未创建(ensure_pipeline 未跑? )");
  }
  if (bytes > ubo_bytes_) {
    return Status::Invalid("UiOverlayPass: 要写 " + std::to_string(bytes) +
                           " 字节到 viewport UBO,但缓冲只有 " + std::to_string(ubo_bytes_) +
                           " 字节 —— shader 的块变大了,需要同步扩容");
  }
  std::memcpy(overlay_ubo_mapped_, data, bytes);
  // 多出来的字节(若有)保持 0:std140 的 padding 不该带上一帧的残留值。
  if (bytes < ubo_bytes_) std::memset(overlay_ubo_mapped_ + bytes, 0, ubo_bytes_ - bytes);

  const VkDescriptorSet target_set = descriptor_set_for_slot(ring_slot);
  if (target_set == VK_NULL_HANDLE) {
    return Status::Invalid("UiOverlayPass: 第 " + std::to_string(ring_slot) +
                           " 份描述符集为空(越界?),无法写入 viewport UBO");
  }
  VkDescriptorBufferInfo dbi{};
  dbi.buffer = overlay_ubo_;
  dbi.offset = 0;
  dbi.range = ubo_bytes_;
  VkWriteDescriptorSet w{};
  w.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
  w.dstSet = target_set;
  w.dstBinding = kOverlayUboBinding;
  w.descriptorCount = 1;
  w.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
  w.pBufferInfo = &dbi;
  vkUpdateDescriptorSets(ctx_.device, 1, &w, 0, nullptr);
  return Status::Ok_();
}

Status UiOverlayPass::ensure_pipeline() {
  if (ready_) return Status::Ok_();

  const Extent2D ext = target_->extent();
  const VkFormat color_fmt = to_vk_format(target_->color_format());

  // --- 绑定:反射直出(不是手写 b0) ---
  //
  // 【t35】原来这里手写"只有 binding 0 = storage buffer(实例数组)",而 t34-B 把
  // uiOverlayVSpc 从 push constant 迁成了 `[[vk::binding(1,0)]] ConstantBuffer`,
  // 于是 shader 声明了 b1、layout 里却没有 —— 校验层报
  //   VUID-VkGraphicsPipelineCreateInfo-layout-07988
  //   "uses descriptor [Set 0, Binding 1, variable "uiOverlayVSpc"] but the binding
  //    was not declared in the VkPipelineLayoutCreateInfo"
  // 而且**不阻断** vkCreateGraphicsPipelines:画面照样出,只是 viewport 常数从没被
  // 写进去(全 0),UI 挤成一团。这正是"分层跟着 .slang 走"要消灭的重复来源 ——
  // 所以这里改成从反射表直出槽位,与别处管线同一条规则,不再手写 binding 号。
  //
  // 失败即 fail-loud:反射拿不到就没有正确的 layout,继续建只会建出一个
  // 声明不全的管线。
  auto ui_slots = resources::reflect::make_descriptor_slots(
      resources::reflect::EntryKey{"overlay", "uiOverlayVS", "vertex"});
  if (!ui_slots.ok()) {
    return Status::InitFailed("UiOverlayPass: 反射产出描述符槽位失败(overlay/uiOverlayVS/vertex): " +
                              ui_slots.status().message);
  }
  const auto ui_ubo_slot = resources::find_descriptor_slot_in_set(
      ui_slots.value(), 0, kOverlayUboBinding);
  const auto ui_inst_slot =
      resources::find_descriptor_slot_in_set(ui_slots.value(), 0, kOverlayInstanceBinding);
  if (ui_inst_slot == nullptr || ui_inst_slot->kind != resources::DescriptorKind::StorageBuffer) {
    return Status::InitFailed("UiOverlayPass: 反射里 binding " +
                              std::to_string(kOverlayInstanceBinding) +
                              " 不是 storage buffer 槽位(实例数组的契约变了?)");
  }
  VkDescriptorSetLayoutBinding bindings[2] = {};
  bindings[0].binding = kOverlayInstanceBinding;
  bindings[0].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
  bindings[0].descriptorCount = 1;
  bindings[0].stageFlags = VK_SHADER_STAGE_VERTEX_BIT;
  std::uint32_t binding_count = 1;
  // UBO 只在反射真的声明了它的时候才加 —— 不给"反正没人用"的空 binding。
  if (ui_ubo_slot != nullptr) {
    if (ui_ubo_slot->kind != resources::DescriptorKind::UniformBuffer) {
      return Status::InitFailed("UiOverlayPass: 反射里 binding " +
                                std::to_string(kOverlayUboBinding) +
                                " 不是 uniform buffer 槽位(uiOverlayVSpc 的契约变了?)");
    }
    bindings[1].binding = kOverlayUboBinding;
    bindings[1].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
    bindings[1].descriptorCount = 1;
    bindings[1].stageFlags = VK_SHADER_STAGE_VERTEX_BIT;
    binding_count = 2;
    ubo_bytes_ = ui_ubo_slot->uniform_block_bytes;
  }
  VkDescriptorSetLayoutCreateInfo dslci{};
  dslci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
  dslci.bindingCount = binding_count;
  dslci.pBindings = bindings;
  VkResult r = vkCreateDescriptorSetLayout(ctx_.device, &dslci, nullptr, &set_layout_);
  if (r != VK_SUCCESS) return Status::InitFailed(fmt_err("vkCreateDescriptorSetLayout", r));

  // ★ t15:池与集按 in-flight 槽位建 N 份,不是 1 份(理由见头文件里的成员注释)。
  //   池的 descriptorCount 也必须 × N:只申请 1 份的量却要 N 份集,
  //   vkAllocateDescriptorSets 会返回 VK_ERROR_OUT_OF_POOL_MEMORY,
  //   而那条错误读起来像"池太小",实际是"集比池多"。
  const std::uint32_t ring = descriptor_ring_slots();
  VkDescriptorPoolSize pool_sizes[2] = {};
  pool_sizes[0] = VkDescriptorPoolSize{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, ring};
  std::uint32_t pool_size_count = 1;
  if (binding_count == 2) {
    pool_sizes[1] = VkDescriptorPoolSize{VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, ring};
    pool_size_count = 2;
  }
  VkDescriptorPoolCreateInfo dpci{};
  dpci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
  dpci.maxSets = ring;
  dpci.poolSizeCount = pool_size_count;
  dpci.pPoolSizes = pool_sizes;
  r = vkCreateDescriptorPool(ctx_.device, &dpci, nullptr, &desc_pool_);
  if (r != VK_SUCCESS) return Status::InitFailed(fmt_err("vkCreateDescriptorPool", r));

  std::vector<VkDescriptorSetLayout> layouts(ring, set_layout_);
  desc_sets_.assign(ring, VK_NULL_HANDLE);
  VkDescriptorSetAllocateInfo dsai{};
  dsai.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
  dsai.descriptorPool = desc_pool_;
  dsai.descriptorSetCount = ring;
  dsai.pSetLayouts = layouts.data();
  r = vkAllocateDescriptorSets(ctx_.device, &dsai, desc_sets_.data());
  if (r != VK_SUCCESS) {
    desc_sets_.clear();
    return Status::InitFailed(fmt_err("vkAllocateDescriptorSets", r));
  }

  // --- t35:viewport UBO(binding 1,只在反射声明了它时) ---
  //
  // 与实例缓冲同一套纪律:走 L1 分页分配器的桶内子块 + 持久映射,稳态帧
  // 只 memcpy。
  //
  // 桶必须选 **Staging**(与实例缓冲同桶):Uniform 桶的策略是设备本地页,
  // 分配出来 mapped == nullptr(见下面那句"桶选了设备页"的 fail-loud);
  // 而本 UBO 每帧都要 CPU 原地覆写,必须持久映射。块只有 16 字节,因此
  // 不另开一页代价 —— 与实例缓冲共用 Staging 页的子块即可。
  if (binding_count == 2 && overlay_ubo_ == VK_NULL_HANDLE) {
    constexpr resources::MemoryKind kUboKind = resources::MemoryKind::Staging;
    if (ctx_.allocator->page_count(kUboKind) == 0) {
      const Status rsv = ctx_.allocator->reserve_pages(kUboKind, 1);
      if (!rsv.ok()) return Status::OOM("UiOverlayPass 预留 viewport UBO 页: " + rsv.message);
    }
    VkBufferCreateInfo bci{};
    bci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    bci.size = ubo_bytes_;
    bci.usage = VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT;
    bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    VkBuffer ub = VK_NULL_HANDLE;
    r = vkCreateBuffer(ctx_.device, &bci, nullptr, &ub);
    if (r != VK_SUCCESS) return Status::InitFailed(fmt_err("vkCreateBuffer(ui viewport ubo)", r));
    auto umem = ctx_.allocator->allocate(kUboKind, ubo_bytes_, 16);
    if (!umem.ok()) {
      vkDestroyBuffer(ctx_.device, ub, nullptr);
      return Status::OOM("UiOverlayPass viewport UBO: " + umem.message());
    }
    const resources::ResourceId ukeep = umem.value().id;
    std::uintptr_t upage_memory = 0;
    u64 upage_offset = 0;
    if (!ctx_.allocator->page_memory_handle(ukeep.page_id, &upage_memory, &upage_offset)) {
      ctx_.allocator->free(ukeep);
      vkDestroyBuffer(ctx_.device, ub, nullptr);
      return Status::InitFailed("UiOverlayPass: viewport UBO 子块所在页没有可取的内存句柄");
    }
    r = vkBindBufferMemory(ctx_.device, ub, reinterpret_cast<VkDeviceMemory>(upage_memory),
                           static_cast<VkDeviceSize>(upage_offset + ukeep.offset));
    if (r != VK_SUCCESS) {
      ctx_.allocator->free(ukeep);
      vkDestroyBuffer(ctx_.device, ub, nullptr);
      return Status::InitFailed(fmt_err("vkBindBufferMemory(ui viewport ubo)", r));
    }
    if (umem.value().mapped == nullptr) {
      ctx_.allocator->free(ukeep);
      vkDestroyBuffer(ctx_.device, ub, nullptr);
      return Status::InitFailed("UiOverlayPass: viewport UBO 未映射(桶选了设备页)");
    }
    overlay_ubo_ = ub;
    overlay_ubo_mapped_ = static_cast<std::uint8_t*>(umem.value().mapped);
    overlay_ubo_chunk_ = ukeep;
  }

  // --- push constant:面板尺寸(viewport_size, float2) ---
  //
  // ★ 尺寸**必须从反射表拿**，不能写死 8。
  //
  //   写死 8 在历史上是对的（uiOverlayVSpc 恰好是 float2 viewport），但它把
  //   "layout 声明的区间" 和 "shader 实际读的区间" 拆成了两份独立维护的数字。
  //   两者一旦不一致，Vulkan 不会静态报错，而是：
  //     - 布局**少声明** → 驱动认为 shader 读了未声明的区间，vkCmdPushConstants
  //       被校验层判 VUID-vkCmdPushConstants-offset-01796，或者数据被静默丢弃，
  //       症状是"UI 全挤在左上角一个点"；
  //     - 布局**多声明** → 悬空区间，同样逐帧报 01796，长期没人读那条日志。
  //   两种都是不报错的静默错误，这正是反射要消灭的重复来源。
  //
  //   反射块为 0 时**不建 range**（不建 = nullptr），不保留一个"反正没人推也无害"的
  //   空 range：range 的 stageFlags 不能为 0，而"声明了却没人推"正是 01796 的病根。
  const char* ui_vs_entry_pc = resources::reflect::entry_point_name_for_symbol("kUiOverlayVS");
  std::uint32_t ui_push_bytes = 0;
  std::uint32_t ui_push_stages = 0;
  if (ui_vs_entry_pc != nullptr) {
    auto pc = resources::reflect::find_push_constants_by_entry(ui_vs_entry_pc);
    if (pc.ok() && pc.value()->size_bytes > 0) {
      ui_push_bytes = pc.value()->size_bytes;
      ui_push_stages = pc.value()->stage_flags;
    }
  }
  VkPushConstantRange push{};
  push.stageFlags = ui_push_stages != 0 ? static_cast<VkShaderStageFlags>(ui_push_stages)
                                        : static_cast<VkShaderStageFlags>(VK_SHADER_STAGE_VERTEX_BIT);
  push.offset = 0;
  push.size = ui_push_bytes;
  // 存成成员：推送端读同一个数（见 render_offscreen）。
  push_bytes_ = ui_push_bytes;

  VkPipelineLayoutCreateInfo plci{};
  plci.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
  plci.setLayoutCount = 1;
  plci.pSetLayouts = &set_layout_;
  // range 存在的前提是**反射真的声明了字节数**（见上面的注释）。
  plci.pushConstantRangeCount = ui_push_bytes > 0 ? 1u : 0u;
  plci.pPushConstantRanges = ui_push_bytes > 0 ? &push : nullptr;
  r = vkCreatePipelineLayout(ctx_.device, &plci, nullptr, &pipeline_layout_);
  if (r != VK_SUCCESS) return Status::InitFailed(fmt_err("vkCreatePipelineLayout", r));

  // --- render pass:LoadOp::Load(旁路, spec §5.2 Pass 2)---
  //
  // 2026-11-11(t6 / R1):这里过去把 `att.samples` 与下面的
  // `ms.rasterizationSamples` **双双写死 1**。于是"UI 层没有 MSAA 入口"——
  // 用户唯一能看到的界面路径上,MSAA 永远关着(哪怕目标本来就有 4 采样)。
  //
  // 现在两者都从**目标的真实形状**派生(target->samples()),并在形状对不上时
  // 显式报错而不是悄悄按 1 采样把图画出来(能力纪律:不支持 → Unsupported)。
  //
  // MSAA 语义:target 的 color_ 是多重采样渲染图,resolve_ 才是单采样可读回图。
  //   - 附件[0] = color_(samples = N)
  //   - pResolveAttachments[0] = resolve_(samples = 1)
  //   - 附件[0].finalLayout = COLOR_ATTACHMENT_OPTIMAL:resolve 写完之后由
  //     调用方的屏障把它转到 TRANSFER_SRC / GENERAL(readback_rgba8 自己那道)。
  const std::uint32_t nsamp = target_samples();
  const VkSampleCountFlagBits vsamp = to_vk_samples(nsamp);
  if (vsamp == 0) {
    return Status::Unsupported("UiOverlayPass: 目标采样数 " + std::to_string(nsamp) +
                               " 不是合法的 MSAA 等级");
  }
  const bool msaa = nsamp > 1;

  VkAttachmentDescription atts[2] = {};
  atts[0].format = color_fmt;
  atts[0].samples = vsamp;
  atts[0].loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
  atts[0].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
  atts[0].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
  atts[0].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
  atts[0].initialLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
  // 非 MSAA:颜色附件本身就是可读回的那张 → 末态必须与 readback_rgba8 的
  //   oldLayout 假定一致(GENERAL)。
  // MSAA:附件[0] 是 MS 图**不可**读回,真正读出的是 resolve 附件;
  //   因此附件[0] 停在 COLOR_ATTACHMENT_OPTIMAL(留给自己那道屏障),
  //   resolve 附件 [1] 末态 GENERAL —— 这正是 readback 期望的布局。
  atts[0].finalLayout = msaa ? VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL : VK_IMAGE_LAYOUT_GENERAL;

  atts[1].format = color_fmt;
  atts[1].samples = VK_SAMPLE_COUNT_1_BIT;  // resolve 目标永远是单采样
  atts[1].loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;  // resolve 会整体覆写
  atts[1].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
  atts[1].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
  atts[1].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
  atts[1].initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
  atts[1].finalLayout = VK_IMAGE_LAYOUT_GENERAL;

  VkAttachmentReference ref{0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
  VkAttachmentReference resolve_ref{1, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
  VkSubpassDescription sub{};
  sub.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
  sub.colorAttachmentCount = 1;
  sub.pColorAttachments = &ref;
  sub.pResolveAttachments = msaa ? &resolve_ref : nullptr;

  VkSubpassDependency dep{};
  dep.srcSubpass = VK_SUBPASS_EXTERNAL;
  dep.dstSubpass = 0;
  dep.srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
  dep.dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
  dep.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
  dep.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_READ_BIT;

  VkRenderPassCreateInfo rpci{};
  rpci.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
  rpci.attachmentCount = msaa ? 2u : 1u;
  rpci.pAttachments = atts;
  rpci.subpassCount = 1;
  rpci.pSubpasses = &sub;
  rpci.dependencyCount = 1;
  rpci.pDependencies = &dep;
  r = vkCreateRenderPass(ctx_.device, &rpci, nullptr, &render_pass_);
  if (r != VK_SUCCESS) {
    return Status::InitFailed(fmt_err(
        ("vkCreateRenderPass(ui, samples=" + std::to_string(nsamp) + ")").c_str(), r));
  }

  // --- 管线:实例化四边形 = 4 个程序化顶点 x N 实例(无 GS)---
  //
  // ★ 两个模块**各自独立判定**，失败立即 return，绝不 fall-through。
  //
  //   曾经的写法是"两个都建完再一起判 `if (!vs || !fs)`"。那是单缓冲的：
  //   若 vs 建失败(= VK_NULL_HANDLE = 0)，代码仍会去建 fs；此时校验层报一次
  //   `pCode 不合法`，但出错的究竟是 VS 还是 FS 从日志上分不出来。
  //   现在每个模块自己带 tag，失败就把 words / codeSize / 首尾字一起打出来。
  VkShaderModule vs = make_module(ctx_.device, shaders::kUiOverlayVS,
                                  shaders::kUiOverlayVSSize / sizeof(std::uint32_t), "uiOverlayVS");
  if (!vs) {
    return Status::InitFailed("UI 顶点着色器模块创建失败(uiOverlayVS，细节见 stderr)");
  }
  VkShaderModule fs = make_module(ctx_.device, shaders::kUiOverlayFS,
                                  shaders::kUiOverlayFSSize / sizeof(std::uint32_t), "uiOverlayFS");
  if (!fs) {
    vkDestroyShaderModule(ctx_.device, vs, nullptr);
    return Status::InitFailed("UI 片元着色器模块创建失败(uiOverlayFS，细节见 stderr)");
  }

  VkPipelineShaderStageCreateInfo stages[2] = {};
  stages[0].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
  stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
  stages[0].module = vs;
  // pName 必须是 SPIR-V 里真实的 OpEntryPoint 名字：Slang 多入口模块之后
  // ui_overlay 的两个入口分别叫 uiOverlayVS / uiOverlayFS，不再是 "main"。
  // 名字从反射表反查，不写字面量（写错 = 建管线失败后崩溃，症状像"渲染坏了"）。
  const char* ui_vs_entry = resources::reflect::entry_point_name_for_symbol("kUiOverlayVS");
  const char* ui_fs_entry = resources::reflect::entry_point_name_for_symbol("kUiOverlayFS");
  if (ui_vs_entry == nullptr || ui_fs_entry == nullptr) {
    return Status::Invalid("VulkanUiOverlay: 反射表里查不到 kUiOverlayVS/kUiOverlayFS 的入口名");
  }
  stages[0].pName = ui_vs_entry;
  stages[1] = stages[0];
  stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
  stages[1].module = fs;
  stages[1].pName = ui_fs_entry;

  VkPipelineVertexInputStateCreateInfo vi{};
  vi.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
  // 顶点输入**不能留空**。
  //
  // uiOverlayVS 的 SPIR-V 声明了两个 Input：
  //   Location 0  uint gl_VertexIndex
  //   Location 1  uint gl_InstanceIndex
  // 这是"规则 I"注入的索引载体（见 shaders/CONVENTIONS.md）：Slang 侧用
  // [[vk::location(0)]] in uint vid 之类显式接收，因为它们不用 SV_VertexID
  // （drawParameters 能力不是所有驱动都有，见工具链记录）。
  //
  // 之前这里是空 vi，后果分两级：
  //   1) 校验层每次都报 VUID-VkGraphicsPipelineCreateInfo-Input-07904
  //      （"pVertexAttributeDescriptions does not have a Location 0/1"）——
  //      一条 ERROR 级、每次建管线都打，长期没人读；
  //   2) 真机驱动按未定义行为处理，顶点索引可能全 0 → UI 图元退化成一个点。
  //
  // 现在按反射契约生成布局。数据由 **顶点缓冲** 提供而不是真实属性流：
  // 索引载体是程序化值（顶点 i 就是 i），所以调用方传一个 8 字节的常量
  // bufva，把 (0,0) 塞进去即可；驱动从 location 0/1 读到的就是那个常量。
  // 这里只负责声明格式，不负责喂数据。
  auto ui_layout = resources::reflect::make_vertex_layout(
      resources::reflect::EntryKey{"overlay", ui_vs_entry, "vertex"});
  if (!ui_layout.ok()) {
    if (vs) vkDestroyShaderModule(ctx_.device, vs, nullptr);
    if (fs) vkDestroyShaderModule(ctx_.device, fs, nullptr);
    return Status::Invalid("UiOverlay: 顶点输入布局无法从反射契约生成: " +
                           ui_layout.message());
  }
  std::vector<VkVertexInputBindingDescription> vi_bindings;
  std::vector<VkVertexInputAttributeDescription> vi_attrs;
  for (const auto& b : ui_layout.value().bindings) {
    VkVertexInputBindingDescription vbd{};
    vbd.binding = b.binding;
    vbd.stride = b.stride;
    vbd.inputRate = b.instanced ? VK_VERTEX_INPUT_RATE_INSTANCE : VK_VERTEX_INPUT_RATE_VERTEX;
    vi_bindings.push_back(vbd);
  }
  for (const auto& a : ui_layout.value().attributes) {
    VkVertexInputAttributeDescription vad{};
    vad.location = a.location;
    vad.binding = a.binding;
    vad.format = to_vk_vertex_format(a.format);
    vad.offset = a.offset;
    vi_attrs.push_back(vad);
  }
  vi.vertexBindingDescriptionCount = static_cast<std::uint32_t>(vi_bindings.size());
  vi.pVertexBindingDescriptions = vi_bindings.empty() ? nullptr : vi_bindings.data();
  vi.vertexAttributeDescriptionCount = static_cast<std::uint32_t>(vi_attrs.size());
  vi.pVertexAttributeDescriptions = vi_attrs.empty() ? nullptr : vi_attrs.data();
  VkPipelineInputAssemblyStateCreateInfo ia{};
  ia.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
  ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP;
  VkViewport vp{0.f, 0.f, static_cast<float>(ext.width), static_cast<float>(ext.height), 0.f, 1.f};
  VkRect2D sc{{0, 0}, {ext.width, ext.height}};
  VkPipelineViewportStateCreateInfo vps{};
  vps.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
  vps.viewportCount = 1;
  vps.pViewports = &vp;
  vps.scissorCount = 1;
  vps.pScissors = &sc;
  VkPipelineRasterizationStateCreateInfo rs{};
  rs.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
  rs.polygonMode = VK_POLYGON_MODE_FILL;
  rs.cullMode = VK_CULL_MODE_NONE;
  rs.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
  rs.lineWidth = 1.f;
  VkPipelineMultisampleStateCreateInfo ms{};
  ms.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
  // 必须与 render pass 附件[0] 的 samples 逐位相等,否则 vkCreateGraphicsPipelines
  // 直接报 VUID-VkGraphicsPipelineCreateInfo-renderPass-06045。
  ms.rasterizationSamples = vsamp;
  // 旁路(spec §5.2 Pass 2):UI 图元在场景之后合成进同一 image
  VkPipelineDepthStencilStateCreateInfo ds{};
  ds.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO;
  ds.depthTestEnable = VK_FALSE;
  ds.depthWriteEnable = VK_FALSE;
  // alpha 濞ｅ嘲鎮?闂堢偤顣╂稊?SRC_ALPHA / ONE_MINUS_SRC_ALPHA
  VkPipelineColorBlendAttachmentState cba{};
  cba.colorWriteMask = 0xF;
  cba.blendEnable = VK_TRUE;
  cba.srcColorBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA;
  cba.dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
  cba.colorBlendOp = VK_BLEND_OP_ADD;
  cba.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
  cba.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
  cba.alphaBlendOp = VK_BLEND_OP_ADD;
  VkPipelineColorBlendStateCreateInfo cb{};
  cb.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
  cb.attachmentCount = 1;
  cb.pAttachments = &cba;

  VkGraphicsPipelineCreateInfo pci{};
  pci.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
  pci.stageCount = 2;
  pci.pStages = stages;
  pci.pVertexInputState = &vi;
  pci.pInputAssemblyState = &ia;
  pci.pViewportState = &vps;
  pci.pRasterizationState = &rs;
  pci.pMultisampleState = &ms;
  pci.pDepthStencilState = &ds;
  pci.pColorBlendState = &cb;
  pci.layout = pipeline_layout_;
  pci.renderPass = render_pass_;
  r = vkCreateGraphicsPipelines(ctx_.device, VK_NULL_HANDLE, 1, &pci, nullptr, &pipeline_);
  vkDestroyShaderModule(ctx_.device, vs, nullptr);
  vkDestroyShaderModule(ctx_.device, fs, nullptr);
  if (r != VK_SUCCESS) return Status::InitFailed(fmt_err("vkCreateGraphicsPipelines(ui)", r));

  // --- 实例缓冲区:预分配到硬上限,稳态帧 0 次分配 ---
  Status s = set_capacity(kHardInstanceLimit);
  if (!s.ok()) return s;

  ready_ = true;
  return Status::Ok_();
}

Status UiOverlayPass::set_capacity(std::uint32_t max_instances) {
  if (max_instances == 0 || max_instances > kHardInstanceLimit) {
    return Status::Invalid("UiOverlayPass::set_capacity: 超出硬实例上限 " +
                           std::to_string(kHardInstanceLimit));
  }
  if (instance_buffer_ && capacity_ >= max_instances) {
    capacity_ = max_instances;  // 上限就是调用方给的值，不再扩容
    return Status::Ok_();
  }
  const VkDeviceSize bytes = kBytesPerInstance * max_instances;
  VkBufferCreateInfo bci{};
  bci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
  bci.size = bytes;
  bci.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
  VkBuffer buf = VK_NULL_HANDLE;
  VkResult r = vkCreateBuffer(ctx_.device, &bci, nullptr, &buf);
  if (r != VK_SUCCESS) return Status::OOM(fmt_err("vkCreateBuffer(ui instances)", r));

  // G4「全仓零裸分配」:实例缓冲的内存**必须**来自 L1 分页分配器。
  // UI 实例是每帧重写的动态数据 → 走 Staging 桶(HostVisible 页,可持久映射)。
  //
  // VkBuffer 必须**按偏移绑定**到所在页的整块内存上,否则描述符写入会被验证层
  // 判为 "buffer is used with no memory bound" 并可能直接崩。分配器头刻意不暴露
  // VmaAllocation,所以用 page_memory_handle() 取 {内存句柄, 页内偏移},
  // 这里把它解释成 VkDeviceMemory + offset(与 VulkanBuffer 同一套做法)。
  if (ctx_.allocator == nullptr) {
    vkDestroyBuffer(ctx_.device, buf, nullptr);
    return Status::InitFailed("UiOverlayPass: 后端分配器未接入(L1 之后不允许裸分配)");
  }
  constexpr resources::MemoryKind kKind = resources::MemoryKind::Staging;
  if (ctx_.allocator->page_count(kKind) == 0) {
    Status rsv = ctx_.allocator->reserve_pages(kKind, 1);
    if (!rsv.ok()) {
      vkDestroyBuffer(ctx_.device, buf, nullptr);
      return Status::OOM("UiOverlayPass 预留实例页: " + rsv.message);
    }
  }
  auto mem = ctx_.allocator->allocate(kKind, bytes, 16);
  if (!mem.ok()) {
    vkDestroyBuffer(ctx_.device, buf, nullptr);
    return Status::OOM("UiOverlayPass 实例缓冲区: " + mem.message());
  }
  const resources::ResourceId chunk = mem.value().id;

  std::uintptr_t page_memory = 0;
  u64 page_offset = 0;
  if (!ctx_.allocator->page_memory_handle(chunk.page_id, &page_memory, &page_offset)) {
    ctx_.allocator->free(chunk);
    vkDestroyBuffer(ctx_.device, buf, nullptr);
    return Status::InitFailed("UiOverlayPass: 实例子块所在页没有可取的内存句柄");
  }
  r = vkBindBufferMemory(ctx_.device, buf, reinterpret_cast<VkDeviceMemory>(page_memory),
                         static_cast<VkDeviceSize>(page_offset + chunk.offset));
  if (r != VK_SUCCESS) {
    ctx_.allocator->free(chunk);
    vkDestroyBuffer(ctx_.device, buf, nullptr);
    return Status::InitFailed(fmt_err("vkBindBufferMemory(ui instances)", r));
  }

  void* mapped = mem.value().mapped;
  if (mapped == nullptr) {
    ctx_.allocator->free(chunk);
    vkDestroyBuffer(ctx_.device, buf, nullptr);
    return Status::InitFailed("UiOverlayPass: 实例缓冲未映射(桶选了设备页)");
  }

  // 旧的先销毁(只在上限扩大时发生,不属稳态帧)
  if (instance_buffer_) {
    vkDestroyBuffer(ctx_.device, instance_buffer_, nullptr);
    if (instance_chunk_.valid()) ctx_.allocator->free(instance_chunk_);
  }
  instance_buffer_ = buf;
  instance_chunk_ = chunk;
  instance_mapped_ = static_cast<std::uint8_t*>(mapped);
  capacity_ = max_instances;
  instances_.clear();
  instances_.reserve(max_instances);

  VkDescriptorBufferInfo dbi{instance_buffer_, 0, bytes};
  // t15:写**本帧那一份**,并且只写本帧那一份。
  //
  // 为什么不在扩容时把 N 份一次写完(那看着更省事):写入的对象是
  // instance_buffer_,它下一帧就会被替换(见上面销毁旧缓冲那段)。一次写满 N 份
  // 等于让第 f+1..f+N-1 帧的 set 提前指向一个"即将被销毁的缓冲" —— 恰好在
  // 分份之后就撞 use-after-free。每帧只写自己那份,才是与"每帧重新指向本帧缓冲"
  // 这个既有语义一致的写法。
  const std::uint32_t ring_slot = descriptor_ring_slot_for_current_frame();
  VkDescriptorSet target_set = descriptor_set_for_slot(ring_slot);
  if (target_set == VK_NULL_HANDLE) {
    return Status::Invalid("UiOverlayPass: 描述符集槽位 " + std::to_string(ring_slot) +
                           " 越界(本 pass 按 in-flight 分了 " +
                           std::to_string(desc_sets_.size()) + " 份);不夹到 0 号 —— "
                           "那会让在飞的多帧同时改写同一份 set");
  }
  VkWriteDescriptorSet w{};
  w.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
  w.dstSet = target_set;
  w.dstBinding = kOverlayInstanceBinding;
  w.descriptorCount = 1;
  w.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
  w.pBufferInfo = &dbi;
  vkUpdateDescriptorSets(ctx_.device, 1, &w, 0, nullptr);
  desc_ring_slot_ = ring_slot;
  desc_ring_written_ = true;

  // 规则 I 的索引载体在 render_offscreen 里按当前实例数重写（见 ensure_index_carrier）。
  // 这里不创建：创建要按实例数分配大小，而实例数在 append 阶段才定。
  return Status::Ok_();
}

// 规则 I 的索引载体：为 4 个顶点 × instance_count 个实例铺一张递增表。
//
// 为什么必须真的递增（而不是"随便给个合法缓冲"）：
//   uiOverlayVS 用 gl_VertexIndex 选 kCorners[4] 里的一个角，用 gl_InstanceIndex
//   选第几条实例。两者若恒为 0，四个顶点全落在 kCorners[0]=(0,0) 上 ——
//   退化三角形，一个像素都不产生，**而校验层零报错**（绑定合法、格式合法）。
//   这是本文件里真实发生过的一次事故：整张 UI 图空白，日志看起来完全正常。
//
// 布局：第 (i, n) 个元素的 vertexIndex = i & 3、instanceIndex = n。
//   draw(4, N) 时驱动为第 n 个实例的 4 个顶点依次取
//   [(0,n), (1,n), (2,n), (3,n)]，正好落在 kCorners 的四角，且实例索引正确。
//   元素数 = 4 * N，stride 8B。
//
// 走 L1 分页分配器（G4：全仓零裸分配），Staging 桶 = HostVisible，持久映射，
// 稳态帧只 memcpy。
Status UiOverlayPass::ensure_index_carrier(std::uint32_t instance_count) {
  if (instance_count == 0) return Status::Ok_();
  const std::uint32_t want = instance_count;
  if (index_carrier_capacity_ >= want && index_carrier_buffer_ != VK_NULL_HANDLE &&
      index_carrier_mapped_ != nullptr) {
    // 容量够：只重写前 4*want 个元素（见下方填充）。
    std::uint32_t* dst = reinterpret_cast<std::uint32_t*>(index_carrier_mapped_);
    for (std::uint32_t n = 0; n < want; ++n) {
      for (std::uint32_t i = 0; i < kUiVertexCount; ++i) {
        dst[(n * kUiVertexCount + i) * 2u + 0u] = i;
        dst[(n * kUiVertexCount + i) * 2u + 1u] = n;
      }
    }
    return Status::Ok_();
  }

  if (ctx_.allocator == nullptr) {
    return Status::InitFailed("UiOverlayPass: 后端分配器未接入(L1 之后不允许裸分配)");
  }
  const std::uint32_t bytes = kUiVertexCount * want * kIndexCarrierStride;

  VkBufferCreateInfo bci{};
  bci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
  bci.size = bytes;
  bci.usage = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT;
  VkBuffer buf = VK_NULL_HANDLE;
  VkResult r = vkCreateBuffer(ctx_.device, &bci, nullptr, &buf);
  if (r != VK_SUCCESS) return Status::OOM(fmt_err("vkCreateBuffer(ui index carrier)", r));

  constexpr resources::MemoryKind kKind = resources::MemoryKind::Staging;
  if (ctx_.allocator->page_count(kKind) == 0) {
    Status rsv = ctx_.allocator->reserve_pages(kKind, 1);
    if (!rsv.ok()) {
      vkDestroyBuffer(ctx_.device, buf, nullptr);
      return Status::OOM("UiOverlayPass 预留索引载体页: " + rsv.message);
    }
  }
  auto mem = ctx_.allocator->allocate(kKind, bytes, 16);
  if (!mem.ok()) {
    vkDestroyBuffer(ctx_.device, buf, nullptr);
    return Status::OOM("UiOverlayPass 索引载体区: " + mem.message());
  }
  const resources::ResourceId chunk = mem.value().id;

  std::uintptr_t page_memory = 0;
  u64 page_offset = 0;
  if (!ctx_.allocator->page_memory_handle(chunk.page_id, &page_memory, &page_offset)) {
    ctx_.allocator->free(chunk);
    vkDestroyBuffer(ctx_.device, buf, nullptr);
    return Status::InitFailed("UiOverlayPass: 索引载体子块所在页没有可取的内存句柄");
  }
  r = vkBindBufferMemory(ctx_.device, buf, reinterpret_cast<VkDeviceMemory>(page_memory),
                         static_cast<VkDeviceSize>(page_offset + chunk.offset));
  if (r != VK_SUCCESS) {
    ctx_.allocator->free(chunk);
    vkDestroyBuffer(ctx_.device, buf, nullptr);
    return Status::InitFailed(fmt_err("vkBindBufferMemory(ui index carrier)", r));
  }
  if (mem.value().mapped == nullptr) {
    ctx_.allocator->free(chunk);
    vkDestroyBuffer(ctx_.device, buf, nullptr);
    return Status::InitFailed("UiOverlayPass: 索引载体未映射(桶选了设备页)");
  }

  // 旧的先销毁（只在上限扩大时发生，不属稳态帧）
  if (index_carrier_buffer_) {
    vkDestroyBuffer(ctx_.device, index_carrier_buffer_, nullptr);
    if (index_carrier_chunk_.valid()) ctx_.allocator->free(index_carrier_chunk_);
  }
  index_carrier_buffer_ = buf;
  index_carrier_chunk_ = chunk;
  index_carrier_mapped_ = static_cast<std::uint8_t*>(mem.value().mapped);
  index_carrier_capacity_ = want;

  std::uint32_t* dst = reinterpret_cast<std::uint32_t*>(index_carrier_mapped_);
  for (std::uint32_t n = 0; n < want; ++n) {
    for (std::uint32_t i = 0; i < kUiVertexCount; ++i) {
      dst[(n * kUiVertexCount + i) * 2u + 0u] = i;
      dst[(n * kUiVertexCount + i) * 2u + 1u] = n;
    }
  }
  return Status::Ok_();
}

Status UiOverlayPass::append_rect(float x0, float y0, float x1, float y1, float r, float g,
                                  float b, float a) {
  if (instances_.size() >= capacity_) {
    return Status::Unsupported("UiOverlayPass: 鐎圭偘绶ラ弫鎷岀Т娑撳﹪妾?" + std::to_string(capacity_) +
                               "(UI drawcall 妫板嫮鐣荤憴?spec 鎼? G3)");
  }
  UiInstance inst;
  inst.x0 = std::min(x0, x1);
  inst.y0 = std::min(y0, y1);
  inst.x1 = std::max(x0, x1);
  inst.y1 = std::max(y0, y1);
  inst.r = r;
  inst.g = g;
  inst.b = b;
  inst.a = a;
  instances_.push_back(inst);
  return Status::Ok_();
}

Status UiOverlayPass::append_stroke(float x0, float y0, float x1, float y1, float r, float g,
                                    float b, float a) {
  constexpr float kT = 1.f;  // 线段宽度 1px(HUD 里所有线都是这个宽度)
  Status s = append_rect(x0, y0, x1, y0 + kT, r, g, b, a);  // 上边
  if (!s.ok()) return s;
  s = append_rect(x0, y1 - kT, x1, y1, r, g, b, a);  // 下边
  if (!s.ok()) return s;
  s = append_rect(x0, y0, x0 + kT, y1, r, g, b, a);  // 左边
  if (!s.ok()) return s;
  return append_rect(x1 - kT, y0, x1, y1, r, g, b, a);  // 右边
}

Status UiOverlayPass::append_line(float ax, float ay, float bx, float by, float width, float r,
                                  float g, float b, float a) {
  // 线段退化成轴对齐细矩形(demo 的 HUD 只用水平/垂直/斜线;斜线按包围盒画)
  // 线段退化成轴对齐细矩形(demo 的 HUD 只用水平/垂直/斜线;斜线按包围盒画,
  // 视觉上可接受且完全确定性)。真正的线段图元等 L3 IOverlay2D 落地后替换。
  const float t = std::max(1.f, width) * 0.5f;
  return append_rect(std::min(ax, bx) - t, std::min(ay, by) - t, std::max(ax, bx) + t,
                     std::max(ay, by) + t, r, g, b, a);
}

std::uint32_t UiOverlayPass::instance_count() const {
  return static_cast<std::uint32_t>(instances_.size());
}

Status UiOverlayPass::render_offscreen() {
  if (!ready_) {
    Status s = ensure_pipeline();
    if (!s.ok()) return s;
  }
  if (!target_) return Status::Invalid("UiOverlayPass: target 为空");
  if (instances_.empty()) {
    draw_calls_ = 0;
    return Status::Ok_();  // 閺?UI:娑撳秴缍?pass,娴ｅ棔绡冩稉宥囩暬婢惰精瑙?
  }

  // 1) 实例数据 -> 持久映射的实例缓冲(不 map/unmap，直接 memcpy)
  void* mapped = nullptr;
  VkDeviceSize bytes = kBytesPerInstance * instances_.size();
  // 持久映射页:直接 memcpy,不再 map/unmap(G4 + 稳态 0 分配)
  VkResult r;
  if (instance_mapped_ == nullptr) return Status::InitFailed("UiOverlayPass: 实例页未映射");
  std::memcpy(instance_mapped_, instances_.data(), static_cast<std::size_t>(bytes));

  // 2) 实例数据 memcpy 进持久映射缓冲,再一次性交给 GPU
  const Extent2D ext = target_->extent();
  const std::uint32_t nsamp = target_samples();
  const bool msaa = nsamp > 1;
  VkImageViewCreateInfo vci{};
  vci.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
  vci.image = target_->color_image();
  vci.viewType = VK_IMAGE_VIEW_TYPE_2D;
  vci.format = to_vk_format(target_->color_format());
  vci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
  VkImageView view = VK_NULL_HANDLE;
  r = vkCreateImageView(ctx_.device, &vci, nullptr, &view);
  if (r != VK_SUCCESS) return Status::InitFailed(fmt_err("vkCreateImageView(ui)", r));

  // MSAA:附件数与 render pass 必须逐一对上 —— [0]=MS 颜色, [1]=单采样 resolve。
  // 少了第二项 → VUID-VkFramebufferCreateInfo-attachmentCount-00816。
  VkImageView att_views[2] = {view, VK_NULL_HANDLE};
  if (msaa) {
    const VkImage rimg = target_->resolve_image();
    if (rimg == VK_NULL_HANDLE) {
      vkDestroyImageView(ctx_.device, view, nullptr);
      return Status::InitFailed("UiOverlayPass: 目标采样数 " + std::to_string(nsamp) +
                                " 但没有 resolve 图像(MSAA 通路必须双图)");
    }
    VkImageViewCreateInfo rvci = vci;
    rvci.image = rimg;
    r = vkCreateImageView(ctx_.device, &rvci, nullptr, &att_views[1]);
    if (r != VK_SUCCESS) {
      vkDestroyImageView(ctx_.device, view, nullptr);
      return Status::InitFailed(fmt_err("vkCreateImageView(ui resolve)", r));
    }
  }

  VkFramebufferCreateInfo fci{};
  fci.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
  fci.renderPass = render_pass_;
  fci.attachmentCount = msaa ? 2u : 1u;
  fci.pAttachments = att_views;
  fci.width = ext.width;
  fci.height = ext.height;
  fci.layers = 1;
  VkFramebuffer fb = VK_NULL_HANDLE;
  r = vkCreateFramebuffer(ctx_.device, &fci, nullptr, &fb);
  if (r != VK_SUCCESS) {
    vkDestroyImageView(ctx_.device, view, nullptr);
    if (att_views[1] != VK_NULL_HANDLE) vkDestroyImageView(ctx_.device, att_views[1], nullptr);
    return Status::InitFailed(fmt_err("vkCreateFramebuffer(ui)", r));
  }

  // 2.5) 规则 I 索引载体：按这一帧的实例数铺递增表。
  // 必须在 draw 之前，且失败要 fail-loud —— 载体内容不递增的症状是"整张图空白、
  // 校验层零报错"，比直接报错难查得多。
  {
    Status cs = ensure_index_carrier(instance_count());
    if (!cs.ok()) {
      vkDestroyImageView(ctx_.device, view, nullptr);
      if (att_views[1] != VK_NULL_HANDLE) vkDestroyImageView(ctx_.device, att_views[1], nullptr);
      vkDestroyFramebuffer(ctx_.device, fb, nullptr);
      return cs;
    }
  }


  // 3) 场景 pass 之后开 UI pass(LoadOp::Load),不清屏
  VkCommandBufferAllocateInfo cai{};
  cai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
  cai.commandPool = ctx_.cmd_pool;
  cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
  cai.commandBufferCount = 1;
  VkCommandBuffer cmd = VK_NULL_HANDLE;
  vkAllocateCommandBuffers(ctx_.device, &cai, &cmd);
  VkCommandBufferBeginInfo bi{};
  bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
  bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
  vkBeginCommandBuffer(cmd, &bi);

  // 清屏走**通用布局**:vkCmdClearColorImage 只接受 GENERAL 或
  // TRANSFER_DST_OPTIMAL(vkCmdClearColorImage-imageLayout 的 VUID),
  // 过去这里传 COLOR_ATTACHMENT_OPTIMAL 是明确的校验层错误(R8)。
  //   UNDEFINED → GENERAL(清屏) → COLOR_ATTACHMENT_OPTIMAL(进 pass)
  // 因此下面拆成两道屏障。
  VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};

  // (a) 清屏前:UNDEFINED → GENERAL。MSAA 时清的是 MS 颜色图(附件[0]);
  //     非 MSAA 时 color_ 本身就是那张图,行为与历史一致。
  VkImageMemoryBarrier to_gen{};
  to_gen.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
  to_gen.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
  to_gen.newLayout = VK_IMAGE_LAYOUT_GENERAL;
  to_gen.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  to_gen.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  to_gen.image = target_->color_image();
  to_gen.subresourceRange = range;
  to_gen.srcAccessMask = 0;
  to_gen.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
  vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                       VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &to_gen);

  // 场景 pass 的替身:清成背景色(spec §5.2 Pass 1 的桩;真场景由 L2 提供)
  // LOAD 的 render pass 无法清屏,因此单独来一次 clear(离屏路径才有这一步)
  VkClearColorValue clear_color{};
  clear_color.float32[0] = 16.f / 255.f;
  clear_color.float32[1] = 18.f / 255.f;
  clear_color.float32[2] = 22.f / 255.f;
  clear_color.float32[3] = 1.f;
  vkCmdClearColorImage(cmd, target_->color_image(), VK_IMAGE_LAYOUT_GENERAL, &clear_color, 1,
                       &range);

  // (b) 清屏后:GENERAL → COLOR_ATTACHMENT_OPTIMAL(读回前还会转 TRANSFER_SRC)
  VkImageMemoryBarrier to_att{};
  to_att.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
  to_att.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
  to_att.newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
  to_att.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  to_att.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  to_att.image = target_->color_image();
  to_att.subresourceRange = range;
  to_att.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
  to_att.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_READ_BIT;
  vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                       VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, 0, 0, nullptr, 0, nullptr, 1,
                       &to_att);

  // (c) MSAA 的 resolve 图:UNDEFINED → COLOR_ATTACHMENT_OPTIMAL(pass 会整体覆写它)
  if (msaa) {
    VkImageMemoryBarrier resolve_att = to_att;
    resolve_att.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    resolve_att.srcAccessMask = 0;
    resolve_att.image = target_->resolve_image();
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                         VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, 0, 0, nullptr, 0, nullptr,
                         1, &resolve_att);
  }

  VkRenderPassBeginInfo rbi{};
  rbi.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
  rbi.renderPass = render_pass_;
  rbi.framebuffer = fb;
  rbi.renderArea = {{0, 0}, {ext.width, ext.height}};
  rbi.clearValueCount = 0;
  vkCmdBeginRenderPass(cmd, &rbi, VK_SUBPASS_CONTENTS_INLINE);
  vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline_);
  // ★【t52 §10-①】viewport UBO 必须在本帧**绑定描述符集之前**写完。
  //
  //   vkUpdateDescriptorSets 若发生在 vkCmdBindDescriptorSets 之后（哪怕同一个
  //   录制中的命令缓冲、哪怕还没提交），本机 NVIDIA 驱动在绑定时就把描述符内容
  //   落进了命令缓冲，之后的更新对这次 draw 不生效 —— 表现为 GPU 读到
  //   viewport=(0,0)，shader 里 px/0 得到 inf/NaN，整批图元被裁剪掉：
  //   **画面全空、校验层零报错**。
  //
  //   实测（同一份 shader / 同一构建，只把这段代码从"绑之后"挪到"绑之前"）：
  //     绑之后：离屏图只有清屏色（ui_Offscreen.* 全红，nonbg=0）
  //     绑之前：UI 完整出图，颜色直方图与 golden 逐项一致
  //
  //   所以描述符集一旦要绑定，它的**全部** write 必须已经完成；
  //   `set_capacity()` 里 binding 0（实例 SSBO）写在建集时就完成，因此不受影响。
  if (ubo_bytes_ > 0) {
    std::vector<std::uint8_t> ubo_raw(ubo_bytes_, 0u);
    if (ubo_bytes_ < sizeof(float) * 2) {
      return Status::Invalid("UiOverlayPass: uiOverlayVSpc 的块只有 " +
                             std::to_string(ubo_bytes_) +
                             " 字节,容不下 viewport(float2) —— 契约变了,需要同步更新写入代码");
    }
    const float dims[2] = {static_cast<float>(ext.width), static_cast<float>(ext.height)};
    std::memcpy(ubo_raw.data(), dims, sizeof(dims));
    const Status us = write_overlay_ubo(desc_ring_slot_, ubo_raw.data(), ubo_bytes_);
    if (!us.ok()) return us;
  }
  // t15:绑**本帧写的那一份**(desc_ring_slot_),不是 0 号。
  // 绑 0 号会让"写对了、绑错了"变成一次静默的画错图 —— 校验层对绑定一份
  // 没写过的 set 完全不报。
  {
    const VkDescriptorSet ds = descriptor_set_for_slot(desc_ring_slot_);
    if (ds == VK_NULL_HANDLE) {
      return Status::Invalid("UiOverlayPass: 第 " + std::to_string(desc_ring_slot_) +
                             " 份描述符集为空(未 alloc 成功?)");
    }
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline_layout_, 0, 1, &ds, 0,
                            nullptr);
  }
  // 规则 I 的索引载体：管线声明了 binding 0（Location 0/1 的 gl_VertexIndex /
  // gl_InstanceIndex），绘制时必须**真的绑着**一个缓冲，否则校验层报
  // VUID-vkCmdDraw-None-04007，驱动侧行为未定义。载体内容由
  // ensure_index_carrier() 按 (顶点, 实例) 逐元素写好，本处只负责绑定。
  constexpr VkDeviceSize kCarrierOffset = 0;
  vkCmdBindVertexBuffers(cmd, 0, 1, &index_carrier_buffer_, &kCarrierOffset);
  // push 的数据长度必须与布局里声明的 range **逐字节相等**。
  //
  // 这里曾经无条件推 8 字节（float2），而布局也写死 8 字节 —— 两处"碰巧一致"。
  // 一旦反射块变长（比如 shader 里加了一个 offset 字段），布局跟着反射变长、
  // 推送仍是 8 字节，剩下那截就是**未初始化数据**：画面会随栈上残留值随机漂移，
  // 校验层报 VUID-vkCmdPushConstants-size-00369，而错误点在离根因很远的 draw 上。
  //
  // 现在两端都从 push_bytes_ 派生：布局建多大，这里就推多大。
  // t35:viewport 常数走 UBO(b1),不再是 push constant。
  //
  // t34-B 把 uiOverlayVSpc 从 push constant 迁成了 `[[vk::binding(1,0)]]
  // ConstantBuffer`。这里若还推 push constant:布局没有 push range(shader 也不声明),
  // vkCmdPushConstants 会被判 01795/01796;而 UBO 从没被写过 → 08114,
  // viewport 读到的全是 0,UI 挤成左上角一个点。所以搬的只是载体。
  //
  // 写入长度按**反射块大小**(ubo_bytes_,std140 16 字节)来,不写死 8:
  // 写 8 会把剩下 8 字节留成上一帧的残留值,画面随帧漂移而不报错。
  // 每个 UI 图元是一条 4 顶点的 TRIANGLE_STRIP，载体按
  // (0,n) (1,n) (2,n) (3,n) 逐实例连续排列（见 shaders/RULE_I_DECISION.md）。
  //
  // 不能把 N 个实例摊平成一条 4N 顶点的 strip：strip 会把相邻矩形的边界顶点
  // 也连成三角形（出现跨图元的错三角形）。也不能写成 vkCmdDraw(4, N)：
  // 顶点属性是 VERTEX-rate，取址只按 vertexIndex 走，每个实例都会读载体前
  // 4 个元素，gl_InstanceIndex 恒为 0。
  //
  // 正确形态是按实例分组、用 firstVertex 定位到该实例的 4 个元素：
  //   vkCmdDraw(vertexCount=4, instanceCount=1, firstVertex=n*4, 0)
  // 代价是 N 次 draw；换来的是每个图元独立成条、语义正确。
  const std::uint32_t n_inst = instance_count();
  for (std::uint32_t n = 0; n < n_inst; ++n) {
    vkCmdDraw(cmd, kUiVertexCount, 1, n * kUiVertexCount, 0);
  }
  vkCmdEndRenderPass(cmd);
  vkEndCommandBuffer(cmd);
  draw_calls_ = n_inst;
  // 4) 提交(离屏路径;UI 层 Presenter 不再为它提交)
  //
  // 【2026-11-11】原来这里是 vkQueueSubmit(…, VK_NULL_HANDLE) + vkQueueWaitIdle ——
  // **渲染主路径上唯一真正每帧都会走到的 queue 级全停**。它把"本帧 UI 画完"的成本
  // 扩大成"整条队列上的一切都停",CPU 与 GPU 的重叠在这里被清零。
  //
  // 现在改为"提交并定向等待这一次提交"(submit_and_wait_directed):
  // 借用设备同步核心的槽位 fence(或没有核心时的临时 fence),只等这一批。
  // 为什么这里仍然需要等(而不是像上屏路径那样交给信号量):紧接着就要销毁
  // framebuffer / imageView,而且 render_to_memory() 返回后调用方会立即读回。
  // 不等就是 use-after-free + 读到未写完的像素。
  {
    const Status sub = submit_and_wait_directed(ctx_, cmd, 1'000'000'000ull);
    vkFreeCommandBuffers(ctx_.device, ctx_.cmd_pool, 1, &cmd);
    vkDestroyFramebuffer(ctx_.device, fb, nullptr);
    vkDestroyImageView(ctx_.device, view, nullptr);
    if (att_views[1] != VK_NULL_HANDLE) vkDestroyImageView(ctx_.device, att_views[1], nullptr);
    if (!sub.ok()) return Status::InitFailed("UI pass 绘制失败: " + sub.message);
    return Status::Ok_();
  }
}

Status UiOverlayPass::readback(std::uint8_t* out, std::size_t bytes) {
  if (!target_) return Status::Invalid("UiOverlayPass: target 为空");
  return target_->readback_rgba8(out, bytes);
}

void UiOverlayPass::destroy_pipeline() {
  if (pipeline_) vkDestroyPipeline(ctx_.device, pipeline_, nullptr);
  if (pipeline_layout_) vkDestroyPipelineLayout(ctx_.device, pipeline_layout_, nullptr);
  if (render_pass_) vkDestroyRenderPass(ctx_.device, render_pass_, nullptr);
  if (desc_pool_) vkDestroyDescriptorPool(ctx_.device, desc_pool_, nullptr);
  if (set_layout_) vkDestroyDescriptorSetLayout(ctx_.device, set_layout_, nullptr);
  pipeline_ = VK_NULL_HANDLE;
  pipeline_layout_ = VK_NULL_HANDLE;
  render_pass_ = VK_NULL_HANDLE;
  desc_pool_ = VK_NULL_HANDLE;
  set_layout_ = VK_NULL_HANDLE;
  desc_sets_.clear();
  desc_ring_slot_ = 0;
  desc_ring_written_ = false;
  ready_ = false;
}

// ---------------------------------------------------------------- VulkanFrameRenderer

VulkanFrameRenderer::VulkanFrameRenderer(const VulkanContext& ctx, OffscreenTarget* offscreen)
    : ctx_(ctx), offscreen_(offscreen) {
  if (!offscreen_) return;
  pass_ = std::make_unique<UiOverlayPass>(ctx_, offscreen_);
  // 必须在这里 init：
  //   1. 建立 render pass / pipeline / 描述符集；
  //   2. **建立实例容量**（set_capacity → capacity_）。
  // 此前 init() 从未被调用，capacity_ 恒为 0，于是每一帧 append_* 全部返回
  // Unsupported、图元被静默丢弃，离屏出图永远是全透明的空图。
  // 调用方（CLI / 测试）只负责 append，不负责初始化。
  Status s = pass_->init();
  if (!s.ok()) {
    std::fprintf(stderr, "[ui] UiOverlayPass::init 失败: %s\n", s.message.c_str());
    pass_.reset();
  }
}

VulkanFrameRenderer::~VulkanFrameRenderer() = default;

bool VulkanFrameRenderer::render_to_memory(ui::u32 width, ui::u32 height,
                                           std::uint8_t* out_rgba8, ui::u32 row_bytes) {
  if (!offscreen_ || !pass_ || !out_rgba8) return false;
  if (offscreen_->extent().width != width || offscreen_->extent().height != height) return false;
  Status s = pass_->render_offscreen();
  if (!s.ok()) {
    std::fprintf(stderr, "[ui] render_offscreen 失败: %s\n", s.message.c_str());
    return false;
  }
  // 读回(离屏路径才允许)。目标格式是 RGBA8,行序自左上,与契约一致。
  std::vector<std::uint8_t> tmp(static_cast<std::size_t>(width) * height * 4u);
  s = pass_->readback(tmp.data(), tmp.size());
  if (!s.ok()) {
    std::fprintf(stderr, "[ui] readback 失败: %s\n", s.message.c_str());
    return false;
  }
  if (row_bytes == width * 4u) {
    std::memcpy(out_rgba8, tmp.data(), tmp.size());
  } else {
    for (ui::u32 y = 0; y < height; ++y) {
      std::memcpy(out_rgba8 + static_cast<std::size_t>(y) * row_bytes,
                  tmp.data() + static_cast<std::size_t>(y) * width * 4u, width * 4u);
    }
  }
  return true;
}

}  // namespace magicblocks::backend
