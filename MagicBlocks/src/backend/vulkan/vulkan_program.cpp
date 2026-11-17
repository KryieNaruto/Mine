// MagicBlocks —— Vulkan 后端:L1 Shader 抽象的唯一 Vk* 落地处
//
// 本文件是 resources/shader_program.h 的后端实现。分层关系:
//
//   resources/shader_program.h        纯值描述 + 校验/计划(零 Vk*,G3 门控范围内)
//   src/backend/vulkan/vulkan_program.h/.cpp   ← 本文件:把描述翻译成
//                                             VkDescriptorSetLayout / VkPipelineLayout /
//                                             VkPipeline 三件套,并回填查询
//
// 为什么不复用现成的 VulkanPipeline:
//   1) VulkanPipeline::init() 会强制建一张**自带**的 VkRenderPass(create_render_pass),
//      而 t2 的契约是"管线由设备帧提交复用 pass"(R3:不带深度、samples 跟随真实生效
//      采样数)。两者混用会同时存在"管线自带 pass"和"提交期 create_pass"两条 pass 来源,
//      正是 VUID-vkCmdDraw-renderPass-02684 的温床。
//   2) VulkanPipeline 已经是既有实体渲染路径(l3_cli / fsk_cli / model_cli / ui_cli)
//      在用的类,不在本任务范围内改动它。
//   ⇒ 所以这里建一个**独立**的 IPipeline 实现,只实现 t2 需要的部分(无 pass、
//     有描述符集、有 push range),共用同一份 hash 纯函数(hash_pipeline_desc_with_shape),
//     于是"同 desc 同形状 → 同 key"在两种实现之间依然成立。
//
// 与三条规则的对应:
//   R1 同步:init() **不**调用任何 waitidle / 帧等待。管线创建与在飞的 N 帧并行是
//            安全的 —— 新管线最早在第 N+1 帧被用上,而那时前 N 帧已经提交完毕。
//            销毁在析构里等 wait_device_frames_idle(排空本设备登记过的提交),
//            与既有 VulkanPipeline::~VulkanPipeline 同一条路径、同一个理由。
//   R2 in-flight:描述符池/描述符集**按 in-flight 槽位建**(ring_slots 份,默认 3),
//            不是 1 份复用。查询里 ring_slots 如实报告。
//   R3 无深度:shape.has_depth 恒为 false(validate 已拒绝 true);
//            管线不建自带 pass,采样数逐项等于 shape.samples。
#include "backend/vulkan/vulkan_program.h"

#include <algorithm>
#include <cstring>
#include <map>
#include <string>
#include <vector>

#include "backend/vulkan/vulkan_render_device.h"
#include "backend/vulkan/vulkan_pass.h"
#include "backend/vulkan/vulkan_resource_common.h"
#include "backend/vulkan/vulkan_sync_core.h"
#include "magicblocks/resources/shader_reflection.h"
#include "magicblocks_shaders.h"

