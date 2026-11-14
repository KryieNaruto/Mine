// MagicBlocks 鈥斺€?Vulkan 鍚庣:L1 绠＄嚎瀹炵幇(R2 / R4 / G1 / P12)
#include "backend/vulkan/vulkan_pipeline.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <set>
#include <string>

#include "backend/vulkan/vulkan_resource_common.h"
// 鏋愭瀯閲岀殑"閿€姣佸墠鎺掔┖鍦ㄩ甯?闇€瑕?wait_device_frames_idle(瑙?~VulkanPipeline)銆?
#include "backend/vulkan/vulkan_sync_core.h"
// 瑙勫垯 I 鐨?push constant 鏍￠獙瑕佽鐑樼剻鍙嶅皠琛紙鎸夊叆鍙ｅ悕鍙嶆煡 push 瀛楁锛夈€?
#include "magicblocks/resources/shader_reflection.h"

namespace magicblocks::backend {

using namespace magicblocks::device;
// 鍙嶅皠琛ㄥ湪 magicblocks::resources 閲岋紝涓旀槸涓?*宓屽鍛藉悕绌洪棿** reflect锛堜笉鏄被鍨嬶級銆?
// 后端本来就把 resources:: 写全，这里给 reflect 和它导出的类型起个别名，
// 璁╄鍒?I 鐨勬牎楠岃璧锋潵鐭竴浜涳紝鍚屾椂涓嶆敼鍔ㄦ枃浠堕噷宸叉湁鐨?resources:: 鍐欐硶銆?
namespace reflect = magicblocks::resources::reflect;

namespace {

constexpr u32 kDefaultMaxPushConstants = 128;  // 移动端下限(spec R4:实测 >= 128)
constexpr u32 kDefaultMaxPushConstantStages = 2;  // Vertex + Fragment
// P0(X1):鏈疆"1 涓?descriptor set + array slot"妯″瀷鐨勪笂闄愩€備笉鍋?bindless,
// 鎵€浠ヤ笉鏀惧鍒板嚑鐧?棰滆壊璐村浘 + 娣卞害璐村浘杩欑被鐢ㄦ硶涓綅鏁板氨澶熴€?
constexpr u32 kMaxSampledTextureSlots = 16;

bool is_power_of_two(u32 v) { return v != 0 && (v & (v - 1)) == 0; }

// push constant 瀛楁鍚嶆槸鍚?閫愰《鐐?閫愬疄渚?銆?
//
// 瑙勫垯 I锛坰haders/RULE_I_DECISION.md锛夌姝?push constant 瑁呴€愰《鐐归噺锛屼絾鍙嶅皠琛?
// 鍙粰鍑哄瓧娈靛悕锛屾病鏈?杩欐槸涓嶆槸閫愰《鐐归噺"鐨勮涔変綅銆傛墍浠ヨ繖閲屾寜鍚嶅瓧鍒ゅ畾锛屽苟涓?
// **鍒绘剰鎶婂尮閰嶆斁瀹?*锛氫换浣曚竴涓彲鑳芥壙杞介《鐐?瀹炰緥绱㈠紩鐨勫父瑙佸啓娉曢兘绠楀懡涓€?
// 璇姤鐨勪唬浠锋槸"寤虹绾挎椂鎶ラ敊銆佹湁浜烘潵鏀逛釜鍚嶆垨鏀规垚椤剁偣灞炴€?锛堝彲瑙併€佸彲淇級锛?
// 婕忔姤鐨勪唬浠锋槸"鎵€鏈夐《鐐瑰叡浜悓涓€涓储寮曘€佺敾闈㈤潤榛橀敊鎺?锛堜笉鍙锛夈€?
//
// 已覆盖：vertexIndex / vertex_index / vertex-id / vertIdx / vert_id / vid（含大小写与
// 鍒嗛殧绗﹀彉浣擄級锛屼互鍙?instance* / inst* 鐨勫悓鏃忓啓娉曘€俙vid`/`iid` 鏄?Vulkan 绀惧尯鎯敤缂╁啓銆?
bool is_per_vertex_push_field_name(const char* name) {
  if (name == nullptr || name[0] == '\0') return false;
  // 鍏堝綊涓€鍖栵細鍘诲ぇ灏忓啓宸紓銆佸幓涓嬪垝绾?杩炲瓧绗?鐐癸紝鍙暀 [a-z0-9]銆?
  // 杩欐牱 vertexIndex / vertex_index / VERTEX-INDEX 浼氳惤鍒板悓涓€涓敭涓婏紝涓嶅繀鏋氫妇銆?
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
  // 瀹炰緥绱㈠紩鏃?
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
  // Disabled 鏄?浠呴噰鏍峰櫒鐢?鐨勫彇鍊?pipeline.h 鐨?DepthState 榛樿鏄?Less;
  // 鍒拌繖閲岃鏄庤皟鐢ㄦ柟鍦?depthOp 閲屼紶浜?Disabled 鈫?鐢?validate() 鍏堟嫤涓嬫潵銆?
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
      // 瑙勫垯 I 鐨勭储寮曡浇浣擄紙gl_VertexIndex / gl_InstanceIndex 娉ㄥ叆鎴愰《鐐硅緭鍏ワ級銆?
      // **蹇呴』**鏄?R32_UINT锛歋PIR-V 閲岃繖涓や釜 Input 澹版槑涓?uint32锛屾牎楠屽眰鎸?
      // VUID-...-Input-08733 姣斿鏁板€肩被鍨嬶紝鎹㈡垚 SFLOAT/SINT 閮芥槸 ERROR銆?
      return VK_FORMAT_R32_UINT;
  }
  return VK_FORMAT_UNDEFINED;
}

// MSAA:閲囨牱鏁?鈫?VkSampleCountFlagBits 宸叉彁鍒?vulkan_resource_common.h锛?
// 鐢辨湰鏂囦欢銆乿ulkan_draw.cpp銆乿ulkan_device_frame.cpp 鍏辩敤涓€浠?涓嶅鍒剁浜屼唤)銆?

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
  // FNV-1a 椋庢牸鐨勪究瀹滄贩鍚?鍙眰"鍚?desc 鈫?鍚?hash銆佷笉鍚?desc 鈫?鏋佸ぇ姒傜巼涓嶅悓"銆?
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

// 鍏紑杞彂锛氳 vulkan_pipeline.h 鐨勮鏄庯紙UI overlay 鎵嬫悡绠＄嚎涔熻鍚屼竴浠芥牸寮忔槧灏勶級銆?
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
    // 涓嶅 SPIR-V 鍏ㄦ枃鍋氬搱甯?鍑?KB 澶吹):鍙栭/涓?灏句笁涓瓧鍋氭寚绾?
    // 瓒充互鍖哄垎"鎹簡 shader"銆傜湡姝ｇ殑鍞竴鎬х敱璁惧灞傛寜 (desc, hash) 寤鸿〃淇濊瘉銆?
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
  // P0(X1):sampled_texture_slots **鍙湪闈?0 鏃?*鍙備笌鍝堝笇銆?
  // 杩欐牱 slots == 0 鐨勬棦鏈夌绾垮搱甯岄€愪綅涓嶅彉(P0-1 鐨勯獙鏀跺彛寰?鏃㈡湁 5 寮?golden
  // 閫愬瓧鑺備笉鍙?,鑰屽０鏄庝簡绾圭悊妲界殑鏂扮绾夸笌鏈０鏄庣殑鏄笉鍚岀绾?鍘婚噸琛ㄤ笉浼氶敊鍚堝苟)銆?
  if (desc.sampled_texture_slots != 0) {
    hash_raw(&h, desc.sampled_texture_slots);
  }
  return h;
}

