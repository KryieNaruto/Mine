// MagicBlocks —— Vulkan 后端:L1 管线实现(R2 / R4 / G1 / P12)
#include "backend/vulkan/vulkan_pipeline.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <map>
#include <set>
#include <string>

#include "backend/vulkan/vulkan_resource_common.h"
// 析构里的"销毁前排空在飞帧"需要 wait_device_frames_idle(见 ~VulkanPipeline)。
#include "backend/vulkan/vulkan_sync_core.h"
// 规则 I 的 push constant 校验要读烘焙反射表（按入口名反查 push 字段）。
#include "magicblocks/resources/shader_reflection.h"

namespace magicblocks::backend {

using namespace magicblocks::device;
// 反射表在 magicblocks::resources 里，且是一个**嵌套命名空间** reflect（不是类型）。
// 后端本来就把 resources:: 写全，这里给 reflect 和它导出的类型起个别名，
// 让规则 I 的校验读起来短一些，同时不改变文件里已有的 resources:: 写法。
namespace reflect = magicblocks::resources::reflect;

namespace {

constexpr u32 kDefaultMaxPushConstants = 128;  // 移动端下限(spec R4:实测 >= 128)
constexpr u32 kDefaultMaxPushConstantStages = 2;  // Vertex + Fragment
// P0(X1):本轮"1 个 descriptor set + array slot"模型的上限。不做 bindless,
// 所以不放宽到几百(颜色贴图 + 深度贴图这类用法个位数就够)。
constexpr u32 kMaxSampledTextureSlots = 16;

bool is_power_of_two(u32 v) { return v != 0 && (v & (v - 1)) == 0; }

// push constant 字段名是否"逐顶点 / 逐实例"。
//
// 规则 I（shaders/RULE_I_DECISION.md）禁止 push constant 装逐顶点量，但反射表
// 只给出字段名，没有"这是不是逐顶点量"的语义位。所以这里按名字判定，并且
// **刻意把匹配放宽**：任何一个可能承载顶点 / 实例索引的常见写法都算命中。
// 误报的代价是"建管线时报错、有人来改个名或改成顶点属性"（可见、可修）；
// 漏报的代价是"所有顶点共享同一个索引、画面静默错乱"（不可见）。
//
// 已覆盖：vertexIndex / vertex_index / vertex-id / vertIdx / vert_id / vid（含大小写与
// 分隔符变体），以及带 instance* / inst* 的同族写法。`vid`/`iid` 是 Vulkan 社区惯用缩写。
bool is_per_vertex_push_field_name(const char* name) {
  if (name == nullptr || name[0] == '\0') return false;
  // 先归一化：去大小写差异、去下划线 / 连字符 / 点，只留 [a-z0-9]。
  // 这样 vertexIndex / vertex_index / VERTEX-INDEX 会落到同一个键上，不必枚举。
  std::string k;
  k.reserve(std::strlen(name));
  for (const char* p = name; *p != '\0'; ++p) {
    const char c = *p;
    if (c == '_' || c == '-' || c == '.' || c == ' ') continue;
    k.push_back(static_cast<char>(c >= 'A' && c <= 'Z' ? c - 'A' + 'a' : c));
  }
  // 椤剁偣绱㈠紩鏃?
  if (k == "vid" || k == "vertexid" || k == "vertexindex") return true;
  if (k.find("vertexid") != std::string::npos) return true;
  if (k.find("vertexindex") != std::string::npos) return true;
  if (k.find("vertindex") != std::string::npos) return true;
  if (k.find("vertid") != std::string::npos) return true;
  // 实例索引族:
  if (k == "iid" || k == "instanceid" || k == "instanceindex") return true;
  if (k.find("instanceid") != std::string::npos) return true;
  if (k.find("instanceindex") != std::string::npos) return true;
  if (k.find("instindex") != std::string::npos) return true;
  if (k.find("instid") != std::string::npos) return true;
  return false;
}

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
  return f == FrontFace::Clockwise ? VK_FRONT_FACE_CLOCKWISE
                                   : VK_FRONT_FACE_COUNTER_CLOCKWISE;
}

VkBlendFactor to_vk_blend_factor(resources::BlendFactor f) {
  switch (f) {
    case resources::BlendFactor::Zero:
      return VK_BLEND_FACTOR_ZERO;
    case resources::BlendFactor::One:
      return VK_BLEND_FACTOR_ONE;
    case resources::BlendFactor::SrcAlpha:
      return VK_BLEND_FACTOR_SRC_ALPHA;
    case resources::BlendFactor::OneMinusSrcAlpha:
      return VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    case resources::BlendFactor::DstAlpha:
      return VK_BLEND_FACTOR_DST_ALPHA;
    case resources::BlendFactor::OneMinusDstAlpha:
      return VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA;
    case resources::BlendFactor::SrcColor:
      return VK_BLEND_FACTOR_SRC_COLOR;
    case resources::BlendFactor::OneMinusSrcColor:
      return VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR;
  }
  return VK_BLEND_FACTOR_ONE;
}

VkBlendOp to_vk_blend_op(resources::BlendOp op) {
  switch (op) {
    case resources::BlendOp::Add:
      return VK_BLEND_OP_ADD;
    case resources::BlendOp::Subtract:
      return VK_BLEND_OP_SUBTRACT;
    case resources::BlendOp::ReverseSubtract:
      return VK_BLEND_OP_REVERSE_SUBTRACT;
    case resources::BlendOp::Min:
      return VK_BLEND_OP_MIN;
    case resources::BlendOp::Max:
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
  // Disabled 是"仅采样器用"的取值；pipeline.h 的 DepthState 默认是 Less;
  // 到这里说明调用方在 depthOp 里传了 Disabled → 由 validate() 先拦下来。
  return VK_COMPARE_OP_LESS;
}

VkPrimitiveTopology to_vk_topology(PrimitiveType p) {
  return p == PrimitiveType::LineList ? VK_PRIMITIVE_TOPOLOGY_LINE_LIST
                                      : VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
}

VkFormat to_vk_vertex_format_impl(resources::VertexFormat f) {
  switch (f) {
    case resources::VertexFormat::Float:
      return VK_FORMAT_R32_SFLOAT;
    case resources::VertexFormat::Float2:
      return VK_FORMAT_R32G32_SFLOAT;
    case resources::VertexFormat::Float3:
      return VK_FORMAT_R32G32B32_SFLOAT;
    case resources::VertexFormat::Float4:
      return VK_FORMAT_R32G32B32A32_SFLOAT;
    case resources::VertexFormat::UByte4Norm:
      return VK_FORMAT_R8G8B8A8_UNORM;
    case resources::VertexFormat::Short2:
      return VK_FORMAT_R16G16_SINT;
    case resources::VertexFormat::Short4:
      return VK_FORMAT_R16G16B16A16_SINT;
    case resources::VertexFormat::UInt:
      // 规则 I 的索引载体（gl_VertexIndex / gl_InstanceIndex 注入成顶点输入）。
      // **必须**是 R32_UINT：SPIR-V 里这两个 Input 声明为 uint32，校验层按
      // VUID-...-Input-08733 比对数值类型，换成 SFLOAT/SINT 都是 ERROR。
      return VK_FORMAT_R32_UINT;
  }
  return VK_FORMAT_UNDEFINED;
}

// MSAA:采样数 → VkSampleCountFlagBits 已提到 vulkan_resource_common.h，
// 由本文件、vulkan_draw.cpp、vulkan_device_frame.cpp 共用一份(不复制第二份)。

std::uint32_t stage_bit(ShaderStage s) {
  switch (s) {
    case ShaderStage::Vertex:
      return static_cast<std::uint32_t>(VK_SHADER_STAGE_VERTEX_BIT);
    case ShaderStage::Fragment:
      return static_cast<std::uint32_t>(VK_SHADER_STAGE_FRAGMENT_BIT);
    case ShaderStage::Compute:
      return static_cast<std::uint32_t>(VK_SHADER_STAGE_COMPUTE_BIT);
  }
  return 0;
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
      return "Vertex";
    case ShaderStage::Fragment:
      return "Fragment";
    case ShaderStage::Compute:
      return "Compute";
  }
  return "?";
}

void hash_mix(u64* h, u64 v) {
  // FNV-1a 风格的便宜混淆，只求"同 desc → 同 hash、不同 desc → 极大概率不同"。
  *h ^= v + 0x9e3779b97f4a7c15ull + (*h << 6) + (*h >> 2);
}

template <typename T>
void hash_raw(u64* h, const T& value) {
  u64 v = 0;
  static_assert(sizeof(T) <= sizeof(u64), "hash_raw 只处理 <= 8 字节的平凡类型");
  std::memcpy(&v, &value, sizeof(T));
  hash_mix(h, v);
}

}  // namespace

// 公开转发：见 vulkan_pipeline.h 的说明（UI overlay 手绘管线也要同一份格式映射）。
VkFormat to_vk_vertex_format(resources::VertexFormat f) {
  return to_vk_vertex_format_impl(f);
}

// ---------------------------------------------------------------- 鍝堝笇

u64 hash_pipeline_desc(const PipelineDesc& desc) {
  u64 h = 0xcbf29ce484222325ull;
  hash_mix(&h, desc.stages.size());
  for (const ShaderModule& m : desc.stages) {
    hash_raw(&h, m.stage);
    hash_mix(&h, m.size_bytes);
    // 不对 SPIR-V 全文做哈希(几 KB 太贵):取首 / 中 / 尾三个字节做指纹，
    // 足以区分"换了 shader"。真正的唯一性由设备层按 (desc, hash) 建表保证。
    if (m.spirv != nullptr && m.size_bytes >= 12) {
      std::uint32_t w[3] = {};
      std::memcpy(w, m.spirv, 12);
      const std::uint32_t* tail = reinterpret_cast<const std::uint32_t*>(m.spirv + m.size_bytes - 4);
      hash_mix(&h, w[0]);
      hash_mix(&h, w[1]);
      hash_mix(&h, w[2]);
      hash_mix(&h, *tail);
    }
  }
  hash_mix(&h, desc.vertexLayout.bindings.size());
  for (const resources::VertexInputBinding& b : desc.vertexLayout.bindings) {
    hash_raw(&h, b.binding);
    hash_raw(&h, b.stride);
    hash_mix(&h, b.instanced ? 1u : 0u);
  }
  hash_mix(&h, desc.vertexLayout.attributes.size());
  for (const resources::VertexAttribute& a : desc.vertexLayout.attributes) {
    hash_raw(&h, a.location);
    hash_raw(&h, a.binding);
    hash_raw(&h, a.format);
    hash_raw(&h, a.offset);
  }
  hash_mix(&h, desc.blend.enabled ? 1u : 0u);
  hash_raw(&h, desc.blend.src_color);
  hash_raw(&h, desc.blend.dst_color);
  hash_raw(&h, desc.blend.color_op);
  hash_raw(&h, desc.blend.src_alpha);
  hash_raw(&h, desc.blend.dst_alpha);
  hash_raw(&h, desc.blend.alpha_op);
  hash_mix(&h, desc.depth.depthTest ? 1u : 0u);
  hash_mix(&h, desc.depth.depthWrite ? 1u : 0u);
  hash_raw(&h, desc.depth.depthOp);
  hash_mix(&h, desc.depth.depthConstWrite ? 1u : 0u);
  hash_raw(&h, desc.depth.depth_const);
  hash_raw(&h, desc.raster.cull);
  hash_raw(&h, desc.raster.front_face);
  hash_mix(&h, desc.raster.depth_bias_enabled ? 1u : 0u);
  hash_raw(&h, desc.raster.depth_bias_constant);
  hash_raw(&h, desc.raster.depth_bias_slope);
  hash_raw(&h, desc.raster.depth_bias_clamp);
  hash_raw(&h, desc.samples);
  hash_raw(&h, desc.primitive);
  hash_mix(&h, desc.compute ? 1u : 0u);
  hash_raw(&h, desc.push_constant_bytes);
  // P0(X1):sampled_texture_slots **只在非 0 时**参与哈希。
  // 这样 slots == 0 的既有管线哈希逐位不变(P0-1 的验收口径:既有 5 张 golden
  // 逐字节不变)，而声明了纹理槽的新管线与未声明的是不同管线(去重表不会错合并)。
  if (desc.sampled_texture_slots != 0) {
    hash_raw(&h, desc.sampled_texture_slots);
  }
  return h;
}

u64 hash_pipeline_desc_with_shape(const PipelineDesc& desc, const AttachmentShape& shape) {
  // 形状为默认值时返回基础哈希 → 与历史命令流/既有单测逐位一致。
  const bool is_default_shape = shape.color_format == device::Format::RGBA8_UNORM &&
                                !shape.has_depth && shape.samples == 1;
  u64 h = hash_pipeline_desc(desc);
  if (is_default_shape) return h;
  hash_raw(&h, shape.color_format);
  hash_mix(&h, shape.has_depth ? 1u : 0u);
  if (shape.has_depth) hash_raw(&h, shape.depth_format);
  hash_raw(&h, shape.samples);
  return h;
}

// ---------------------------------------------------------------- 校验