namespace magicblocks::backend {

namespace {

using resources::BlendFactor;
using resources::BlendOp;
using resources::CullMode;
using resources::DescriptorKind;
using resources::DescriptorSlot;
using resources::FrontFace;
using resources::PrimitiveType;
using resources::ShaderEntry;
using resources::ShaderProgramDesc;
using resources::ShaderStage;

// ---------------------------------------------------------------- 枚举映射
// 取值必须与 VulkanPipeline(既有路径)里的同名映射**逐项一致**,否则同一条 desc
// 经两条入口建出来的管线在驱动侧不是同一个对象。

VkCullModeFlags to_vk_cull(CullMode m) {
  switch (m) {
    case CullMode::None:
      return VK_CULL_MODE_NONE;
    case CullMode::Front:
      return VK_CULL_MODE_FRONT_BIT;
    case CullMode::Back:
      return VK_CULL_MODE_BACK_BIT;
  }
  return VK_CULL_MODE_BACK_BIT;
}

VkFrontFace to_vk_front_face(FrontFace f) {
  return f == FrontFace::Clockwise ? VK_FRONT_FACE_CLOCKWISE : VK_FRONT_FACE_COUNTER_CLOCKWISE;
}

VkBlendFactor to_vk_blend_factor(BlendFactor f) {
  switch (f) {
    case BlendFactor::Zero:
      return VK_BLEND_FACTOR_ZERO;
    case BlendFactor::One:
      return VK_BLEND_FACTOR_ONE;
    case BlendFactor::SrcAlpha:
      return VK_BLEND_FACTOR_SRC_ALPHA;
    case BlendFactor::OneMinusSrcAlpha:
      return VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    case BlendFactor::DstAlpha:
      return VK_BLEND_FACTOR_DST_ALPHA;
    case BlendFactor::OneMinusDstAlpha:
      return VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA;
    case BlendFactor::SrcColor:
      return VK_BLEND_FACTOR_SRC_COLOR;
    case BlendFactor::OneMinusSrcColor:
      return VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR;
  }
  return VK_BLEND_FACTOR_ONE;
}

VkBlendOp to_vk_blend_op(BlendOp op) {
  switch (op) {
    case BlendOp::Add:
      return VK_BLEND_OP_ADD;
    case BlendOp::Subtract:
      return VK_BLEND_OP_SUBTRACT;
    case BlendOp::ReverseSubtract:
      return VK_BLEND_OP_REVERSE_SUBTRACT;
    case BlendOp::Min:
      return VK_BLEND_OP_MIN;
    case BlendOp::Max:
      return VK_BLEND_OP_MAX;
  }
  return VK_BLEND_OP_ADD;
}

VkCompareOp to_vk_compare(resources::CompareOp op) {
  switch (op) {
    case resources::CompareOp::Never:
      return VK_COMPARE_OP_NEVER;
    case resources::CompareOp::Less:
      return VK_COMPARE_OP_LESS;
    case resources::CompareOp::Equal:
      return VK_COMPARE_OP_EQUAL;
    case resources::CompareOp::LessOrEqual:
      return VK_COMPARE_OP_LESS_OR_EQUAL;
    case resources::CompareOp::Greater:
      return VK_COMPARE_OP_GREATER;
    case resources::CompareOp::NotEqual:
      return VK_COMPARE_OP_NOT_EQUAL;
    case resources::CompareOp::GreaterOrEqual:
      return VK_COMPARE_OP_GREATER_OR_EQUAL;
    case resources::CompareOp::Always:
      return VK_COMPARE_OP_ALWAYS;
    case resources::CompareOp::Disabled:
      break;
  }
  return VK_COMPARE_OP_LESS;
}

VkPrimitiveTopology to_vk_topology(PrimitiveType p) {
  return p == PrimitiveType::LineList ? VK_PRIMITIVE_TOPOLOGY_LINE_LIST
                                      : VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
}

VkShaderStageFlagBits to_vk_stage(ShaderStage s) {
  switch (s) {
    case ShaderStage::Vertex:
      return VK_SHADER_STAGE_VERTEX_BIT;
    case ShaderStage::Fragment:
      return VK_SHADER_STAGE_FRAGMENT_BIT;
    case ShaderStage::Compute:
      return VK_SHADER_STAGE_COMPUTE_BIT;
  }
  return VK_SHADER_STAGE_VERTEX_BIT;
}

const char* stage_name(ShaderStage s) {
  switch (s) {
    case ShaderStage::Vertex:
      return "vertex";
    case ShaderStage::Fragment:
      return "fragment";
    case ShaderStage::Compute:
      return "compute";
  }
  return "?";
}

// 把 AttachmentShape(公共值类型)翻成提交期用的 PassShape。
//
// 只有一处不显然:from_swapchain。管线创建时并不知道自己将来会画到交换链还是离屏目标,
// 而 PassShape::from_swapchain 会改变颜色附件的 initialLayout/finalLayout,
// 进而让两张 pass **不兼容**。所以这里按描述原样转发 —— 调用方在
// ShaderProgramDesc::attachments 里写清楚它的目标是什么。
PassShape render_pass_shape(const resources::AttachmentShape& s) {
  PassShape p{};
  p.color_format = vk_format_of(s.color_format);
  p.has_depth = s.has_depth;  // validate 已保证 false(R3)
  p.depth_format = vk_format_of(s.depth_format);
  p.samples = s.samples == 0 ? 1u : s.samples;
  p.from_swapchain = s.from_swapchain;
  p.clear_color = s.clear_color;
  p.clear_depth = s.clear_depth;
  return p;
}

// 入口名 → 反射条目。Desc 只带名字,这里按名字取回符号,再由
// resources::make_shader_module_for_entry() 变成 (SPIR-V, 入口名) 同源的一份模块。
bool find_symbol_for_entry(const char* entry_name, ShaderStage& stage_out, std::string& symbol_out) {
  if (entry_name == nullptr || entry_name[0] == '\0') return false;
  for (u32 i = 0; i < resources::reflect::entry_count(); ++i) {
    auto e = resources::reflect::entry_at(i);
    if (!e.ok()) return false;
    const resources::reflect::ShaderEntrySpec* spec = e.value();
    if (spec->key.entry == nullptr || std::strcmp(spec->key.entry, entry_name) != 0) continue;
    const std::string st = spec->key.stage == nullptr ? "" : spec->key.stage;
    if (st == "vertex") {
      stage_out = ShaderStage::Vertex;
    } else if (st == "fragment") {
      stage_out = ShaderStage::Fragment;
    } else if (st == "compute") {
      stage_out = ShaderStage::Compute;
    } else {
      return false;
    }
    symbol_out = spec->symbol == nullptr ? "" : spec->symbol;
    return !symbol_out.empty();
  }
  return false;
}

// ---------------------------------------------------------------- mutable binding
// 槽位表 → 描述符类型。映射必须与 create_descriptor_objects 里的 switch 逐项一致。
bool descriptor_type_of(DescriptorKind kind, VkDescriptorType& out) {
  switch (kind) {
    case DescriptorKind::Texture2D:
    case DescriptorKind::Cube:
      out = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
      return true;
    case DescriptorKind::StorageBuffer:
      out = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
      return true;
    case DescriptorKind::UniformBuffer:
      out = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
      return true;
  }
  return false;
}

// 逐阶段问一次反射，找出**同一个 (set,binding) 上被不同阶段用不同类型声明**的那几条。
//
// 为什么不能从 descriptor_slots_ 反推：那张表按"一种 kind 一条"合并过，同号的
// 第二种类型已经被丢掉了（见 reflect_declared_pipeline_slots 的注释）。pbr 的
// binding 0 在表里只剩 UniformBuffer，而 FS 的 pbrSceneFSuIrradiance 是
// COMBINED_IMAGE_SAMPLER —— 这个事实只能从各阶段的反射里读回来。
//
// 候选类型**必须来自反射**，不能在这里按 binding 号写死：Material 参数由 Slang
// 反射 + CPU 侧手动绑定提供（用户裁定），binding 号与类型的对应关系是资源侧的事实。
//
// 返回的 map 只包含**真的有 ≥2 种类型**的 binding；顺序固定成
// UBO / SSBO / 采样器（按首次出现的顺序累积后排序），保证同一份形态在任意机器上
// 建出同一份 layout —— 顺序不稳会让 vkCreateDescriptorSetLayout 的参数不可复现。
device::Result<std::map<u32, std::vector<VkDescriptorType>>> collect_mutable_binding_types(
    const resources::PipelineDesc& desc, const std::string& module_name) {
  std::map<u32, std::vector<VkDescriptorType>> by_binding;
  const char* mod = module_name.c_str();
  for (const resources::ShaderModule& e : desc.stages) {
    // ShaderModule.entry_point -> 反射的 (module, entry, stage) 三元组。
    if (e.entry_point == nullptr || e.entry_point[0] == '\0') continue;
    const char* stage = nullptr;
    switch (e.stage) {
      case ShaderStage::Vertex:
        stage = "vertex";
        break;
      case ShaderStage::Fragment:
        stage = "fragment";
        break;
      case ShaderStage::Compute:
        stage = "compute";
        break;
    }
    if (stage == nullptr) continue;
    auto slots = resources::reflect::make_descriptor_slots(
        resources::reflect::EntryKey{mod, e.entry_point, stage});
    if (!slots.ok()) {
      // 反射查不到这个入口是**上游**的问题（validate 已保证入口来自反射表），
      // 但这里不能静默当成"没有 mutable"—— 那正好会退回 07990。
      return device::Status(slots.status().code,
                            std::string("VulkanShaderPipeline: 反射 ") + mod + "/" +
                                e.entry_point + "/" + stage + " 失败: " +
                                slots.status().message);
    }
    for (const DescriptorSlot& s : slots.value()) {
      if (s.set != 0) continue;  // 只建 set=0，其它 set 由上面的检查拒绝
      VkDescriptorType dt = VK_DESCRIPTOR_TYPE_MAX_ENUM;
      if (!descriptor_type_of(s.kind, dt)) continue;
      std::vector<VkDescriptorType>& v = by_binding[s.binding];
      if (std::find(v.begin(), v.end(), dt) == v.end()) v.push_back(dt);
    }
  }
  // 只剩一种类型的 binding 不是 mutable，去掉（避免挂空的 mutable 列表）。
  for (auto it = by_binding.begin(); it != by_binding.end();) {
    if (it->second.size() < 2) {
      it = by_binding.erase(it);
    } else {
      std::sort(it->second.begin(), it->second.end());
      ++it;
    }
  }
  return by_binding;
}

}  // namespace

// ============================================================================
// VulkanShaderPipeline —— 只实现 t2 需要的 IPipeline 面
// ============================================================================
class VulkanShaderPipeline final : public resources::IPipeline {
 public:
  VulkanShaderPipeline(const VulkanContext& ctx, const resources::PipelineDesc& desc,
                       const resources::AttachmentShape& shape, u32 ring_slots,
                       std::string module_name)
      : ctx_(ctx),
        desc_(desc),
        shape_(shape),
        ring_slots_(ring_slots),
        module_name_(std::move(module_name)) {}

  ~VulkanShaderPipeline() override {
    // ---- 销毁路径(R1 的唯一豁免) ----
    //
    // 管线可能在**异步提交**里还在被 GPU 引用(命令缓冲的 vkCmdBindPipeline)。
    // 直接 vkDestroyPipeline 会让校验层报 VUID-vkDestroyPipeline-pipeline-00765,
    // 驱动侧则踩到已释放对象(实测 SEH 0xC0000005)。
    //
    // 用 wait_device_frames_idle(排空**本设备登记过的**那些提交)而不是
    // vkDeviceWaitIdle —— 前者只等我们自己的 N 个槽,后者会把队列上一切外来工作停住。
    // 这与既有 VulkanPipeline 的析构是同一条路径、同一个理由。
    if (ctx_.device != VK_NULL_HANDLE) (void)wait_device_frames_idle(ctx_);
    if (ctx_.device != VK_NULL_HANDLE) {
      if (vk_pipeline_ != VK_NULL_HANDLE) vkDestroyPipeline(ctx_.device, vk_pipeline_, nullptr);
      if (vk_layout_ != VK_NULL_HANDLE) vkDestroyPipelineLayout(ctx_.device, vk_layout_, nullptr);
      // 描述符池先于 set layout 销毁(与创建顺序相反)。
      if (descriptor_pool_ != VK_NULL_HANDLE) {
        vkDestroyDescriptorPool(ctx_.device, descriptor_pool_, nullptr);
      }
      if (set_layout_ != VK_NULL_HANDLE) {
        vkDestroyDescriptorSetLayout(ctx_.device, set_layout_, nullptr);
      }
      for (VkShaderModule m : vk_modules_) vkDestroyShaderModule(ctx_.device, m, nullptr);
    }
    vk_pipeline_ = VK_NULL_HANDLE;
    vk_layout_ = VK_NULL_HANDLE;
    set_layout_ = VK_NULL_HANDLE;
    descriptor_pool_ = VK_NULL_HANDLE;
    descriptor_sets_.clear();
    vk_modules_.clear();
  }

  // -------------------------------------------------------------- IPipeline
  const resources::PipelineDesc& desc() const override { return desc_; }
  bool is_compute() const override { return desc_.compute; }
  u32 descriptor_set_count() const override { return set_layout_ == VK_NULL_HANDLE ? 0u : 1u; }
  u32 sampled_texture_slots() const override { return desc_.sampled_texture_slots; }
  u32 push_constant_bytes() const override { return push_declared_bytes_; }
  u32 push_constant_stage_mask() const override { return push_stage_mask_; }
  u64 hash() const override { return hash_; }