u64 hash_pipeline_desc_with_shape(const PipelineDesc& desc, const AttachmentShape& shape) {
  // 褰㈢姸涓洪粯璁ゅ€兼椂杩斿洖鍩虹鍝堝笇 鈫?涓庡巻鍙插懡浠ゆ祦/鏃㈡湁鍗曟祴閫愪綅涓€鑷淬€?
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
  // 1) stages 绌?鈫?InvalidArgument(Pipeline.RejectsEmptyStages)
  if (desc.stages.empty()) {
    return Status::Invalid("PipelineDesc: stages 涓虹┖(鍥惧舰绠＄嚎闇€瑕?Vertex+Fragment,璁＄畻绠＄嚎闇€瑕?"
                           "Compute)");
  }
  // 2) 姣忎唤 stage 鐨勫瓧鑺傜爜蹇呴』鏈夋晥(SPIR-V 瀛楀榻愩€侀潪绌?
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
    // 3) 璁＄畻绠＄嚎:蹇呴』鍙湁 Compute(娣峰叆 Vertex/Fragment 鈫?InvalidArgument)
    if (!has_cs) {
      return Status::Invalid("PipelineDesc: compute=true 但 stages 里没有 Compute");
    }
    if (has_vs || has_fs) {
      return Status::Invalid("PipelineDesc: compute=true 时 stages 只允许 Compute,"
                             "不得混入 Vertex/Fragment");
    }
  } else {
    // 4) 鍥惧舰绠＄嚎:蹇呴』鏈?Vertex 涓?Fragment(缂轰竴 鈫?InvalidArgument)
    if (!has_vs) {
      return Status::Invalid("PipelineDesc: 鍥惧舰绠＄嚎缂哄皯 Vertex stage");
    }
    if (!has_fs) {
      return Status::Invalid("PipelineDesc: 鍥惧舰绠＄嚎缂哄皯 Fragment stage");
    }
    // 5) 鍥惧舰绠＄嚎娣峰叆 Compute 鈫?InvalidArgument
    if (has_cs) {
      return Status::Invalid("PipelineDesc: 图形管线不得混入 Compute stage(请用 compute=true)");
    }
    // 6) 椤剁偣甯冨眬锛氱粦瀹氬搴?鍞竴鎬с€佸睘鎬у紩鐢ㄥ瓨鍦ㄦ€с€乷ffset 涓嶈秺 stride銆乴ocation 涓嶉噸澶?
    //    锛?*涓嶅惈**"location 鏄惁杩炵画"鈥斺€?鍘熷洜瑙佹湰娈垫湯灏撅級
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
          return Status::Invalid("PipelineDesc: 灞炴€?location=" + std::to_string(a.location) +
                                 " 引用了不存在的绑定" + std::to_string(a.binding));
        }
        const u32 fmt_size = resources::vertex_format_size(a.format);
        if (fmt_size == 0) {
          return Status::Invalid("PipelineDesc: 灞炴€?location=" + std::to_string(a.location) +
                                 " 的格式无效");
        }
        for (const resources::VertexInputBinding& b : desc.vertexLayout.bindings) {
          if (b.binding == a.binding && a.offset + fmt_size > b.stride) {
            return Status::Invalid("PipelineDesc: 灞炴€?location=" + std::to_string(a.location) +
                                   " 瓒婂嚭缁戝畾 " + std::to_string(b.binding) + " 鐨?stride");
          }
        }
        if (!locs.insert(a.location).second) {
          return Status::Invalid("PipelineDesc: 灞炴€?location=" +
                                 std::to_string(a.location) + " 重复");
        }
      }
      // 杩欓噷**涓嶅啀瑕佹眰 location 浠?0 璧疯繛缁?*銆?
      //
      // 鏇剧粡鐨勮姹傛槸"location 蹇呴』鏄?0..N-1 鐨勫瘑闆嗗悎"锛岀悊鐢卞啓鍦?pipeline.h 閲?
      // 锛?绉诲姩绔┍鍔ㄤ笂璺冲彿鏄€ц兘闄烽槺"锛夈€傚疄娴嬫帹缈讳簡瀹冿細slangc 瀵瑰鍙傛暟 vertex
      // entry point 鎸夈€屽墠闈㈡墍鏈夊弬鏁扮殑瀛楁鏁?+ 鏈弬鏁板０鏄庡€笺€嶉噸鎺?location锛?
      // l3SceneVS 鐨勭湡瀹炰骇鐗╂槸 0..3 + 8..14 鈥斺€?4..7 鏄紪璇戝櫒鐣欎笅鐨勭┖娲烇紝涓嶆槸
      // 鎴戜滑婕忓０鏄庝簡鍥涗釜灞炴€с€傛寜鏃у彛寰勶紝涓€浠?*姝ｇ‘**鐨勫竷灞€浼氳鍒ゆ垚
      // "涓嶅厑璁歌烦鍙?缂?location=4" 鑰屾嫆缁濆缓绠＄嚎銆?
      //
      // 涓婇潰鐨?location 閲嶅"妫€鏌ユ墠鏄湡涓嶅彉閲忥紙涓や釜灞炴€ф姠鍚屼竴涓?location 鈫?
      // 椹卞姩鍙杺鍏朵腑涓€涓紝鍙︿竴涓亽涓?0锛岄潤榛橀敊鍊硷級锛沷ffset 瓒婄晫妫€鏌ュ悓鐞嗐€?
      // "浠庡摢寮€濮嬨€佷腑闂存湁娌℃湁娲?灞炰簬 shader 鐨勪簨瀹烇紝鐢卞弽灏勭粰鍑猴紝杩欓噷涓嶄簩娆＄寽娴嬨€?
    }
    // 7) 娣卞害姣旇緝鍑芥暟:Disabled 鍙閲囨牱鍣ㄦ湁鎰忎箟,R2 鐨?DepthState 涓嶅厑璁?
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

  // 8.5) P0(X1) sampled_texture_slots:鏈疆鍙仛"1 涓?set + 鑻ュ共 array slot",
  // 鎵€浠ラ檺鍒跺湪 [0, kMaxSampledTextureSlots]銆? 鏄粯璁ゅ€?涓嶅缓鎻忚堪绗﹂泦)銆?
  if (desc.sampled_texture_slots > kMaxSampledTextureSlots) {
    return Status::Unsupported("PipelineDesc: sampled_texture_slots=" +
                               std::to_string(desc.sampled_texture_slots) + " 超过本轮上限 " +
                               std::to_string(kMaxSampledTextureSlots));
  }

  // 8.6) 鍛藉悕妲戒綅琛紙descriptorSlots锛夆€斺€?鏂版ā鍨嬬殑鏍￠獙銆?
  //
  // 涓ゅ璇箟**鍚屾椂闈炵┖**鏃舵妸鍚屼竴涓?set 鐨?layout 璇存垚涓ょ鏍峰瓙锛屾槸璋冪敤鏂圭殑 bug锛?
  // 涓嶉潤榛樻嫨涓€锛堟嫨涓€绛変簬鏇胯皟鐢ㄦ柟鐚滄剰鍥撅紝鐚滈敊浜嗚〃鐜颁负"绾圭悊涓蹭簡"锛夈€?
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

  // 8.7) 瑙勫垯 I 鈥斺€?push constant 閲?*涓嶈**鍑虹幇閫愰《鐐圭殑瀛楁銆?
  //
  // 鍑哄锛歁agicBlocks/shaders/RULE_I_DECISION.md锛堢敤鎴疯鍐筹紝鏁堝姏楂樹簬 CONVENTIONS.md 搂3锛?
  // "绂佺敤 push constant 鍙備笌椤剁偣鐩稿叧灞炴€э紝push_constant 鍙兘鐢ㄤ簬鍏ㄥ眬鐫€鑹插櫒鐨勫彉浣撶瓑
  // 鍏ㄩ《鐐圭浉鍚岀殑灞炴€?锛夈€?
  //
  // 涓轰粈涔堝繀椤诲湪杩欓噷鏌ヨ€屼笉鏄彧闈犵害瀹氾細push constant 鏄?*閫?draw 涓€涓€?*鐨勫唴瀛橈紝
  // 鍚屼竴 draw 鐨勬瘡涓《鐐硅鍒扮殑閮芥槸瀹冦€傛妸 vertexIndex / instanceIndex 濉炶繘鍘伙紝
  // 鍙湁"涓€娆?draw 鍙敾涓€涓《鐐?鎵嶇宸у锛涗竴鏃﹁蛋瀹炰緥鍖栨垨涓€娆＄敾鏁村潡鍑犱綍锛?
  // 鎵€鏈夐《鐐瑰氨鍏变韩鍚屼竴涓储寮曪紝琛ㄧ幇涓?鍑犱綍鍏ㄦ尋鍦ㄤ竴澶?鈥斺€旇€屼笖鏄?*闈欓粯**鐨勶紝
  // 鏍￠獙灞備笉浼氭姤閿欙紙瀹冨彧鐪嬪唴瀛樺竷灞€锛屼笉鐪嬭涔夛級銆備箣鍓嶅叏浠撳簱灏辨槸杩欐牱韪╃殑锛?
  // 姣忎唤 shader 鍦?push 鍧楅噷鑷甫涓€浠?vertexIndex锛岃皝蹇樹簡鍐欏氨鎭掕 0锛?
  // 46 鏉?VUID-vkCmdPushConstants-offset-01796 閮芥槸杩欎釜鏍瑰洜鐨勫壇浜х墿銆?
  //
  // 鍒ゅ畾渚濇嵁鏄?*鍙嶅皠琛ㄩ噷鐨勫瓧娈靛悕**锛屼笉鏄?璋佸湪鐢?銆傚悕瀛楁鏌ュ急浜庤涔夋鏌ワ紝
  // 浣嗗畠鏄繖閲屽敮涓€鑳芥嬁鍒扮殑璇佹嵁锛歚PipelineDesc` 鍙惡甯?`ShaderModule::entry_point`锛?
  // 涓嶆惡甯?(module, stage)锛屾墍浠ユ寜鍏ュ彛鍚嶅弽鏌?push 濂戠害锛堝弽灏勮〃淇濊瘉鍏ュ彛鍚嶅敮涓€锛夈€?
  // 鍚嶅瓧瀵逛笉涓婏紙姣斿鏈変汉鏀瑰彨 `vert_idx`锛夋椂鏈鏌ヤ細婕?鈥斺€?杩欏睘浜庡凡鐭ヤ笂闄愶紝
  // 鐪熸鐨勬牴娌绘槸"閫愰《鐐?鈫?娉ㄥ叆椤剁偣灞炴€?锛岃 RULE_I_DECISION.md 鐨?Location 0/1 鏂规銆?
  for (const ShaderModule& m : desc.stages) {
    const char* entry = m.entry_point;
    if (entry == nullptr || entry[0] == '\0') {
      // 绌哄叆鍙ｅ悕涓嶈璧板埌杩欓噷锛坰tages 鏍￠獙鍙煡浜嗗瓧鑺傜爜鏈夋晥鎬э級锛?
      // 浣嗘嬁绌哄悕瀛楀幓鍙嶆煡鏄病鏈夋剰涔夌殑璋冪敤锛岀洿鎺ュ垽閿欐洿璇氬疄銆?
      return Status::Invalid("PipelineDesc: " + std::string(stage_name(m.stage)) +
                             " 的 entry_point 为空（管线必须指向 OpEntryPoint）");
    }
    auto push = reflect::find_push_constants_by_entry(entry);
    if (!push.ok()) {
      // 鍙嶅皠琛ㄩ噷娌℃湁杩欎釜鍏ュ彛 = 鐑樼剻浜х墿涓庢簮鐮佷笉鍚屾銆傝繖閲?*涓?*褰撲綔"娌℃湁 push 瀛楁"鏀捐繃锛?
      // 鏀捐繃绛変簬璁╀竴鏉℃病琚鏌ヨ繃鐨勭绾块『鍒╁缓璧锋潵锛屾鏄鍫电殑閭ｆ潯缂濄€?
      return Status::Invalid("PipelineDesc: " + std::string(stage_name(m.stage)) +
                             " 入口 '" + std::string(entry) +
                             "' 不在反射表里，无法校验 push constant（" +
                             push.status().message + "）");
    }
    const reflect::PushConstantSpec* pc = push.value();
    for (u32 i = 0; i < pc->field_count; ++i) {
      const char* fname = pc->fields[i].name;
      if (!is_per_vertex_push_field_name(fname)) continue;
      return Status::Invalid(std::string("PipelineDesc: 鍏ュ彛 '") + entry +
                             "' 的 push constant 字段 '" + std::string(fname) +
                             "' 是逐顶点量（规则 I：push_constant 只能装"
                             "全顶点相同的属性；顶点/实例索引必须是注入的顶点属性）。"
                             "瑙?shaders/RULE_I_DECISION.md");
    }
    // 灏哄鏍稿锛?*鎸夐樁娈?*姣斿璇ラ樁娈佃嚜宸卞０鏄庣殑鍧楀ぇ灏忋€?
    //
    // 涓轰粈涔堜笉鏄?desc.push_constant_bytes 蹇呴』绛変簬姣忎釜闃舵鐨勫潡澶у皬"锛?
    // Vulkan 鐨?push range 鏄?*鎸夌绾?*鐨勪竴浠斤紝鍚勯樁娈靛０鏄庣殑鍧楀ぇ灏忓彲浠ヤ笉鍚?
    // 锛坙3SceneVS=128 / l3SceneFS=0 鏄悎娉曠殑涓€瀵癸紝瑙?CONVENTIONS 绗洓鑺傦級銆?
    // 绠＄嚎绾х殑 desc.push_constant_bytes 搴斿綋瑕嗙洊璇ョ绾挎墍鏈夐樁娈碉紝鍗冲彇鏈€澶ц€咃紱
    // 鑻ユ煇闃舵澹版槑鐨勫潡**澶т簬**瀹冿紝閭ｄ釜闃舵璇诲埌鐨勫氨鏄病琚０鏄庣殑鍖洪棿 鈥斺€?
    // 杩欐鏄?VUID-vkCmdPushConstants-offset-01796 閭ｄ竴鏃忋€?
    // 灏忎簬鍒欏彧璇存槑杩欎釜闃舵鐢ㄥ緱灏戯紝鏄甯哥殑锛堜緥濡?skyVS 涓嶇敤 push锛夈€?
    if (pc->size_bytes > desc.push_constant_bytes) {
      return Status::Invalid(
          "PipelineDesc: 鍏ュ彛 '" + std::string(entry) + "' 澹版槑鐨?push 鍧楁槸 " +
          std::to_string(pc->size_bytes) + "B，但管线只声明了 " +
          std::to_string(desc.push_constant_bytes) +
          "B —— 该阶段会读到未声明的区间（VUID-vkCmdPushConstants-offset-01796）。"
          "见 shaders/RULE_I_DECISION.md 的 push constant 尺寸契约");
    }
  }

  // 9) samples 涓嶆敮鎸?鈫?Unsupported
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