Status VulkanPipeline::validate(const PipelineDesc& desc, u32 max_push_constant_size,
                                u32 supported_samples_bitmask) {
  // 1) stages 为空 → InvalidArgument(Pipeline.RejectsEmptyStages)
  if (desc.stages.empty()) {
    return Status::Invalid("PipelineDesc: stages 为空(图形管线需要 Vertex+Fragment,计算管线需要 Compute)");
  }
  // 2) 每份 stage 的字节码必须有效(SPIR-V 字对齐、非空)
  std::set<int> seen;
  for (const ShaderModule& m : desc.stages) {
    if (!m.valid()) {
      return Status::Invalid("PipelineDesc: " + std::string(stage_name(m.stage)) +
                             " 的 SPIR-V 无效(空指针 / 长度不足 / 不是 4 的倍数)");
    }
    const int key = static_cast<int>(m.stage);
    if (!seen.insert(key).second) {
      return Status::Invalid("PipelineDesc: " + std::string(stage_name(m.stage)) +
                             " stage 重复出现");
    }
  }
  bool has_vs = false, has_fs = false, has_cs = false;
  for (const ShaderModule& m : desc.stages) {
    switch (m.stage) {
      case ShaderStage::Vertex:
        has_vs = true;
        break;
      case ShaderStage::Fragment:
        has_fs = true;
        break;
      case ShaderStage::Compute:
        has_cs = true;
        break;
    }
  }

  if (desc.compute) {
    // 3) 计算管线:必须只有 Compute(混入 Vertex/Fragment → InvalidArgument)
    if (!has_cs) {
      return Status::Invalid("PipelineDesc: compute=true 但 stages 里没有 Compute");
    }
    if (has_vs || has_fs) {
      return Status::Invalid("PipelineDesc: compute=true 时 stages 只允许 Compute,"
                             "不得混入 Vertex/Fragment");
    }
  } else {
    // 4) 图形管线:必须有 Vertex 与 Fragment(缺一 → InvalidArgument)
    if (!has_vs) {
      return Status::Invalid("PipelineDesc: 图形管线缺少 Vertex stage");
    }
    if (!has_fs) {
      return Status::Invalid("PipelineDesc: 图形管线缺少 Fragment stage");
    }
    // 5) 图形管线混入 Compute → InvalidArgument
    if (has_cs) {
      return Status::Invalid("PipelineDesc: 图形管线不得混入 Compute stage(请用 compute=true)");
    }
    // 6) 顶点布局的来源标记（t52-D3）：非空布局必须来自反射 + CPU 对账。
    //
    // 为什么要在后端这一层挡：手写布局的危害不是"写错"，而是"写错了没人知道"。
    // 本项目六处绕开反射的手写布局里，有三处已经和 shader 漂移过（最近一次是
    // PBR 管线用 48B stride 去读 36B 顶点 —— 几何炸成尖刺、Vulkan 零报错）。
    // 这三处当时都编译通过、校验层通过，因为它们**形状自洽**，只是和 shader
    // 要的不一样。唯一能廉价发现的判据就是"这份布局是谁算的"。
    //
    // 合法来源只有两个，都在 L1 里置位：
    //   reflect::make_vertex_layout(...)       —— 纯反射
    //   reflect::bind_cpu_vertex_streams(...)  —— 反射 + 人为 CPU 声明对账
    // 空布局（零顶点流 / compute）不参与检查。
    if (!desc.vertexLayout.empty() && !desc.vertexLayout.reflected) {
      return Status::Invalid(
          "PipelineDesc: 顶点布局是手写的（VertexLayout::reflected == false）。"
          "顶点契约必须由 slang 反射 + CPU 声明对账得出："
          "用 reflect::make_vertex_layout(入口三元组) 或 "
          "reflect::bind_cpu_vertex_streams(入口三元组, CPU 字段台账) 取布局，"
          "不要 push_back 手抄 location/format/offset/stride —— "
          "手抄的布局与 shader 漂移时 Vulkan 不会报错，只会画错。");
    }
    // 7) 顶点布局：绑定宽度、唯一性、属性引用存在性、offset 不越 stride、location 不重复
    //    （**不含**"location 是否连续"——原因见本段末尾）
    if (!desc.vertexLayout.bindings.empty()) {
      std::set<u32> binding_ids;
      for (const resources::VertexInputBinding& b : desc.vertexLayout.bindings) {
        if (b.stride == 0) return Status::Invalid("PipelineDesc: 顶点绑定的 stride 必须 > 0");
        if (!binding_ids.insert(b.binding).second) {
          return Status::Invalid("PipelineDesc: 顶点绑定 " + std::to_string(b.binding) + " 重复");
        }
      }
      std::set<u32> locs;
      for (const resources::VertexAttribute& a : desc.vertexLayout.attributes) {
        if (binding_ids.find(a.binding) == binding_ids.end()) {
          return Status::Invalid("PipelineDesc: 属性 location=" + std::to_string(a.location) +
                                 " 引用了不存在的绑定" + std::to_string(a.binding));
        }
        const u32 fmt_size = resources::vertex_format_size(a.format);
        if (fmt_size == 0) {
          return Status::Invalid("PipelineDesc: 属性 location=" + std::to_string(a.location) +
                                 " 的格式无效");
        }
        for (const resources::VertexInputBinding& b : desc.vertexLayout.bindings) {
          if (b.binding == a.binding && a.offset + fmt_size > b.stride) {
            return Status::Invalid("PipelineDesc: 属性 location=" + std::to_string(a.location) +
                                   " 越出绑定 " + std::to_string(b.binding) + " 的 stride");
          }
        }
        if (!locs.insert(a.location).second) {
          return Status::Invalid("PipelineDesc: 属性 location=" +
                                 std::to_string(a.location) + " 重复");
        }
      }
      // 这里**不再要求 location 从 0 起连续**。
      //
      // 曾经的要求是"location 必须是 0..N-1 的密集集合"，理由写在 pipeline.h 里
      // （"移动端驱动上跳号是性能陷阱"）。实测推翻了它：slangc 对多参数 vertex
      // entry point 按「前面所有参数的字段数 + 本参数声明值」重排 location，
      // l3SceneVS 的真实产物是 0..3 + 8..14 —— 4..7 是编译器留下的空洞，不是
      // 我们漏声明了四个属性。按旧口径，一份**正确**的布局会被判成
      // "不允许跳号(缺 location=4)"而拒绝建管线。
      //
      // 上面的"location 重复"检查才是真不变量（两个属性抢同一个 location →
      // 驱动只喂入其中一个，另一个恒为 0，静默错值）；offset 越界检查同理。
      // "从哪开始、中间有没有洞"属于 shader 的事实，由反射给出，这里不二次猜测。
    }
    // 7) 深度比较函数:Disabled 只对采样器有意义,R2 的 DepthState 不允许
    if (desc.depth.depthOp == resources::CompareOp::Disabled) {
      return Status::Invalid("PipelineDesc: DepthState.depthOp 不能是 Disabled"
                             "(那是采样器专用取值)");
    }
  }

  // 8) push_constant_bytes 瓒呴檺 鈫?Unsupported
  const u32 limit = max_push_constant_size != 0 ? max_push_constant_size : kDefaultMaxPushConstants;
  if (desc.push_constant_bytes > limit) {
    return Status::Unsupported("PipelineDesc: push_constant_bytes=" +
                               std::to_string(desc.push_constant_bytes) + " 超过设备上限 " +
                               std::to_string(limit));
  }
  if (desc.push_constant_bytes % 4 != 0) {
    return Status::Invalid("PipelineDesc: push_constant_bytes 必须是 4 的倍数");
  }

  // 8.5) P0(X1) sampled_texture_slots:本轮只做"1 个 set + 若干 array slot",
  // 所以限制在 [0, kMaxSampledTextureSlots]。(0 是默认值，不建描述符集)。
  if (desc.sampled_texture_slots > kMaxSampledTextureSlots) {
    return Status::Unsupported("PipelineDesc: sampled_texture_slots=" +
                               std::to_string(desc.sampled_texture_slots) + " 超过本轮上限 " +
                               std::to_string(kMaxSampledTextureSlots));
  }

  // 8.6) 命名槽位表（descriptorSlots）—— 新模型的校验。
  //
  // 两套语义**同时非空**时把同一个 set 的 layout 说成两种样子，是调用方的 bug,
  // 不静默择一（择一等于替调用方猜意图，猜错了表现为"纹理串了"）。
  if (!desc.descriptorSlots.empty()) {
    if (desc.sampled_texture_slots != 0) {
      return Status::Invalid(
          "PipelineDesc: sampled_texture_slots 与 descriptorSlots 不能同时声明"
          "（前者 single binding 数组，后者每 binding 一个槽，同一 set 的两种说法）");
    }
    std::string why;
    if (!resources::validate_descriptor_slots(desc.descriptorSlots, &why)) {
      return Status::Invalid("PipelineDesc::descriptorSlots: " + why);
    }
  }

  // 8.7) 规则 I —— push constant 里**不许**出现逐顶点的字段。
  //
  // 出处：MagicBlocks/shaders/RULE_I_DECISION.md（用户裁定，效力高于 CONVENTIONS.md §3):
  // "禁用 push constant 参与顶点相关属性，push_constant 只能用于全局着色器的变体等
  // 全顶点相同的属性"。
  //
  // 为什么必须在这里查而不是只靠约定：push constant 是**每次 draw 一个值**的内存，
  // 同一 draw 的每个顶点读到的都是它。把 vertexIndex / instanceIndex 填进去，
  // 只有"一次 draw 只画一个顶点"才碰巧对；一旦走实例化或一次画整块几何，
  // 所有顶点就共享同一个索引，表现为"几何全挤在一处"——而且是**静默**的，
  // 校验层不会报错（它只看内存布局，不看语义）。之前全仓库就是这样踩的：
  // 每份 shader 在 push 块里自带一份 vertexIndex，谁忘了写就恒读 0,
  // 46 条 VUID-vkCmdPushConstants-offset-01796 都是这个根因的副产品。
  //
  // 判定依据是**反射表里的字段名**，不是"谁在用"。名字检查弱于语义检查，
  // 但它是这里唯一能拿到的证据：`PipelineDesc` 只携带 `ShaderModule::entry_point`,
  // 不携带 (module, stage)，所以按入口名反查 push 契约（反射表保证入口名唯一）。
  // 名字对不上（比如有人改名 `vert_idx`）时本检查会漏 —— 这属于已知上限，
  // 真正的根治是"逐顶点 → 注入顶点属性"，见 RULE_I_DECISION.md 的 Location 0/1 方案。
  for (const ShaderModule& m : desc.stages) {
    const char* entry = m.entry_point;
    if (entry == nullptr || entry[0] == '\0') {
      // 空入口名不该走到这里（stages 校验只查了字节码有效性）,
      // 但拿空名字去反查是没有意义的调用，直接判错更诚实。
      return Status::Invalid("PipelineDesc: " + std::string(stage_name(m.stage)) +
                             " 的 entry_point 为空（管线必须指向 OpEntryPoint）");
    }
    auto push = reflect::find_push_constants_by_entry(entry);
    if (!push.ok()) {
      // 反射表里没有这个入口 = 烘焙产物与源码不同步。这里**不**当作"没有 push 字段"放过,
      // 放过等于让一条没被检查过的管线顺利建起来，正是要堵的那条缝。
      return Status::Invalid("PipelineDesc: " + std::string(stage_name(m.stage)) +
                             " 入口 '" + std::string(entry) +
                             "' 不在反射表里，无法校验 push constant（" +
                             push.status().message + "）");
    }
    const reflect::PushConstantSpec* pc = push.value();
    for (u32 i = 0; i < pc->field_count; ++i) {
      const char* fname = pc->fields[i].name;
      if (!is_per_vertex_push_field_name(fname)) continue;
      return Status::Invalid(std::string("PipelineDesc: 入口 '") + entry +
                             "' 的 push constant 字段 '" + std::string(fname) +
                             "' 是逐顶点量（规则 I：push_constant 只能装"
                             "全顶点相同的属性；顶点/实例索引必须是注入的顶点属性）。"
                             "瑙?shaders/RULE_I_DECISION.md");
    }
    // 尺寸核对:**按阶段**比对该阶段自己声明的块大小。
    //
    // 为什么不是"desc.push_constant_bytes 必须等于每个阶段的块大小"：
    // Vulkan 的 push range 是**按管线**的一份，各阶段声明的块大小可以不同
    // （l3SceneVS=128 / l3SceneFS=0 是合法的一对，见 CONVENTIONS 第四节）。
    // 管线级的 desc.push_constant_bytes 应当覆盖该管线所有阶段，即取最大者；
    // 若某阶段声明的块**大于**它，那个阶段读到的就是没被声明的区间 ——
    // 这正是 VUID-vkCmdPushConstants-offset-01796 那一族。
    // 小于则只说明这个阶段用得少，是正常的（例如 skyVS 不用 push）。
    if (pc->size_bytes > desc.push_constant_bytes) {
      return Status::Invalid(
          "PipelineDesc: 入口 '" + std::string(entry) + "' 声明的 push 块是 " +
          std::to_string(pc->size_bytes) + "B，但管线只声明了 " +
          std::to_string(desc.push_constant_bytes) +
          "B —— 该阶段会读到未声明的区间（VUID-vkCmdPushConstants-offset-01796）。"
          "见 shaders/RULE_I_DECISION.md 的 push constant 尺寸契约");
    }
  }

  // 9) samples 不支持 → Unsupported
  if (desc.samples == 0 || !is_power_of_two(desc.samples)) {
    return Status::Unsupported("PipelineDesc: samples=" + std::to_string(desc.samples) +
                               " 不是 2 的幂");
  }
  const u32 bit = desc.samples;  // 位图口径:第 N 位=采样数 N(1<<0 = 1 采样)
  (void)kDefaultMaxPushConstantStages;
  if (supported_samples_bitmask != 0 && (supported_samples_bitmask & bit) == 0) {
    return Status::Unsupported("PipelineDesc: samples=" + std::to_string(desc.samples) +
                               " 不在设备支持列表里(位图 " +
                               std::to_string(supported_samples_bitmask) + ")");
  }
  return Status::Ok_();
}

// ---------------------------------------------------------------- 构造 / 析构

VulkanPipeline::VulkanPipeline(const PipelineDesc& desc) : has_ctx_(false), desc_(desc) {}

VulkanPipeline::VulkanPipeline(const VulkanContext& ctx, const PipelineDesc& desc)
    : ctx_(ctx), has_ctx_(true), desc_(desc) {}

VulkanPipeline::VulkanPipeline(const VulkanContext& ctx, const PipelineDesc& desc,
                               const AttachmentShape& shape)
    : ctx_(ctx), has_ctx_(true), desc_(desc), shape_(shape) {}