  const resources::AttachmentShape& shape() const { return shape_; }
  u32 ring_slots() const { return ring_slots_; }
  u32 descriptor_slot_count() const { return static_cast<u32>(descriptor_slots_.size()); }
  u32 descriptor_set_allocated() const { return static_cast<u32>(descriptor_sets_.size()); }
  VkPipelineLayout vk_pipeline_layout() const { return vk_layout_; }
  VkDescriptorSetLayout vk_set_layout() const { return set_layout_; }

  // -------------------------------------------------------------- 创建
  Status init(const resources::ProgramPlan& plan) {
    if (desc_.samples == 0) desc_.samples = 1;
    hash_ = hash_pipeline_desc_with_shape(desc_, shape_);
    ring_slots_ = plan.ring_slots;
    push_declared_bytes_ = plan.push_declared_bytes;
    push_stage_mask_ = plan.push_stage_mask;
    descriptor_slots_ = desc_.descriptorSlots;
    if (ctx_.device == VK_NULL_HANDLE) {
      return Status::InitFailed("VulkanShaderPipeline: 需要真实设备(纯软件态不走本实现)");
    }
    if (desc_.compute) return build_compute();
    return build_graphics();
  }

 private:
  // ------------------------------------------------------------ 描述符集(R2)
  Status create_descriptor_objects() {
    if (descriptor_slots_.empty()) return Status::Ok_();  // 不声明 → 不建(既有行为)
    //
    //    槽位表是**一种 kind 一条**:(set, binding) 在表里唯一,数组长度记在
    //    DescriptorSlot::count 里。所以这里**直接**把 count 抄进 descriptorCount,
    //    不做"按 binding 合并出现次数"那一套 —— 那套的前提是表被展开过,而展开
    //    恰恰是错的(见 resources/descriptor.h 里 count 字段的说明)。
    //
    //    两代错误的记录,免得再退回其中任何一个:
    //      1) 每个槽都写 descriptorCount = 1:shader 里 `uPrefiltered[5]` 要求
    //         binding=1 的 count >= 5,校验层报
    //           VUID-VkGraphicsPipelineCreateInfo-layout-07991
    //         "binding 1 ... array size of 5 in the SPIR-V but descriptorCount of 1",
    //         而 vkCreateGraphicsPipelines 照样返回成功。
    //      2) 把数组展开成 binding 1..5 再按 binding 计次:每条 count 仍是 1,
    //         **报的还是 07991** —— 只是把错误从"没展开"搬到了"展开得不对"。
    //    两次的症状完全一样:采样 uPrefiltered[1..4] 得到垃圾值,画面只是暗了一点。
    //
    //    同一 binding 上出现多条槽位(种类/阶段不一致)同样明确报错,而不是
    //    "合并"成一条 —— 那是两份互相矛盾的声明。
    //
    //    描述符类型也必须跟着种类走:采样器与 SSBO 的 descriptorType 不同。
    //    曾经这里一律写 COMBINED_IMAGE_SAMPLER,于是 uiOverlayVS 的
    //    StructuredBuffer 在 layout 里根本不存在,校验层报:
    //      VUID-VkGraphicsPipelineCreateInfo-layout-07988
    //      "uses descriptor [Set 0, Binding 0, variable uiOverlayVSkInstances]
    //       but the binding was not declared ... Possible VkDescriptorType ...
    //       STORAGE_BUFFER"
    //    而 vkCreateGraphicsPipelines 依然返回成功 —— UI 覆盖层画出来是空的。
    struct Group {
      u32 binding;
      u32 kind;
      u32 stage_mask;
      u32 count;
      VkDescriptorType type;
    };
    std::vector<Group> groups;
    groups.reserve(descriptor_slots_.size());
    for (const DescriptorSlot& s : descriptor_slots_) {
      if (s.set != 0) {
        return Status::Unsupported("VulkanShaderPipeline: 描述符 set=" + std::to_string(s.set) +
                                   " 不支持(t2 只建 set=0 一个描述符集)");
      }
      VkDescriptorType type = VK_DESCRIPTOR_TYPE_MAX_ENUM;
      switch (s.kind) {
        case DescriptorKind::Texture2D:
        case DescriptorKind::Cube:
          type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
          break;
        case DescriptorKind::StorageBuffer:
          type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
          break;
        case DescriptorKind::UniformBuffer:
          // t26: 参数类 ConstantBuffer<T> —— 用户裁定 #3 要求参数禁止走 push constant。
          type = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
          break;
      }
      if (type == VK_DESCRIPTOR_TYPE_MAX_ENUM) {
        return Status::Invalid("VulkanShaderPipeline: 槽位种类 " +
                               std::to_string(static_cast<int>(s.kind)) +
                               " 没有对应的描述符类型");
      }
      auto it = std::find_if(groups.begin(), groups.end(),
                            [&s](const Group& g) { return g.binding == s.binding; });
      if (it != groups.end()) {
        return Status::Invalid(
            "VulkanShaderPipeline: binding=" + std::to_string(s.binding) +
            " 被声明了两次 —— 一种 kind 只能占一个 binding 号,数组长度用 count 表达");
      }
      groups.push_back(Group{s.binding, static_cast<u32>(s.kind), s.stage_mask, s.count, type});
    }
    // ---- 同号 binding 上的"不同类型"要登记成 mutable ----
    //
    // 槽位表本身**表达不了**这个事实：reflect_declared_pipeline_slots 把
    // (set,binding) 合成**一条**，kind 取 UniformBuffer（常量块是 range 下限校验
    // 的对象）。于是 pbr 的 binding 0 在表里只有 UNIFORM_BUFFER 一种类型 ——
    // 而着色器里还住着 FS 的 Cube 采样器 pbrSceneFSuIrradiance。
    //
    // 直接按表建 layout 的后果（实测 2026-11-14，11 条 vk-ERROR）：
    //   VUID-VkGraphicsPipelineCreateInfo-layout-07990
    //   "pStages[1] shader [VK_SHADER_STAGE_FRAGMENT_BIT] uses descriptor
    //    [Set 0, Binding 0, variable "pbrSceneFSuIrradiance"] which has a
    //    VkDescriptorType mismatch."
    // 而 vkCreateGraphicsPipelines **照样返回成功** —— 运行时那块 cube 采样读到
    // 未定义值，IBL 只是黑了一点，没有别的症状。
    //
    // 正解只有一个：把那条 binding 声明成 VK_DESCRIPTOR_TYPE_MUTABLE_EXT 并列出
    // 候选类型。候选类型**必须来自反射**（用户裁定：Material 参数由 Slang 反射 +
    // CPU 侧手动绑定提供），不能在这里写死"binding 0 一定是 UBO+Cube"。
    //
    // 这一步要重新问反射：槽位表为了"一种 kind 一条"已经把同号的第二种类型丢掉了，
    // 从它身上问不出"这条 binding 上还有别的类型吗"。
    std::map<u32, std::vector<VkDescriptorType>> mutable_types;
    {
      auto per_entry = collect_mutable_binding_types(desc_, module_name_);
      if (!per_entry.ok()) return per_entry.status();
      mutable_types = per_entry.take();
      for (const auto& kv : mutable_types) {
        if (ctx_.mutable_descriptor_type) continue;
        // 设备没启用 VK_EXT_mutable_descriptor_type 时**不静默降级**：那种情况下
        // 无论挑哪种类型都是错的，只能硬失败并把两边的类型都说出来。
        // 与 VulkanPipeline 里的同一判断保持同一条口径（见 vulkan_pipeline.cpp）。
        std::string types;
        for (VkDescriptorType t : kv.second) {
          types += (types.empty() ? "" : " / ") + std::to_string(static_cast<int>(t));
        }
        return Status::InitFailed(
            "VulkanShaderPipeline: set=0 binding=" + std::to_string(kv.first) +
            " 被不同阶段用不同描述符类型声明（" + types +
            "），只能声明成 VK_DESCRIPTOR_TYPE_MUTABLE_EXT，但本设备没有启用 "
            "VK_EXT_mutable_descriptor_type。普通类型必报 07990 且建管线仍返回成功 —— "
            "拒绝以「管线建成了但那个描述符类型不对」的状态继续");
      }
    }

    std::vector<VkDescriptorSetLayoutBinding> bindings;
    bindings.reserve(groups.size());
    // mutable 列表按 binding 顺序排好，供 pMutableDescriptorTypeLists 一一对应。
    std::vector<std::vector<VkDescriptorType>> mutable_lists;
    std::vector<bool> binding_is_mutable;
    mutable_lists.reserve(groups.size());
    binding_is_mutable.reserve(groups.size());
    for (const Group& g : groups) {
      VkDescriptorSetLayoutBinding b{};
      b.binding = g.binding;
      b.descriptorType = g.type;
      b.descriptorCount = g.count;  // ★ 数组长度,不是 1
      b.stageFlags = g.stage_mask;
      b.pImmutableSamplers = nullptr;
      std::vector<VkDescriptorType> types;
      auto mi = mutable_types.find(g.binding);
      if (mi != mutable_types.end() && mi->second.size() >= 2) {
        b.descriptorType = VK_DESCRIPTOR_TYPE_MUTABLE_EXT;
        types = mi->second;
      }
      bindings.push_back(b);
      mutable_lists.push_back(std::move(types));
      binding_is_mutable.push_back(!mutable_lists.back().empty());
    }

    // pMutableDescriptorTypeLists[i] 与 bindings[i] 一一对应，非 mutable 的行给
    // {0, nullptr}（VUID-VkMutableDescriptorTypeCreateInfoEXT 要求逐条对应）。
    std::vector<VkMutableDescriptorTypeListEXT> mut_ci_lists(bindings.size());
    bool has_mutable_binding = false;
    for (std::size_t i = 0; i < bindings.size(); ++i) {
      mut_ci_lists[i].descriptorTypeCount = 0;
      mut_ci_lists[i].pDescriptorTypes = nullptr;
      if (!binding_is_mutable[i]) continue;
      has_mutable_binding = true;
      mut_ci_lists[i].descriptorTypeCount = static_cast<u32>(mutable_lists[i].size());
      mut_ci_lists[i].pDescriptorTypes = mutable_lists[i].data();
    }
    VkMutableDescriptorTypeCreateInfoEXT mut_ci{};
    mut_ci.sType = VK_STRUCTURE_TYPE_MUTABLE_DESCRIPTOR_TYPE_CREATE_INFO_EXT;
    mut_ci.mutableDescriptorTypeListCount = static_cast<u32>(mut_ci_lists.size());
    mut_ci.pMutableDescriptorTypeLists = mut_ci_lists.empty() ? nullptr : mut_ci_lists.data();

    VkDescriptorSetLayoutCreateInfo slci{};
    slci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
    // ★ 只在**真的有** MUTABLE binding 时挂 pNext：挂着它却没有 MUTABLE binding
    //   本身就是一条 vk-ERROR（"mutableDescriptorTypeListCount is not equal to the
    //   number of bindings with VK_DESCRIPTOR_TYPE_MUTABLE_EXT"）。
    slci.pNext = has_mutable_binding ? &mut_ci : nullptr;
    slci.bindingCount = static_cast<u32>(bindings.size());
    slci.pBindings = bindings.data();
    VkResult r = vkCreateDescriptorSetLayout(ctx_.device, &slci, nullptr, &set_layout_);
    if (r != VK_SUCCESS) {
      set_layout_ = VK_NULL_HANDLE;
      return Status::InitFailed(fmt_err("vkCreateDescriptorSetLayout(shader program)", r));
    }

    // ★ 描述符池按 in-flight 槽位建 **ring_slots** 份,不是 1 份(见 R2)。
    //   一份复用的症状:GPU 还在读第 f 帧的 set 时,第 f+1 帧 CPU 已经把它改写 ——
    //   "偶发一帧串色",不报错、不可复现、只在多帧并行时出现。
    const u32 count = ring_slots_ == 0 ? 1u : ring_slots_;
    // 池按**每种描述符类型**各报一行,数量 = 该类型在 layout 里的总元素数 × 槽位数。
    // 只报采样器那一行的话,SSBO 无从分配 —— vkAllocateDescriptorSets 直接
    // VK_ERROR_OUT_OF_POOL_MEMORY,而错误信息看起来像是"池太小"。
    u32 sampler_elements = 0;
    u32 storage_elements = 0;
    u32 uniform_elements = 0;
    for (const Group& g : groups) {
      // MUTABLE binding 的池子按**每种候选类型各留一份**(见下面的 mutable 分支),
      // 不能计入下面这三类 —— 一枚 MUTABLE 元素在池里要能装成任意一种候选类型。
      auto mi = mutable_types.find(g.binding);
      if (mi != mutable_types.end() && mi->second.size() >= 2) continue;
      if (g.type == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER) {
        storage_elements += g.count;
      } else if (g.type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER) {
        uniform_elements += g.count;
      } else {
        sampler_elements += g.count;
      }
    }
    // 三条普通行 + MUTABLE 的候选类型行(最多 3 种 × 每条 binding 一行,按需扩容)。
    std::vector<VkDescriptorPoolSize> pss;
    pss.reserve(8);
    u32 ps_count = 0;
    if (sampler_elements != 0) {
      VkDescriptorPoolSize ps{};
      ps.type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
      ps.descriptorCount = sampler_elements * count;
      pss.push_back(ps);
    }
    if (storage_elements != 0) {
      VkDescriptorPoolSize ps{};
      ps.type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
      ps.descriptorCount = storage_elements * count;
      pss.push_back(ps);
    }
    if (uniform_elements != 0) {
      VkDescriptorPoolSize ps{};
      ps.type = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
      ps.descriptorCount = uniform_elements * count;
      pss.push_back(ps);
    }
    // MUTABLE binding：池里必须有一行 **VK_DESCRIPTOR_TYPE_MUTABLE_EXT**。
    //
    // 这一行是硬要求，不是可选优化：VkDescriptorSetLayout 里那条 binding 的类型
    // 就是 MUTABLE_EXT，vkAllocateDescriptorSets 按 layout 的类型去池里要 ——
    // 池里只有 UBO / SAMPLER 而没有 MUTABLE_EXT 这一行时，校验层报
    //   "pSetLayouts[0] binding 0 was created with VK_DESCRIPTOR_TYPE_MUTABLE_EXT
    //    but VkDescriptorPool ... was not created with any VkDescriptorPoolSize::type
    //    with VK_DESCRIPTOR_TYPE_MUTABLE_EXT"
    // 并**分配失败**（主维护 1 下驱动会返回 OUT_OF_POOL_MEMORY，但"某些实现不会"）。
    // 只加各候选类型那几行是不够的 —— 那几行描述的是"这一枚 MUTABLE 元素可以装成
    // 哪些类型"，而不是"池里有多少枚 MUTABLE 元素"。
    for (const Group& g : groups) {
      auto mi = mutable_types.find(g.binding);
      if (mi == mutable_types.end() || mi->second.size() < 2) continue;
      VkDescriptorPoolSize ps{};
      ps.type = VK_DESCRIPTOR_TYPE_MUTABLE_EXT;
      ps.descriptorCount = g.count * count;
      pss.push_back(ps);
      // 候选类型行同样要留：写入侧按实际类型（UBO / 采样器）核账，
      // 少了哪一行，那次 vkUpdateDescriptorSets 就会 OUT_OF_POOL_MEMORY。
      for (VkDescriptorType t : mi->second) {
        VkDescriptorPoolSize one{};
        one.type = t;
        one.descriptorCount = g.count * count;
        pss.push_back(one);
      }
    }
    ps_count = static_cast<u32>(pss.size());
    VkDescriptorPoolCreateInfo dpci{};
    dpci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
    dpci.maxSets = count;
    dpci.poolSizeCount = ps_count;
    dpci.pPoolSizes = pss.empty() ? nullptr : pss.data();
    r = vkCreateDescriptorPool(ctx_.device, &dpci, nullptr, &descriptor_pool_);
    if (r != VK_SUCCESS) {
      descriptor_pool_ = VK_NULL_HANDLE;
      return Status::InitFailed(fmt_err("vkCreateDescriptorPool(shader program)", r));
    }
    std::vector<VkDescriptorSetLayout> layouts(count, set_layout_);
    descriptor_sets_.assign(count, VK_NULL_HANDLE);
    VkDescriptorSetAllocateInfo dsai{};
    dsai.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
    dsai.descriptorPool = descriptor_pool_;
    dsai.descriptorSetCount = count;
    dsai.pSetLayouts = layouts.data();
    r = vkAllocateDescriptorSets(ctx_.device, &dsai, descriptor_sets_.data());
    if (r != VK_SUCCESS) {
      descriptor_sets_.clear();
      return Status::InitFailed(fmt_err("vkAllocateDescriptorSets(shader program)", r));
    }
    return Status::Ok_();
  }