// ---------------------------------------------------------------- 鏋勯€?/ 鏋愭瀯

VulkanPipeline::VulkanPipeline(const PipelineDesc& desc) : has_ctx_(false), desc_(desc) {}

VulkanPipeline::VulkanPipeline(const VulkanContext& ctx, const PipelineDesc& desc)
    : ctx_(ctx), has_ctx_(true), desc_(desc) {}

VulkanPipeline::VulkanPipeline(const VulkanContext& ctx, const PipelineDesc& desc,
                               const AttachmentShape& shape)
    : ctx_(ctx), has_ctx_(true), desc_(desc), shape_(shape) {}

VulkanPipeline::~VulkanPipeline() {
  // 銆愬繀椤诲厛绛夋湰璁惧宸叉彁浜ょ殑甯ц窇瀹屻€?
  //
  // 绠＄嚎浼氬湪**鍛戒护褰曞埗鏈?*琚?vkCmdBindPipeline 寮曠敤,鑰岄偅浜涘懡浠ょ紦鍐茬殑鎻愪氦鏄?
  // 寮傛鐨?澶氬抚骞惰)銆傜绾垮湪杩欓噷琚攢姣佹椂,GPU / 椹卞姩渚у彲鑳借繕鍦ㄦ墽琛屽紩鐢ㄥ畠鐨?
  // 鍛戒护 鈥斺€?鏍￠獙灞傜洿鎺ユ姤 VUID-vkDestroyPipeline-pipeline-00765,闅忓悗椹卞姩鍦?
  // 鍐呴儴琛ㄩ噷韪╁埌宸查噴鏀剧殑 VkPipeline(瀹炴祴 SEH 0xC0000005,宕╁湪涓€鏉℃涓嶇浉骞茬殑璇彞涓?銆?
  //
  // 鐢?wait_device_frames_idle(鎺掔┖ N 涓Ы浣?fence)鑰屼笉鏄?vkDeviceWaitIdle:
  // 鍓嶈€呭彧绛?*鏈澶囩櫥璁拌繃鐨勯偅鍑犳鎻愪氦**,鍚庤€呬細鎶?queue 涓婁竴鍒囧鏉ョ殑宸ヤ綔涔熷仠浣忋€?
  // 杩欓噷涓嶆槸鐑矾寰?绠＄嚎閿€姣佹槸瑁呴厤鏈?鐢ㄤ緥缁撴潫),浠ｄ环鍙帴鍙椼€?
  if (ctx_.device != VK_NULL_HANDLE) (void)wait_device_frames_idle(ctx_);
  if (ctx_.device != VK_NULL_HANDLE) {    if (vk_pipeline_ != VK_NULL_HANDLE) vkDestroyPipeline(ctx_.device, vk_pipeline_, nullptr);
    if (vk_layout_ != VK_NULL_HANDLE) vkDestroyPipelineLayout(ctx_.device, vk_layout_, nullptr);
    if (vk_render_pass_ != VK_NULL_HANDLE) {
      vkDestroyRenderPass(ctx_.device, vk_render_pass_, nullptr);
    }
    // P0(X1):鎻忚堪绗﹂泦闅?pool 涓€璧烽噴鏀?layout 鏈€鍚庨攢姣?涓庡垱寤洪『搴忕浉鍙?銆?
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
  desc_set_ = VK_NULL_HANDLE;
  vk_modules_.clear();
}

// ---------------------------------------------------------------- P0 鎻忚堪绗﹂泦(X1)

Status VulkanPipeline::create_descriptor_objects() {
  if (!has_ctx_ || ctx_.device == VK_NULL_HANDLE) {
    return Status::Invalid("VulkanPipeline::create_descriptor_objects: 需要设备态");
  }
  if (descriptor_slots_.empty()) return Status::Ok_();  // 幂等:无事可做
  if (set_layouts_ != VK_NULL_HANDLE) return Status::Ok_();     // 宸插缓杩?

  // 1) layout锛氭寜 descriptor_slots_ **閫愪釜 binding** 寤猴紝姣忎釜 descriptorCount 鎭?1銆?
  //
  //    涓轰粈涔堜笉鍐嶅啓"鍗曚釜 binding + descriptorCount = N"锛氭柊妯″瀷锛坉escriptorSlots锛?
  //    閲屾瘡涓?binding 鏄?*鍚勮嚜鐙珛**鐨勬Ы浣嶏紙samplerCube 涓?sampler2D 娣风敤锛夛紝
  //    鍚堟垚涓€涓暟缁?binding 浼氳 cube 涓?2D 鎶㈠悓涓€涓?binding 鈥斺€?椹卞姩渚ч噰鏍峰繀閿欍€?
  //    鏃фā鍨嬬粡 init() 鍚堟垚鍚庡悓鏍锋槸"涓€涓?binding 涓€涓Ы鏂?锛屼袱鏉¤矾寰勭敱姝ゅ悎娴併€?
  //
  //    descriptorType 涓€寰?COMBINED_IMAGE_SAMPLER锛氭湰杞笉鏀寔 storage image /
  //    uniform buffer 杩欑被鍒殑鎻忚堪绗︾被鍨嬶紙闇€瑕佹椂鍐嶅姞锛屼笉棰勭暀锛夈€?
  std::vector<VkDescriptorSetLayoutBinding> bindings;
  bindings.reserve(descriptor_slots_.size());
  u32 max_binding = 0;
  for (const resources::DescriptorSlot& s : descriptor_slots_) {
    // 鏈疆鍙惤 set=0锛堜笌 set_layouts_ 鐨?涓€涓?set"鍓嶆彁涓€鑷达級銆傚嚭鐜板埆鐨?set
    // 璇存槑璋冪敤鏂规寜澶氶泦鍚堝啓浜?desc锛岃€?layout/pool/鍒嗛厤閮借繕娌¤窡涓?鈥斺€?鏄庣‘鎶ラ敊锛?
    // 涓嶉潤榛樻妸瀹冨杩?set0锛堥偅浼氳 set1.b0 涓?set0.b0 鎶㈠悓涓€涓Ы锛夈€?
    if (s.set != 0) {
      return Status::Unsupported("VulkanPipeline: 鎻忚堪绗?set=" + std::to_string(s.set) +
                                 " 暂不支持（本轮只有 set=0）");
    }
    // stage 位直接取槽位声明：移动端驱动会把不可见阶段的 binding 从常量表里剔掉，
    // 鍏ㄧ粰 V|F 绛変簬鏇?shader 澶氬０鏄庝簡涓€浠藉彲瑙佹€с€?
    VkDescriptorSetLayoutBinding b{};
    b.binding = s.binding;
    b.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    b.descriptorCount = 1;
    b.stageFlags = s.stage_mask;
    b.pImmutableSamplers = nullptr;  // 采样器运行期通过 bind_sampled_texture 写
    bindings.push_back(b);
    if (s.binding > max_binding) max_binding = s.binding;
  }

  VkDescriptorSetLayoutCreateInfo slci{};
  slci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
  slci.bindingCount = static_cast<u32>(bindings.size());
  slci.pBindings = bindings.data();
  VkResult r = vkCreateDescriptorSetLayout(ctx_.device, &slci, nullptr, &set_layouts_);
  if (r != VK_SUCCESS) {
    set_layouts_ = VK_NULL_HANDLE;
    return Status::InitFailed(fmt_err("vkCreateDescriptorSetLayout", r));
  }

  // 2) pool锛氫竴涓?layout銆佷竴涓?set銆佷笌妲戒綅鏁扮浉鍚岀殑 combined image sampler銆?
  VkDescriptorPoolSize ps{};
  ps.type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
  ps.descriptorCount = static_cast<u32>(bindings.size());
  VkDescriptorPoolCreateInfo dpci{};
  dpci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
  dpci.maxSets = 1;
  dpci.poolSizeCount = 1;
  dpci.pPoolSizes = &ps;
  r = vkCreateDescriptorPool(ctx_.device, &dpci, nullptr, &desc_pool_);
  if (r != VK_SUCCESS) {
    desc_pool_ = VK_NULL_HANDLE;
    return Status::InitFailed(fmt_err("vkCreateDescriptorPool", r));
  }

  // 3) set:鍒嗛厤涓€涓€?
  VkDescriptorSetAllocateInfo dsai{};
  dsai.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
  dsai.descriptorPool = desc_pool_;
  dsai.descriptorSetCount = 1;
  dsai.pSetLayouts = &set_layouts_;
  r = vkAllocateDescriptorSets(ctx_.device, &dsai, &desc_set_);
  if (r != VK_SUCCESS) {
    desc_set_ = VK_NULL_HANDLE;
    return Status::InitFailed(fmt_err("vkAllocateDescriptorSets", r));
  }
  return Status::Ok_();
}

Status VulkanPipeline::write_sampled_texture(u32 slot, VkImageView view, VkSampler sampler,
                                             bool cube_compatible) {
  if (set_layouts_ == VK_NULL_HANDLE || desc_set_ == VK_NULL_HANDLE) {
    return Status::Invalid("VulkanPipeline::write_sampled_texture: 该管线未声明任何采样纹理"
                           "(descriptorSlots 涓?sampled_texture_slots 閮戒负绌?");
  }
  if (view == VK_NULL_HANDLE || sampler == VK_NULL_HANDLE) {
    return Status::Invalid("VulkanPipeline::write_sampled_texture: view/sampler 涓虹┖");
  }

  // 涓ゅ妯″瀷鐨勫敮涓€鐪熺浉锛歞escriptor_slots_ 鏄惁涓虹┖锛堢敱 init() 濉ソ锛夈€?
  //
  //   旧模型（sampled_texture_slots > 0，desc().descriptorSlots 为空）：
  //     `slot` 鏄?*鏁扮粍涓嬫爣** 鈫?dstBinding 鎭?0銆乨stArrayElement = slot锛?
  //   鏂版ā鍨嬶紙descriptorSlots 闈炵┖锛夛細
  //     `slot` 鏄?*binding 鍙?* 鈫?dstBinding = slot銆乨stArrayElement 鎭?0銆?
  //
  // 鍒ゆ嵁鐢?`desc().descriptorSlots.empty()` 鑰屼笉鏄?descriptor_slots_ 閲屾湁鍑犱釜"锛?
  // 鍥犱负 init() 浼氭妸鏃фā鍨嬩篃鍚堟垚杩?descriptor_slots_锛屼袱浠借〃闈炵┖杩欎欢浜?
  // 鍖哄垎涓嶅嚭妯″瀷銆?
  const bool legacy = desc_.descriptorSlots.empty();
  VkWriteDescriptorSet w{};
  w.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
  w.dstSet = desc_set_;

  if (legacy) {
    if (slot >= desc_.sampled_texture_slots) {
      return Status::Invalid("VulkanPipeline::write_sampled_texture: slot " +
                             std::to_string(slot) + " 瓒婄晫(澹版槑浜?" +
                             std::to_string(desc_.sampled_texture_slots) + " 涓?");
    }
    w.dstBinding = 0;          // 鍗?binding锛宎rray 鍐呮寜 slot 瀹氫綅
    w.dstArrayElement = slot;  // → slot 即 array 下标
  } else {
    // 鏂版ā鍨嬶細slot 鏄?binding 鍙凤紝蹇呴』鍦ㄨ〃閲岀湡鐨勫０鏄庤繃銆傚啓涓€涓病澹版槑鐨?binding
    // 鍦?Vulkan 閲屾槸鏍￠獙灞?ERROR锛圴UID-VkWriteDescriptorSet-dstBinding-00315锛夛紝
    // 鏍￠獙灞傚叧鎺夋椂鏄湭瀹氫箟琛屼负 鈥斺€?鎵€浠ヨ繖閲?fail-loud锛屼笉闈犻┍鍔ㄥ厹搴曘€?
    const resources::DescriptorSlot* ds = descriptor_slot(slot);
    if (ds == nullptr) {
      return Status::Invalid("VulkanPipeline::write_sampled_texture: binding " +
                             std::to_string(slot) +
                             " 未在 descriptorSlots 里声明（写未声明的 binding 是"
                             "VUID-VkWriteDescriptorSet-dstBinding-00315");
    }
    // 缁戠殑涓滆タ蹇呴』涓庡０鏄庣殑 DescriptorKind 涓€鑷淬€?
    // 鎶?samplerCube 缁戝埌 Texture2D 妲斤紙鎴栧弽涔嬶級椹卞姩涓嶄細鎶ラ敊锛屽彧浼氶噰鏍峰嚭鍨冨溇锛?
    // 鑰?鐢婚潰鑴?鏈€闅惧弽鎺ㄥ埌"缁戦敊绫诲瀷"銆傚垽鎹細cube 妲藉繀椤诲甫 cube_compatible锛?
    // 2D 妲藉繀椤讳笉甯︼紙甯︿簡璇存槑璋冪敤鏂规妸瀹冨綋 cube 鐢紝涓よ竟璁ょ煡宸茬粡鍒嗗弶锛夈€?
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
    w.dstArrayElement = 0;     // 姣忎釜 binding 鐨?descriptorCount 閮芥槸 1
  }

  // 绔嬫柟浣撹创鍥撅細view 鏄?VIEW_TYPE_CUBE锛屾弿杩扮閲岀殑 VkSampler 蹇呴』甯?
  // CUBE_COMPATIBLE 浣嶃€傜敱 command list 鍦?cube 缁戝畾鏃朵紶鍏ヨ繖鏍风殑閲囨牱鍣?
  // (瑙?VulkanCommandList::bind_sampled_texture 鐨?cube 鍒嗘敮)銆?
  // 杩欓噷鍙仛**浜嬪悗鏍￠獙**锛氫笉甯﹁浣嶅氨鏄庣‘鎶ラ敊锛岃€屼笉鏄椹卞姩缁欏嚭鏈畾涔夐噰鏍风粨鏋溿€?
  if (cube_compatible && sampler == VK_NULL_HANDLE) {
    return Status::Invalid(
        "VulkanPipeline::write_sampled_texture: 绔嬫柟浣撹创鍥惧繀椤讳紶鍏ュ甫 "
        "CUBE_COMPATIBLE 位的采样器(见 backend::cube_sampler_for)");
  }

  VkDescriptorImageInfo ii{};
  ii.sampler = sampler;
  ii.imageView = view;
  ii.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

  w.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
  w.descriptorCount = 1;
  w.pImageInfo = &ii;
  vkUpdateDescriptorSets(ctx_.device, 1, &w, 0, nullptr);
  return Status::Ok_();
}

const resources::DescriptorSlot* VulkanPipeline::descriptor_slot(u32 binding) const {
  // 鍙煡 set=0锛堟湰杞彧鏈?set0锛岃 create_descriptor_objects 鐨?set 妫€鏌ワ級銆?
  // 鐢?find_descriptor_slot_in_set 鑰屼笉鏄嚜宸遍亶鍘?binding锛氶偅寮犺〃甯?set锛?
  // 鍙寜 binding 閬嶅巻浼氬湪鍑虹幇 set1.b0 鏃堕殢鏈哄懡涓厛鍑虹幇鐨勯偅涓紙descriptor.h 閲?
  // 鐐瑰悕鐨勫潙锛夈€傜储寮曚竴鑷存€ч潬"鏌ヨ〃鍑芥暟鍙湁涓€涓?鏉ヤ繚璇侊紝涓嶉潬涓ゅ绠楁硶鎭板ソ鐩稿悓銆?
  if (descriptor_slots_.empty()) return nullptr;
  return resources::find_descriptor_slot_in_set(descriptor_slots_, /*set=*/0, binding);
}

// ---------------------------------------------------------------- init

Status VulkanPipeline::init() {
  if (desc_.samples == 0) desc_.samples = 1;
  if (shape_.samples == 0) shape_.samples = desc_.samples;
  if (!desc_.compute) shape_.samples = desc_.samples;

  // 绾蒋浠舵€佹棤浠庢帰娴嬭澶囦笂闄?鎸?128 / "涓嶉檺鍒堕噰鏍锋暟" 鏍￠獙 鈥斺€?鍙傛暟绾ч敊璇収鏍锋嫤銆?
  const u32 max_pc = has_ctx_ ? ctx_.props.limits.maxPushConstantsSize : kDefaultMaxPushConstants;
  const u32 sample_mask = 0;
  Status s = validate(desc_, max_pc, sample_mask);
  if (!s.ok()) return s;

  effective_depth_ = desc_.depth;
  push_constant_bytes_ = desc_.push_constant_bytes;
  // push range 鐨?stageFlags锛?*鍝釜闃舵鐪熺殑澹版槑浜?push 鍧楋紝灏卞彧缁欏摢涓樁娈?*銆?
  //
  // 鏇剧粡杩欓噷鏃犳潯浠跺啓 Vertex|Fragment銆傞偅鏄釜"鐪嬭捣鏉ュ緢绋?鐨勫啓娉曪紝瀹為檯鏄?46 鏉?
  // VUID-vkCmdPushConstants-offset-01796 鐨勬牴鍥狅細layout 澹版槑浜?FRAGMENT 浣嶇殑
  // [0,64) 鍖洪棿锛岃€屽紩鎿庡彧瀵?VERTEX 鎺?128B / 鍙 FRAGMENT 鎺?64B锛?
  // 浜庢槸"澹版槑浜嗗嵈娌′汉鎺?鐨勯偅涓€浣嶆垚浜嗘偓绌哄尯闂达紝鏍￠獙灞傞€愬抚鎶ラ敊銆?
  //
  // 鎵╁ぇ range 鏄不涓嶄簡瀹冪殑锛堥偅鍙細鎶婃偓绌轰綅浠庝竴浣嶅彉鎴愪袱浣嶏級锛屽敮涓€姝ｇ‘鐨勮涔夋槸
  // "璋佸０鏄庤皝鎷ユ湁"銆傛暟鎹潵婧愭槸鍙嶅皠琛細姣忎釜鍏ュ彛鍚勮嚜澹版槑鑷繁鐨?push 鍧楀昂瀵镐笌
  // stage_flags（入口级契约，见 CONVENTIONS 第四节），把本管线所有阶段的
  // **澹版槑浜嗛潪绌?push 鍧?*鐨?stage 浣嶆垨璧锋潵鍗冲彲銆?
  push_stage_mask_ = 0;
  for (const ShaderModule& m : desc_.stages) {
    const char* entry = m.entry_point;
    if (entry == nullptr || entry[0] == '\0') continue;  // validate() 宸叉嫤杩?
    auto push = reflect::find_push_constants_by_entry(entry);
    if (!push.ok()) continue;  // 鍚屼笂锛歷alidate() 宸叉嫤
    if (push.value()->size_bytes == 0) continue;  // 该阶段没有 push 块 → 不该有这一位
    push_stage_mask_ |= stage_bit(m.stage);
  }
  // 鍏滃簳锛氱绾垮０鏄庝簡 push 瀛楄妭鏁帮紝浣嗘墍鏈夐樁娈靛弽灏勫嚭鐨勫潡閮芥槸 0銆?
  //
  // 杩欑缁勫悎鍦?Vulkan 涓婃槸鑷浉鐭涚浘鐨勶細range 鐨?stageFlags **涓嶈兘涓?0**
  // 锛圴UID-VkPushConstantRange-stageFlags-requiredbitmask锛屽疄娴嬫牎楠屽眰鐩存帴鎶?
  // "stageFlags is zero" 骞惰 vkCreatePipelineLayout 澶辫触锛夈€傛垚鍥犳湁涓ょ锛?
  //   路 绠＄嚎鐢ㄧ殑鏄潪鍙嶅皠鏉ユ簮鐨勬ā鍧楋紙杞姸鎬?鑷€?SPIR-V锛夛紝鍙嶅皠琛ㄩ噷鏌ヤ笉鍒帮紱
  //   路 璋冪敤鏂瑰０鏄庝簡 push_constant_bytes 浣嗗疄闄呮病鏈変换浣?shader 鐢?push銆?
  // 杩欓噷**涓嶉潤榛樺缓甯冨眬**锛屼篃涓嶅伔鍋锋墿鎴?V|F锛氬墠鑰呬細璁?range 涓嶅悎瑙勶紝
  // 鍚庤€呮鏄?01796/01795 鍙嶅鍑洪棶棰樼殑閭ｄ釜"澶氬０鏄庝竴浣?鐨勮€佹瘺鐥呫€?
  // 鍙湁"纭疄澹版槑浜嗗瓧鑺傛暟鍗存病鏈変富浜?鎵嶈惤鍒拌繖閲岋紝姝ゆ椂閫€鍥炲巻鍙茶涓猴紙Vertex|Fragment锛?
  // 骞跺ぇ澹拌涓€鏉★紝璁╀汉鑳藉畾浣嶅埌鏄摢涓叆鍙ｆ病鍦ㄥ弽灏勮〃閲屻€?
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
  // 这是唯一不会撒谎的结果，并且大声留痕（不静默降级，见 D8）。  // 鍝堝笇蹇呴』瑕嗙洊闄勪欢褰㈢姸:鍚屼竴 desc 鍦?鏈夋繁搴?涓?鏃犳繁搴?鐨?pass 閲屾槸涓ゆ潯涓嶅悓鐨?
  // VkPipeline;鑻ュ搱甯岀浉鍚?璁惧灞傜殑绠＄嚎缂撳瓨浼氫覆鐢?鍛戒护娴佷篃浼氭妸涓ゆ潯绠＄嚎娣蜂负涓€璋堛€?
  // 榛樿褰㈢姸鏃?hash_pipeline_desc_with_shape 閫€鍖栦负 hash_pipeline_desc(鍚戝悗涓€鑷?銆?
  hash_ = hash_pipeline_desc_with_shape(desc_, shape_);

  // 鐢熸晥鐨勬弿杩扮妲戒綅琛?鈥斺€?鍏ㄥ悗绔?杩欐潯绠＄嚎澹版槑浜嗗摢浜涙Ы浣?鐨?*鍞竴鐪熺浉**銆?
  // 两套模型都要落到这里（见 vulkan_pipeline.h:219-222），不能只填新模型：
  //   * 鏃фā鍨嬶紙sampled_texture_slots > 0锛夊悎鎴?N 涓?Texture2D 妲斤紝binding = i锛?
  //   * 鏂版ā鍨嬶紙descriptorSlots 闈炵┖锛夊師鏍锋嫹涓€浠姐€?
  // 杩欐牱 `descriptor_slots_.empty()` 灏辩瓑浠蜂簬"鏈绾夸笉澹版槑浠讳綍鎻忚堪绗?锛?
  // set layout / pool / write_sampled_texture / descriptor_slot / 鍛戒护灞傜殑
  // descriptor_slot_kind 鍏ㄩ儴璇诲悓涓€浠斤紝涓嶄細鍑虹幇涓ゆ妸灏哄瓙瀵逛笉涓娿€?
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

  if (!has_ctx_ || ctx_.device == VK_NULL_HANDLE) {
    soft_ready_ = true;
    return Status::Ok_();
  }
  return desc_.compute ? build_compute() : build_graphics();
}

// ---------------------------------------------------------------- 鍥惧舰绠＄嚎

Status VulkanPipeline::create_render_pass() {
  // 闄勪欢鎺掑竷涓?vulkan_device_frame.cpp 鐨?create_pass() **蹇呴』閫愰」涓€鑷?*:
  //   [0]=color, [1]=depth(鑻ユ湁), 鏈€鍚?color resolve(MSAA 鏃惰拷鍔?
  // 璁惧甯ф彁浜や細浼樺厛澶嶇敤鏈嚱鏁板缓鐨?pass(pass_compatible),涓ゆ潯璺緞鎺掑竷涓嶅悓
  // 浼氬緱鍒颁袱绉嶈涓?鏋侀毦鎺掓煡銆?
  VkAttachmentDescription atts[3] = {};
  std::uint32_t att_count = 0;
  atts[0].format = vk_format_of(shape_.color_format);
  atts[0].samples = to_vk_samples(shape_.samples);
  // 鈿狅笍 绠＄嚎**鍐呭缓** pass 鎭掔敤 CLEAR,涓嶆寜 shape_.clear_* 鍒嗘敮銆?
  //
  // 2026-11-11 瀹氭(msaa 鐨?t6 寮曞叆銆侀殢鍗冲洖閫€):
  //   - loadOp 鏄?**闄勪欢鎻忚堪**銆佸垱寤烘椂鍥哄畾;`begin_pass` 鐨?pClearValues 鍙湪
  //     loadOp==CLEAR 鐨勯檮浠朵笂鐢熸晥銆傛墍浠?娓呬笉娓?鍦ㄧ绾胯繖涓€渚ф牴鏈棤娉曢€?pass 琛ㄨ揪銆?
  //   - 鏇剧粡鎸?shape_.clear_color/clear_depth 閫?LOAD,浣嗘繁搴﹂檮浠剁殑 initialLayout
  //     鎭掍负 UNDEFINED(涓嬮潰 atts[1].initialLayout),浜庢槸
  //     **LOAD + UNDEFINED 杩濆弽 VUID-VkAttachmentDescription-format-06699**:
  //     鏍￠獙灞傛姤閿欍€乸ass 鍐呭鏈畾涔?鈫?L3 鍦烘櫙/鎸ゅ嚭浣撹鐩栫巼鍙?0(鍍忕礌鐢ㄤ緥鍏ㄧ孩)銆?
  //   - 鍙︿竴涓柟鍚?鐢?clear 鏍囧織鍚﹀喅鏁存潯 pass 鐨勫鐢?鏇寸碂:浼氳 L3 鎵€鏈夌绾?pass
  //     閮戒笉澶嶇敤,瑙﹀彂 vkCmdDrawIndexed E-02684銆俧vx 璇曡繃涓€娆?宸插洖婊氥€?
  //
  // 缁撹:鍐呭缓 pass 鎭?CLEAR 寤?鐪熸"涓嶆竻灞?鐨勫彔鍔犲紡 pass 鐢?
  // `vulkan_device_frame.cpp::create_pass()` 鎸?*鏈 begin_pass 鐨勫疄闄呭舰鐘?*
  // 鏂板缓涓€寮?pass 鏉ヨ〃杈俱€傝繖鏄敮涓€鑷唇鐨勫垎宸ャ€?
  atts[0].loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
  atts[0].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
  atts[0].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
  atts[0].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
  // 浜ゆ崲閾惧浘涓庣灞忓浘鐨勫竷灞€濂戠害涓嶅悓(2026-11-11 淇?vkQueuePresentKHR E-01430):
  //   - 绂诲睆:UNDEFINED 鈫?GENERAL(璇诲洖璺緞鐨勭害瀹氭湯鎬?瑙?vulkan_target.cpp)
  //   - 浜ゆ崲閾?PRESENT_SRC_KHR 鈫?PRESENT_SRC_KHR(acquire 鎷垮埌鐨勫浘灏卞湪鍙?present 鐨勫竷灞€;
  //     鏈€佽嫢涓嶆槸 PRESENT_SRC_KHR,vkQueuePresentKHR 浼氭姤 "must be in PRESENT_SRC_KHR ...
  //     but is in GENERAL",帧被丢掉,用户看到黑屏/残帧)
  // 浠ュ墠杩欓噷鎭掑啓 GENERAL 鈥斺€?鍙浜ゆ崲閾捐矾寰勫鐢ㄧ绾胯嚜甯?pass,present 灏卞繀鍧忋€?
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

  // MSAA resolve 闄勪欢(鏂偣 B)銆傛病鏈?pResolveAttachments 鏃?澶氶噸閲囨牱棰滆壊
  // 涓嶄細闄嶉噰鏍锋垚鍗曢噰鏍峰浘鍍?璇诲洖鎷垮埌鐨勬槸鏈畾涔夊唴瀹广€備綅缃浐瀹氬湪鏈€鍚?
  // 鏈€佷笌鍗曢噰鏍锋椂鐨勯鑹查檮浠朵竴鑷?finalLayout=GENERAL),璇诲洖璺緞涓嶇敤鍒嗘敮銆?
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
    // resolve 鐨勭洰鏍囨槸鍗曢噰鏍烽偅寮犲浘:绂诲睆涓?GENERAL(璇诲洖濂戠害),
    // 浜ゆ崲閾句负 PRESENT_SRC_KHR(鍚﹀垯 present 鎶?E-01430 涓㈠抚)銆?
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

  // subpass 渚濊禆锛?*涓嶈兘鐪?*銆?
  //
  // loadOp=CLEAR/LOAD 涓庨殢鍚庣潃鑹插櫒鐨勯鑹插啓鍏ヤ箣闂?濡傛灉娌℃湁涓€鏉?EXTERNAL鈫抯ubpass 鐨?
  // 鎵ц/鍐呭瓨渚濊禆,瑙勮寖涓婄湅灏辨槸"鏈畾涔夐『搴?銆係wiftShader 瀵规鐨勫疄闄呰〃鐜版槸
  // **鏁寸墖鍖哄煙淇濇寔娓呭睆鑹层€佷竴鍍忕礌閮戒笉鍐?*,骞朵笖瀹屽叏涓嶆姤閿?鈥斺€?涓婂眰鍙細鎷垮埌涓€寮?
  // 骞插噣鐨勭┖鍥?鏋佹槗璇垽涓?鍑犱綍娌¤繘绠＄嚎/鍓旈櫎杩囨縺/鐫€鑹插櫒鍧愭爣閿欎簡"銆?
  //
  // create_pass()(vulkan_device_frame.cpp)涓庤繖閲屽繀椤讳繚鎸佷竴鑷?
  // 璁惧甯ф彁浜や細浼樺厛澶嶇敤**绠＄嚎鑷甫鐨?render pass**(瑙?BeginPass 鍥炴斁鍒嗘敮),
  // 鎵€浠ヤ袱鏉¤矾寰勭殑渚濊禆缂哄け浼氬緱鍒颁袱绉嶄笉鍚岃涓?鏇撮毦鎺掓煡銆?
  //
  // 鈿狅笍 鑰屼笖 render pass **鍏煎鎬?*鏈韩灏辨妸 dependencyCount 绠楄繘鍘讳簡:
  // 鏍￠獙灞傚師鏂?`vkCmdDraw(): dependencyCount is incompatible between
  // VkRenderPass ... and VkRenderPass ... (2 != 1)`(VUID-vkCmdDraw-renderPass-02684)銆?
  // 涔熷氨鏄"绠＄嚎鑷甫 pass 涓?create_pass 鐨勪緷璧栨潯鏁颁笉鍚?浼氳 vkCmdDraw
  // 鐩存帴琚垽鎴愪笉鍏煎 鈥斺€?鐢婚潰闈欓粯鍙樼┖銆傛墍浠ヨ繖閲?*蹇呴』閫愭潯瀵归綈 create_pass**:
  // 鍏ュ彛渚濊禆(EXTERNAL鈫?)+ 鍑哄彛渚濊禆(0鈫扙XTERNAL)銆?
  VkSubpassDependency dep{};
  dep.srcSubpass = VK_SUBPASS_EXTERNAL;
  dep.dstSubpass = 0;
  // 鍏ュ彛:srcStage 浠?TOP_OF_PIPE 璧?涓婃父鍙兘鏄?TRANSFER 鎴栧埆鐨?pass 鐨勯鑹插啓銆?
  dep.srcStageMask = VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT;
  dep.dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
                     VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT |
                     VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
  dep.srcAccessMask = 0;
  dep.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
  if (shape_.has_depth) {
    // 涓?create_pass 鍚屽彛寰?娣卞害娓呭睆/娣卞害鍐欑殑鍙鎬с€?
    dep.dstAccessMask |= VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT |
                         VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT;
  }
  dep.dependencyFlags = 0;
  // 鍑哄彛:pass 鏈熬鐨勫啓(鍚?MSAA resolve)瀵瑰悗缁?TRANSFER_READ / present 鍙銆?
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
  if (r != VK_SUCCESS) return Status::InitFailed(fmt_err("vkCreateRenderPass(绠＄嚎)", r));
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
    // pName 蹇呴』鏄骇鐗╅噷鐨?OpEntryPoint 鍚嶅瓧銆?
    //
    // 杩欓噷鏇剧粡鍐欐 "main"锛欸LSL 鏃朵唬姣忎釜 .spv 鍙湁涓€涓?"main"锛岀瓑浠凤紱
    // 迁到 Slang 多入口模块后，入口叫 l3SceneVS / pbrSceneFS …，写死 "main"
    // 会让校验层报 VUID-VkPipelineShaderStageCreateInfo-pName-00707
    // 锛坋ntry point not found锛夛紝椹卞姩渚у垯鍙兘鐩存帴宕╂簝 鈥斺€?鐥囩姸鏄?娓叉煋鍧忎簡"锛?
    // 鑰岀湡姝ｇ殑鍘熷洜鍦ㄥ缓绠＄嚎杩欎竴姝ャ€?
    //
    // 用模块自己携带的名字，不查表：调用方已经通过 make_shader_module()
    // 浠庡弽灏勮〃鎷垮埌杩囷紙鎷夸笉鍒板氨鏄?nullptr锛屼笅闈?fail-loud锛夛紝杩欓噷鍐嶆煡涓€閬?
    // 鍙細寮曞叆绗簩澶勭湡鐩搞€?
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

  // ---- 瑙嗗彛/瑁佸壀:鍔ㄦ€佺姸鎬?鍛戒护鍒楄〃閲岀殑 set_viewport / set_scissor 鍏ㄩ潬瀹? ----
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

  // ---- 鍏夋爡(R2:polygonMode 鎭?FILL;鍙湁鍓旈櫎 / 姝ｉ潰鍚?/ 娣卞害鍋忕Щ) ----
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

  // ---- 娣卞害/妯℃澘(P12:鍏ㄥ瓧娈? ----
  VkPipelineDepthStencilStateCreateInfo ds{};
  ds.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO;
  ds.depthTestEnable = desc_.depth.depthTest ? VK_TRUE : VK_FALSE;
  ds.depthWriteEnable = desc_.depth.depthWrite ? VK_TRUE : VK_FALSE;
  ds.depthCompareOp = to_vk_compare(desc_.depth.depthOp);
  ds.depthBoundsTestEnable = desc_.depth.depthConstWrite ? VK_TRUE : VK_FALSE;
  // depthConstWrite 鐨勮惤鍦?寮€鍚?depthBounds 骞舵妸涓婁笅鐣岄兘閽夊湪 depth_const,
  // 浜庢槸"閫氳繃娣卞害娴嬭瘯鐨勭墖鍏?鍙湁娣卞害鎭颁负璇ュ€肩殑閭ｄ竴鐗?缁撴灉鏄暣鐗囧啓鍚屼竴涓繁搴﹀€?
  // (P12:depthTest=OFF + depthWrite=ON 鏃?姘歌繙鏄剧ず鍐呴潰")銆?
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

  // ---- 绠＄嚎甯冨眬(R4 榛樿鍙缓 push constant range;P0 璧锋寜闇€甯?1 涓弿杩扮闆? ----
  VkPushConstantRange pcr{};
  pcr.stageFlags = static_cast<VkShaderStageFlags>(push_stage_mask_);
  pcr.offset = 0;
  pcr.size = push_constant_bytes_;
  // 鍒ゆ嵁鏄?descriptor_slots_ 鏄惁涓虹┖锛坕nit() 宸叉妸涓ゅ妯″瀷閮借惤杩涘幓锛夛紝
  // 涓嶅啀鐪?sampled_texture_slots 鈥斺€?鏂版ā鍨嬮偅涓€兼亽涓?0锛屾寜瀹冨垽浼氭紡寤?set銆?
  // 涓虹┖鏃朵笅闈笁琛屼繚鎸佸巻鍙茶涓?setLayoutCount=0/pSetLayouts=nullptr)锛?
  // 鏃㈡湁绠＄嚎涓?golden 涓嶅彉銆?
  //
  // 鍙橀噺鍚嶅繀椤诲彨 desc_status 鑰屼笉鏄?ds:鏈嚱鏁颁笂闈㈠凡缁忔湁涓€涓?
  // `VkPipelineDepthStencilStateCreateInfo ds`(P12 鐨勬繁搴?妯℃澘鐘舵€?,
  // 涓よ€呭悓鍚嶄細鏁翠綋缂栬瘧澶辫触(C2371 閲嶅畾涔?銆傛敼鐨勬槸鍚嶅瓧,涓嶆槸璇箟銆?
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

// ---------------------------------------------------------------- 璁＄畻绠＄嚎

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
  // 璁＄畻绠＄嚎鍚屾牱鑳藉０鏄庨噰鏍风汗鐞嗘Ы锛堝垽鎹悓鍥惧舰绠＄嚎锛歞escriptor_slots_ 闈炵┖锛夈€?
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
  // 鍚屽浘褰㈢绾匡細pName 鍙栨ā鍧楄嚜甯﹀叆鍙ｅ悕锛屼笉鍐欐 "main"锛堣涓婇潰閭ｆ娉ㄩ噴锛夈€?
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

// WATCHER_PROBE_182532