VulkanPipeline::~VulkanPipeline() {
  // 【必须先等本设备已提交的帧跑完】
  //
  // 管线会在**命令录制期**被 vkCmdBindPipeline 引用,而那些命令缓冲的提交是
  // 异步的(多帧并行)。管线在这里被销毁时,GPU / 驱动侧可能还在执行引用它的
  // 命令 —— 校验层直接报 VUID-vkDestroyPipeline-pipeline-00765,随后驱动在
  // 内部表里踩到已释放的 VkPipeline(实测 SEH 0xC0000005,崩在一条毫不相干的语句上)。
  //
  // 用 wait_device_frames_idle(排空 N 个槽位 fence)而不是 vkDeviceWaitIdle:
  // 前者只等**本设备登记过的那几次提交**,后者会把 queue 上一切外来工作也停住。
  // 这里不是热路径(管线销毁是装配期/用例结束),代价可接受。
  if (ctx_.device != VK_NULL_HANDLE) (void)wait_device_frames_idle(ctx_);
  if (ctx_.device != VK_NULL_HANDLE) {    if (vk_pipeline_ != VK_NULL_HANDLE) vkDestroyPipeline(ctx_.device, vk_pipeline_, nullptr);
    if (vk_layout_ != VK_NULL_HANDLE) vkDestroyPipelineLayout(ctx_.device, vk_layout_, nullptr);
    if (vk_render_pass_ != VK_NULL_HANDLE) {
      vkDestroyRenderPass(ctx_.device, vk_render_pass_, nullptr);
    }
    // P0(X1):描述符集随 pool 一起释放,layout 最后销毁(与创建顺序相反)。
    if (desc_pool_ != VK_NULL_HANDLE) {
      vkDestroyDescriptorPool(ctx_.device, desc_pool_, nullptr);
    }
    if (set_layouts_ != VK_NULL_HANDLE) {
      vkDestroyDescriptorSetLayout(ctx_.device, set_layouts_, nullptr);
    }
    for (VkShaderModule m : vk_modules_) vkDestroyShaderModule(ctx_.device, m, nullptr);
  }
  vk_pipeline_ = VK_NULL_HANDLE;
  vk_layout_ = VK_NULL_HANDLE;
  vk_render_pass_ = VK_NULL_HANDLE;
  set_layouts_ = VK_NULL_HANDLE;
  desc_pool_ = VK_NULL_HANDLE;
  desc_sets_.clear();
  vk_modules_.clear();
}

// ---------------------------------------------------------------- P0 鎻忚堪绗﹂泦(X1)

Status VulkanPipeline::create_descriptor_objects() {
  if (!has_ctx_ || ctx_.device == VK_NULL_HANDLE) {
    return Status::Invalid("VulkanPipeline::create_descriptor_objects: 需要设备态");
  }
  if (descriptor_slots_.empty()) return Status::Ok_();  // 幂等:无事可做
  if (set_layouts_ != VK_NULL_HANDLE) return Status::Ok_();     // 宸插缓杩?

  // 1) layout：按 descriptor_slots_ **逐个 binding** 建，descriptorCount 取槽位的 count。
  //
  //    两条必须是不同 binding 的情形：samplerCube 与 sampler2D 混用，
  //    合成一个数组 binding 会让 cube 与 2D 抢同一个 binding —— 驱动侧采样必错。
  //    但**同一条声明**里的数组（`uniform samplerCube uPrefiltered[5]`）是一个
  //    binding + 长度 5，不能拆成 5 个独立 binding：拆开后每条 descriptorCount
  //    又变回 1，VUID-VkGraphicsPipelineCreateInfo-layout-07991 照报，而且
  //    vkCreateGraphicsPipelines 返回成功，画面上只是暗一点。
  //    所以 descriptorCount 直接取 s.count（数组长度），标量声明 count=1。
  //
  //    descriptorType 跟着槽位种类走：采样器（2D / cube）用
  //    COMBINED_IMAGE_SAMPLER，StorageBuffer 用 STORAGE_BUFFER。
  //
  //    以前这里一律 COMBINED_IMAGE_SAMPLER，而 L1 也没有 StorageBuffer 这个
  //    种类 —— 两边的"暂不支持"正好互相掩盖：反射把 uiOverlayVS 的
  //    StructuredBuffer 报成 descriptor_type=7，here 建出来的却是采样器
  //    binding，于是校验层报 VUID-VkGraphicsPipelineCreateInfo-layout-07988
  //    （"uses descriptor ... but the binding was not declared"），
  //    而 vkCreateGraphicsPipelines 依然返回成功，UI 覆盖层画出来是空的。
  std::vector<VkDescriptorSetLayoutBinding> bindings;
  bindings.reserve(descriptor_slots_.size());
  // 同号 binding 被多个阶段用不同类型声明时的 mutable 列表（见 VulkanContext）。
  std::vector<std::vector<VkDescriptorType>> mutable_types;
  mutable_types.reserve(descriptor_slots_.size());
  u32 max_binding = 0;
  for (const resources::DescriptorSlot& s : descriptor_slots_) {
    // 本轮只落 set=0（与 set_layouts_ 的"一个 set"前提一致）。出现别的 set
    // 说明调用方按多集合写了 desc，而 layout/pool/分配都还没跟上 —— 明确报错,
    // 不静默把它塞进 set0（那会让 set1.b0 与 set0.b0 抢同一个槽）。
    if (s.set != 0) {
      return Status::Unsupported("VulkanPipeline: 描述符 set=" + std::to_string(s.set) +
                                 " 暂不支持（本轮只有 set=0）");
    }
    // stage 位直接取槽位声明：移动端驱动会把不可见阶段的 binding 从常量表里剔掉，
    // 全给 V|F 等于替 shader 多声明了一份可见性。
    VkDescriptorType dtype = VK_DESCRIPTOR_TYPE_MAX_ENUM;
    switch (s.kind) {
      case resources::DescriptorKind::Texture2D:
      case resources::DescriptorKind::Cube:
        dtype = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        break;
      case resources::DescriptorKind::StorageBuffer:
        dtype = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        break;
      case resources::DescriptorKind::UniformBuffer:
        // t26: 参数的 ConstantBuffer<T>(用户裁定 #3 —— 参数类禁止放 push constant)。
        dtype = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
        break;
    }
    if (dtype == VK_DESCRIPTOR_TYPE_MAX_ENUM) {
      return Status::Invalid("VulkanPipeline: 槽位种类 " +
                             std::to_string(static_cast<int>(s.kind)) +
                             " 没有对应的描述符类型");
    }
    VkDescriptorSetLayoutBinding b{};
    b.binding = s.binding;
    b.descriptorType = dtype;
    b.descriptorCount = s.count;  // ★ 数组长度,不是恒 1(见上面 07991 的说明)
    b.stageFlags = s.stage_mask;
    b.pImmutableSamplers = nullptr;  // 采样器运行期通过 bind_sampled_texture 写
    // 同号 binding 上被**多个阶段用不同类型**声明 → 这条 binding 必须是
    // MUTABLE_EXT，否则 07990（描述符类型不符）且建管线仍返回成功。
    // 类型集合来自反射（backend 的反射合并把各阶段的类型都记了下来），
    // 顺序固定成 UBO/SSBO/采样器三种，保证描述符池与校验口径一致。
    for (const auto& kv : ctx_.mutable_slots) {
      if (kv.first != s.binding) continue;
      std::vector<VkDescriptorType> types = kv.second;
      // mutable 列表里至少要两种类型才有意义；一种时走普通布局。
      if (types.size() < 2) break;
      b.descriptorType = VK_DESCRIPTOR_TYPE_MUTABLE_EXT;
      // 池子要为这条 binding 的每种类型各留一份，所以 descriptorCount 保持
      // 数组长度，但池里按 types.size() 倍计（见下面的 sampler/storage/uniform 统计）。
      mutable_types.push_back(std::move(types));
      break;
    }
    bindings.push_back(b);
    if (s.binding > max_binding) max_binding = s.binding;
  }

  // MUTABLE 列表：pMutableDescriptorTypeLists[i] 与 bindings[i] 一一对应，
  // 非 mutable 的那几行给 {0, nullptr}。
  std::vector<VkMutableDescriptorTypeListEXT> mut_lists(bindings.size());
  {
    std::size_t mi = 0;
    for (std::size_t i = 0; i < bindings.size(); ++i) {
      mut_lists[i].descriptorTypeCount = 0;
      mut_lists[i].pDescriptorTypes = nullptr;
      if (bindings[i].descriptorType != VK_DESCRIPTOR_TYPE_MUTABLE_EXT) continue;
      if (mi >= mutable_types.size()) {
        return Status::Invalid("VulkanPipeline::create_descriptor_objects: mutable 类型表长度不符");
      }
      mut_lists[i].descriptorTypeCount = static_cast<u32>(mutable_types[mi].size());
      mut_lists[i].pDescriptorTypes = mutable_types[mi].data();
      ++mi;
    }
    if (mi != mutable_types.size()) {
      return Status::Invalid("VulkanPipeline::create_descriptor_objects: mutable 类型表长度不符");
    }
  }
  VkMutableDescriptorTypeCreateInfoEXT mut_ci{};
  mut_ci.sType = VK_STRUCTURE_TYPE_MUTABLE_DESCRIPTOR_TYPE_CREATE_INFO_EXT;
  mut_ci.mutableDescriptorTypeListCount = static_cast<u32>(mut_lists.size());
  mut_ci.pMutableDescriptorTypeLists = mut_lists.empty() ? nullptr : mut_lists.data();

  VkDescriptorSetLayoutCreateInfo slci{};
  slci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
  // VK_EXT_mutable_descriptor_type 没有专属的 layout-create 标志位：
  // 只要 pNext 里挂了 VkMutableDescriptorTypeCreateInfoEXT、binding 类型写
  // MUTABLE_EXT 就够了（扩展规范 "New Descriptor Set Layout Create Info"）。
  slci.flags = 0;
  // ★ 只在**真的有** MUTABLE binding 时挂 pNext。
  //
  //   VUID-VkDescriptorSetLayoutCreateInfo-pNext-09458：descriptionIndexCount /
  //   类型列表只在 pNext 挂着 VkMutableDescriptorTypeCreateInfoEXT 时才合法；
  //   反过来，挂着它而 bindingCount 里没有 MUTABLE 类型的 binding 也会报一条
  //   错误（"mutableDescriptorTypeListCount is not equal to the number of
  //   bindings with VK_DESCRIPTOR_TYPE_MUTABLE_EXT"）。
  //   所以判据必须是"本管线真的建了 MUTABLE binding"，不是"类型表非空"。
  const bool has_mutable_binding = !mutable_types.empty();
  slci.pNext = has_mutable_binding ? &mut_ci : nullptr;
  slci.bindingCount = static_cast<u32>(bindings.size());
  slci.pBindings = bindings.data();
  VkResult r = vkCreateDescriptorSetLayout(ctx_.device, &slci, nullptr, &set_layouts_);
  if (r != VK_SUCCESS) {
    set_layouts_ = VK_NULL_HANDLE;
    return Status::InitFailed(fmt_err("vkCreateDescriptorSetLayout", r));
  }

  // 2) pool：一个 layout、一个 set；**每种描述符类型各一行**，数量 = 该类型
  //    在 layout 里的元素数。只报采样器那一行时，SSBO 槽位无处分配 ——
  //    vkAllocateDescriptorSets 返回 VK_ERROR_OUT_OF_POOL_MEMORY，报错看起来
  //    像是"池太小"，而实际是池里根本没有那个类型。
  u32 sampler_elements = 0;
  u32 storage_elements = 0;
  u32 uniform_elements = 0;
  VkDescriptorPoolSize pss_ext[8]{};
  u32 ps_ext_count = 0;
  for (const VkDescriptorSetLayoutBinding& b : bindings) {
    if (b.descriptorType == VK_DESCRIPTOR_TYPE_MUTABLE_EXT) {
      // MUTABLE 的池子按**每种候选类型各一行**申请，
      // 且这一行不计入下面三类（三类只统计普通 binding 的元素数）。
      for (const std::vector<VkDescriptorType>& types : mutable_types) {
        for (VkDescriptorType t : types) {
          if (ps_ext_count >= 8) break;
          VkDescriptorPoolSize& ps = pss_ext[ps_ext_count];
          ps.type = t;
          ps.descriptorCount = b.descriptorCount;
          ++ps_ext_count;
        }
        break;  // mutable_types 与 MUTABLE binding 一一对应，见上面的校验
      }
      continue;
    }
    if (b.descriptorType == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER) {
      storage_elements += b.descriptorCount;
    } else if (b.descriptorType == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER) {
      uniform_elements += b.descriptorCount;
    } else {
      sampler_elements += b.descriptorCount;
    }
  }
  VkDescriptorPoolSize pss[3]{};
  u32 ps_count = 0;
  if (sampler_elements != 0) {
    pss[ps_count].type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    pss[ps_count].descriptorCount = sampler_elements;
    ++ps_count;
  }
  if (storage_elements != 0) {
    pss[ps_count].type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    pss[ps_count].descriptorCount = storage_elements;
    ++ps_count;
  }
  if (uniform_elements != 0) {
    pss[ps_count].type = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
    pss[ps_count].descriptorCount = uniform_elements;
    ++ps_count;
  }
  // MUTABLE binding 的候选类型行接在后面（每种类型一行），与普通三类同一口径。
  VkDescriptorPoolSize pss_all[3 + 8]{};
  u32 ps_all = 0;
  for (u32 i = 0; i < ps_count; ++i) {
    pss_all[ps_all++] = pss[i];
  }
  for (u32 i = 0; i < ps_ext_count; ++i) {
    bool merged = false;
    for (u32 j = 0; j < ps_all; ++j) {
      if (pss_all[j].type != pss_ext[i].type) continue;
      pss_all[j].descriptorCount += pss_ext[i].descriptorCount;
      merged = true;
      break;
    }
    if (!merged) pss_all[ps_all++] = pss_ext[i];
  }
  // ★ 池里还必须有一行 **VK_DESCRIPTOR_TYPE_MUTABLE_EXT**。
  //
  //   上面那几行候选类型描述的是"一枚 MUTABLE 元素可以装成哪些类型"，而
  //   vkAllocateDescriptorSets 是**按 layout 里那条 binding 的类型**去池里要的 ——
  //   那条 binding 的类型就是 MUTABLE_EXT。池里没有这一行时校验层报
  //     "pSetLayouts[0] binding 0 was created with VK_DESCRIPTOR_TYPE_MUTABLE_EXT
  //      but VkDescriptorPool ... was not created with any
  //      VkDescriptorPoolSize::type with VK_DESCRIPTOR_TYPE_MUTABLE_EXT"
  //   并且分配失败（主维护 1 下驱动返回 OUT_OF_POOL_MEMORY，"某些实现不会"）。
  //   曾经这里只加候选类型行，症状就是 pbr 程序的描述符集根本分配不出来。
  {
    VkDescriptorPoolSize ps_mut{};
    ps_mut.type = VK_DESCRIPTOR_TYPE_MUTABLE_EXT;
    ps_mut.descriptorCount = 0;
    for (const VkDescriptorSetLayoutBinding& b : bindings) {
      if (b.descriptorType == VK_DESCRIPTOR_TYPE_MUTABLE_EXT) {
        ps_mut.descriptorCount += b.descriptorCount;
      }
    }
    if (ps_mut.descriptorCount != 0 && ps_all < (3 + 8)) {
      bool merged = false;
      for (u32 j = 0; j < ps_all; ++j) {
        if (pss_all[j].type != VK_DESCRIPTOR_TYPE_MUTABLE_EXT) continue;
        pss_all[j].descriptorCount += ps_mut.descriptorCount;
        merged = true;
        break;
      }
      if (!merged) pss_all[ps_all++] = ps_mut;
    }
  }
  // ★ t15:池与集按 in-flight 槽位建 **N 份**,不是 1 份。
  //
  //   一份复用的症状:第 f 帧提交后 GPU 可能还在读这一份 set(提交是异步的,
  //   见 vulkan_device_frame.cpp),第 f+1 帧录制时 vkUpdateDescriptorSets 把它
  //   改写 —— 校验层不报,画面"偶发一帧串色",属于纯未定义行为。
  //   池的 descriptorCount 也必须 × N:池里没有那么多元素时
  //   vkAllocateDescriptorSets 返回 VK_ERROR_OUT_OF_POOL_MEMORY,而那条错误读起来
  //   像是"池太小",实际是"你建了 N 份集却只申请了 1 份的量"。
  const u32 ring = resolve_descriptor_ring_slots();
  for (u32 i = 0; i < ps_all; ++i) {
    pss_all[i].descriptorCount *= ring;
  }
  VkDescriptorPoolCreateInfo dpci{};
  dpci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
  dpci.maxSets = ring;
  dpci.poolSizeCount = ps_all;
  dpci.pPoolSizes = pss_all;
  r = vkCreateDescriptorPool(ctx_.device, &dpci, nullptr, &desc_pool_);
  if (r != VK_SUCCESS) {
    desc_pool_ = VK_NULL_HANDLE;
    return Status::InitFailed(fmt_err("vkCreateDescriptorPool", r));
  }

  // 3) set:按槽位数各分配一份。同一份 layout 重复 ring 次。
  std::vector<VkDescriptorSetLayout> layouts(ring, set_layouts_);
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
  return Status::Ok_();
}