  // ------------------------------------------------------------ 管线布局
  Status create_pipeline_layout() {
    VkPushConstantRange pcr{};
    pcr.stageFlags = static_cast<VkShaderStageFlags>(push_stage_mask_);
    pcr.offset = 0;
    pcr.size = push_declared_bytes_;
    // range 只在"有主且非空"时建:mask 为 0 时建出来会被校验层判
    // VUID-VkPushConstantRange-stageFlags-requiredbitmask。
    const bool has_push = push_stage_mask_ != 0 && push_declared_bytes_ != 0;
    VkPipelineLayoutCreateInfo plci{};
    plci.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    plci.setLayoutCount = set_layout_ != VK_NULL_HANDLE ? 1u : 0u;
    plci.pSetLayouts = set_layout_ != VK_NULL_HANDLE ? &set_layout_ : nullptr;
    plci.pushConstantRangeCount = has_push ? 1u : 0u;
    plci.pPushConstantRanges = has_push ? &pcr : nullptr;
    const VkResult r = vkCreatePipelineLayout(ctx_.device, &plci, nullptr, &vk_layout_);
    if (r != VK_SUCCESS) {
      return Status::InitFailed(fmt_err("vkCreatePipelineLayout(shader program)", r));
    }
    return Status::Ok_();
  }

  // ------------------------------------------------------------ 着色器模块
  Status create_shader_modules(std::vector<VkPipelineShaderStageCreateInfo>& stages) {
    stages.clear();
    stages.reserve(desc_.stages.size());
    for (const resources::ShaderModule& m : desc_.stages) {
      if (m.entry_point == nullptr || m.entry_point[0] == '\0') {
        return Status::Invalid(
            "VulkanShaderPipeline: 有阶段缺少 entry_point —— 必须来自反射表(pName-00707 的成因)");
      }
      VkShaderModuleCreateInfo smci{};
      smci.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
      smci.codeSize = m.size_bytes;
      smci.pCode = reinterpret_cast<const std::uint32_t*>(m.spirv);
      VkShaderModule mod = VK_NULL_HANDLE;
      const VkResult r = vkCreateShaderModule(ctx_.device, &smci, nullptr, &mod);
      if (r != VK_SUCCESS) {
        return Status::InitFailed(fmt_err("vkCreateShaderModule(shader program)", r));
      }
      vk_modules_.push_back(mod);
      VkPipelineShaderStageCreateInfo si{};
      si.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
      si.stage = to_vk_stage(m.stage);
      si.module = mod;
      si.pName = m.entry_point;
      stages.push_back(si);
    }
    return Status::Ok_();
  }

  // ------------------------------------------------------------ 图形管线
  Status build_graphics() {
    Status s = create_descriptor_objects();
    if (!s.ok()) return s;
    s = create_pipeline_layout();
    if (!s.ok()) return s;

    std::vector<VkPipelineShaderStageCreateInfo> stages;
    s = create_shader_modules(stages);
    if (!s.ok()) return s;

    // 顶点输入(形状来自反射;见 resources/shader_program.h 的 make_declared_vertex_streams)
    std::vector<VkVertexInputBindingDescription> vk_bindings;
    vk_bindings.reserve(desc_.vertexLayout.bindings.size());
    for (const resources::VertexInputBinding& b : desc_.vertexLayout.bindings) {
      VkVertexInputBindingDescription d{};
      d.binding = b.binding;
      d.stride = b.stride;
      d.inputRate = b.instanced ? VK_VERTEX_INPUT_RATE_INSTANCE : VK_VERTEX_INPUT_RATE_VERTEX;
      vk_bindings.push_back(d);
    }
    std::vector<VkVertexInputAttributeDescription> vk_attrs;
    vk_attrs.reserve(desc_.vertexLayout.attributes.size());
    for (const resources::VertexAttribute& a : desc_.vertexLayout.attributes) {
      VkVertexInputAttributeDescription d{};
      d.location = a.location;
      d.binding = a.binding;
      d.format = to_vk_vertex_format(a.format);
      d.offset = a.offset;
      vk_attrs.push_back(d);
    }
    VkPipelineVertexInputStateCreateInfo vi{};
    vi.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
    vi.vertexBindingDescriptionCount = static_cast<u32>(vk_bindings.size());
    vi.pVertexBindingDescriptions = vk_bindings.empty() ? nullptr : vk_bindings.data();
    vi.vertexAttributeDescriptionCount = static_cast<u32>(vk_attrs.size());
    vi.pVertexAttributeDescriptions = vk_attrs.empty() ? nullptr : vk_attrs.data();

    VkPipelineInputAssemblyStateCreateInfo ia{};
    ia.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
    ia.topology = to_vk_topology(desc_.primitive);
    ia.primitiveRestartEnable = VK_FALSE;

    // 视口/裁剪是动态状态 —— 命令面只有 set_viewport / set_scissor(见 command.h),
    // 所以这里必须是动态,创建时给的 0 尺寸值不会被使用。
    const VkDynamicState dyn_states[2] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo dyn{};
    dyn.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
    dyn.dynamicStateCount = 2;
    dyn.pDynamicStates = dyn_states;
    VkViewport vp{0.f, 0.f, 0.f, 0.f, 0.f, 1.f};
    VkRect2D sc{{0, 0}, {0, 0}};
    VkPipelineViewportStateCreateInfo vps{};
    vps.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
    vps.viewportCount = 1;
    vps.pViewports = &vp;
    vps.scissorCount = 1;
    vps.pScissors = &sc;

    VkPipelineRasterizationStateCreateInfo rs{};
    rs.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
    rs.depthClampEnable = VK_FALSE;
    rs.rasterizerDiscardEnable = VK_FALSE;
    rs.polygonMode = VK_POLYGON_MODE_FILL;  // 不支持线框
    rs.cullMode = to_vk_cull(desc_.raster.cull);
    rs.frontFace = to_vk_front_face(desc_.raster.front_face);
    rs.depthBiasEnable = desc_.raster.depth_bias_enabled ? VK_TRUE : VK_FALSE;
    rs.depthBiasConstantFactor = desc_.raster.depth_bias_constant;
    rs.depthBiasSlopeFactor = desc_.raster.depth_bias_slope;
    rs.depthBiasClamp = desc_.raster.depth_bias_clamp;
    rs.lineWidth = 1.0f;

    // 采样数 = **真实生效**的采样数(R3)。shape.samples 由调用方按目标填,
    // validate/plan 已确认它在设备支持列表里。
    VkPipelineMultisampleStateCreateInfo ms{};
    ms.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
    ms.rasterizationSamples = to_vk_samples(shape_.samples == 0 ? 1u : shape_.samples);
    ms.sampleShadingEnable = VK_FALSE;

    // 深度状态:t2 的管线**不带深度附件**,但深度状态本身仍按 desc 原样交给驱动。
    //   * 目标/管线两侧都没有深度附件 ⇒ 深度测试状态对结果无影响(规范允许),
    //     所以保留调用方的选择,不替它改值;
    //   * 真正的陷阱是"目标带深度、管线不带"(VUID-vkCmdDraw-renderPass-02684),
    //     那一侧由 validate(has_depth 一律 Unsupported)与 IShaderProgram::check_target 兜住。
    VkPipelineDepthStencilStateCreateInfo ds{};
    ds.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO;
    ds.depthTestEnable = desc_.depth.depthTest ? VK_TRUE : VK_FALSE;
    ds.depthWriteEnable = desc_.depth.depthWrite ? VK_TRUE : VK_FALSE;
    ds.depthCompareOp = to_vk_compare(desc_.depth.depthOp);
    ds.depthBoundsTestEnable = desc_.depth.depthConstWrite ? VK_TRUE : VK_FALSE;
    if (desc_.depth.depthConstWrite) {
      ds.minDepthBounds = (std::max)(0.0f, (std::min)(1.0f, desc_.depth.depth_const));
      ds.maxDepthBounds = ds.minDepthBounds;
    } else {
      ds.minDepthBounds = 0.0f;
      ds.maxDepthBounds = 1.0f;
    }
    ds.stencilTestEnable = VK_FALSE;

    VkPipelineColorBlendAttachmentState cba{};
    cba.blendEnable = desc_.blend.enabled ? VK_TRUE : VK_FALSE;
    cba.srcColorBlendFactor = to_vk_blend_factor(desc_.blend.src_color);
    cba.dstColorBlendFactor = to_vk_blend_factor(desc_.blend.dst_color);
    cba.colorBlendOp = to_vk_blend_op(desc_.blend.color_op);
    cba.srcAlphaBlendFactor = to_vk_blend_factor(desc_.blend.src_alpha);
    cba.dstAlphaBlendFactor = to_vk_blend_factor(desc_.blend.dst_alpha);
    cba.alphaBlendOp = to_vk_blend_op(desc_.blend.alpha_op);
    cba.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
                         VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
    VkPipelineColorBlendStateCreateInfo cb{};
    cb.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
    cb.logicOpEnable = VK_FALSE;
    cb.attachmentCount = 1;
    cb.pAttachments = &cba;

    VkGraphicsPipelineCreateInfo pci{};
    pci.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
    pci.stageCount = static_cast<u32>(stages.size());
    pci.pStages = stages.data();
    pci.pVertexInputState = &vi;
    pci.pInputAssemblyState = &ia;
    pci.pViewportState = &vps;
    pci.pRasterizationState = &rs;
    pci.pMultisampleState = &ms;
    pci.pDepthStencilState = desc_.depth.depthTest || desc_.depth.depthWrite ||
                                     desc_.depth.depthConstWrite
                                 ? &ds
                                 : nullptr;
    pci.pColorBlendState = &cb;
    pci.pDynamicState = &dyn;
    pci.layout = vk_layout_;
    // ★ renderPass 必须是**提交期 begin_pass 会用的那一张**(不是 VK_NULL_HANDLE)。
    //
    // 曾经这里写 VK_NULL_HANDLE(走"管线不带 pass"的思路),但设备的 features 查询里
    // **没有**开 dynamicRendering,于是校验层直接判:
    //   VUID-VkGraphicsPipelineCreateInfo-dynamicRendering-06576
    //   "renderPass must not be VK_NULL_HANDLE"
    // ——而 vkCreateGraphicsPipelines 仍然**返回成功**,症状就是"管线建出来了但画不出来"
    // 加一堆校验层错误。所以管线必须携带 pass。
    //
    // 兼容性靠"同一个对象"保证:这里和 vulkan_device_frame.cpp 的 begin_pass 都走
    // device_pass_cache(shape).acquire(),同形状拿到的是**同一张** VkRenderPass。
    // 不要改成自己 create_pass —— 那就退回"两张看起来一样的 pass",而漏比一个字段
    // 的后果是每条 vkCmdDraw 被静默丢弃(02684),像素断言照样绿。
    std::string pass_err;
    pci.renderPass = device_pass_cache(ctx_.device).acquire(render_pass_shape(shape_), &pass_err);
    if (pci.renderPass == VK_NULL_HANDLE) {
      return Status::InitFailed("VulkanShaderPipeline: 建 render pass 失败 —— " + pass_err);
    }
    pci.subpass = 0;
    const VkResult r =
        vkCreateGraphicsPipelines(ctx_.device, VK_NULL_HANDLE, 1, &pci, nullptr, &vk_pipeline_);
    if (r != VK_SUCCESS) {
      return Status::InitFailed(fmt_err("vkCreateGraphicsPipelines(shader program)", r));
    }
    return Status::Ok_();
  }