bool VulkanPipeline::descriptor_slot_held(u32 slot) const {
  if (!has_ctx_ || ctx_.device == VK_NULL_HANDLE) return false;
  VulkanSyncCore* core = VulkanSyncRegistry::find(ctx_.device);
  if (core == nullptr || !core->ready()) return false;
  if (slot >= core->slot_count()) return false;
  return core->slot(slot).holds_gpu_data;
}

// t35:探一次"这一槽是否已经不持有 GPU 数据",并把陈腐标记就地清掉。
//
// 只有三种情况返回 true,而且都不做长等待:
//   - 没有同步核心(纯软件态):本就没有异步提交,谈不上持有;
//   - 该槽没有 fence:它从没提交过,自然没东西在读它;
//   - vkGetFenceStatus 已经 signaled:上一轮提交在 GPU 侧早就跑完了。
// VK_NOT_READY 一律返回 false —— 那是"真的还在跑",调用方必须换一份写。
bool VulkanPipeline::try_confirm_slot_released(u32 slot) {
  if (!has_ctx_ || ctx_.device == VK_NULL_HANDLE) return true;
  VulkanSyncCore* core = VulkanSyncRegistry::find(ctx_.device);
  if (core == nullptr || !core->ready()) return true;
  if (slot >= core->slot_count()) return false;
  FrameSlot& s = core->slot(slot);
  if (s.in_flight == VK_NULL_HANDLE) {
    s.holds_gpu_data = false;
    return true;
  }
  const VkResult r = vkGetFenceStatus(ctx_.device, s.in_flight);
  if (r == VK_SUCCESS) {
    // 与 wait_slot_fence 同一条规则:该槽的 fence 已信号 ⇒ 它不再持有任何
    // GPU 侧数据(见 vulkan_sync_core.cpp 里"漏清一处"的那段说明)。
    s.holds_gpu_data = false;
    return true;
  }
  return false;
}

// 描述符环的槽位数 N —— **取自设备的真源**,不新起常量。
//
// 为什么要在这里解析而不是让调用方传进来:管线的构造点有两处(公共
// create_pipeline / 设备内部的 create_pipeline_for_shape),都只有 VulkanContext,
// 拿不到 IRenderDevice。而 VulkanContext 里没有设备指针;能给出 N 的唯一真源是
// 该设备登记的 VulkanSyncCore(N = 槽位数 = DeviceDesc::in_flight_frames,
// 见 VulkanRenderDevice::init 里 sync_core_->init(..., desc.in_flight_frames))。
//
// 解析不到(设备未就绪 / ctx 来自纯软件态)时返回 1:此时根本不会有异步提交,
// "1 份"是正确的;而一旦有异步提交,ring 必然 >= 2,不需要也不允许在这里猜。
u32 VulkanPipeline::resolve_descriptor_ring_slots() const {
  if (!has_ctx_ || ctx_.device == VK_NULL_HANDLE) return 1u;
  VulkanSyncCore* core = VulkanSyncRegistry::find(ctx_.device);
  if (core == nullptr || !core->ready()) return 1u;
  const u32 n = core->slot_count();
  return n == 0 ? 1u : n;
}

Status VulkanPipeline::write_sampled_texture(u32 slot, VkImageView view, VkSampler sampler,
                                             bool cube_compatible, u32 ring_slot) {
  if (set_layouts_ == VK_NULL_HANDLE || desc_sets_.empty()) {
    return Status::Invalid("VulkanPipeline::write_sampled_texture: 该管线未声明任何采样纹理"
                           "(descriptorSlots 与 sampled_texture_slots 都为空)");
  }
  if (view == VK_NULL_HANDLE || sampler == VK_NULL_HANDLE) {
    return Status::Invalid("VulkanPipeline::write_sampled_texture: view/sampler 为空");
  }

  // ---- t15:写入前的一致性断言(违反 ⇒ fail-loud,绝不静默覆盖)----
  //
  // ① ring_slot 必须落在本管线实际分配的份数内。
  //
  //    这是本函数**唯一**能给出的"这一份 set 是不是在飞帧持有的"判断点:
  //    真正"仍在被 GPU 使用"的状态只有槽位 fence 知道,而本函数在录制期被调用,
  //    此刻一个槽位 fence 都还没 signal。所以判据取"调用方给的槽位号是否合法" ——
  //    调用方若把**上一帧**的槽位号带过来(典型 bug:缓存了 slot 却没刷新),
  //    或者把 set 夹到 0 号(改造前的旧行为),都会在这里被拦下。
  //
  //    绝不夹到 0:夹到 0 = 让 N 帧同时写同一份 set,正是要修的 bug 形态,
  //    而且它会静默成功(校验层对"重复写同一 set"不报错)。
  if (ring_slot >= desc_sets_.size()) {
    ++desc_write_failures_;
    return Status::Invalid(
        "VulkanPipeline::write_sampled_texture: 描述符集槽位 " + std::to_string(ring_slot) +
        " 越界(本管线按 in-flight 分了 " + std::to_string(desc_sets_.size()) +
        " 份;不夹到 0 号 —— 那会让在飞的多帧同时改写同一份 set)");
  }
  // ② 目标那一份**不能被在飞帧持有**。
  //
  //    这是"最后一道闸":写入一份仍有 GPU 在执行的 set 是未定义行为,而校验层
  //    对它完全不报。判据来自 VulkanSyncCore 的 FrameSlot::holds_gpu_data
  //    (提交置 true、该槽 fence 确认后清 false),不是靠猜测。
  if (descriptor_slot_held(ring_slot)) {
    ++desc_write_failures_;
    return Status::Invalid(
        "VulkanPipeline::write_sampled_texture: 第 " + std::to_string(ring_slot) +
        " 份描述符集仍在被在飞帧持有(该槽已提交、fence 尚未确认)—— 改写它就是"
        "让 GPU 读到正在被 CPU 覆盖的描述符。此处的正确做法是等该槽自然推进到"
        "下一轮,绝不能靠 vkDeviceWaitIdle");
  }
  VkDescriptorSet target_set = desc_sets_[ring_slot];
  if (target_set == VK_NULL_HANDLE) {
    ++desc_write_failures_;
    return Status::Invalid("VulkanPipeline::write_sampled_texture: 第 " +
                           std::to_string(ring_slot) + " 份描述符集为空(分配失败?)");
  }

  // 两套模型的唯一真相：descriptor_slots_ 是否为空（由 init() 填好）。
  //
  //   旧模型（sampled_texture_slots > 0，desc().descriptorSlots 为空）：
  //     `slot` 是**数组下标** → dstBinding 恒 0、dstArrayElement = slot;
  //   新模型（descriptorSlots 非空）：
  //     `slot` 是**binding 号** → dstBinding = slot、dstArrayElement 恒 0。
  //
  // 判据用 `desc().descriptorSlots.empty()` 而不是"descriptor_slots_ 里有几个",
  // 因为 init() 会把旧模型也合成进 descriptor_slots_，两份表非空这件事
  // 区分不出模型。
  const bool legacy = desc_.descriptorSlots.empty();
  VkWriteDescriptorSet w{};
  w.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
  w.dstSet = target_set;

  if (legacy) {
    if (slot >= desc_.sampled_texture_slots) {
      return Status::Invalid("VulkanPipeline::write_sampled_texture: slot " +
                             std::to_string(slot) + " 瓒婄晫(澹版槑浜?" +
                             std::to_string(desc_.sampled_texture_slots) + " 个");
    }
    w.dstBinding = 0;          // 单 binding，array 内按 slot 定位
    w.dstArrayElement = slot;  // → slot 即 array 下标
  } else {
    // 新模型：slot 是 binding 号，必须在表里真的声明过。写一个没声明的 binding
    // 在 Vulkan 里是校验层 ERROR（VUID-VkWriteDescriptorSet-dstBinding-00315），
    // 校验层关掉时是未定义行为 —— 所以这里 fail-loud，不靠驱动兜底。
    const resources::DescriptorSlot* ds = descriptor_slot(slot);
    if (ds == nullptr) {
      return Status::Invalid("VulkanPipeline::write_sampled_texture: binding " +
                             std::to_string(slot) +
                             " 未在 descriptorSlots 里声明（写未声明的 binding 是"
                             "VUID-VkWriteDescriptorSet-dstBinding-00315");
    }
    if (ds->kind == resources::DescriptorKind::StorageBuffer) {
      return Status::Invalid(
          "VulkanPipeline::write_sampled_texture: binding " + std::to_string(slot) +
          " 声明为 StorageBuffer，不能用采样纹理入口写它"
          "(写进去的描述符类型与 layout 不符 = VUID-VkWriteDescriptorSet-descriptorType-00324)");
    }
    // 绑的东西必须与声明的 DescriptorKind 一致。
    // 把 samplerCube 绑到 Texture2D 槽（或反之）驱动不会报错，只会采样出垃圾,
    // 而"画面脏"最难反推到"绑错类型"。判据：cube 槽必须带 cube_compatible,
    // 2D 槽必须不带（带了说明调用方把它当 cube 用，两边认知已经分叉）。
    const bool is_cube = ds->kind == resources::DescriptorKind::Cube;
    if (is_cube && !cube_compatible) {
      return Status::Invalid(
          "VulkanPipeline::write_sampled_texture: binding " + std::to_string(slot) +
          " 声明为 Cube，但传入的采样器没有 CUBE_COMPATIBLE 位(见 backend::cube_sampler_for)");
    }
    if (!is_cube && cube_compatible) {
      return Status::Invalid("VulkanPipeline::write_sampled_texture: binding " +
                             std::to_string(slot) +
                             " 声明为 Texture2D，却按 Cube 绑定（立方体采样器不能塞进 2D 槽）");
    }
    w.dstBinding = slot;       // → slot 即 binding 号
    w.dstArrayElement = 0;     // 每个 binding 的 descriptorCount 都是 1
  }

  // 立方体贴图：view 是 VIEW_TYPE_CUBE，描述符里的 VkSampler 必须带
  // CUBE_COMPATIBLE 位。由 command list 在 cube 绑定时传入这样的采样器
  // (见 VulkanCommandList::bind_sampled_texture 的 cube 分支)。
  // 这里只做**事后校验**：不带该位就明确报错，而不是让驱动给出未定义采样结果。
  if (cube_compatible && sampler == VK_NULL_HANDLE) {
    return Status::Invalid(
        "VulkanPipeline::write_sampled_texture: 立方体贴图必须传入带 "
        "CUBE_COMPATIBLE 位的采样器(见 backend::cube_sampler_for)");
  }

  VkDescriptorImageInfo ii{};
  ii.sampler = sampler;
  ii.imageView = view;
  ii.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

  w.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
  // 同号 binding 被多阶段用不同类型声明时，layout 里那条是 MUTABLE_EXT；
  // 写描述符时必须报 MUTABLE_EXT 本身（VUID-VkWriteDescriptorSet-descriptorType-00324）。
  if (mutable_binding(slot)) w.descriptorType = VK_DESCRIPTOR_TYPE_MUTABLE_EXT;
  w.descriptorCount = 1;
  w.pImageInfo = &ii;
  vkUpdateDescriptorSets(ctx_.device, 1, &w, 0, nullptr);
  // 探针:记下"这次写落在哪一份"。测试用它证明 N 帧各自写自己那份,
  // 而不是靠"画面看起来对"这种假绿。
  last_written_slot_ = static_cast<std::int32_t>(ring_slot);
  return Status::Ok_();
}

u32 VulkanPipeline::uniform_block_bytes(u32 binding) const {
  const resources::DescriptorSlot* ds = descriptor_slot(binding);
  if (ds == nullptr) return 0;
  if (ds->kind != resources::DescriptorKind::UniformBuffer) return 0;
  // 块大小来自反射(DescriptorSlot::uniform_block_bytes,由 make_descriptor_slots 填入)。
  return ds->uniform_block_bytes;
}