  // ------------------------------------------------------------ 计算管线
  Status build_compute() {
    Status s = create_descriptor_objects();
    if (!s.ok()) return s;
    s = create_pipeline_layout();
    if (!s.ok()) return s;
    std::vector<VkPipelineShaderStageCreateInfo> stages;
    s = create_shader_modules(stages);
    if (!s.ok()) return s;
    if (stages.size() != 1) {
      return Status::Invalid("VulkanShaderPipeline: 计算管线只允许一个 Compute 入口");
    }
    VkComputePipelineCreateInfo cpci{};
    cpci.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
    cpci.stage = stages[0];
    cpci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    cpci.layout = vk_layout_;
    const VkResult r =
        vkCreateComputePipelines(ctx_.device, VK_NULL_HANDLE, 1, &cpci, nullptr, &vk_pipeline_);
    if (r != VK_SUCCESS) {
      return Status::InitFailed(fmt_err("vkCreateComputePipelines(shader program)", r));
    }
    return Status::Ok_();
  }

  VulkanContext ctx_{};
  resources::PipelineDesc desc_{};
  resources::AttachmentShape shape_{};
  u32 ring_slots_ = 0;
  u32 push_declared_bytes_ = 0;
  u32 push_stage_mask_ = 0;
  u64 hash_ = 0;
  std::vector<DescriptorSlot> descriptor_slots_;
  // 模块名("scene"/"pbr"/"overlay"/...)：反射表按 (module, entry, stage) 索引，
  // mutable binding 的候选类型要回反射里问，就必须带上它。PipelineDesc 本身不带
  // 模块名（那是 ShaderProgramDesc 的字段），所以由构造函数显式传进来。
  std::string module_name_;

  VkPipeline vk_pipeline_ = VK_NULL_HANDLE;
  VkPipelineLayout vk_layout_ = VK_NULL_HANDLE;
  VkDescriptorSetLayout set_layout_ = VK_NULL_HANDLE;
  VkDescriptorPool descriptor_pool_ = VK_NULL_HANDLE;
  std::vector<VkDescriptorSet> descriptor_sets_;
  std::vector<VkShaderModule> vk_modules_;
};

// ============================================================================
// VulkanShaderProgram —— IShaderProgram 的设备态实现
// ============================================================================

namespace {

// ---------------------------------------------------------------- 字典型入口
//
// ShaderProgramDesc 只带入口**名字**;而 SPIR-V 是 shaders/generated 里
// `magicblocks::shaders::kXxx[]` 形式的 C++ 数组 —— 只能在链接期按符号名取到
// (runtime 没有"按字符串查符号"的手段)。所以这里刻意维护一张**很小的查表**,
// 只收录 t2 契约里登记的渲染风格入口。
//
// 不把所有 24 条都写进来的理由:每条都要手抄 `kXxx` 与数组长度两个东西,正是
// "抄错一个字母"错误的温床;而表一旦与反射表分叉,症状是"某个风格建管线时报
// '入口取不到'"——大声失败,不会静默。想加新入口,用
// make_shader_module_for_entry(symbol, words, word_count) 从调用方传进来即可。
struct EmbeddedSpirv {
  const char* symbol;
  const std::uint32_t* words;
  std::size_t word_count;
};

template <std::size_t N>
constexpr EmbeddedSpirv spirv_of(const char* symbol, const std::uint32_t (&words)[N]) {
  return EmbeddedSpirv{symbol, words, N};
}

const EmbeddedSpirv* find_embedded_spirv(const char* symbol) {
  if (symbol == nullptr) return nullptr;
  static const EmbeddedSpirv kTable[] = {
      spirv_of("kL3SceneVS", ::magicblocks::shaders::kL3SceneVS),
      spirv_of("kL3SceneFS", ::magicblocks::shaders::kL3SceneFS),
      spirv_of("kL3SceneTexturedVS", ::magicblocks::shaders::kL3SceneTexturedVS),
      spirv_of("kL3SceneTexturedFS", ::magicblocks::shaders::kL3SceneTexturedFS),
      spirv_of("kPbrSceneVS", ::magicblocks::shaders::kPbrSceneVS),
      spirv_of("kPbrSceneFS", ::magicblocks::shaders::kPbrSceneFS),
      spirv_of("kSkyVS", ::magicblocks::shaders::kSkyVS),
      spirv_of("kSkyFS", ::magicblocks::shaders::kSkyFS),
      spirv_of("kUiOverlayVS", ::magicblocks::shaders::kUiOverlayVS),
      spirv_of("kUiOverlayFS", ::magicblocks::shaders::kUiOverlayFS),
      spirv_of("kOverlay2dVS", ::magicblocks::shaders::kOverlay2dVS),
      spirv_of("kOverlay2dFS", ::magicblocks::shaders::kOverlay2dFS),
      spirv_of("kStrokeRibbonVS", ::magicblocks::shaders::kStrokeRibbonVS),
      spirv_of("kStrokeRibbonFS", ::magicblocks::shaders::kStrokeRibbonFS),
      spirv_of("kFullscreenVS", ::magicblocks::shaders::kFullscreenVS),
      spirv_of("kFullscreenFS", ::magicblocks::shaders::kFullscreenFS),
      spirv_of("kL2SceneVS", ::magicblocks::shaders::kL2SceneVS),
      spirv_of("kL2SceneFS", ::magicblocks::shaders::kL2SceneFS),
      spirv_of("kCubeVS", ::magicblocks::shaders::kCubeVS),
      spirv_of("kCubeFS", ::magicblocks::shaders::kCubeFS),
      spirv_of("kPixelRegressionVS", ::magicblocks::shaders::kPixelRegressionVS),
      spirv_of("kPixelRegressionFS", ::magicblocks::shaders::kPixelRegressionFS),
      spirv_of("kSolidVS", ::magicblocks::shaders::kSolidVS),
      spirv_of("kSolidFS", ::magicblocks::shaders::kSolidFS),
  };
  for (const EmbeddedSpirv& e : kTable) {
    if (std::strcmp(e.symbol, symbol) == 0) return &e;
  }
  return nullptr;
}

// 入口名 → 反射条目,再按符号取字节码,最后交给 L1 的 make_shader_module_for_entry
// 补上长度与 OpEntryPoint 名。三步任何一步失败都给出**具体是哪一环**。
Status make_module_for_entry(const ShaderProgramDesc& desc, const ShaderEntry& e,
                            resources::ShaderModule* out) {
  ShaderStage stage = ShaderStage::Vertex;
  std::string symbol;
  if (!find_symbol_for_entry(e.entry_point.c_str(), stage, symbol)) {
    return Status::Invalid("ShaderProgramDesc(" + desc.name + "): 入口 '" + e.entry_point +
                           "' 在反射表里查不到内嵌符号 —— 烘焙产物与源码不同步?");
  }
  if (stage != e.stage) {
    return Status::Invalid("ShaderProgramDesc(" + desc.name + "): 入口 '" + e.entry_point +
                           "' 声明的阶段是 " + stage_name(e.stage) + ",反射表里却是 " +
                           stage_name(stage));
  }
  const EmbeddedSpirv* spv = find_embedded_spirv(symbol.c_str());
  if (spv == nullptr) {
    return Status::Invalid(
        "ShaderProgramDesc(" + desc.name + "): 入口 '" + e.entry_point + "' 的符号 " + symbol +
        " 没有登记字节码。请在 backend/vulkan/vulkan_program.cpp 的 find_embedded_spirv 表里补一条,"
        "或改用 make_shader_module_for_entry(symbol, words, count) 从调用方传入");
  }
  resources::ShaderModule m =
      resources::make_shader_module_for_entry(symbol.c_str(), spv->words, spv->word_count);
  if (!m.valid() || m.entry_point == nullptr) {
    return Status::Invalid("ShaderProgramDesc(" + desc.name + "): 入口 '" + e.entry_point +
                           "' 的 SPIR-V / OpEntryPoint 名取不到(符号 " + symbol + ")");
  }
  *out = m;
  return Status::Ok_();
}

// 把 shader_program.h 的**值描述**翻译成后端既有的 PipelineDesc。
//
// 两者字段一一对应,只有三处需要显式对齐,每一处都对应一条规则:
//   1) push_constant_bytes = **计划里算出的声明值**(反射 max ∪ payload),不是 payload 本身;
//      纯函数的 hash_pipeline_desc 会把它算进 key,所以"payload 变大"若直接写进去会换管线 ——
//      那正是 I1 要禁止的。用声明值后,只要各阶段反射块不变,payload 随便变都不换 key。
//   2) descriptorSlots 原样转过去(与 x1 的 sampled_texture_slots 互斥,固定用命名表)。
//   3) samples = attachments.samples(真实生效采样数),不是设备默认值 ——
//      validate/plan 已经确认过;这里以描述为准。
Status translate_desc(const ShaderProgramDesc& desc, const resources::ProgramPlan& plan,
                      resources::PipelineDesc& out) {
  out = resources::PipelineDesc{};
  out.vertexLayout = desc.vertex_streams.layout;
  out.blend = desc.blend;
  out.depth = desc.depth;
  out.raster = desc.raster;
  out.primitive = desc.primitive;
  out.compute = desc.compute();
  out.samples = desc.attachments.samples;
  out.push_constant_bytes = plan.push_declared_bytes;
  out.sampled_texture_slots = 0;  // 命名槽位表与 x1 数组通路互斥
  out.descriptorSlots = desc.descriptors;
  out.attachment = desc.attachments;
  for (const ShaderEntry& e : desc.entries) {
    resources::ShaderModule m{};
    Status s = make_module_for_entry(desc, e, &m);
    if (!s.ok()) return s;
    out.stages.push_back(m);
  }
  return Status::Ok_();
}

class VulkanShaderProgram final : public resources::IShaderProgram {
 public:
  VulkanShaderProgram(resources::PipelineDesc raw, std::unique_ptr<VulkanShaderPipeline> pipe,
                      const ShaderProgramDesc& desc, const resources::ProgramPlan& plan,
                      u32 device_ring_slots)
      : raw_(std::move(raw)),
        pipe_(std::move(pipe)),
        desc_(desc),
        plan_(plan),
        device_ring_slots_(device_ring_slots) {
    query_.name = desc_.name;
    query_.compute = desc_.compute();
    query_.texture_slots = desc_.descriptors;
    query_.descriptor_set_count = pipe_->descriptor_set_count();
    query_.ring_slots = pipe_->ring_slots();
    query_.has_parameter_buffer = desc_.has_parameter_buffer;
    query_.parameter_stride_bytes = plan_.parameter_stride_bytes;
    query_.parameter_ring_slots = plan_.parameter_ring_slots;
    query_.parameter_stage_mask =
        desc_.has_parameter_buffer ? desc_.parameter_buffer.stage_mask : 0u;
    query_.push_payload_bytes = desc_.push_payload_bytes;
    query_.push_declared_bytes = pipe_->push_constant_bytes();
    query_.push_stage_mask = pipe_->push_constant_stage_mask();
    query_.color_format = pipe_->shape().color_format;
    query_.has_depth = pipe_->shape().has_depth;
    query_.samples = pipe_->shape().samples == 0 ? 1u : pipe_->shape().samples;
    query_.hash = pipe_->hash();
  }

  resources::IPipeline* pipeline() const override { return pipe_.get(); }
  u64 pipeline_key() const override { return pipe_->hash(); }
  const resources::PipelineQuery& query() const override { return query_; }
  const resources::ProgramPlan& plan() const override { return plan_; }

  Status check_target(const resources::AttachmentShape& target) const override {
    // 逐项比较(与 vulkan_device_frame.cpp 的 pass_compatible 同口径):
    // 颜色格式 / 采样数 / 是否带深度。光栅器要求逐项相等,否则 vkCmdDraw 被静默丢弃。
    const resources::AttachmentShape& mine = pipe_->shape();
    std::string diff;
    auto add = [&diff](const std::string& s) {
      if (!diff.empty()) diff += "; ";
      diff += s;
    };
    if (mine.color_format != target.color_format) {
      add("颜色格式 管线=" + std::to_string(static_cast<int>(mine.color_format)) + " 目标=" +
          std::to_string(static_cast<int>(target.color_format)));
    }
    if (mine.samples != target.samples) {
      add("采样数 管线=" + std::to_string(mine.samples) + " 目标=" + std::to_string(target.samples));
    }
    if (mine.has_depth != target.has_depth) {
      add(std::string("深度附件 管线=") + (mine.has_depth ? "有" : "无") + " 目标=" +
          (target.has_depth ? "有" : "无"));
    }
    if (diff.empty()) return Status::Ok_();
    return Status::Invalid("ShaderProgram(" + desc_.name + ") 不能录进该目标: " + diff +
                           "。render pass 与管线必须逐项兼容,否则 vkCmdDraw 被静默丢弃"
                           "(画面只剩清屏色,校验层报 VUID-vkCmdDraw-renderPass-02684)");
  }