Status VulkanPipeline::write_uniform_buffer(u32 slot, VkBuffer buffer, std::uint64_t data_offset,
                                            std::uint64_t bytes_used, u32 ring_slot) {
  if (set_layouts_ == VK_NULL_HANDLE || desc_sets_.empty()) {
    return Status::Invalid(
        "VulkanPipeline::write_uniform_buffer: 该管线没有任何描述符槽位(descriptorSlots 为空)");
  }
  if (buffer == VK_NULL_HANDLE) {
    return Status::Invalid("VulkanPipeline::write_uniform_buffer: VkBuffer 为空");
  }
  // ---- 与 write_sampled_texture 逐条对齐的 t15 槽位闸 ----
  //
  // 两条独立理由,任何一条都不许夹到 0:
  //   ① 越界 = 调用方带着上一帧的槽位号 / 或管线只建了 1 份 —— 夹到 0 会让在飞的
  //      N 帧同时改写同一份 set,这正是 t15 修的"偶发一帧串色"。
  //   ② 该槽仍被在飞帧持有 = 改写一份 GPU 正在读的描述符,校验层完全不报。
  if (ring_slot >= desc_sets_.size()) {
    ++desc_write_failures_;
    return Status::Invalid("VulkanPipeline::write_uniform_buffer: 描述符集槽位 " +
                           std::to_string(ring_slot) + " 越界(本管线按 in-flight 分了 " +
                           std::to_string(desc_sets_.size()) + " 份;不夹到 0 号)");
  }
  if (descriptor_slot_held(ring_slot)) {
    ++desc_write_failures_;
    return Status::Invalid("VulkanPipeline::write_uniform_buffer: 第 " +
                           std::to_string(ring_slot) +
                           " 份描述符集仍在被在飞帧持有(fence 尚未确认)");
  }
  VkDescriptorSet target_set = desc_sets_[ring_slot];
  if (target_set == VK_NULL_HANDLE) {
    ++desc_write_failures_;
    return Status::Invalid("VulkanPipeline::write_uniform_buffer: 第 " + std::to_string(ring_slot) +
                           " 份描述符集为空(分配失败?)");
  }

  // slot 是 binding 号:uniform buffer 只在命名槽位表模型下成立(旧模型的合成槽位
  // 全是 Texture2D),所以这里不做 legacy 分支。
  const resources::DescriptorSlot* ds = descriptor_slot(slot);
  if (ds == nullptr) {
    return Status::Invalid("VulkanPipeline::write_uniform_buffer: binding " +
                           std::to_string(slot) + " 没有在本管线声明过");
  }
  if (ds->kind != resources::DescriptorKind::UniformBuffer) {
    return Status::Invalid(
        "VulkanPipeline::write_uniform_buffer: binding " + std::to_string(slot) + " 声明为 " +
        std::to_string(static_cast<int>(ds->kind)) +
        "(非 UniformBuffer),用缓冲写它 = VUID-VkWriteDescriptorSet-descriptorType-00324"
        "(描述符类型与 layout 不符)");
  }

  // ---- 偏移对齐:Vulkan 规范要求 (offset % minUniformBufferOffsetAlignment) == 0 ----
  //
  // 这条**必须**在写描述符之前拦:违反时是校验层 ERROR,而某些驱动照样接受、
  // 读出来的却是错位的常数 —— 表现为"模型位置错了半格",无从反推。
  //
  // 注意这里**不允许**用"无条件取整"来容错:静默把 100 改成 0 等于把调用方的 bug
  // 变成一次错误的正确渲染,比崩溃更难查。
  const u64 min_align = ctx_.props.limits.minUniformBufferOffsetAlignment;
  if (min_align != 0 && (data_offset % min_align) != 0) {
    return Status::Invalid("VulkanPipeline::write_uniform_buffer: offset " +
                           std::to_string(data_offset) + " 不是 minUniformBufferOffsetAlignment(" +
                           std::to_string(min_align) + ") 的整数倍");
  }

  // ---- range 下限:>= 着色器块大小 ----
  //
  // 小于块大小时着色器读越界部分是**未定义值**,而这不是"崩溃"而是"颜色/位置不对",
  // 最难从画面反推 —— 所以硬失败并带上两个数字。
  // bytes_used == 0 表示"整块 buffer",形状上无害,但块大小仍要能容纳得下。
  const u64 block_bytes = ds->uniform_block_bytes;
  if (block_bytes != 0) {
    if (bytes_used == 0) {
      return Status::Invalid(
          "VulkanPipeline::write_uniform_buffer: binding " + std::to_string(slot) +
          " 的着色器块有 " + std::to_string(block_bytes) +
          " 字节,但 range 传 0(整块)—— 必须在描述符里写明 range,"
          "VK_WHOLE_SIZE 会让着色器块下限失去约束");
    }
    if (bytes_used < block_bytes) {
      return Status::Invalid("VulkanPipeline::write_uniform_buffer: binding " +
                             std::to_string(slot) + " 的 range " + std::to_string(bytes_used) +
                             " 字节 < 着色器块 " + std::to_string(block_bytes) +
                             " 字节 —— 着色器读到块尾之外是未定义值(画面只是颜色不对,不报错)");
    }
  }

  VkDescriptorBufferInfo dbi{};
  dbi.buffer = buffer;
  dbi.offset = static_cast<VkDeviceSize>(data_offset);
  dbi.range = static_cast<VkDeviceSize>(bytes_used);

  VkWriteDescriptorSet w{};
  w.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
  w.dstSet = target_set;
  w.dstBinding = slot;

  VkDescriptorType want_type = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
  // t26 变异证明用:把 uniform 写成 storage(类型不匹配)→ 对照见测试。
  if (uniform_write_uses_storage_type_) {
    want_type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
  }
  // MUTABLE binding：写入时也报 MUTABLE_EXT，由 pBufferInfo 决定实际是 UBO。
  if (mutable_binding(slot)) want_type = VK_DESCRIPTOR_TYPE_MUTABLE_EXT;
  w.dstArrayElement = 0;
  w.descriptorType = want_type;
  w.descriptorCount = 1;
  w.pBufferInfo = &dbi;
  vkUpdateDescriptorSets(ctx_.device, 1, &w, 0, nullptr);
  last_written_slot_ = static_cast<std::int32_t>(ring_slot);
  return Status::Ok_();
}

void VulkanPipeline::mark_descriptor_slot_submitted(u32 slot) {
  if (!has_ctx_ || ctx_.device == VK_NULL_HANDLE) return;
  VulkanSyncCore* core = VulkanSyncRegistry::find(ctx_.device);
  if (core == nullptr || !core->ready()) return;
  if (slot >= core->slot_count()) return;
  core->slot(slot).holds_gpu_data = true;
}

const resources::DescriptorSlot* VulkanPipeline::descriptor_slot(u32 binding) const {
  // 用 find_descriptor_slot_in_set 而不是自己遍历 binding：那张表带 set,
  // 只按 binding 遍历会在出现 set1.b0 时随机命中先出现的那个（descriptor.h 里
  // 点名的坑）。索引一致性靠"查表函数只有一个"来保证，不靠两处算法恰好相同。
  if (descriptor_slots_.empty()) return nullptr;
  return resources::find_descriptor_slot_in_set(descriptor_slots_, /*set=*/0, binding);
}

bool VulkanPipeline::mutable_binding(u32 binding) const {
  for (const auto& kv : ctx_.mutable_slots) {
    if (kv.first == binding && kv.second.size() >= 2) return true;
  }
  return false;
}

// ---------------------------------------------------------------- init