  bool descriptor_ring_writable(u32 slot) const override {
    if (query_.descriptor_set_count == 0) return false;
    if (desc_.descriptors_ring == resources::RingMode::Static) return false;
    return slot < query_.ring_slots;
  }

  // 后端私有探针(测试用):分配了几份描述符集、设备环数是多少。
  u32 descriptor_sets_allocated() const { return pipe_->descriptor_set_allocated(); }
  u32 device_ring_slots() const { return device_ring_slots_; }

 private:
  resources::PipelineDesc raw_;
  std::unique_ptr<VulkanShaderPipeline> pipe_;
  ShaderProgramDesc desc_;
  resources::ProgramPlan plan_;
  u32 device_ring_slots_ = 0;
  resources::PipelineQuery query_{};
};

}  // namespace


u64 shader_program_hash(const ShaderProgramDesc& desc, const resources::ProgramPlan& plan) {
  // 纯函数,与设备无关:把值描述翻成 PipelineDesc 后走既有 hash。
  // 翻译失败(入口查不到 / 符号没登记)时返回 0 —— 调用方拿到 0 必须当失败处理。
  resources::PipelineDesc raw;
  Status s = translate_desc(desc, plan, raw);
  if (!s.ok()) return 0;
  return hash_pipeline_desc_with_shape(raw, desc.attachments);
}

// 真正的设备态创建:VulkanRenderDevice 的成员不能从 L1 直接调(那会把 backend 类型
// 漏进公共面),所以这里做成"自由函数 + 运行时类型校验"。
//
// dynamic_cast 在这里是**合理**的:入参就是公共面给的多态基类指针,而"这条描述能不能
// 落成 Vulkan 对象"本来就要问具体后端。失败一律显式返回,不降级成假实现 ——
// L1 的 create_shader_program 见到 Unsupported 会原样上抛。
device::Result<std::unique_ptr<resources::IShaderProgram>> vulkan_create_shader_program(
    device::IRenderDevice& device, const ShaderProgramDesc& desc) {
  if (device.backend() != device::BackendType::Vulkan) {
    return Status::Unsupported("vulkan_create_shader_program: 传入设备不是 Vulkan 后端");
  }
  auto* vk_device = dynamic_cast<VulkanRenderDevice*>(&device);
  if (vk_device == nullptr) {
    return Status::Unsupported(
        "vulkan_create_shader_program: 设备自称 Vulkan 但不是 VulkanRenderDevice 实现");
  }
  // 环数取**设备真值**(IFrameSync::in_flight_count(),2 或 3),不用默认值。
  // 设备没就绪时它返回 0,这里必须当失败处理(见 program_ring_slots 的契约)。
  const u32 ring = resources::program_ring_slots(device);
  if (ring == 0) {
    return Status::InitFailed(
        "vulkan_create_shader_program: 设备未就绪或帧环数不是 {2,3} —— 无法确定描述符环的槽位数");
  }
  auto plan = resources::plan_shader_program(desc, device.caps(), ring);
  if (!plan.ok()) return plan.status();

  // ---------------------------------------------------------------
  // ★ 反射兜底：管线布局跟着 .slang 走。
  //
  // t34 B 把 10 个 push 块全量迁成了 `ConstantBuffer<T>`（set=0 的某条 binding）。
  // 迁移之后"shader 声明了哪些描述符"这件事只有反射知道，而 desc.descriptors 是
  // 调用方另写的一份。两份一旦漂移，vkCreateGraphicsPipelines **照样返回成功**，
  // 只有校验层报 VUID-VkGraphicsPipelineCreateInfo-layout-07988，运行时那块常量
  // 读到全 0（相机不动、IBL 全黑）—— 没有任何别的症状。
  //
  // 所以这里在**真正建管线之前**，把各阶段反射出来的槽位并进 desc.descriptors：
  //   · 调用方声明了、反射里没有 → 保留（可能来自非反射来源的模块）
  //   · 反射里有、调用方没声明   → 补上（这正是 07988 的缺口）
  //   · 两边都有但 kind/count/块大小不一致 → Invalid，不替任何一方兜底
  // 只在设备态做：纯逻辑路径（*_Pipeline 那批用例）读的就是调用方写下的 desc。
  //
  // ★ 例外：调用方**明说不要描述符集**时（descriptors 与旧的采样槽数组都空，
  //   也没有 payload），这条管线就不该被反射补出槽位 —— 那是 L1 既有的
  // ★ 例外：调用方给出的槽位表本来就是空的，且没有 payload —— 那就是 L1 既有的
  //   "无描述符形态"（descriptor_set_count==0），单测
  //   L1ShaderProgramDevice.NoDescriptorProgramReportsZeroSets 钉着它，
  //   反射不该替它补出一组槽位。
  //   反过来，只要调用方填了任何东西，就以反射为准。
  if (desc.descriptors.empty() && desc.push_payload_bytes == 0) {
    auto out = vk_device->create_shader_program(desc, plan.value());
    if (!out.ok()) return out.status();
    return out;
  }
  {
    // 模块名由调用方的 `desc.name` 给出（"scene"/"pbr"/"overlay"/"sky"/"debug"/"screen"）。
    // ShaderProgramDesc 里没有独立的 module 字段 —— 这是 L1 现有的约定，
    // 反射表按 (module, entry, stage) 三元组索引，模块名对不上就查不到。
    auto refl = resources::reflect_declared_pipeline_slots(desc.name.c_str(), desc.entries);
    if (!refl.ok()) {
      return Status(refl.status().code,
                    "vulkan_create_shader_program(" + desc.name + "): " + refl.status().message);
    }
    // ★ 只在**两边都有东西**时才算漂移。
    //
    //   反射合并的空表含义是"这些入口没有声明任何描述符"（例如 l3Scene：
    //   VS 只有一个 push 块、FS 什么都没有）。这时调用方也没有声明 —— 程序
    //   就是无描述符的形态，不该因为"反射说没有"而变成"建一组空 set"。
    //   反过来，调用方声明了而反射里没有 = 调用方写了一份不存在的绑定，
    //   那才是漂移，交给下面的 plan 对比去拦。
    if (refl.value().empty() && desc.descriptors.empty()) {
      // 无描述符形态：原样走下面的老路径。
    } else {
    auto merged = desc;
    merged.descriptors = refl.value();
    auto merged_plan = resources::plan_shader_program(merged, device.caps(), ring);
    if (!merged_plan.ok()) return merged_plan.status();

    const std::uint32_t outer_before = device.validation_error_count();
    auto out = vk_device->create_shader_program(merged, merged_plan.value());
    const std::uint32_t outer_after = device.validation_error_count();
    if (!out.ok()) return out.status();
    if (!((*out.value()).plan() == merged_plan.value())) {
      return Status::InitFailed(
          "vulkan_create_shader_program: 建出来的 ProgramPlan 与纯计划不一致 —— 预测与实现分叉");
    }
    return out;
    }
  }
}

device::Result<std::unique_ptr<resources::IShaderProgram>> VulkanRenderDevice::create_shader_program(
    const resources::ShaderProgramDesc& desc, const resources::ProgramPlan& plan) {
  if (!logical_ready_) return Status::InitFailed("设备未初始化");

  // 计划与真值必须一致:环数取设备实际的 in-flight 槽位数复算一遍 planar,
  // 不一致说明调用方喂了错的假设。
  const u32 ring = resources::program_ring_slots(*this);
  resources::Result<resources::ProgramPlan> again =
      resources::plan_shader_program(desc, caps_, ring);
  if (!again.ok()) return again.status();
  if (!(again.value() == plan)) {
    return Status::Invalid("create_shader_program(" + desc.name +
                           "): 传入的 ProgramPlan 与设备态复算结果不一致"
                           "(环数/描述符/参数块某一项被改过?纯计划必须与实现同源)");
  }

  resources::PipelineDesc raw;
  Status s = translate_desc(desc, again.value(), raw);
  if (!s.ok()) return s;

  auto pipe = std::make_unique<VulkanShaderPipeline>(ctx_, raw, desc.attachments, ring,
                                                    desc.name);
  s = pipe->init(again.value());
  if (!s.ok()) return s;

  auto program = std::make_unique<VulkanShaderProgram>(std::move(raw), std::move(pipe), desc,
                                                       again.value(), ring);
  return std::unique_ptr<resources::IShaderProgram>(std::move(program));
}

}  // namespace magicblocks::backend