Status VulkanPipeline::init() {
  if (desc_.samples == 0) desc_.samples = 1;
  if (shape_.samples == 0) shape_.samples = desc_.samples;
  if (!desc_.compute) shape_.samples = desc_.samples;

  // 纯软件态无从探测设备上限，按 128 / "不限制采样数" 校验 —— 参数级错误照样拦。
  const u32 max_pc = has_ctx_ ? ctx_.props.limits.maxPushConstantsSize : kDefaultMaxPushConstants;
  const u32 sample_mask = 0;
  Status s = validate(desc_, max_pc, sample_mask);
  if (!s.ok()) return s;

  effective_depth_ = desc_.depth;
  push_constant_bytes_ = desc_.push_constant_bytes;
  // push range 的 stageFlags：**哪个阶段真的声明了 push 块，就只给哪个阶段**。
  //
  // 曾经这里无条件写 Vertex|Fragment。那是个"看起来很稳"的写法，实际是 46 条
  // VUID-vkCmdPushConstants-offset-01796 的根因：layout 声明了 FRAGMENT 位的
  // [0,64) 区间，而引擎只对 VERTEX 推 128B / 只对 FRAGMENT 推 64B,
  // 于是"声明了却没人推"的那一位成了悬空区间，校验层逐帧报错。
  //
  // 扩大 range 是治不了它的（那只会把悬空位从一位变成两位），唯一正确的语义是
  // "谁声明谁拥有"。数据来源是反射表：每个入口各自声明自己的 push 块尺寸与
  // stage_flags（入口级契约，见 CONVENTIONS 第四节），把本管线所有阶段的
  // **声明了非空 push 块**的 stage 位或起来即可。
  push_stage_mask_ = 0;
  for (const ShaderModule& m : desc_.stages) {
    const char* entry = m.entry_point;
    if (entry == nullptr || entry[0] == '\0') continue;  // validate() 宸叉嫤杩?
    auto push = reflect::find_push_constants_by_entry(entry);
    if (!push.ok()) continue;  // 同上，validate() 已拦
    if (push.value()->size_bytes == 0) continue;  // 该阶段没有 push 块 → 不该有这一位
    push_stage_mask_ |= stage_bit(m.stage);
  }
  // 兜底：管线声明了 push 字节数，但所有阶段反射出的块都是 0。
  //
  // 这种组合在 Vulkan 上是自相矛盾的：range 的 stageFlags **不能为 0**
  // （VUID-VkPushConstantRange-stageFlags-requiredbitmask，实测校验层直接报
  // "stageFlags is zero" 并让 vkCreatePipelineLayout 失败）。成因有两种：
  //   · 管线用的是非反射来源的模块（软状态 / 自造 SPIR-V），反射表里查不到；
  //   · 调用方声明了 push_constant_bytes 但实际上没有任何 shader 用 push。
  // 这里**不静默建布局**，也不偷偷扩成 V|F：前者会让 range 不合规，
  // 后者正是 01796/01795 反复出问题的那个"多声明一位"的老毛病。
  // 只有"确实声明了字节数却没有主"才需要保留历史行为（Vertex|Fragment）,
  // 并大声记一条，让人能定位到是哪个入口没在反射表里。
  // 【V|F 退回分支已删除，不要再加回来】
  //
  // 这里曾经是：push_stage_mask_ == 0 且 desc_.push_constant_bytes > 0 时，
  // 把 stageFlags 退回 Vertex|Fragment 并打一条警告。理由是"给非反射来源的模块留活路"。
  // 代价是声明了一段**没人拥有**的 [0,N) range，而引擎只对其中某些阶段推数据 ——
  // 那些"声明了却没人推"的位，正是 VUID-vkCmdPushConstants-offset-01796 的病根。
  //
  // 反射成为唯一权威之后，"bytes>0 但各阶段反射块全为 0"没有任何合法成因：
  //   * 反射表查不到该入口 → validate() 早已以 Invalid 拦下（见上面的 push 契约检查）；
  //   * 调用方多写了字节数   → 那本来就是调用方错了，该它改，不该这里替它兜。
  // 于是改走下面的路：bytes 归零、pPushConstantRanges 成为 nullptr，
  // 这是唯一不会撒谎的结果，并且大声留痕（不静默降级，见 D8）。
  // 哈希必须覆盖附件形状：同一 desc 在"有深度"与"无深度"的 pass 里是两条不同的
  // VkPipeline；若哈希相同，设备层的管线缓存会串用，命令流也会把两条管线混为一谈。
  hash_ = hash_pipeline_desc_with_shape(desc_, shape_);

  // 生效的描述符槽位表 —— 全后端"这条管线声明了哪些槽位"的**唯一真相**。
  // 两套模型都要落到这里（见 vulkan_pipeline.h:219-222），不能只填新模型：
  //   * 旧模型（sampled_texture_slots > 0）合成 N 个 Texture2D 槽，binding = i;
  //   * 新模型（descriptorSlots 非空）原样拷一份。
  // 这样 `descriptor_slots_.empty()` 就等价于"本管线不声明任何描述符",
  // set layout / pool / write_sampled_texture / descriptor_slot / 鍛戒护灞傜殑
  // descriptor_slot_kind 全部读同一份，不会出现两把尺子对不上。
  descriptor_slots_.clear();
  if (!desc_.descriptorSlots.empty()) {
    descriptor_slots_ = desc_.descriptorSlots;
  } else if (desc_.sampled_texture_slots > 0) {
    descriptor_slots_.reserve(desc_.sampled_texture_slots);
    for (u32 i = 0; i < desc_.sampled_texture_slots; ++i) {
      resources::DescriptorSlot s{};
      s.set = 0;
      s.binding = i;
      s.kind = resources::DescriptorKind::Texture2D;
      s.stage_mask = resources::kDescriptorStageVertex | resources::kDescriptorStageFragment;
      descriptor_slots_.push_back(s);
    }
  }
  // ---------------------------------------------------------------
  // ★ 反射兜底：把「各阶段 .slang 里声明了的描述符」并进上面那张表。
  //
  // 起因是 t34 的 B 项（push constant 全量迁 UBO）：10 个 push 块从
  // `[[vk::push_constant]]` 变成 `[[vk::binding(N,0)]] ConstantBuffer<T>`。
  // 迁移之后，**声明这件事发生在 shader 里**，而 desc_.descriptorSlots 是
  // 调用方另写的一份 —— 两份一旦漂移，vkCreateGraphicsPipelines 依然返回成功，
  // 只有校验层报一条 VUID-VkGraphicsPipelineCreateInfo-layout-07988，运行时
  // 表现为"那块常量读到全 0"（相机不动、画面不亮）。
  //
  // 用户的铁律是「管线跟着 .slang 来，布局跟着 set 走」，所以这里把反射当裁判：
  //   · 调用方声明了、反射里没有  → 保留（可能来自非反射来源的模块，别删别人的）
  //   · 反射里有、调用方没声明    → 补上（这就是 07988 的缺口）
  //   · 两边都有但 kind/count/块大小不一致 → **不替任何一方兜底**，直接 Invalid
  //
  // 补进来的槽位 stage_mask 用反射的 stage_flags；块大小用反射的 std140
  // `block_bytes`（后端拿它做 range 下限校验，填 0 会让防线整段失效）。
  // 只有真去建管线（有设备上下文）时才补：软态路径（`*_Pipeline` 那批
  // 纯逻辑用例）读的就是调用方写下的 desc，补进去会让"调用方声明了什么"
  // 这个事实消失，用例就测不到自己该测的东西。
  if (has_ctx_ && ctx_.device != VK_NULL_HANDLE) {
    // ---- 反射侧：按**阶段**收齐，键是 (set,binding,kind)。
    //
    // 为什么键里必须带 stage：Vulkan 允许同一个 set 的同一个 binding 在不同
    // 阶段是**不同类型**，这正是 t34 B 之后的真实形态 ——
    //     pbrSceneVS: set=0 binding=0 = pbrSceneVSpc  (UNIFORM_BUFFER)
    //     pbrSceneFS: set=0 binding=0 = uIrradiance   (COMBINED_IMAGE_SAMPLER)
    // 两块在各自阶段里读各自的变量，互不干扰。把它当成"冲突"会直接建不出管线。
    //
    // 而**同一阶段**对同一 binding 说两种类型，才是真的自相矛盾。
    struct Want {
      u32 set = 0;
      u32 binding = 0;
      resources::DescriptorKind kind = resources::DescriptorKind::Texture2D;
      u32 count = 1;
      u32 stage_mask = 0;
      u32 block_bytes = 0;
      const char* entry = "";
    };
    std::vector<Want> wants;
    for (const ShaderModule& m : desc_.stages) {
      const char* entry = m.entry_point;
      if (entry == nullptr || entry[0] == '\0') continue;
      auto refl = reflect::find_descriptors_by_entry(entry);
      if (!refl.ok()) return Status(refl.status().code, refl.status().message);
      const u32 my_stage = stage_bit(m.stage);
      for (u32 i = 0; i < refl.value()->binding_count; ++i) {
        const reflect::DescriptorBinding& d = refl.value()->bindings[i];
        const resources::DescriptorKind kind =
            d.descriptor_type == reflect::kUniformBuffer
                ? resources::DescriptorKind::UniformBuffer
                : (d.descriptor_type == reflect::kDescriptorStorageBuffer
                       ? resources::DescriptorKind::StorageBuffer
                       : (d.is_cube ? resources::DescriptorKind::Cube
                                    : resources::DescriptorKind::Texture2D));
        Want* hit = nullptr;
        for (Want& w : wants) {
          if (w.set != d.set || w.binding != d.binding) continue;
          if (w.kind != kind) {
            // 【判定"自相矛盾"必须看**入口**，不能看 stage_mask】
            //
            // stage_mask 在生成期被**模块级并集**过（tools/mb_shader_tool.cpp
            // 的 t26 合并）：同一个 .slang 里只要任一入口在 (set,binding) 上
            // 声明过，其它入口的同号声明也会被并进这一位。于是 PBR 的
            //     pbrSceneVS: set=0/binding=0 = pbrSceneVSpc (UNIFORM_BUFFER)
            //     pbrSceneFS: set=0/binding=0 = uIrradiance  (COMBINED_IMAGE_SAMPLER)
            // 在表里**两条都写着 0x11**，用 stage_mask 判"同阶段"必然把这对
            // 合法的跨阶段异构用法判成矛盾 —— 真机现象是选天空盒时
            // rebuild_pbr_pipelines 失败、UI 报"加载失败"，而 IBL 已算完。
            //
            // 真正自相矛盾的定义是：**同一个入口**在同一 (set,binding) 上
            // 声明了两种类型（同一份 SPIR-V 自己说不清）。不同入口之间的
            // 同号异构由 MUTABLE_EXT 布局表达（见下面的 mutable 登记）。
            if (std::strcmp(w.entry, entry) == 0) {
              return Status::Invalid(
                  std::string("VulkanPipeline: 入口 '") + entry + "' 的 set=" +
                  std::to_string(d.set) + " binding=" + std::to_string(d.binding) +
                  " 在同一入口里被声明成了两种类型（kind " +
                  std::to_string(static_cast<int>(w.kind)) + " vs " +
                  std::to_string(static_cast<int>(kind)) + "）—— 这不是阶段差异，是自相矛盾");
            }
            continue;  // 另一个入口的同号 binding 是**另一个描述符**，各有各的槽位
          }
          // 同 (set,binding,kind)：只在**阶段有交集**时才算条目的延展。
          // 阶段不交集就是两条独立声明，别把它们的 count/块大小拿来互比。
          if ((w.stage_mask & my_stage) == 0) continue;
          hit = &w;
          break;
        }
        if (hit == nullptr) {
          Want w;
          w.set = d.set;
          w.binding = d.binding;
          w.kind = kind;
          w.count = d.count == 0 ? 1u : d.count;
          w.stage_mask = d.stage_flags;
          w.block_bytes = d.block_bytes;
          w.entry = entry;
          wants.push_back(w);
          continue;
        }
        if (hit->count != (d.count == 0 ? 1u : d.count)) {
          return Status::Invalid(std::string("VulkanPipeline: 入口 '") + entry + "' 的 set=" +
                                 std::to_string(d.set) + " binding=" +
                                 std::to_string(d.binding) + " 数组长度在不同阶段不一致");
        }
        if (kind == resources::DescriptorKind::UniformBuffer &&
            hit->block_bytes != d.block_bytes) {
          return Status::Invalid(
              std::string("VulkanPipeline: 入口 '") + entry + "' 的 set=" +
              std::to_string(d.set) + " binding=" + std::to_string(d.binding) +
              " 常量块大小在不同阶段不一致（" + std::to_string(hit->block_bytes) + " vs " +
              std::to_string(d.block_bytes) + "）");
        }
        hit->stage_mask |= d.stage_flags;
      }
    }

    // ---- 与调用方声明对账：按**layout 槽位**（一个 (set,binding) 一条）对，
    //      而不是按单个入口的声明逐条要求 kind 相同。
    //
    // 调用方那份 `descriptorSlots` 是**管线级 layout 视图**：Vulkan 一个
    // (set,binding) 只能有一条 binding，同号 binding 上不同阶段的两种类型
    // 会被折成一条（见 scene_renderer.cpp 的 reflected_pipeline_slots，
    // kind 取 UniformBuffer 优先）。
    //
    // 因此这里**不能**拿另一个入口的 want 去要求调用方同 kind —— 那正是
    // PBR 的合法形态：
    //     pbrSceneVS: set=0 binding=0 = pbrSceneVSpc (UNIFORM_BUFFER)
    //     pbrSceneFS: set=0 binding=0 = uIrradiance  (COMBINED_IMAGE_SAMPLER)
    // 调用方在这一条上只能写一种 kind（UBO），拿 FS 的采样器 want 去比必然
    // 误报"两边不一致"—— 真机现象是选天空盒时 PBR 管线建不出来、UI 报
    // "加载失败"，而 IBL 本身已经算完。
    //
    // 对账口径改为：
    //   · 调用方的 kind 必须是反射在该 (set,binding) 上声明过的**某一种**；
    //   · 与它同 kind 的反射声明逐项比 count / 块大小（同 kind 才是同一个描述符）。
    for (const resources::DescriptorSlot& s : descriptor_slots_) {
      bool binding_seen = false;
      bool kind_seen = false;
      for (const Want& w : wants) {
        if (s.set != w.set || s.binding != w.binding) continue;
        binding_seen = true;
        if (s.kind != w.kind) continue;
        kind_seen = true;
        if (s.count != w.count ||
            (w.kind == resources::DescriptorKind::UniformBuffer &&
             s.uniform_block_bytes != w.block_bytes)) {
          return Status::Invalid(
              std::string("VulkanPipeline: 入口 '") + w.entry + "' 的 set=" +
              std::to_string(w.set) + " binding=" + std::to_string(w.binding) +
              " 在 .slang 反射与 PipelineDesc::descriptorSlots 两边不一致 —— 反射 kind=" +
              std::to_string(static_cast<int>(w.kind)) + " count=" + std::to_string(w.count) +
              " block_bytes=" + std::to_string(w.block_bytes) + "，声明 kind=" +
              std::to_string(static_cast<int>(s.kind)) + " count=" + std::to_string(s.count) +
              " block_bytes=" + std::to_string(s.uniform_block_bytes) +
              "。管线布局跟着 .slang 走，请改 PipelineDesc 那一侧");
        }
      }
      if (binding_seen && !kind_seen) {
        return Status::Invalid(
            std::string("VulkanPipeline: set=") + std::to_string(s.set) +
            " binding=" + std::to_string(s.binding) + " 的 kind=" +
            std::to_string(static_cast<int>(s.kind)) +
            " 在 .slang 反射里没有任何入口声明过（同号 binding 上反射到的是别的类型）"
            " —— 管线布局跟着 .slang 走，请改 PipelineDesc 那一侧");
      }
    }

    // ---- 应用：反射里有、调用方没声明的**补上**；已有的只补块大小与阶段位。
    //
    // 注意 (set,binding) 的**第一个**占位者是 layout 里那条 binding 本身 ——
    // Vulkan 一个 set 里一个 binding 号只能出现一次，所以同一 binding 上
    // 不同阶段的两种类型共用一条 layout binding（descriptorType 取先出现的那个，
    // stageFlags 取并集）。这正是引擎现有实现的形态，也是 07988 不报的原因。
    for (const Want& w : wants) {
      resources::DescriptorSlot* same_binding = nullptr;
      for (resources::DescriptorSlot& s : descriptor_slots_) {
        if (s.set != w.set || s.binding != w.binding) continue;
        same_binding = &s;
        if (s.kind == w.kind) break;
      }
      if (same_binding == nullptr) {
        resources::DescriptorSlot s{};
        s.set = w.set;
        s.binding = w.binding;
        s.kind = w.kind;
        s.stage_mask = w.stage_mask;
        s.count = w.count;
        s.uniform_block_bytes = w.block_bytes;
        descriptor_slots_.push_back(s);
        continue;
      }
      if (same_binding->kind == w.kind) {
        same_binding->stage_mask |= w.stage_mask;
        if (w.kind == resources::DescriptorKind::UniformBuffer) {
          same_binding->uniform_block_bytes = w.block_bytes;
        }
      }
      // kind 不同的同号 binding：layout 里只有一条 binding，它已经由先出现的
      // 那条占位。这里不新增槽位（新增会被 validate_descriptor_slots 拒成重复），
      // 但阶段位必须并进去，否则那一阶段读它时就是 07988。
      same_binding->stage_mask |= w.stage_mask;
    }
    std::string why;
    if (!resources::validate_descriptor_slots(descriptor_slots_, &why)) {
      return Status::Invalid("VulkanPipeline: 反射合并后的描述符槽位表不合法: " + why);
    }

    // ---------------------------------------------------------------
    // ★ t40：A ⊋ B 分叉守卫 —— 「反射补进来的槽位，调用方没写进 B」= 硬失败。
    //
    // 【两张表】A = `descriptor_slots_`（上面刚合并完，**layout 按它建**）；
    //           B = `desc_.descriptorSlots`（**调用方手写**，命令层用它做闸门）。
    //
    // 【为什么必须有这道守卫】上面那段"反射兜底"只往 A 里补，**不补 B**。
    // 补进去的槽位：
    //   · layout 里有 → 校验层认为声明齐全，不会报 07988；
    //   · 命令层眼里不是命名槽位 → `bind_uniform_buffer` / `record_sampled_binding`
    //     一进门就按 B 判，看到的是"这条管线没声明这个 binding"，于是**谁也不绑它**；
    //   · 结果是那块 UBO 读全 0（相机不动 / 材质参数不生效）或那张纹理未定义，
    //     而**所有计数器都正常**：没有 VUID、没有错误返回、帧率照涨。
    // 这是"一个能判红的环节从未执行"的典型 —— 靠人读代码和 review 兜不住，
    // 所以在这里把它变成一次明确的失败。
    //
    // 【为什么不只是 Debug 断言】tools/build.ps1:48 配的是
    // `-DCMAKE_BUILD_TYPE=Release`，`assert()` 在该配置下被 NDEBUG 整条编译掉，
    // 守卫会**静默消失**，而那正是要防的形态。所以这里不写 assert，只是普通
    // 的 `return Status::Invalid(...)`：Debug / Release 走同一条代码路径，
    // 没有 NDEBUG 分支，也没有"仅调试期生效"的开关。
    //
    // 【只覆盖实际要绑定的种类】Texture2D / Cube / StorageBuffer / UniformBuffer
    // 四种都要靠命令层去绑，全部算在内。跳过的只有两种**本来就没有绑定通道**的：
    //   · `count == 0`：占位槽，什么都不绑（validate 已拒，这里只是防御）；
    //   · `stage_mask == 0`：没有任何阶段可见的死声明（validate 已拒）。
    // 换句话说：**凡是不在这个名单里的，都不是"合法不绑"，而是漏了。**
    //
    // 【纯逻辑用例不受影响】整段在 `has_ctx_ && ctx_.device != VK_NULL_HANDLE`
    // 分支内部：无设备态时反射兜底根本不跑，A 与 B 由同一段代码填出来（要么都空，
    // 要么都是调用方那份），A ⊋ B 不可能成立。所以 `*_Pipeline` 那批用例的
    // "调用方声明了什么"判据一字不变。
    // 【为什么"纯老形态管线"要豁免】`descriptorSlots` 与 `sampled_texture_slots`
    // 是**互斥**的两套声明（vulkan_pipeline.cpp:451 会拒掉同时非空）。一条管线若
    // 只写 `sampled_texture_slots = N`（纯老形态、一个名字都不写），就是**明说**
    // "我的描述符按数组下标访问，不走命名槽位表" —— 命令层那时走的是老分支
    // （`vulkan_command.cpp:825-863` 的 `named == false` 路径，按
    // `binding < declared_texture_slots()` 合成结论），本来就不读 B。
    // 补进来的反射槽位在这种管线上**确实绑不上**（`bind_uniform_buffer` 会明确
    // 拒绝，见 `vulkan_command.cpp:1237` 的注释），所以那不是"静默分叉"，
    // 是"这套布局本来就没有这个能力"。把它报成 Invalid 只会让本来正确的老用例变红。
    //
    // 反过来，只要管线**写了任何一条** B（哪怕没写全），它就是在用命名槽位表，
    // 这时漏掉反射声明的槽位才是真分叉 —— 守卫照报。
    const bool pure_legacy = desc_.descriptorSlots.empty() && desc_.sampled_texture_slots > 0;
    if (!pure_legacy) {
      std::vector<const resources::DescriptorSlot*> missing;
      for (const resources::DescriptorSlot& a : descriptor_slots_) {
        // 只关心"真的需要命令层去绑"的槽位（见上）。
        if (a.count == 0 || a.stage_mask == 0) continue;
        if (resources::find_descriptor_slot_in_set(desc_.descriptorSlots, a.set, a.binding) !=
            nullptr) {
          continue;  // B 里有 → 一致，无事
        }
        missing.push_back(&a);
      }
      if (!missing.empty()) {
        const auto kind_name = [](resources::DescriptorKind k) -> const char* {
          switch (k) {
            case resources::DescriptorKind::Texture2D: return "Texture2D";
            case resources::DescriptorKind::Cube: return "Cube";
            case resources::DescriptorKind::StorageBuffer: return "StorageBuffer";
            case resources::DescriptorKind::UniformBuffer: return "UniformBuffer";
          }
          return "?";
        };
        std::string msg =
            "VulkanPipeline: 描述符槽位两张表分叉 —— .slang 反射声明了、layout 也建上了，"
            "但 PipelineDesc::descriptorSlots 里没有（命令层因此永远不会去绑它们）。";
        msg += "缺 " + std::to_string(missing.size()) + " 个槽位：";
        for (std::size_t i = 0; i < missing.size(); ++i) {
          const resources::DescriptorSlot& a = *missing[i];
          if (i != 0) msg += "；";
          msg += "set=" + std::to_string(a.set) + " binding=" + std::to_string(a.binding) +
                 " kind=" + kind_name(a.kind);
          if (a.count != 1) msg += " count=" + std::to_string(a.count);
          if (a.kind == resources::DescriptorKind::UniformBuffer) {
            msg += " block_bytes=" + std::to_string(a.uniform_block_bytes);
          }
        }
        msg +=
            "。后果不是报错而是**静默**：布局里声明齐全，校验层不报 07988；"
            "命令层按 PipelineDesc::descriptorSlots 判，谁也不会绑这些槽，"
            "着色器读到全 0 或未定义值（相机不动 / 参数不生效）。"
            "修法：把这几条写进 PipelineDesc::descriptorSlots，"
            "推荐直接 `d.descriptorSlots = make_descriptor_slots(EntryKey{...}).take()` "
            "让两边同源，而不是手抄一份。";
        return Status::Invalid(msg);
      }
    }

    // ---- 同号 binding 上的"不同类型"要登记成 mutable ----
    //
    // 这一步是本节的收尾：上面把两阶段的两种类型都收进了 wants，但 layout 里
    // 一条 binding 只能有一种 descriptorType。普通类型 = 07990 且建管线仍成功。
    // 登记到 ctx_.mutable_slots 后，create_descriptor_objects 会把那条 binding
    // 声明成 MUTABLE_EXT 并列出候选类型，写入侧报 MUTABLE_EXT。
    //
    // 设备没启用 VK_EXT_mutable_descriptor_type 时**不静默降级**：那种情况下
    // 无论选哪种类型都是错的，只能硬失败并把两边的类型都说出来。
    {
      std::map<u32, std::vector<VkDescriptorType>> by_binding;
      for (const Want& w : wants) {
        VkDescriptorType dt = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        switch (w.kind) {
          case resources::DescriptorKind::UniformBuffer:
            dt = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
            break;
          case resources::DescriptorKind::StorageBuffer:
            dt = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
            break;
          default:
            dt = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
            break;
        }
        std::vector<VkDescriptorType>& v = by_binding[w.binding];
        bool have = false;
        for (VkDescriptorType t : v) {
          if (t == dt) have = true;
        }
        if (!have) v.push_back(dt);
      }
      for (const auto& kv : by_binding) {
        if (kv.second.size() < 2) continue;
        if (!ctx_.mutable_descriptor_type) {
          std::string types;
          for (VkDescriptorType t : kv.second) {
            types += (types.empty() ? "" : " / ") + std::to_string(static_cast<int>(t));
          }
          return Status::InitFailed(
              "VulkanPipeline: set=0 binding=" + std::to_string(kv.first) +
              " 被不同阶段用不同描述符类型声明（" + types +
              "），只能声明成 VK_DESCRIPTOR_TYPE_MUTABLE_EXT，但本设备没有启用 "
              "VK_EXT_mutable_descriptor_type。普通类型必报 07990 且建管线仍返回成功 —— "
              "拒绝以「管线建成了但那个描述符类型不对」的状态继续");
        }
        ctx_.mutable_slots.emplace_back(kv.first, kv.second);
      }
    }

    // ---- 与调用方（以及本设备上其它管线）登记的候选类型对账 ----
    //
    // 同号 binding 的候选类型是**设备级**的事实：VkDescriptorSetLayout 与
    // VkDescriptorPool 都在 VulkanContext 里，ctx_.mutable_slots 一旦登记就是
    // 本设备所有管线共用。所以这里必须双向核对，否则会出现只在
    // vkCreateGraphicsPipelines 里才暴露、而返回值照样是 VK_SUCCESS 的 07990：
    //
    //   · 上下文登记的候选 ⊄ 本管线形态的候选
    //       → 建出来的 layout 是 MUTABLE_EXT，而本管线的 slci 按更窄的类型集建，
    //         校验层照样逐条报 07990；
    //   · 本管线形态的候选 ⊄ 上下文登记的候选
    //       → 建出来的 layout 是普通类型，另一阶段报 07990。
    //
    // 两种都只能硬失败并把两边的类型都说出来。要真正解决得让
    // VkDescriptorSetLayout 变成**每条管线一份**（现在的实现是设备一份），
    // 那是后端结构改动，不在 t34 B 的范围里。
    {
      std::map<u32, std::vector<VkDescriptorType>> mine;
      for (const Want& w : wants) {
        VkDescriptorType dt = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        switch (w.kind) {
          case resources::DescriptorKind::UniformBuffer:
            dt = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
            break;
          case resources::DescriptorKind::StorageBuffer:
            dt = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
            break;
          default:
            dt = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
            break;
        }
        std::vector<VkDescriptorType>& v = mine[w.binding];
        bool have = false;
        for (VkDescriptorType t : v) {
          if (t == dt) have = true;
        }
        if (!have) v.push_back(dt);
      }
      for (const auto& kv : mine) {
        const std::vector<VkDescriptorType>* reg = nullptr;
        for (const auto& r : ctx_.mutable_slots) {
          if (r.first == kv.first) reg = &r.second;
        }
        if (reg == nullptr) continue;  // 本管线这一号不是多类型，也还没登记
        auto has = [](const std::vector<VkDescriptorType>& v, VkDescriptorType t) {
          for (VkDescriptorType x : v) {
            if (x == t) return true;
          }
          return false;
        };
        std::string a, b;
        for (VkDescriptorType t : *reg) a += (a.empty() ? "" : "/") + std::to_string(int(t));
        for (VkDescriptorType t : kv.second) b += (b.empty() ? "" : "/") + std::to_string(int(t));
        bool subset_ab = true, subset_ba = true;
        for (VkDescriptorType t : kv.second) subset_ab = subset_ab && has(*reg, t);
        for (VkDescriptorType t : *reg) subset_ba = subset_ba && has(kv.second, t);
        if (!subset_ab || !subset_ba) {
          return Status::InitFailed(
              "VulkanPipeline: set=0 binding=" + std::to_string(kv.first) +
              " 的候选描述符类型与本设备已登记的 mutable 槽位不一致（本管线 {" + b +
              "} vs 已登记 {" + a +
              "}）。VkDescriptorSetLayout 是设备级的，两套类型集不可能同时满足 —— "
              "任何一侧都会报 07990，而建管线仍返回成功。拒绝以「建成了但类型不对」继续");
        }
      }
    }
  }

  if (!has_ctx_ || ctx_.device == VK_NULL_HANDLE) {
    soft_ready_ = true;
    return Status::Ok_();
  }
  return desc_.compute ? build_compute() : build_graphics();
}

// ---------------------------------------------------------------- 图形管线

Status VulkanPipeline::create_render_pass() {
  // 附件排布与 vulkan_device_frame.cpp 的 create_pass() **必须逐项一致**:
  //   [0]=color, [1]=depth(若有), 最后 color resolve(MSAA 时追加)
  // 设备帧提交会优先复用本函数建的 pass(pass_compatible),两条路径排布不同
  // 会得到两种行为(极难排查)。
  VkAttachmentDescription atts[3] = {};
  std::uint32_t att_count = 0;
  atts[0].format = vk_format_of(shape_.color_format);
  atts[0].samples = to_vk_samples(shape_.samples);
  // ⚠️ 管线**内建** pass 恒用 CLEAR,不按 shape_.clear_* 分支。
  //
  // 2026-11-11 定案(msaa 的 t6 引入、随即回退):
  //   - loadOp 是**附件描述**、创建时固定;`begin_pass` 的 pClearValues 只在
  //     loadOp==CLEAR 的附件上生效。所以"清不清"在管线这一侧根本无法透过 pass 表达。
  //   - 曾经按 shape_.clear_color/clear_depth 选 LOAD,但深度附件的 initialLayout
  //     恒为 UNDEFINED(下面 atts[1].initialLayout),于是
  //     **LOAD + UNDEFINED 杩濆弽 VUID-VkAttachmentDescription-format-06699**:
  //     校验层报错、pass 内容未定义 → L3 场景/挤出体覆盖率变成 0(像素用例全红)。
  //   - 另一个方向(用 clear 标志否决整条 pass 的复用)更糟:会让 L3 所有管线 pass
  //     都不复用,触发 vkCmdDrawIndexed E-02684。fvx 试过一次,已回滚。
  //
  // 结论:内建 pass 恒 CLEAR 建,真正"不清屏"的叠加式 pass 用
  // `vulkan_device_frame.cpp::create_pass()` 按**本次 begin_pass 的实际形状**
  // 新建一张 pass 来表达。这是唯一自洽的分工。
  atts[0].loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
  atts[0].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
  atts[0].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
  atts[0].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
  // 交换链图与离屏图的布局契约不同(2026-11-11 修 vkQueuePresentKHR E-01430):
  //   - 离屏:UNDEFINED → GENERAL(读回路径的约定终态,见 vulkan_target.cpp)
  //   - 交换链:PRESENT_SRC_KHR → PRESENT_SRC_KHR(acquire 拿到的图就在可 present 的布局;
  //     终态若不是 PRESENT_SRC_KHR,vkQueuePresentKHR 会报 "must be in PRESENT_SRC_KHR ...
  //     but is in GENERAL",帧被丢掉,用户看到黑屏/残帧)
  // 以前这里恒写 GENERAL —— 只要交换链路径复用管线自带 pass,present 就必坏。
  if (shape_.from_swapchain) {
    atts[0].initialLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
    atts[0].finalLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
  } else {
    atts[0].initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    atts[0].finalLayout = VK_IMAGE_LAYOUT_GENERAL;
  }
  att_count = 1;
  if (shape_.has_depth) {
    atts[1].format = vk_format_of(shape_.depth_format);
    atts[1].samples = to_vk_samples(shape_.samples);
    atts[1].loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    atts[1].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    atts[1].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    atts[1].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    atts[1].initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    atts[1].finalLayout = VK_IMAGE_LAYOUT_GENERAL;
    att_count = 2;
  }

  // MSAA resolve 附件(断点 B)。没有 pResolveAttachments 时,多重采样颜色
  // 不会降采样成单采样图像,读回拿到的是未定义内容。位置固定在最后,
  // 终态与单采样时的颜色附件一致(finalLayout=GENERAL),读回路径不用分支。
  const bool resolve = shape_.samples > 1;
  std::uint32_t resolve_index = 0;
  if (resolve) {
    resolve_index = att_count;
    atts[resolve_index].format = vk_format_of(shape_.color_format);
    atts[resolve_index].samples = VK_SAMPLE_COUNT_1_BIT;
    atts[resolve_index].loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;  // resolve 会整体覆盖
    atts[resolve_index].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    atts[resolve_index].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    atts[resolve_index].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    // resolve 的目标是单采样那张图:离屏用 GENERAL(读回契约),
    // 交换链为 PRESENT_SRC_KHR(否则 present 报 E-01430 丢帧)。
    atts[resolve_index].initialLayout = shape_.from_swapchain ? VK_IMAGE_LAYOUT_PRESENT_SRC_KHR
                                                              : VK_IMAGE_LAYOUT_UNDEFINED;
    atts[resolve_index].finalLayout = atts[0].finalLayout;
    ++att_count;
  }

  VkAttachmentReference color_ref{0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
  VkAttachmentReference depth_ref{1, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL};
  VkAttachmentReference resolve_ref{resolve_index, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
  VkSubpassDescription sub{};
  sub.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
  sub.colorAttachmentCount = 1;
  sub.pColorAttachments = &color_ref;
  sub.pDepthStencilAttachment = shape_.has_depth ? &depth_ref : nullptr;
  sub.pResolveAttachments = resolve ? &resolve_ref : nullptr;

  // subpass 依赖：**不能省**。
  //
  // loadOp=CLEAR/LOAD 与随后着色器的颜色写入之间,如果没有一条 EXTERNAL→subpass 的
  // 执行/内存依赖,规范上看就是"未定义顺序"。实测的实际表现是
  // **整片区域保持清屏色、一像素都不写**,并且完全不报错 —— 上层只会拿到一张
  // 干净的空图,极易误判为"几何没进管线/剔除过激/着色器坐标错了"。
  //
  // create_pass()(vulkan_device_frame.cpp)与这里必须保持一致:
  // 设备帧提交会优先复用**管线自带的 render pass**(见 BeginPass 回放分支),
  // 所以两条路径的依赖缺失会得到两种不同行为,更难排查。
  //
  // ⚠️ 而且 render pass **兼容性**本身就把 dependencyCount 算进去了:
  // 校验层原文 `vkCmdDraw(): dependencyCount is incompatible between
  // VkRenderPass ... and VkRenderPass ... (2 != 1)`(VUID-vkCmdDraw-renderPass-02684)。
  // 也就是说"管线自带 pass 与 create_pass 的依赖条数不同"会让 vkCmdDraw
  // 直接被判成不兼容 —— 画面静默变空。所以这里**必须逐条对齐 create_pass**:
  // 入口依赖(EXTERNAL→0)+ 出口依赖(0→EXTERNAL)。
  VkSubpassDependency dep{};
  dep.srcSubpass = VK_SUBPASS_EXTERNAL;
  dep.dstSubpass = 0;
  // 入口:srcStage 从 TOP_OF_PIPE 起,上游可能是 TRANSFER 或别的 pass 的颜色写。
  dep.srcStageMask = VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT;
  dep.dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
                     VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT |
                     VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
  dep.srcAccessMask = 0;
  dep.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
  if (shape_.has_depth) {
    // 与 create_pass 同口径:深度清屏/深度写的可见性。
    dep.dstAccessMask |= VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT |
                         VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT;
  }
  dep.dependencyFlags = 0;
  // 出口:pass 末尾的写(含 MSAA resolve)对后续 TRANSFER_READ / present 可见。
  VkSubpassDependency deps[2] = {};
  deps[0] = dep;
  deps[1].srcSubpass = 0;
  deps[1].dstSubpass = VK_SUBPASS_EXTERNAL;
  deps[1].srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
  deps[1].srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
  deps[1].dstStageMask = VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT;
  deps[1].dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
  if (shape_.has_depth) {
    deps[1].srcStageMask |= VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
    deps[1].srcAccessMask |= VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
  }
  deps[1].dependencyFlags = 0;

  VkRenderPassCreateInfo rpci{};
  rpci.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
  rpci.attachmentCount = att_count;
  rpci.pAttachments = atts;
  rpci.subpassCount = 1;
  rpci.pSubpasses = &sub;
  rpci.dependencyCount = 2;
  rpci.pDependencies = deps;
  const VkResult r = vkCreateRenderPass(ctx_.device, &rpci, nullptr, &vk_render_pass_);
  if (r != VK_SUCCESS) return Status::InitFailed(fmt_err("vkCreateRenderPass(管线)", r));
  return Status::Ok_();
}

Status VulkanPipeline::build_graphics() {
  Status s = create_render_pass();
  if (!s.ok()) return s;

  // ---- shader modules ----
  VkPipelineShaderStageCreateInfo stage_infos[2] = {};
  std::uint32_t stage_count = 0;
  for (const ShaderModule& m : desc_.stages) {
    VkShaderModuleCreateInfo smci{};
    smci.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
    smci.codeSize = m.size_bytes;
    smci.pCode = reinterpret_cast<const std::uint32_t*>(m.spirv);
    VkShaderModule mod = VK_NULL_HANDLE;
    const VkResult r = vkCreateShaderModule(ctx_.device, &smci, nullptr, &mod);
    if (r != VK_SUCCESS) return Status::InitFailed(fmt_err("vkCreateShaderModule", r));
    vk_modules_.push_back(mod);
    VkPipelineShaderStageCreateInfo& si = stage_infos[stage_count++];
    si.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    si.stage = to_vk_stage(m.stage);
    si.module = mod;
    // pName 必须是产物里的 OpEntryPoint 名字。
    //
    // 这里曾经写死 "main"：GLSL 时代每个 .spv 只有一个 "main"，等价；
    // 迁到 Slang 多入口模块后，入口叫 l3SceneVS / pbrSceneFS …，写死 "main"
    // 会让校验层报 VUID-VkPipelineShaderStageCreateInfo-pName-00707
    // （entry point not found），驱动侧则可能直接崩溃 —— 症状是"渲染坏了",
    // 而真正的原因在建管线这一步。
    //
    // 用模块自己携带的名字，不查表：调用方已经通过 make_shader_module()
    // 从反射表拿到过（拿不到就是 nullptr，下面 fail-loud），这里再查一遍
    // 只会引入第二处真相。
    if (m.entry_point == nullptr || m.entry_point[0] == '\0') {
      return Status::Invalid(
          "PipelineDesc: 本 shader 阶段没有入口名（entry_point 为空）——"
          "用 make_shader_module(symbol) 从反射表取，不要手写");
    }
    si.pName = m.entry_point;
  }

  // ---- 顶点输入 ----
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
  vi.vertexBindingDescriptionCount = static_cast<std::uint32_t>(vk_bindings.size());
  vi.pVertexBindingDescriptions = vk_bindings.empty() ? nullptr : vk_bindings.data();
  vi.vertexAttributeDescriptionCount = static_cast<std::uint32_t>(vk_attrs.size());
  vi.pVertexAttributeDescriptions = vk_attrs.empty() ? nullptr : vk_attrs.data();

  // ---- 杈撳叆瑁呴厤(R2:primitive = TriangleList / LineList) ----
  VkPipelineInputAssemblyStateCreateInfo ia{};
  ia.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
  ia.topology = to_vk_topology(desc_.primitive);
  ia.primitiveRestartEnable = VK_FALSE;

  // ---- 视口/裁剪:动态状态,命令列表里的 set_viewport / set_scissor 全靠它 ----
  const VkDynamicState dyn_states[2] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
  VkPipelineDynamicStateCreateInfo dyn{};
  dyn.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
  dyn.dynamicStateCount = 2;
  dyn.pDynamicStates = dyn_states;
  VkViewport vp{0.f, 0.f, 0.f, 0.f, 0.f, 1.f};  // 动态:创建时值无意义,但指针必须有效
  VkRect2D sc{{0, 0}, {0, 0}};
  VkPipelineViewportStateCreateInfo vps{};
  vps.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
  vps.viewportCount = 1;
  vps.pViewports = &vp;
  vps.scissorCount = 1;
  vps.pScissors = &sc;

  // ---- 光栅(R2:polygonMode 恒 FILL;只有剔除 / 正面向 / 深度偏移) ----
  VkPipelineRasterizationStateCreateInfo rs{};
  rs.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
  rs.depthClampEnable = VK_FALSE;
  rs.rasterizerDiscardEnable = VK_FALSE;
  rs.polygonMode = VK_POLYGON_MODE_FILL;  // → 不支持线框(R2 明文)
  rs.cullMode = to_vk_cull(desc_.raster.cull);
  rs.frontFace = to_vk_front_face(desc_.raster.front_face);
  rs.depthBiasEnable = desc_.raster.depth_bias_enabled ? VK_TRUE : VK_FALSE;
  rs.depthBiasConstantFactor = desc_.raster.depth_bias_constant;
  rs.depthBiasSlopeFactor = desc_.raster.depth_bias_slope;
  rs.depthBiasClamp = desc_.raster.depth_bias_clamp;
  rs.lineWidth = 1.0f;

  // ---- 多重采样 ----
  VkPipelineMultisampleStateCreateInfo ms{};
  ms.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
  ms.rasterizationSamples = to_vk_samples(desc_.samples);
  ms.sampleShadingEnable = VK_FALSE;

  // ---- 深度/模板(P12:全字段) ----
  VkPipelineDepthStencilStateCreateInfo ds{};
  ds.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO;
  ds.depthTestEnable = desc_.depth.depthTest ? VK_TRUE : VK_FALSE;
  ds.depthWriteEnable = desc_.depth.depthWrite ? VK_TRUE : VK_FALSE;
  ds.depthCompareOp = to_vk_compare(desc_.depth.depthOp);
  ds.depthBoundsTestEnable = desc_.depth.depthConstWrite ? VK_TRUE : VK_FALSE;
  // depthConstWrite 的落地:开启 depthBounds 并把上下界都钉在 depth_const,
  // 于是"通过深度测试的片元"只有深度恰为该值的那一片,结果是整片写同一个深度值
  // (P12:depthTest=OFF + depthWrite=ON 时"永远显示内面")。
  if (desc_.depth.depthConstWrite) {
    ds.minDepthBounds = (std::max)(0.0f, (std::min)(1.0f, desc_.depth.depth_const));
    ds.maxDepthBounds = ds.minDepthBounds;
  } else {
    ds.minDepthBounds = 0.0f;
    ds.maxDepthBounds = 1.0f;
  }
  ds.stencilTestEnable = VK_FALSE;

  // ---- 棰滆壊娣峰悎 ----
  VkPipelineColorBlendAttachmentState cba{};
  cba.blendEnable = desc_.blend.enabled ? VK_TRUE : VK_FALSE;
  cba.srcColorBlendFactor = to_vk_blend_factor(desc_.blend.src_color);
  cba.dstColorBlendFactor = to_vk_blend_factor(desc_.blend.dst_color);
  cba.colorBlendOp = to_vk_blend_op(desc_.blend.color_op);
  cba.srcAlphaBlendFactor = to_vk_blend_factor(desc_.blend.src_alpha);
  cba.dstAlphaBlendFactor = to_vk_blend_factor(desc_.blend.dst_alpha);
  cba.alphaBlendOp = to_vk_blend_op(desc_.blend.alpha_op);
  cba.colorWriteMask =
      VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT |
      VK_COLOR_COMPONENT_A_BIT;
  VkPipelineColorBlendStateCreateInfo cb{};
  cb.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
  cb.logicOpEnable = VK_FALSE;
  cb.attachmentCount = 1;
  cb.pAttachments = &cba;

  // ---- 管线布局(R4 默认只建 push constant range;P0 起按需带 1 个描述符集) ----
  VkPushConstantRange pcr{};
  pcr.stageFlags = static_cast<VkShaderStageFlags>(push_stage_mask_);
  pcr.offset = 0;
  pcr.size = push_constant_bytes_;
  // 判据是 descriptor_slots_ 是否为空（init() 已把两套模型都落进去），
  // 不再看 sampled_texture_slots —— 新模型那个值恒为 0，按它判会漏建 set。
  // 为空时下面三行保持历史行为(setLayoutCount=0/pSetLayouts=nullptr),
  // 既有管线与 golden 不变。
  //
  // 变量名必须叫 desc_status 而不是 ds:本函数上面已经有一个
  // `VkPipelineDepthStencilStateCreateInfo ds`(P12 的深度/模板状态),
  // 两者同名会整体编译失败(C2371 重定义)。改的是名字,不是语义。
  Status desc_status = Status::Ok_();
  if (!descriptor_slots_.empty()) {
    desc_status = create_descriptor_objects();
    if (!desc_status.ok()) return desc_status;
  }
  VkPipelineLayoutCreateInfo plci{};
  plci.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
  plci.setLayoutCount = (set_layouts_ != VK_NULL_HANDLE) ? 1u : 0u;
  plci.pSetLayouts = (set_layouts_ != VK_NULL_HANDLE) ? &set_layouts_ : nullptr;
  // push range 的成立条件必须是"有主且非空"，不能只看字节数。
  // 只看 push_constant_bytes_ 会踩两个坑：
  //   * 调用方写了字节数、但没有任何阶段声明 push 块 → push_stage_mask_ == 0，
  //     建出来的 range stageFlags 为 0，校验层报
  //     VUID-VkPushConstantRange-stageFlags-requiredbitmask 并让建布局失败；
  //   * 那条被删掉的"V|F 退回"正是为了绕开第一种情况，结果制造 01796。
  // 反射是唯一权威：掩码为空就等于"本管线没有 push 块"，range 一个都不建。
  plci.pushConstantRangeCount = push_stage_mask_ != 0 ? 1 : 0;
  plci.pPushConstantRanges = push_stage_mask_ != 0 ? &pcr : nullptr;
  VkResult r = vkCreatePipelineLayout(ctx_.device, &plci, nullptr, &vk_layout_);
  if (r != VK_SUCCESS) return Status::InitFailed(fmt_err("vkCreatePipelineLayout", r));

  VkGraphicsPipelineCreateInfo pci{};
  pci.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
  pci.stageCount = stage_count;
  pci.pStages = stage_infos;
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
  pci.renderPass = vk_render_pass_;
  pci.subpass = 0;
  r = vkCreateGraphicsPipelines(ctx_.device, VK_NULL_HANDLE, 1, &pci, nullptr, &vk_pipeline_);
  if (r != VK_SUCCESS) return Status::InitFailed(fmt_err("vkCreateGraphicsPipelines", r));
  return Status::Ok_();
}

// ---------------------------------------------------------------- 计算管线

Status VulkanPipeline::build_compute() {
  VkShaderModuleCreateInfo smci{};
  smci.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
  smci.codeSize = desc_.stages[0].size_bytes;
  smci.pCode = reinterpret_cast<const std::uint32_t*>(desc_.stages[0].spirv);
  VkShaderModule mod = VK_NULL_HANDLE;
  VkResult r = vkCreateShaderModule(ctx_.device, &smci, nullptr, &mod);
  if (r != VK_SUCCESS) return Status::InitFailed(fmt_err("vkCreateShaderModule(compute)", r));
  vk_modules_.push_back(mod);

  VkPushConstantRange pcr{};
  pcr.stageFlags = static_cast<VkShaderStageFlags>(push_stage_mask_);
  pcr.offset = 0;
  pcr.size = push_constant_bytes_;
  // 计算管线同样能声明采样纹理槽（判据同图形管线：descriptor_slots_ 非空）。
  Status ds = Status::Ok_();
  if (!descriptor_slots_.empty()) {
    ds = create_descriptor_objects();
    if (!ds.ok()) return ds;
  }
  VkPipelineLayoutCreateInfo plci{};
  plci.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
  plci.setLayoutCount = (set_layouts_ != VK_NULL_HANDLE) ? 1u : 0u;
  plci.pSetLayouts = (set_layouts_ != VK_NULL_HANDLE) ? &set_layouts_ : nullptr;
  // push range 的成立条件必须是"有主且非空"，不能只看字节数。
  // 只看 push_constant_bytes_ 会踩两个坑：
  //   * 调用方写了字节数、但没有任何阶段声明 push 块 → push_stage_mask_ == 0，
  //     建出来的 range stageFlags 为 0，校验层报
  //     VUID-VkPushConstantRange-stageFlags-requiredbitmask 并让建布局失败；
  //   * 那条被删掉的"V|F 退回"正是为了绕开第一种情况，结果制造 01796。
  // 反射是唯一权威：掩码为空就等于"本管线没有 push 块"，range 一个都不建。
  plci.pushConstantRangeCount = push_stage_mask_ != 0 ? 1 : 0;
  plci.pPushConstantRanges = push_stage_mask_ != 0 ? &pcr : nullptr;
  r = vkCreatePipelineLayout(ctx_.device, &plci, nullptr, &vk_layout_);
  if (r != VK_SUCCESS) return Status::InitFailed(fmt_err("vkCreatePipelineLayout(compute)", r));

  VkComputePipelineCreateInfo cpci{};
  cpci.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
  cpci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
  cpci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
  cpci.stage.module = mod;
  // 同图形管线：pName 取模块自带入口名，不写死 "main"（见上面那段注释）。
  if (desc_.stages.empty() || desc_.stages[0].entry_point == nullptr ||
      desc_.stages[0].entry_point[0] == '\0') {
    return Status::Invalid(
        "PipelineDesc: 计算管线阶段没有入口名（entry_point 为空）——"
        "用 make_shader_module(symbol) 从反射表取，不要手写");
  }
  cpci.stage.pName = desc_.stages[0].entry_point;
  cpci.layout = vk_layout_;
  r = vkCreateComputePipelines(ctx_.device, VK_NULL_HANDLE, 1, &cpci, nullptr, &vk_pipeline_);
  if (r != VK_SUCCESS) return Status::InitFailed(fmt_err("vkCreateComputePipelines", r));
  return Status::Ok_();
}

}  // namespace magicblocks::backend
