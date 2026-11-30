// MagicBlocks SDK —— L1 反射驱动布局的**实现**
//
// 配套说明见 resources/shader_reflection.h（为什么烘焙、三条硬规则）。
// 本文件只有一件事要做：把烘焙表**确定性**地翻译成 L1 的值类型，并在翻译
// 与校验的每个岔路口 fail-loud。
//
// 纪律：
//   * 本文件**不分配 GPU 内存**、不碰设备（G4/C7 —— 它只产出 CPU 侧的值）；
//   * 不读时钟、不用随机数（命令回放/像素回归依赖确定性）；
//   * 任何"映射不出来"都返回明确 Status，绝不返回"差不多能用"的默认值。
#include "magicblocks/resources/shader_reflection.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <set>
#include <string>
#include <utility>
#include <vector>

// 反射契约的**唯一**数据源：构建期由 mb_shader_tool 用 slang 反射 + SPIR-V
// 对账产出的生成头。本文件末尾的 detail::AdaptedEntries() 把它摊平成
// ShaderEntrySpec。为什么要摊平（而不是让消费侧直接用生成头的类型）见
// shader_reflection_table.h 的文件头 —— 一句话：公开 API 的契约稳定，
// 数据源可以换，但不许有两份。
#include "shader_reflection_table.h"
#include "magicblocks_shader_reflection.h"

namespace magicblocks::resources::reflect {

namespace {

namespace gen = ::magicblocks::shader_reflection;

std::string num(u32 v) { return std::to_string(v); }

// 字段是否"落在某条顶点流里"。无绑定输入既没有 location 也没有偏移。
bool param_is_bound(const VertexInputParam& p) {
  return !p.no_binding && p.location != kNoLocation && p.offset_in_vertex != kNoOffset;
}

// 顶点输入的参数名是不是 SV_* 系统值风格。
//
// 为什么要在**消费端**再查一遍：烘焙时已经按 slang 的 VaryingInput category
// 过滤过，但表可能被人手改过（或者将来工具回归）。系统值一旦混进绑定列表，
// stride 会凭空多出 4 字节 —— 症状是"从第二个顶点起全错位、零报错"，
// 与那个 36/48 字节的历史事故是同一种故障，所以这里再挡一次。
bool looks_like_system_value(const char* name) {
  if (name == nullptr) return false;
  return name[0] == 's' && name[1] == 'v' && name[2] == '_';
}

// 统计某条流里出现的 location 是否**互不重复**。
//
// 这里**刻意不再要求连续**。曾经的实现要求"该流最小 location 到最大 location
// 之间一个不缺"，理由是"移动端驱动上跳号是性能陷阱"。实践推翻了它：
//
//   Slang 的多参数顶点入口会按「累计基准 + 声明值」重排 location，
//   l3SceneVS 的真实形状是 0..3（顶点流）+ 8..14（实例流），4..7 是重排留下
//   的空档 —— 那不是"我们漏了四个属性"，而是**编译器的既定产出**。
//   把它判成错误，等于要求反射认可一种 shader 并没有采用的布局。
//
// 更强的一点是：location 空间是所有流共用的全局编号，单看一条流根本判不出
// "跳号"是不是合法（4..7 属于别的流很正常）。跨流之间的重叠检测在
// validate_vertex_layout_shape 里做，那里能看到全部流。
//
// 保留的唯一硬约束是**同一条流内不能重复**：两个属性抢同一个 location，
// 驱动只会给其中一个喂数据，另一个恒为 0 —— 静默错值，必须挡。
Status check_locations_unique_within_stream(const std::vector<const VertexInputParam*>& bound,
                                            const char* entry, const char* struct_name) {
  if (bound.empty()) return Status::Ok_();
  std::set<u32> seen;
  for (const VertexInputParam* p : bound) {
    if (!seen.insert(p->location).second) {
      return Status::Invalid(std::string("反射契约 ") + entry + " → " + struct_name +
                             ": location " + num(p->location) + " 重复（属性 " + p->name + "）");
    }
  }
  return Status::Ok_();
}

}  // namespace

// ---------------------------------------------------------------- 入口三元组

bool EntryKey::same(const char* a, const char* b) {
  // 空指针按空串处理：三个字段都可能没填，比较时不该因此崩。
  const char* sa = a == nullptr ? "" : a;
  const char* sb = b == nullptr ? "" : b;
  return std::strcmp(sa, sb) == 0;
}

std::string describe_key(const EntryKey& key) {
  std::string out = key.module == nullptr ? "<null>" : key.module;
  out += "::";
  out += key.entry == nullptr ? "<null>" : key.entry;
  out += "(";
  out += key.stage == nullptr || key.stage[0] == '\0' ? "?" : key.stage;
  out += ")";
  return out;
}

// ---------------------------------------------------------------- 查询入口

device::Result<const ShaderEntrySpec*> find_entry(const EntryKey& key) {
  // 三个字段缺一不可：任何一个是空串都说明调用方没想清楚要查哪个入口，
  // 这时返回"最像的那个"是最糟的做法 —— 会把 A 的契约静默挂到 B 上。
  const std::string where = "reflect::find_entry(" + describe_key(key) + ")";
  if (key.module == nullptr || key.module[0] == '\0') {
    return Status::Invalid(where + ": module 为空（三元组 (module, entry, stage) 缺一不可）");
  }
  if (key.entry == nullptr || key.entry[0] == '\0') {
    return Status::Invalid(where + ": entry 为空（三元组缺一不可）");
  }
  if (key.stage == nullptr || key.stage[0] == '\0') {
    return Status::Invalid(where + ": stage 为空（三元组缺一不可）");
  }
  const ShaderEntrySpec* const entries = detail::AdaptedEntries();
  const u32 count = detail::AdaptedEntryCount();
  for (u32 i = 0; i < count; ++i) {
    if (entries[i].key == key) return &entries[i];
  }
  // 找不到时把"同模块同阶段有哪些入口"列出来：迁移期最常见的错误是
  // stage 写成 "vs"/"fs" 或入口名大小写不对，只说"没有"等于让人干瞪眼。
  std::string hint;
  for (u32 i = 0; i < count; ++i) {
    const EntryKey& c = entries[i].key;
    if (EntryKey::same(c.module, key.module) && EntryKey::same(c.stage, key.stage)) {
      if (!hint.empty()) hint += ", ";
      hint += c.entry;
    }
  }
  return Status::Invalid(where + ": 反射表里没有这个入口" +
                         (hint.empty() ? "（该模块该阶段也没有任何入口）"
                                       : "（该模块该阶段现有：" + hint + "）") +
                         "。烘焙产物与源码不同步？先重新生成 magicblocks_shader_reflection.h");
}

// 按内嵌符号名反查 SPIR-V 的 OpEntryPoint 名字。
//
// 表里 EntryKey::entry **本身**就是 OpEntryPoint 名（"cubeVS"/"fullscreenVS"…），
// 所以这里只是把 symbol（C++ 数组名 "kCubeVS"）翻译成它。两者不是同一个字符串：
//   symbol  = kCubeVS          ← magicblocks_shaders.h 里的数组名，带 k 前缀
//   entry   = cubeVS           ← SPIR-V 里的 OpEntryPoint，pName 要的就是这个
// 曾经全仓库写死 "main"，在单入口 GLSL 上等价；多入口模块之后必须点名。
const char* entry_point_name_for_symbol(const char* symbol) {
  if (symbol == nullptr || symbol[0] == '\0') return nullptr;
  const ShaderEntrySpec* const entries = detail::AdaptedEntries();
  const u32 count = detail::AdaptedEntryCount();
  for (u32 i = 0; i < count; ++i) {
    if (EntryKey::same(entries[i].symbol, symbol)) return entries[i].key.entry;
  }
  return nullptr;
}

// resources::pipeline.h 里 make_shader_module() 用的查表入口。
// 放在这里而不是 pipeline.h 里内联，是为了让 pipeline.h 不必包含反射头
// （反射头本身要用 res::VertexLayout 等类型，互相包含会成环）。
const char* shader_entry_point_for_symbol(const char* symbol) {
  return entry_point_name_for_symbol(symbol);
}

device::Result<const VertexInputSpec*> find_vertex_input(const EntryKey& key) {
  auto e = find_entry(key);  if (!e.ok()) return e.status();
  return &e.value()->vertex_input;
}

device::Result<const DescriptorSpec*> find_descriptors(const EntryKey& key) {
  auto e = find_entry(key);
  if (!e.ok()) return e.status();
  return &e.value()->descriptors;
}

device::Result<const PushConstantSpec*> find_push_constants(const EntryKey& key) {
  auto e = find_entry(key);
  if (!e.ok()) return e.status();
  return &e.value()->push_constants;
}

device::Result<const PushConstantSpec*> find_push_constants_by_entry(const char* entry_name) {
  const std::string where = "reflect::find_push_constants_by_entry(" +
                            std::string(entry_name == nullptr ? "<null>" : entry_name) + ")";
  if (entry_name == nullptr || entry_name[0] == '\0') {
    return Status::Invalid(where + ": 入口名为空");
  }
  const ShaderEntrySpec* const entries = detail::AdaptedEntries();
  const u32 count = detail::AdaptedEntryCount();
  const PushConstantSpec* found = nullptr;
  for (u32 i = 0; i < count; ++i) {
    if (!EntryKey::same(entries[i].key.entry, entry_name)) continue;
    if (found != nullptr) {
      // 名字本该唯一。真撞了却随便挑一个，等于让调用方的校验随机化 ——
      // 这里宁可拒绝，也不返回"第一个碰上的"。
      return Status::Invalid(where + ": 入口名在反射表里不唯一（至少出现在 " +
                             describe_key(found->key) + " 与 " +
                             describe_key(entries[i].key) +
                             "）。表结构被改坏了？先重新生成 magicblocks_shader_reflection.h");
    }
    found = &entries[i].push_constants;
  }
  if (found == nullptr) {
    return Status::Invalid(where + ": 反射表里没有这个入口名。" +
                           "烘焙产物与源码不同步？先重新生成 magicblocks_shader_reflection.h");
  }
  return found;
}

// 与 find_push_constants_by_entry 完全同构，只是取 descriptors 而不是 push_constants。
// t34 B 之后管线布局必须跟着 .slang 走，后端只有入口名可用，所以这个口子是必须的。
device::Result<const DescriptorSpec*> find_descriptors_by_entry(const char* entry_name) {
  const std::string where = "reflect::find_descriptors_by_entry(" +
                            std::string(entry_name == nullptr ? "<null>" : entry_name) + ")";
  if (entry_name == nullptr || entry_name[0] == '\0') {
    return Status::Invalid(where + ": 入口名为空");
  }
  const ShaderEntrySpec* const entries = detail::AdaptedEntries();
  const u32 count = detail::AdaptedEntryCount();
  const DescriptorSpec* found = nullptr;
  for (u32 i = 0; i < count; ++i) {
    if (!EntryKey::same(entries[i].key.entry, entry_name)) continue;
    if (found != nullptr) {
      return Status::Invalid(where + ": 入口名在反射表里不唯一（至少出现在 " +
                             describe_key(found->key) + " 与 " +
                             describe_key(entries[i].key) +
                             "）。表结构被改坏了？先重新生成 magicblocks_shader_reflection.h");
    }
    found = &entries[i].descriptors;
  }
  if (found == nullptr) {
    return Status::Invalid(where + ": 反射表里没有这个入口名。" +
                           "烘焙产物与源码不同步？先重新生成 magicblocks_shader_reflection.h");
  }
  return found;
}

// 取某个入口里指定 set/binding 的 UNIFORM_BUFFER 块。push constant 迁 UBO 之后，
// "C++ 结构体大小 == shader 块大小"这条契约就只剩这里能表达（block_bytes 是 std140 大小）。
device::Result<const DescriptorBinding*> find_uniform_block(const EntryKey& key, u32 set,
                                                           u32 binding) {
  const std::string where = "reflect::find_uniform_block(" + describe_key(key) + ", set=" +
                            num(set) + ", binding=" + num(binding) + ")";
  auto spec = find_descriptors(key);
  if (!spec.ok()) return spec.status();
  for (u32 i = 0; i < spec.value()->binding_count; ++i) {
    const DescriptorBinding& d = spec.value()->bindings[i];
    if (d.set != set || d.binding != binding) continue;
    if (d.descriptor_type != kUniformBuffer) {
      return Status::Invalid(where + ": 该 binding 上声明的是描述符类型 " + num(d.descriptor_type) +
                             "（" + (d.name == nullptr ? "<unnamed>" : d.name) +
                             "），不是 UNIFORM_BUFFER(" + num(kUniformBuffer) + ")");
    }
    return &d;
  }
  return Status::Invalid(where + ": 该入口没有在 set=" + num(set) + " binding=" + num(binding) +
                         " 上声明常量块。push constant 迁 UBO 之后，块必须显式落在某个"
                         " binding 上；找不到说明 .slang 改了而反射头没重新生成，"
                         "或者调用方记错了 binding 号");
}

device::Result<u32> max_push_constant_bytes(const ShaderModule* stages, u32 count) {
  if (stages == nullptr || count == 0) return 0u;
  u32 max_bytes = 0;
  for (u32 i = 0; i < count; ++i) {
    const char* entry = stages[i].entry_point;
    auto pc = find_push_constants_by_entry(entry);
    if (!pc.ok()) {
      // 不跳过：跳过等于把没查过的阶段当成"没有 push 块"，最后算出来的
      // 尺寸会偏小，而这个偏小只会在画面上体现（读到缓冲区外/残留值）。
      return pc.status();
    }
    if (pc.value()->size_bytes > max_bytes) max_bytes = pc.value()->size_bytes;
  }
  return max_bytes;
}

u32 entry_count() { return detail::AdaptedEntryCount(); }

device::Result<const ShaderEntrySpec*> entry_at(u32 index) {
  const u32 count = detail::AdaptedEntryCount();
  if (index >= count) {
    return Status::Invalid("reflect::entry_at: 序号越界（" + num(index) + " >= " +
                           num(count) + "）");
  }
  return &detail::AdaptedEntries()[index];
}

u64 table_fingerprint() {
  // FNV-1a 64，喂进去的是"语义"而不是字节：名字、location、格式、偏移、绑定、
  // 描述符与 push constant 的每个数值。表里加个注释或换行不影响指纹，
  // 但任何一条布局变化都会换指纹 —— 命令流/日志里记一份就够追溯了。
  u64 h = 0xcbf29ce484222325ull;
  auto mix_byte = [&h](std::uint8_t b) {
    h ^= b;
    h *= 0x100000001b3ull;
  };
  auto mix_str = [&mix_byte](const char* s) {
    if (s == nullptr) {
      mix_byte(0xFF);
      return;
    }
    for (const char* p = s; *p != '\0'; ++p) mix_byte(static_cast<std::uint8_t>(*p));
    mix_byte(0);
  };
  auto mix_u32 = [&mix_byte](u32 v) {
    for (int i = 0; i < 4; ++i) mix_byte(static_cast<std::uint8_t>((v >> (i * 8)) & 0xFFu));
  };
  const ShaderEntrySpec* const entries = detail::AdaptedEntries();
  const u32 count = detail::AdaptedEntryCount();
  for (u32 i = 0; i < count; ++i) {
    const ShaderEntrySpec& e = entries[i];
    mix_str(e.key.module);
    mix_str(e.key.entry);
    mix_str(e.key.stage);
    mix_str(e.symbol);
    const VertexInputSpec& vi = e.vertex_input;
    mix_u32(vi.stream_count);
    for (u32 s = 0; s < vi.stream_count; ++s) {
      const VertexStream& st = vi.streams[s];
      mix_u32(st.binding);
      mix_u32(st.stride);
      mix_u32(st.instanced ? 1u : 0u);
      mix_u32(st.param_count);
      for (u32 p = 0; p < st.param_count; ++p) {
        const VertexInputParam& pr = st.params[p];
        mix_str(pr.name);
        mix_u32(pr.location);
        mix_u32(pr.vk_format);
        mix_u32(pr.offset_in_vertex);
        mix_u32(pr.size_bytes);
        mix_u32(pr.binding);
        mix_u32(pr.instanced ? 1u : 0u);
        mix_u32(pr.no_binding ? 1u : 0u);
      }
    }
    const DescriptorSpec& ds = e.descriptors;
    mix_u32(ds.binding_count);
    for (u32 b = 0; b < ds.binding_count; ++b) {
      const DescriptorBinding& d = ds.bindings[b];
      mix_str(d.name);
      mix_u32(d.set);
      mix_u32(d.binding);
      mix_u32(d.descriptor_type);
      mix_u32(d.count);
      mix_u32(d.stage_flags);
      mix_u32(d.is_cube ? 1u : 0u);
      // t26:块大小进哈希。否则两份只差 UBO 块大小的管线描述会撞同一个哈希,
      // 拿到同一份缓存管线 —— 而那正是 range 下限校验读的字段。
      mix_u32(d.block_bytes);
      // UBO 成员布局也进哈希：总大小相同、成员错位的两份契约不能共用一个指纹。
      for (u32 f = 0; f < d.uniform_field_count; ++f) {
        mix_u32(d.uniform_fields[f].offset);
        mix_u32(d.uniform_fields[f].size);
      }
    }
    mix_u32(e.push_constants.size_bytes);
    mix_u32(e.push_constants.stage_flags);
  }
  return h;
}

// ---------------------------------------------------------------- 格式映射

u32 vk_format_byte_width(u32 vk_format) {
  switch (vk_format) {
    case kFormatR8G8B8A8_UNORM:
    case kFormatR8G8B8A8_SRGB:
    case kFormatR32_SFLOAT:
    case kFormatR32_UINT:
    case kFormatR32_SINT:
      return 4;
    case kFormatR16G16_SFLOAT:
    case kFormatR32G32_SFLOAT:
    case kFormatR32G32_UINT:
    case kFormatR32G32_SINT:
      return 8;
    case kFormatR32G32B32_SFLOAT:
    case kFormatR32G32B32_UINT:
    case kFormatR32G32B32_SINT:
      return 12;
    case kFormatR32G32B32A32_SFLOAT:
    case kFormatR32G32B32A32_UINT:
    case kFormatR32G32B32A32_SINT:
      return 16;
    default:
      return 0;
  }
}

device::Result<VertexFormat> to_vertex_format(u32 vk_format) {
  switch (vk_format) {
    case kFormatR32_SFLOAT:
      return VertexFormat::Float;
    case kFormatR32G32_SFLOAT:
      return VertexFormat::Float2;
    case kFormatR32G32B32_SFLOAT:
      return VertexFormat::Float3;
    case kFormatR32G32B32A32_SFLOAT:
      return VertexFormat::Float4;
    // 归一化 8 位：C++ 侧就是 std::uint8_t[4]，值域 [0,1]。
    // 这条格式路线装不下 2.0 之类的哨兵值（上一轮试过"G=2.0 当标记位"，
    // 在 ubyte4 上根本不可能实现），所以这里连"扩展"的念头都不要有。
    case kFormatR8G8B8A8_UNORM:
      return VertexFormat::UByte4Norm;
    case kFormatR16G16_SFLOAT:
      return VertexFormat::Short2;  // 16 位半精度对：L1 里语义最近的取值
    case kFormatR16G16B16A16_SFLOAT:
      return VertexFormat::Short4;
    // 规则 I：注入的 gl_VertexIndex / gl_InstanceIndex 是 uint 顶点属性。
    // 注意这里**不吃** R32_SINT / R32G32_*_UINT 之类"宽度相近"的格式：索引是
    // 标量 uint，格式放宽会让后端喂错类型（std430 里 uint 与 int 的读取语义不同，
    // 负数索引会变成极大值）。
    case kFormatR32_UINT:
      return VertexFormat::UInt;
    default:
      // 明确 Unsupported：res::VertexFormat 是**受限**枚举，没有对应取值时
      // 不允许"凑一个宽度相同的"糊过去（那会让 shader 读到错误的 decoded 值）。
      return Status::Unsupported("reflect::to_vertex_format: format=" + num(vk_format) +
                                 " 在 res::VertexFormat 里没有对应取值"
                                 "（需要的格式先加进 L1 枚举与后端映射，不要在这里降级）");
  }
}

device::Result<ScalarKind> to_scalar_kind(u32 vk_format) {
  switch (vk_format) {
    case kFormatR32_SFLOAT:
    case kFormatR32G32_SFLOAT:
    case kFormatR32G32B32_SFLOAT:
    case kFormatR32G32B32A32_SFLOAT:
    case kFormatR16G16_SFLOAT:
    case kFormatR16G16B16A16_SFLOAT:
      return ScalarKind::Float;
    case kFormatR8G8B8A8_UNORM:
    case kFormatR8G8B8A8_SRGB:
      return ScalarKind::Unorm;
    case kFormatR32_UINT:
    case kFormatR32G32_UINT:
    case kFormatR32G32B32_UINT:
    case kFormatR32G32B32A32_UINT:
      return ScalarKind::Uint;
    case kFormatR32_SINT:
    case kFormatR32G32_SINT:
    case kFormatR32G32B32_SINT:
    case kFormatR32G32B32A32_SINT:
      return ScalarKind::Sint;
    default:
      return Status::Invalid("reflect::to_scalar_kind: 未知 format=" + num(vk_format));
  }
}

// ---------------------------------------------------------------- 表 → L1 布局

Status validate_vertex_layout_shape(const VertexLayout& layout, const char* context) {
  const std::string ctx = context == nullptr ? std::string("reflect::validate_vertex_layout_shape")
                                             : std::string(context);
  std::set<u32> bindings;
  for (const VertexInputBinding& b : layout.bindings) {
    if (b.stride == 0) {
      return Status::Invalid(ctx + ": 顶点绑定 " + num(b.binding) + " 的 stride 必须 > 0");
    }
    if (!bindings.insert(b.binding).second) {
      return Status::Invalid(ctx + ": 顶点绑定 " + num(b.binding) + " 重复声明");
    }
  }
  std::set<u32> locations;
  for (const VertexAttribute& a : layout.attributes) {
    if (bindings.find(a.binding) == bindings.end()) {
      return Status::Invalid(ctx + ": 属性 location=" + num(a.location) + " 引用了不存在的绑定 " +
                             num(a.binding));
    }
    const u32 width = vertex_format_size(a.format);
    if (width == 0) {
      return Status::Invalid(ctx + ": 属性 location=" + num(a.location) + " 的格式宽度为 0");
    }
    for (const VertexInputBinding& b : layout.bindings) {
      if (b.binding != a.binding) continue;
      if (a.offset + width > b.stride) {
        return Status::Invalid(ctx + ": 属性 location=" + num(a.location) + " 在绑定 " +
                               num(a.binding) + " 上越界（offset " + num(a.offset) + " + 宽度 " +
                               num(width) + " > stride " + num(b.stride) + "）");
      }
    }
    if (!locations.insert(a.location).second) {
      return Status::Invalid(ctx + ": 属性 location=" + num(a.location) + " 重复");
    }
  }
  if (!locations.empty()) {
    // ★ 这里曾经是"从 0 开始逐个查，缺任何一个就报跳号"，即要求 location
    //   全局是 0..N-1 的密集合。随后又改成"每条绑定内部连续"。**两个都不成立**：
    //
    //   slangc 对多参数 vertex entry point 按"参数累积基址 + 源码声明值"
    //   分配 location。实测 l3SceneVS(MeshVert v, InstAttr i /*声明 4..10*/)
    //   的产物是 0..3 加 8..14 —— 第二个参数整体后移 4，位移量是**该参数之前
    //   所有参数的字段数**，不是常量，所以实例流内部也不连续：4..7 与 8..14
    //   之间隔着一段由声明值留下的空洞（实测 7 个字段整体 +4，落到 8..14）。
    //
    //   按"绑定内连续"判，这份**正确**的布局仍会被判成"顶点绑定 1 内部跳号"，
    //   继续把正确的管线挡在门外，并把人引向"去把 shader 改回 4..10"这个
    //   恰好相反的修法。
    //
    // 真正成立的不变量只有两条：
    //   (1) 同一个 location 不能被两个属性占用（above 已查）；
    //   (2) 属性的 offset + 宽度不得越过其绑定的 stride（above 已查）。
    // "从哪开始、中间有没有洞"由反射源（真实 SPIR-V）决定，这里不做二次猜测 ——
    // 手写一套更严的规则，只会和编译器产出打架。
  }
  return Status::Ok_();
}

device::Result<VertexLayout> make_vertex_layout(const VertexInputSpec& spec) {
  VertexLayout layout;
  const std::string entry = describe_key(spec.key);

  for (u32 s = 0; s < spec.stream_count; ++s) {
    const VertexStream& stream = spec.streams[s];
    VertexInputBinding b;
    b.binding = stream.binding;
    b.stride = stream.stride;
    b.instanced = stream.instanced;
    layout.bindings.push_back(b);

    for (u32 p = 0; p < stream.param_count; ++p) {
      const VertexInputParam& param = stream.params[p];
      // 系统值不得混进绑定列表（见文件头硬规则 2）。
      if (looks_like_system_value(param.name) && param_is_bound(param)) {
        return Status::Invalid(std::string("reflect::make_vertex_layout(") + entry + "): 参数 " +
                               param.name + " 是系统值却带了绑定（location " +
                               num(param.location) + " / offset " + num(param.offset_in_vertex) +
                               "）—— 系统值不是顶点属性，会让 stride 凭空变长");
      }
      if (!param_is_bound(param)) continue;

      if (param.binding != stream.binding) {
        return Status::Invalid(std::string("reflect::make_vertex_layout(") + entry + "): 参数 " +
                               param.name + " 声明属于绑定 " + num(param.binding) +
                               "，却排在绑定 " + num(stream.binding) + " 的流里");
      }
      if (param.instanced != stream.instanced) {
        return Status::Invalid(std::string("reflect::make_vertex_layout(") + entry + "): 参数 " +
                               param.name + " 的 step rate 与其所在绑定 " + num(stream.binding) +
                               " 不一致（instanced=" + std::string(stream.instanced ? "true" : "false") +
                               "）");
      }
      auto fmt = to_vertex_format(param.vk_format);
      if (!fmt.ok()) {
        return Status(fmt.status().code, std::string("reflect::make_vertex_layout(") + entry +
                                             ") 参数 " + param.name + ": " + fmt.status().message);
      }
      if (vertex_format_size(fmt.value()) != param.size_bytes) {
        return Status::Invalid(std::string("reflect::make_vertex_layout(") + entry + "): 参数 " +
                               param.name + " 的格式宽度 " + num(vertex_format_size(fmt.value())) +
                               " 与烘焙的 size_bytes " + num(param.size_bytes) + " 不一致");
      }
      VertexAttribute a;
      // 名字照抄反射值，**只用于诊断**（见 pipeline.h VertexAttribute::name 的
      // 禁令）。刻意不在这里拿它做任何比对/查表：顶点输入的身份是 location。
      // 反射名在 `-obfuscate` 下会整体消失（实测见 .probe-tmp/t28/FACTS.txt），
      // 依赖它的逻辑会在那个编译形态下静默失效。
      a.name = param.name;
      a.location = param.location;
      a.binding = stream.binding;
      a.format = fmt.value();
      a.offset = param.offset_in_vertex;
      layout.attributes.push_back(a);
    }
  }

  // 构造完立刻自检：把"布局形状不对"挡在构造点，而不是几层之外的建管线里。
  const Status s = validate_vertex_layout_shape(layout, "reflect::make_vertex_layout");
  if (!s.ok()) return s;
  // 来源标记：这份布局的每一个 location/format/offset 都来自反射产物。
  // 后端据此区分"反射出来的"与"人拍脑袋 push_back 的"（见 VertexLayout::reflected）。
  layout.reflected = true;
  return layout;
}

device::Result<VertexLayout> make_vertex_layout(const EntryKey& key) {
  auto spec = find_vertex_input(key);
  if (!spec.ok()) return spec.status();
  return make_vertex_layout(*spec.value());
}


// ---------------------------------------------------------------- CPU 侧人为绑定
//
// 设计理由全写在 shader_reflection.h 的「CPU 侧人为绑定（t52-D3）」小节里。
// 这里只强调一件事：**本小节不生产任何默认值**。反射回答"这条流要几个 location、
// 每个多宽、是不是逐实例"，人回答"这些 location 在 CPU 内存里长什么样"，
// 两边对不上就是 Invalid —— 没有"取第一个候选"、没有"缺字段就补 0"、
// 没有"stride 猜 sizeof(某个结构体)"。

namespace {

// 某条流的反射属性，按 location 升序（= 该流内部的字节顺序）。
//
// 为什么按 location 排而不是按声明序：反射里 params 的顺序是 slangc 的产出顺序，
// 而"第 i 个字段对应第 i 个 location"是本契约的对齐口径。用 location 排序把两者
// 钉死，顺带把"跨流 location 有空洞"这件事自动消解（空洞属于别的流，不参与本条
// 流的排序）。
device::Result<std::vector<const VertexInputParam*>> bound_params_of_stream(
    const VertexInputSpec& spec, const VertexStream& stream, const std::string& where) {
  std::vector<const VertexInputParam*> bound;
  for (u32 p = 0; p < stream.param_count; ++p) {
    const VertexInputParam& pr = stream.params[p];
    if (looks_like_system_value(pr.name) && param_is_bound(pr)) {
      return Status::Invalid(where + ": 参数 " + std::string(pr.name == nullptr ? "<unnamed>" : pr.name) +
                             " 是系统值却带了绑定 —— 系统值不是顶点属性，会让 stride 凭空变长");
    }
    if (!param_is_bound(pr)) continue;
    if (pr.binding != stream.binding) {
      return Status::Invalid(where + ": 参数 " + std::string(pr.name == nullptr ? "<unnamed>" : pr.name) +
                             " 声明属于绑定 " + num(pr.binding) + "，却排在绑定 " +
                             num(stream.binding) + " 的流里");
    }
    bound.push_back(&pr);
  }
  std::sort(bound.begin(), bound.end(),
            [](const VertexInputParam* a, const VertexInputParam* b) {
              return a->location < b->location;
            });
  const Status uniq =
      check_locations_unique_within_stream(bound, describe_key(spec.key).c_str(), "cpu-binding");
  if (!uniq.ok()) return uniq;
  return bound;
}

}  // namespace

device::Result<BoundVertexStream> bind_cpu_vertex_stream(const VertexInputSpec& spec,
                                                         const CpuVertexBinding& cpu) {
  const std::string entry = describe_key(spec.key);
  const std::string cpu_name = cpu.cpu_struct == nullptr ? std::string("<null>") : std::string(cpu.cpu_struct);
  const std::string where = "reflect::bind_cpu_vertex_stream(" + entry + " ← " + cpu_name + ")";
  auto fail = [&](const std::string& why) { return Status::Invalid(where + ": " + why); };

  // ---- 0. 语义键必须给出。空键无法认领，也无法进生成头的 cpu_struct 列。
  if (cpu_name.empty() || cpu_name == "<null>") {
    return fail("cpu_struct 为空 —— CPU 侧绑定必须自报是哪个 C++ 结构体/字节块，"
                "空键无法与生成头的 cpu_struct 列对账");
  }

  // ---- 1. 认领是哪条流。
  //
  // binding >= 0：显式指定，必须存在（同一入口有多条逐顶点流时才需要）。
  // binding <  0：由反射决定 —— 但只在**恰好一条**流时才无歧义。两条以上就让
  // 调用方把 binding 写下来：这里猜错一次（认领成实例流）的表现是"每顶点数据
  // 按每实例步长读"，画面错而 Vulkan 一声不响。
  const VertexStream* stream = nullptr;
  if (cpu.binding >= 0) {
    for (u32 s = 0; s < spec.stream_count; ++s) {
      if (spec.streams[s].binding == static_cast<u32>(cpu.binding)) {
        stream = &spec.streams[s];
        break;
      }
    }
    if (stream == nullptr) {
      std::string have;
      for (u32 s = 0; s < spec.stream_count; ++s) {
        if (!have.empty()) have += ", ";
        have += num(spec.streams[s].binding);
      }
      return fail("显式要求绑定 " + num(static_cast<u32>(cpu.binding)) + "，但该入口只有绑定 [" +
                  (have.empty() ? std::string("<无顶点流>") : have) + "]");
    }
  } else {
    if (spec.stream_count == 0) {
      return fail("该入口零顶点流（几何由 vertexIndex 程序化生成），没有可绑定的流 —— "
                  "给零流入口登记 CPU 顶点结构体一定是搞错了入口");
    }
    if (spec.stream_count > 1) {
      std::string have;
      for (u32 s = 0; s < spec.stream_count; ++s) {
        if (!have.empty()) have += ", ";
        have += "绑定 " + num(spec.streams[s].binding) + (spec.streams[s].instanced ? "(逐实例)" : "(逐顶点)") +
                " ← " + std::string(spec.streams[s].cpu_struct == nullptr ? "?" : spec.streams[s].cpu_struct);
      }
      return fail("该入口有 " + num(spec.stream_count) +
                  " 条顶点流，binding=-1（由反射决定）在此处有歧义，必须显式写 binding。候选：" + have);
    }
    stream = &spec.streams[0];
  }

  // ---- 2. 收齐这条流的反射属性（按 location 升序）。
  auto bound_res = bound_params_of_stream(spec, *stream, where);
  if (!bound_res.ok()) return bound_res.status();
  const std::vector<const VertexInputParam*>& bound = bound_res.value();

  const std::string stream_where = where + " 绑定 " + num(stream->binding);
  if (bound.empty()) {
    return fail("绑定 " + num(stream->binding) +
                " 在反射里没有任何带绑定的属性 —— 一条空流不该有 CPU 结构体喂它");
  }
  if (cpu.fields == nullptr) {
    return fail("fields 为空指针，但" + stream_where + " 反射出 " + num(static_cast<u32>(bound.size())) +
                " 个属性");
  }
  if (cpu.field_count != bound.size()) {
    return fail("反射出 " + num(static_cast<u32>(bound.size())) + " 个属性，CPU 侧声明了 " +
                num(cpu.field_count) +
                " 个字段 —— 数量不一致意味着必有字段错位（多一个 = shader 不知道的洞，"
                "少一个 = 读到邻居顶点的字节；两种都零报错）");
  }

  // ---- 3. 逐字段对账：名序、宽度、标量种类、显式归一化压缩。
  BoundVertexStream out;
  out.binding = stream->binding;
  out.instanced = stream->instanced;  // 由反射给出，调用方无权改
  out.cpu_struct = cpu.cpu_struct;
  out.fields = cpu.fields;
  out.field_count = cpu.field_count;
  out.attributes.reserve(bound.size());

  u32 covered = 0;  // 字段覆盖到的最高字节位置
  for (u32 i = 0; i < cpu.field_count; ++i) {
    const VertexInputParam& pr = *bound[i];
    const CpuVertexField& f = cpu.fields[i];
    const std::string rname = pr.name == nullptr ? std::string("<unnamed>") : std::string(pr.name);
    const std::string fname =
        f.name == nullptr || f.name[0] == '\0' ? std::string("<unnamed>") : std::string(f.name);
    const std::string at = stream_where + " 第 " + num(i) + " 个字段（location " + num(pr.location) + "）";

    if (f.name == nullptr || f.name[0] == '\0') {
      return fail(at + ": CPU 字段名为空 —— 名字序列是本契约的对齐口径，无名无法对账");
    }
    if (fname != rname) {
      return fail(at + ": CPU 写的是 '" + fname + "'，反射给的是 '" + rname +
                  "' —— 名字序列必须与 location 升序一致（这是最强的错位信号，"
                  "历史上 36/48 字节事故就是靠它与 offset 一起抓到的）");
    }

    auto fmt = to_vertex_format(pr.vk_format);
    if (!fmt.ok()) return fail(at + " '" + rname + "': " + fmt.status().message);
    auto kind = to_scalar_kind(pr.vk_format);
    if (!kind.ok()) return fail(at + " '" + rname + "': " + kind.status().message);

    const u32 reflected_width = pr.size_bytes;
    if (vertex_format_size(fmt.value()) != reflected_width) {
      return fail(at + " '" + rname + "': 反射的 format 宽度 " + num(vertex_format_size(fmt.value())) +
                  " 与烘焙的 size_bytes " + num(reflected_width) + " 不一致（表被改坏了？）");
    }

    if (f.width == 0) {
      return fail(at + " '" + fname + "': CPU 侧宽度为 0 —— 宽度必须逐字段写清（offsetof 差值或 sizeof），"
                  "不许由名字或类型推断");
    }

    if (f.width != reflected_width) {
      // 唯一允许的"宽度不等"：CPU 侧显式声明了归一化压缩。
      //   shader float4(16B) ← CPU RGBA8(4B)，归一化后语义等价；
      //   shader uint(4B)    ← 不可能被压缩成更小，所以 normalized 不能当万能钥匙。
      if (!f.normalized) {
        return fail(at + " '" + fname + "': shader 这一位占 " + num(reflected_width) + "B（" +
                    num(pr.vk_format) + "），CPU 侧声明 " + num(f.width) +
                    "B —— 宽度不同会把后续字段整体错位。若确实是归一化压缩（例如 float4 ← RGBA8），"
                    "必须在该字段上显式写 normalized=true；本函数不按名字/类型自动推断");
      }
      if (f.width >= reflected_width) {
        return fail(at + " '" + fname + "': 声明了 normalized=true 但 CPU 宽度 " + num(f.width) +
                    " >= shader 宽度 " + num(reflected_width) +
                    " —— 归一化压缩的定义是「CPU 存得更小」，这个声明自相矛盾");
      }
      // 压缩存储只能是整型（unorm/snorm 从整型扩到浮点）。shader 侧若已经是
      // 小整数（uint 索引），把它"归一化"成浮点会让值域彻底变样。
      if (kind.value() != ScalarKind::Float) {
        return fail(at + " '" + fname + "': normalized=true 只能用于 shader 侧声明为浮点属性的"
                    "归一化采样；本属性标量种类是 " + num(static_cast<u32>(kind.value())) +
                    "（不是 Float），压缩后值域会变样");
      }
    } else if (f.normalized) {
      return fail(at + " '" + fname + "': 声明了 normalized=true，但宽度与 shader 一致（" +
                  num(f.width) + "B）—— 这不是压缩，标记本身错了");
    }

    out.attributes.push_back(VertexAttribute{fname.c_str(), pr.location, stream->binding, fmt.value(),
                                             f.offset});
    const u32 end = f.offset + f.width;
    if (end > covered) covered = end;
  }

  // ---- 4. 字段之间不许重叠、首字段必须落在 0。
  //
  // 允许"字段 × 填充"的对齐洞（C++ 结构体天然有），但**不允许两字段共用同一段
  // 字节**：那说明 offsetof 写错了，而 shader 会读到混合数据。
  for (u32 i = 0; i < cpu.field_count; ++i) {
    const CpuVertexField& a = cpu.fields[i];
    for (u32 j = i + 1; j < cpu.field_count; ++j) {
      const CpuVertexField& b = cpu.fields[j];
      const u32 ae = a.offset + a.width;
      const u32 be = b.offset + b.width;
      if (a.offset < be && b.offset < ae) {
        return fail(stream_where + ": 字段 '" + std::string(a.name) + "' [" + num(a.offset) + "," + num(ae) +
                    ") 与 '" + std::string(b.name) + "' [" + num(b.offset) + "," + num(be) +
                    ") 重叠 —— 两个 location 共用字节，offsetof 写错了");
      }
    }
  }
  {
    const CpuVertexField* first = nullptr;
    for (u32 i = 0; i < cpu.field_count; ++i) {
      if (first == nullptr || cpu.fields[i].offset < first->offset) first = &cpu.fields[i];
    }
    if (first != nullptr && first->offset != 0) {
      return fail(stream_where + ": 最低偏移字段 '" + std::string(first->name) + "' 落在 " +
                  num(first->offset) + "，不是 0 —— 流的第一字节没有 shader 在读，"
                  "说明 CPU 结构体头部多了字段（或 offsetof 基准不是结构体首地址）");
    }
  }

  // ---- 5. stride。
  //
  // stride=0 → 由字段自己算（最小可行步长）。给了就必须 >= 字段覆盖范围：
  // "送得比读得短"正是 8..14 事故（24B 步长喂 32B 数据）的形态。
  if (cpu.stride == 0) {
    out.stride = covered;
    out.padding_bytes = 0;
  } else {
    if (cpu.stride < covered) {
      return fail(stream_where + ": CPU 声明 stride = " + num(cpu.stride) + "，但字段覆盖到第 " +
                  num(covered) + " 字节 —— 送得比 shader 读得短，从第二个元素起全错位");
    }
    out.stride = cpu.stride;
    out.padding_bytes = cpu.stride - covered;
  }

  // ---- 6. 反射自己算出的 stride 必须落在 [covered, out.stride]。
  //
  // 反射的 stride = Σ 各属性 size_bytes（紧凑累加，见 mb_shader_tool）。CPU 侧
  // 可以有对齐填充（所以允许 out.stride > 反射 stride），但**不允许比反射还短**
  // —— 那意味着有两个 shader 属性挤在同一段字节里，是反射表被改坏的信号。
  if (stream->stride < covered) {
    return fail(stream_where + ": 反射给出的 stride " + num(stream->stride) + " 小于 CPU 字段覆盖范围 " +
                num(covered) + "（烘焙产物异常？）");
  }
  if (out.stride < stream->stride) {
    return fail(stream_where + ": CPU 步长 " + num(out.stride) + " 小于反射步长 " + num(stream->stride) +
                " —— CPU 每个元素都要能把 shader 要的 " + num(stream->stride) +
                " 字节喂完，短了就必然读到邻居元素");
  }

  // ---- 7. 摊平结果本身也要过形状校验（stride>0、不越界、location 不重复）。
  VertexLayout shape;
  VertexInputBinding vb;
  vb.binding = out.binding;
  vb.stride = out.stride;
  vb.instanced = out.instanced;
  shape.bindings.push_back(vb);
  shape.attributes = out.attributes;
  const Status shape_status = validate_vertex_layout_shape(shape, "reflect::bind_cpu_vertex_stream");
  if (!shape_status.ok()) return shape_status;
  return out;
}

device::Result<BoundVertexStream> bind_cpu_vertex_stream(const EntryKey& key,
                                                         const CpuVertexBinding& cpu) {
  auto spec = find_vertex_input(key);
  if (!spec.ok()) return spec.status();
  return bind_cpu_vertex_stream(*spec.value(), cpu);
}

device::Result<VertexLayout> bind_cpu_vertex_streams(const VertexInputSpec& spec,
                                                     const CpuVertexBinding* bindings,
                                                     u32 binding_count,
                                                     std::vector<BoundVertexStream>* out_streams) {
  const std::string entry = describe_key(spec.key);
  const std::string where = "reflect::bind_cpu_vertex_streams(" + entry + ")";
  auto fail = [&](const std::string& why) { return Status::Invalid(where + ": " + why); };

  if (out_streams != nullptr) out_streams->clear();

  // 零流入口 + 零绑定 = 唯一合法的空契约（几何按 vertexIndex 生成）。
  if (spec.stream_count == 0) {
    if (binding_count != 0) {
      return fail("该入口零顶点流，却给了 " + num(binding_count) +
                  " 份 CPU 绑定 —— 多出来的绑定说明调用方认错了入口");
    }
    return VertexLayout{};
  }
  if (bindings == nullptr || binding_count == 0) {
    return fail("该入口有 " + num(spec.stream_count) +
                " 条顶点流，却一份 CPU 绑定都没给 —— 布局里少一条流等于"
                "「shader 在用、layout 里没有」，驱动只会报缺 location，不会说清是流没绑");
  }

  // 每条流认领一份绑定，认领不到的绑定 / 被认领两次的流 / 没被认领的流都是错。
  std::vector<BoundVertexStream> streams;
  streams.reserve(spec.stream_count);
  std::vector<bool> claimed(spec.stream_count, false);

  // 认领口径（确定性的，不依赖流声明顺序）：
  //   ① binding >= 0 的绑定只认领同号那条流；同一条流被认领两次 / 认领到不存在的
  //      流 → Invalid。
  //   ② 剩余的流按 binding 升序，依次吃掉 binding<0 的绑定（按它们在数组里的
  //      出现顺序）；数量对不上 → Invalid。
  // 为什么②要"数量必须相等"而不是"能配几个算几个"：逐顶点流与逐实例流的形状
  // 不同，绑错一次的表现是"每顶点数据按每实例步长读"，零报错全错位。
  std::vector<const CpuVertexBinding*> per_stream(spec.stream_count, nullptr);
  bool any_problem = false;
  std::string problem;

  for (u32 i = 0; i < binding_count; ++i) {
    if (bindings[i].binding < 0) continue;
    const u32 b = static_cast<u32>(bindings[i].binding);
    bool matched = false;
    for (u32 s = 0; s < spec.stream_count; ++s) {
      if (spec.streams[s].binding != b) continue;
      matched = true;
      if (per_stream[s] != nullptr) {
        any_problem = true;
        problem = "绑定 " + num(b) + " 被两份 CPU 绑定同时认领（cpu_struct=" +
                  std::string(per_stream[s]->cpu_struct) + " 与 " + std::string(bindings[i].cpu_struct) +
                  "）—— 一份流只能有一份 CPU 形状";
      } else {
        per_stream[s] = &bindings[i];
      }
    }
    if (!matched) {
      any_problem = true;
      problem = "给了一份 binding=" + num(b) + " 的 CPU 绑定，但该入口没有绑定 " + num(b) + " 的顶点流";
    }
  }
  if (any_problem) return fail(problem);

  // 剩余流（按 binding 升序）依次吃掉 binding<0 的绑定（按出现顺序）。
  std::vector<u32> remaining;
  for (u32 s = 0; s < spec.stream_count; ++s) {
    if (per_stream[s] == nullptr) remaining.push_back(s);
  }
  std::sort(remaining.begin(), remaining.end(),
            [&](u32 a, u32 b) { return spec.streams[a].binding < spec.streams[b].binding; });
  std::vector<u32> implicit;
  for (u32 i = 0; i < binding_count; ++i) {
    if (bindings[i].binding < 0) implicit.push_back(i);
  }

  if (implicit.size() != remaining.size()) {
    std::string unbound;
    for (u32 s : remaining) {
      if (!unbound.empty()) unbound += ", ";
      unbound += num(spec.streams[s].binding);
    }
    return fail("该入口有 " + num(spec.stream_count) + " 条流、其中 " +
                num(static_cast<u32>(remaining.size())) + " 条（绑定 " + (unbound.empty() ? "-" : unbound) +
                "）没有显式 binding 的 CPU 绑定，而 binding=-1 的绑定有 " +
                num(static_cast<u32>(implicit.size())) +
                " 份 —— 数量对不上就无法一一对应。逐顶点流与逐实例流的形状不同，"
                "绑错一次就是把每顶点数据按每实例步长读，必须显式写明");
  }
  for (std::size_t k = 0; k < remaining.size(); ++k) {
    per_stream[remaining[k]] = &bindings[implicit[k]];
  }

  // 逐流对账。
  for (u32 s = 0; s < spec.stream_count; ++s) {
    if (per_stream[s] == nullptr) {
      return fail("绑定 " + num(spec.streams[s].binding) + " 的流没有 CPU 形状（内部逻辑异常）");
    }
    auto one = bind_cpu_vertex_stream(spec, *per_stream[s]);
    if (!one.ok()) return one.status();
    streams.push_back(one.value());
  }

  VertexLayout layout;
  layout.bindings.reserve(streams.size());
  for (const BoundVertexStream& bs : streams) {
    VertexInputBinding vb;
    vb.binding = bs.binding;
    vb.stride = bs.stride;
    vb.instanced = bs.instanced;
    layout.bindings.push_back(vb);
    for (const VertexAttribute& a : bs.attributes) layout.attributes.push_back(a);
  }

  // 跨流形状校验（location 全局唯一、offset+宽度不越 stride）。
  const Status shape = validate_vertex_layout_shape(layout, "reflect::bind_cpu_vertex_streams");
  if (!shape.ok()) return shape;
  // 来源标记：反射 + 人为 CPU 声明对账得出的布局（不是纯反射，也绝不是手写）。
  layout.reflected = true;
  if (out_streams != nullptr) *out_streams = streams;
  return layout;
}

device::Result<VertexLayout> bind_cpu_vertex_streams(const EntryKey& key,
                                                     const CpuVertexBinding* bindings,
                                                     u32 binding_count,
                                                     std::vector<BoundVertexStream>* out_streams) {
  auto spec = find_vertex_input(key);
  if (!spec.ok()) return spec.status();
  return bind_cpu_vertex_streams(*spec.value(), bindings, binding_count, out_streams);
}

// ---------------------------------------------------------------- 入口绑定表
//
// 为什么是进程级静态表而不是参数：同一个 C++ 结构体（primitives::Vertex）在
// l3SceneVS / pbrSceneVS / cubeVS 三个入口的形状必须一致，而这三条管线分别由
// 渲染器、CLI、demo 三个 TU 建。表放 L1，谁都能读；新增一个入口只加一行
// (module, entry) → 绑定，**不改任何固定枚举、不改任何结构体**。
//
// 线程模型与 AdaptedEntries() 一致：构建一次、之后只读。唯一允许的写入口是
// clear_entry_vertex_binding_registry()，且只给测试用。

namespace {

// 静态表的容器。用函数内 static 避免静态初始化顺序问题。
std::vector<EntryVertexBinding>& registry() {
  static std::vector<EntryVertexBinding> table;
  return table;
}

}  // namespace

Status register_entry_vertex_bindings(const EntryVertexBinding* entries, u32 entry_count) {
  auto& table = registry();
  if (entries == nullptr) {
    if (entry_count != 0) {
      return Status::Invalid("reflect::register_entry_vertex_bindings: entries 为空但 entry_count = " +
                             num(entry_count));
    }
    table.clear();
    return Status::Ok_();
  }

  // 先全量自检、再一次性替换：半张表生效会让"某些入口有契约、某些没有"
  // 变成一种谁都没预料到的中间态。
  std::vector<EntryVertexBinding> staged;
  staged.reserve(entry_count);
  for (u32 i = 0; i < entry_count; ++i) {
    const EntryVertexBinding& e = entries[i];
    const std::string where = "reflect::register_entry_vertex_bindings[" + num(i) + "] " +
                              describe_key(e.key);
    if (e.key.module == nullptr || e.key.module[0] == '\0' || e.key.entry == nullptr ||
        e.key.entry[0] == '\0' || e.key.stage == nullptr || e.key.stage[0] == '\0') {
      return Status::Invalid(where + ": 入口三元组必须三段齐全（module/entry/stage）");
    }
    if (e.bindings == nullptr && e.binding_count != 0) {
      return Status::Invalid(where + ": bindings 为空但 binding_count = " + num(e.binding_count));
    }
    // 入口名必须唯一：同名两条会让 find_entry_vertex_binding 变成掷骰子。
    for (std::size_t k = 0; k < staged.size(); ++k) {
      if (EntryKey::same(staged[k].key.entry, e.key.entry)) {
        return Status::Invalid(where + ": 入口名 '" + std::string(e.key.entry) +
                               "' 在表里重复（已登记 " + describe_key(staged[k].key) +
                               "）。入口名是后端唯一的反查键，重名会让查表结果不确定");
      }
    }
    // 逐流回反射对账 —— 登记不通过就不许进表。
    auto layout = bind_cpu_vertex_streams(e.key, e.bindings, e.binding_count, nullptr);
    if (!layout.ok()) {
      return Status(layout.status().code, where + ": " + layout.status().message);
    }
    staged.push_back(e);
  }
  table = std::move(staged);
  return Status::Ok_();
}

device::Result<const EntryVertexBinding*> find_entry_vertex_binding(const char* entry_name) {
  const std::string where = "reflect::find_entry_vertex_binding(" +
                            std::string(entry_name == nullptr ? "<null>" : entry_name) + ")";
  if (entry_name == nullptr || entry_name[0] == '\0') {
    return Status::Invalid(where + ": 入口名为空 —— 空名无法在表里定位");
  }
  const auto& table = registry();
  const EntryVertexBinding* found = nullptr;
  for (const EntryVertexBinding& e : table) {
    if (!EntryKey::same(e.key.entry, entry_name)) continue;
    if (found != nullptr) {
      return Status::Invalid(where + ": 入口名在绑定表里不唯一（" + describe_key(found->key) + " 与 " +
                             describe_key(e.key) + "）—— 表被改坏了？");
    }
    found = &e;
  }
  if (found == nullptr) {
    // 刻意不返回"最像的那个"：把 A 的顶点契约挂到 B 上是 t9-F2 那类事故的根源。
    return Status::Invalid(where + ": 绑定表里没有这个入口。要么该入口还没人登记 CPU 顶点"
                           "形状，要么入口名写错了 —— 先 register_entry_vertex_bindings");
  }
  return found;
}

device::Result<const EntryVertexBinding*> entry_vertex_binding_at(u32 index) {
  const auto& table = registry();
  if (index >= table.size()) {
    return Status::Invalid("reflect::entry_vertex_binding_at(" + num(index) + "): 表里只有 " +
                           num(static_cast<u32>(table.size())) + " 条");
  }
  return &table[index];
}

u32 entry_vertex_binding_count() { return static_cast<u32>(registry().size()); }

void clear_entry_vertex_binding_registry() { registry().clear(); }

device::Result<std::vector<DescriptorSlot>> make_descriptor_slots(const DescriptorSpec& spec) {
  const std::string entry = describe_key(spec.key);
  std::vector<DescriptorSlot> slots;
  slots.reserve(spec.binding_count);
  for (u32 i = 0; i < spec.binding_count; ++i) {
    const DescriptorBinding& d = spec.bindings[i];
    // set 轴：接受反射报告的任何 set 号，**不设人为上限**。
    //
    // 为什么不写死白名单 {0,1} 或某个上界：写死几个值等于把"材质放在 set1"
    // 变成新的硬编码契约，和这一轮要消灭的"手工维护布局"同构。反射报告什么
    // set 就接受什么；唯一要守的是 Vulkan 真正的约束 —— pipeline layout 的
    // set 必须**连续且从 0 开始**（缺号建不出 layout）。那条检查在函数末尾
    // 对整张表统一做，不在逐条循环里。
    // 接受三类：采样器（纹理/cube）、storage buffer（SSBO）、uniform buffer（UBO）。
    if (d.descriptor_type != kDescriptorCombinedImageSampler &&
        d.descriptor_type != kDescriptorStorageBuffer &&
        d.descriptor_type != kUniformBuffer) {
      return Status::Unsupported(std::string("reflect::make_descriptor_slots(") + entry +
                                 "): 绑定 " + d.name + " 是描述符类型 " + num(d.descriptor_type) +
                                 "，L1 只支持 COMBINED_IMAGE_SAMPLER(1) / UNIFORM_BUFFER(6) / "
                                 "STORAGE_BUFFER(8)");
    }
    if (d.count == 0) {
      return Status::Invalid(std::string("reflect::make_descriptor_slots(") + entry + "): 绑定 " +
                             d.name + " 的 count 为 0（至少 1 个元素）");
    }
    if (d.stage_flags == 0) {
      return Status::Invalid(std::string("reflect::make_descriptor_slots(") + entry + "): 绑定 " +
                             d.name + " 的 stage_flags 为 0（没有任何阶段能看到的绑定是死代码）");
    }
    // ---------------------------------------------------------------
    // Buffer 类（SSBO / UBO）：`StructuredBuffer<T>` / `ConstantBuffer<T>`
    //   → DescriptorKind::StorageBuffer / DescriptorKind::UniformBuffer。
    //
    // 与采样器同为"1 binding = 1 个描述符"，只是种类不同；后端据此选
    // VK_DESCRIPTOR_TYPE_STORAGE_BUFFER / VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER，
    // 而不是 COMBINED_IMAGE_SAMPLER。
    //
    // SSBO 以前这里直接 Unsupported，于是 uiOverlayVS 那条管线建不出来；而如果
    // 硬翻译成采样器，校验层会报 VUID-VkGraphicsPipelineCreateInfo-layout-07988,
    // vkCreateGraphicsPipelines 却依然返回成功 —— UI 面板画出来是空的。
    //
    // UBO 是 t26 补的（用户裁定 #3：参数类常数禁止放 push constant）：Slang 里
    // 去掉 `[[vk::push_constant]]` 的 `ConstantBuffer<T>` 就是这个类型，反射侧
    // mb_shader_tool 早就翻成 descriptor_type=6，一直卡在这个函数。
    //
    // 两条共用一个分支：**它们对 L1 是同一件事**（一个 buffer 描述符 + 一个数组
    // 长度），差别只在 kind，由后端翻译成不同的 VkDescriptorType。
    //
    // 数组用 count 表达（与采样器同一条规则），不展开成多个 binding。
    if (d.descriptor_type == kDescriptorStorageBuffer || d.descriptor_type == kUniformBuffer) {
      DescriptorSlot slot;
      slot.set = d.set;
      slot.binding = d.binding;
      slot.kind = d.descriptor_type == kUniformBuffer ? DescriptorKind::UniformBuffer
                                                      : DescriptorKind::StorageBuffer;
      slot.stage_mask = d.stage_flags;
      slot.count = d.count;  // 数组长度照抄反射事实
      // t26:UBO 的块大小随槽位一起走,后端拿它做 range 下限校验。
      // 非 UBO 保持 0（反射侧也只对 UBO 填它）。
      slot.uniform_block_bytes = d.block_bytes;
      slots.push_back(slot);
      continue;
    }
    // ---------------------------------------------------------------
    // 采样器：一种 kind、**一个槽位**、count = 反射里的数组长度。
    //
    // 这里曾经把数组展开成 binding..binding+count-1 这 count 个独立槽位，
    // 理由是"L1 的 DescriptorSlot 只有 binding 号、没有数组概念"。那个理由
    // 现在是错的，而且错得很贵：
    //
    //   shader 声明的是 `TextureCube uPrefiltered[5] @ binding=1`，
    //   Vulkan 要求 layout 里 binding=1 的 descriptorCount >= 5
    //   （VUID-VkGraphicsPipelineCreateInfo-layout-07991）。展开成 binding 1..5
    //   各自 count=1 之后，binding=1 只剩 1 个元素 —— 校验层报 07991，
    //   **而 vkCreateGraphicsPipelines 照样返回成功**。症状是采样
    //   uPrefiltered[1..4] 得到垃圾值，画面只是暗了一点，没有任何报错。
    //
    //   pbrSceneFSuPrefiltered 的 5 张图对应 5 级 roughness。ICubeMap 的
    //   mipLevels 写死 1、没有回读能力，所以确实要 5 张独立的图 —— 但那是
    //   **绑定侧**用 bind_sampled_texture_at(binding=1, index=k) 逐元素写，
    //   不是把 layout 改写成 5 个 binding。
    // ---------------------------------------------------------------
    {
      DescriptorSlot slot;
      slot.set = d.set;
      slot.binding = d.binding;
      slot.kind = d.is_cube ? DescriptorKind::Cube : DescriptorKind::Texture2D;
      slot.stage_mask = d.stage_flags;
      slot.count = d.count;  // 数组长度照抄反射事实，不展开、不近似
      slots.push_back(slot);
    }
  }
  // set 集合必须连续且从 0 开始。缺号（只有 0 和 2）建不出合法 pipeline layout。
  //
  // 判据用"最大 set 号 + 1 == 出现过的不同 set 数"：连续从 0 开始时这两个数
  // 必然相等；出现缺号时不同 set 数会小于最大号+1。
  //
  // 放在整表建完之后统一做。错误信息要打**期望集合 vs 实际集合**，
  // 口径与 validate_descriptor_slots 统一（R5）。
  {
    std::set<u32> seen;
    u32 max_set = 0;
    for (const DescriptorSlot& s : slots) {
      seen.insert(s.set);
      if (s.set > max_set) max_set = s.set;
    }
    if (!seen.empty() && seen.size() != static_cast<std::size_t>(max_set) + 1) {
      std::string expected;
      for (u32 i = 0; i <= max_set; ++i) {
        if (i != 0) expected += ", ";
        expected += std::to_string(i);
      }
      std::string actual;
      bool first = true;
      for (u32 s : seen) {
        if (!first) actual += ", ";
        actual += std::to_string(s);
        first = false;
      }
      return Status::Unsupported(std::string("reflect::make_descriptor_slots(") + entry +
                                 "): set 集合必须连续且从 0 开始 —— 期望 {" + expected +
                                 "}，实际 {" + actual +
                                 "}。Vulkan 的 pipeline layout 不接受缺号的 set。");
    }
  }
  // 复用 L1 自带的槽位校验（binding 上限/去重/stage_mask 非零），错误信息保持一致。
  std::string why;
  if (!resources::validate_descriptor_slots(slots, &why)) {
    return Status::Invalid(std::string("reflect::make_descriptor_slots(") + entry + "): " + why);
  }
  return slots;
}

device::Result<std::vector<DescriptorSlot>> make_descriptor_slots(const EntryKey& key) {
  auto spec = find_descriptors(key);
  if (!spec.ok()) return spec.status();
  return make_descriptor_slots(*spec.value());
}

device::Result<u32> check_push_constants(const EntryKey& key, u32 expected_bytes) {
  auto spec = find_push_constants(key);
  if (!spec.ok()) return spec.status();
  const u32 actual = spec.value()->size_bytes;
  if (actual != expected_bytes) {
    // push constant 布局错了不会有任何报错，只表现为"相机位置/曝光读错"，
    // 所以这里必须硬失败并带上两个数字。
    return Status::Invalid("reflect::check_push_constants(" + describe_key(key) +
                           "): C++ 侧声明 " + num(expected_bytes) + " 字节，shader 反射出 " +
                           num(actual) + " 字节");
  }
  return actual;
}

// ---------------------------------------------------------------- struct 布局声明对账
//
// 设计说明与实测依据全在 shader_reflection.h 的 StructBlockDecl 上方；
// 这是 set() 声明在反射侧的**唯一**职责，所以这里的检查必须一条不省。

namespace {

// 声明自洽：每个成员的 [offset, offset+size) 都要落在 total_bytes 里。
// 不自洽的声明本身就是错的，且它会**掩盖**真正的不匹配 —— 例如
// total=112 / 一个字段在 +0 宽 200，总大小恰好对上而几何上不可能。
Status validate_block_decl_shape(const StructBlockDecl& d, const std::string& ctx) {
  for (u32 i = 0; i < d.field_count; ++i) {
    const StructBlockField& f = d.fields[i];
    const u64 end = static_cast<u64>(f.offset) + f.size;
    if (end > static_cast<u64>(d.total_bytes)) {
      return Status::Invalid(ctx + ": 声明自相矛盾 —— 成员 '" +
                             (f.name == nullptr ? "<null>" : f.name) + "' 占 [" +
                             num(f.offset) + ", " + num(end) + ")，越出声明的块大小 " +
                             num(d.total_bytes) + " 字节");
    }
  }
  return Status::Ok_();
}

// 两个入口名重载共用的主体。
Status finish_block_decl_check(const std::string& ctx, u32 reflected_bytes, u32 declared_bytes) {
  if (reflected_bytes != declared_bytes) {
    return Status::Invalid(ctx + ": set() 声明 " + num(declared_bytes) +
                           " 字节，shader 反射出 " + num(reflected_bytes) +
                           " 字节 —— 声明的 struct 布局与 shader 里的块不是同一份内存。"
                           "少了会让 shader 后半段读到残留值（静默错值），多了会越界写坏"
                           "紧随其后的数据；两种情况校验层都不会报。");
  }
  return Status::Ok_();
}

}  // namespace

device::Result<u32> check_struct_block_decl(const EntryKey& key, const StructBlockDecl& decl) {
  const std::string ctx = "reflect::check_struct_block_decl(" + describe_key(key) + ")";
  // 空块名无法认领：跳过它等于让这条检查对"最该管的情况"（没填名字）失效。
  if (decl.block == nullptr || decl.block[0] == '\0') {
    return Status::Invalid(ctx + ": StructBlockDecl::block 为空 —— 块名是声明与反射"
                                 "对上的唯一凭据（填 .slang 里那个 push constant 变量名，"
                                 "例如 \"l3SceneVSpc\"）");
  }
  const Status shape = validate_block_decl_shape(decl, ctx + " 块 '" + decl.block + "'");
  if (!shape.ok()) return shape;

  auto spec = find_push_constants(key);
  if (!spec.ok()) {
    return Status(spec.status().code, ctx + " 块 '" + decl.block + "': " + spec.status().message);
  }
  const PushConstantSpec& pc = *spec.value();
  if (pc.size_bytes == 0) {
    return Status::Invalid(ctx + ": 入口 " + describe_key(key) +
                           " 没有 push constant 块，却用 set() 声明了块 '" + decl.block + "'（" +
                           num(decl.total_bytes) +
                           " 字节）—— 声明了一个不存在的东西，说明入口或块名写错了");
  }
  const Status eq = finish_block_decl_check(ctx + " 块 '" + decl.block + "'", pc.size_bytes,
                                            decl.total_bytes);
  if (!eq.ok()) return eq;
  return decl.total_bytes;
}

device::Result<u32> check_struct_block_decl_by_entry(const char* entry_name,
                                                     const StructBlockDecl& decl) {
  if (entry_name == nullptr || entry_name[0] == '\0') {
    return Status::Invalid(
        "reflect::check_struct_block_decl_by_entry: entry_name 为空（应是 OpEntryPoint 名，"
        "如 \"l3SceneVS\"）");
  }
  const std::string ctx = std::string("reflect::check_struct_block_decl_by_entry(") + entry_name + ")";
  if (decl.block == nullptr || decl.block[0] == '\0') {
    return Status::Invalid(ctx + ": StructBlockDecl::block 为空 —— 块名是声明与反射"
                                 "对上的唯一凭据");
  }
  const Status shape = validate_block_decl_shape(decl, ctx + " 块 '" + decl.block + "'");
  if (!shape.ok()) return shape;

  auto spec = find_push_constants_by_entry(entry_name);
  if (!spec.ok()) {
    return Status(spec.status().code, ctx + " 块 '" + decl.block + "': " +
                                          spec.status().message);
  }
  const PushConstantSpec& pc = *spec.value();
  if (pc.size_bytes == 0) {
    return Status::Invalid(ctx + ": 入口 '" + std::string(entry_name) +
                           "' 没有 push constant 块，却用 set() 声明了块 '" + decl.block + "'（" +
                           num(decl.total_bytes) + " 字节）");
  }
  const Status eq = finish_block_decl_check(ctx + " 块 '" + decl.block + "'", pc.size_bytes,
                                            decl.total_bytes);
  if (!eq.ok()) return eq;
  return decl.total_bytes;
}

device::Result<u32> check_uniform_block_decl(const EntryKey& key, u32 set, u32 binding,
                                             const StructBlockDecl& decl) {
  const std::string ctx = "reflect::check_uniform_block_decl(" + describe_key(key) + ", set=" +
                          num(set) + ", binding=" + num(binding) + ")";
  // 空块名无法认领：跳过它等于让这条检查对"忘了填名字"失效。
  if (decl.block == nullptr || decl.block[0] == '\0') {
    return Status::Invalid(ctx + ": StructBlockDecl::block 为空 —— 块名是声明与反射"
                                 "对上的唯一凭据（填 .slang 里那个 ConstantBuffer 变量名）");
  }
  if (decl.field_count > 0 && decl.fields == nullptr) {
    return Status::Invalid(ctx + " 块 '" + decl.block + "': 声明了 " + num(decl.field_count) +
                           " 个成员但 fields 为空指针");
  }
  const Status shape = validate_block_decl_shape(decl, ctx + " 块 '" + decl.block + "'");
  if (!shape.ok()) return shape;

  auto blk = find_uniform_block(key, set, binding);
  if (!blk.ok()) return blk.status();
  const DescriptorBinding& d = *blk.value();

  const std::string reflected_name = d.name == nullptr ? std::string("<null>") : d.name;
  if (reflected_name != decl.block) {
    return Status::Invalid(ctx + ": 块名不一致 —— 反射是 '" + reflected_name + "'，声明是 '" +
                           decl.block + "'");
  }
  if (d.block_bytes != decl.total_bytes) {
    return Status::Invalid(ctx + " 块 '" + decl.block + "': 声明 " + num(decl.total_bytes) +
                           " 字节，反射 " + num(d.block_bytes) +
                           " 字节 —— 声明的 struct 布局与 shader 里的块不是同一份内存");
  }
  if (d.uniform_field_count != decl.field_count) {
    return Status::Invalid(ctx + " 块 '" + decl.block + "': 反射 " + num(d.uniform_field_count) +
                           " 个成员，声明 " + num(decl.field_count) +
                           " 个 —— 数量不一致必有字段错位");
  }
  for (u32 i = 0; i < decl.field_count; ++i) {
    const UniformField& rf = d.uniform_fields[i];
    const StructBlockField& df = decl.fields[i];
    const std::string where = ctx + " 块 '" + decl.block + "' 成员[" + num(i) + "]";
    const std::string rname = rf.name == nullptr ? std::string("<unnamed>") : rf.name;
    const std::string dname = df.name == nullptr ? std::string("<unnamed>") : df.name;
    if (rname != dname) {
      return Status::Invalid(where + ": 名字不一致 —— 反射 '" + rname + "'，声明 '" + dname + "'");
    }
    if (rf.offset != df.offset) {
      return Status::Invalid(where + " '" + rname + "': 偏移不一致 —— 反射 " + num(rf.offset) +
                             "，声明 " + num(df.offset) +
                             "（总大小对得上也不能放行：成员互换后 shader 读到的是另一段数据）");
    }
    if (rf.size != df.size) {
      return Status::Invalid(where + " '" + rname + "': 宽度不一致 —— 反射 " + num(rf.size) +
                             "，声明 " + num(df.size));
    }
  }
  return decl.total_bytes;
}

// ---------------------------------------------------------------- 校验器

std::string describe_field(const StructDecl& decl, u32 index) {
  if (index >= decl.field_count) return std::string("<field #") + num(index) + " 不存在>";
  const FieldDecl& f = decl.fields[index];
  const char* scalar = "float";
  switch (f.scalar) {
    case ScalarKind::Float:
      scalar = "float";
      break;
    case ScalarKind::Uint:
      scalar = "uint";
      break;
    case ScalarKind::Sint:
      scalar = "sint";
      break;
    case ScalarKind::Unorm:
      scalar = "unorm8";
      break;
  }
  std::string s = f.name == nullptr ? std::string("<unnamed>") : std::string(f.name);
  s += " [offset " + num(f.offset) + ", " + num(f.size) + "B, " + scalar + "]";
  if (f.padding_bytes != 0) s += " +pad" + num(f.padding_bytes);
  return s;
}

std::string describe_layout(const VertexLayout& layout) {
  std::string s = "bindings{";
  for (std::size_t i = 0; i < layout.bindings.size(); ++i) {
    const VertexInputBinding& b = layout.bindings[i];
    if (i != 0) s += ", ";
    s += num(b.binding) + ":" + (b.instanced ? "instance" : "vertex") + " stride=" + num(b.stride);
  }
  s += "} attributes{";
  for (std::size_t i = 0; i < layout.attributes.size(); ++i) {
    const VertexAttribute& a = layout.attributes[i];
    if (i != 0) s += ", ";
    s += "loc" + num(a.location) + "@b" + num(a.binding) + " fmt=" +
         num(static_cast<u32>(a.format)) + " off=" + num(a.offset);
  }
  s += "}";
  return s;
}

Status validate_vertex_layout(const VertexInputSpec& spec, u32 binding, const StructDecl& decl) {
  const std::string entry = describe_key(spec.key);
  const std::string struct_name = decl.name == nullptr ? "<unnamed>" : decl.name;
  auto fail = [&](const std::string& why) {
    return Status::Invalid("reflect::validate_vertex_layout(" + entry + " 绑定 " + num(binding) +
                           " ← " + struct_name + "): " + why);
  };

  // 找流。
  const VertexStream* stream = nullptr;
  for (u32 s = 0; s < spec.stream_count; ++s) {
    if (spec.streams[s].binding == binding) {
      stream = &spec.streams[s];
      break;
    }
  }
  if (stream == nullptr) {
    return fail("shader 没有绑定 " + num(binding) + " 这条顶点流"
                "（shader 声明了几条流就只允许校验那几条，不给默认值）");
  }

  // 收齐这条流里有绑定的属性，并按 location 升序（= 顶点里的字节顺序）。
  std::vector<const VertexInputParam*> bound;
  for (u32 p = 0; p < stream->param_count; ++p) {
    const VertexInputParam& pr = stream->params[p];
    if (looks_like_system_value(pr.name) && param_is_bound(pr)) {
      return fail(std::string("参数 ") + pr.name + " 是系统值却带了绑定 —— stride 会算错");
    }
    if (!param_is_bound(pr)) continue;
    if (pr.binding != binding) {
      return fail(std::string("参数 ") + pr.name + " 声明属于绑定 " + num(pr.binding) +
                  "，却排在绑定 " + num(binding) + " 的流里");
    }
    bound.push_back(&pr);
  }
  std::sort(bound.begin(), bound.end(),
            [](const VertexInputParam* a, const VertexInputParam* b) { return a->location < b->location; });

  const Status cont = check_locations_unique_within_stream(bound, entry.c_str(), struct_name.c_str());
  if (!cont.ok()) return cont;

  // a. 数量必须一致。
  if (bound.size() != decl.field_count) {
    return fail("shader 声明了 " + num(static_cast<u32>(bound.size())) + " 个顶点属性，结构体声明了 " +
                num(decl.field_count) + " 个字段 —— 数量不一致意味着必有字段错位"
                "（不要在这里开例外：要么改 shader，要么改结构体）");
  }
  if (decl.size == 0) return fail("结构体 sizeof 为 0");

  // b~d. 逐字段比对（顺序即 location 顺序）。
  //
  // 注意匹配是**相对**的：第 i 个字段对应这条流里第 i 个属性，而不是"location 恰好
  // 等于 i"。因为 location 是全局编号 —— 实例流的第一个字段在 location 4，而不是 0。
  // 用 location_base 把两者对齐，既保留"顺序必须一致"的约束，又不误判实例流。
  const u32 location_base = bound.empty() ? 0u : bound.front()->location;
  for (u32 i = 0; i < decl.field_count; ++i) {
    const VertexInputParam& pr = *bound[i];
    const FieldDecl& f = decl.fields[i];
    const std::string fname = f.name == nullptr ? std::string("<unnamed>") : std::string(f.name);
    if (pr.location != location_base + i) {
      // 说明：这里只做**字段序 ↔ location 序**的对齐，不构成"location 全局连续"的断言。
      // location_base 是**本条流自己**的最小 location（实例流可能是 8），所以
      //   0,1,2,3 + 8,9,10,11,12,13,14 这类"跨流有空档"的形状完全通过。
      // 唯一被挡的是**单条流内部** location 与字段序对不上 —— 那意味着 offset
      // 与字段的对应关系已经错位，静默放行才会出画面全错且零报错的事故。
      return fail("字段 " + fname + " 期望 location " + num(location_base + i) + "，反射给出 " +
                  num(pr.location));
    }
    auto kind = to_scalar_kind(pr.vk_format);
    if (!kind.ok()) {
      return fail(std::string("属性 ") + pr.name + ": " + kind.status().message);
    }
    auto fmt = to_vertex_format(pr.vk_format);
    if (!fmt.ok()) {
      return fail(std::string("属性 ") + pr.name + ": " + fmt.status().message);
    }
    const std::string reflected =
        "location " + num(pr.location) + " (" + (pr.name == nullptr ? "?" : pr.name) +
        ", format=" + num(pr.vk_format) + ", " + num(pr.size_bytes) + "B, 期望偏移 " +
        num(pr.offset_in_vertex) + ")";
    const std::string declared = "字段 " + fname + " (offset " + num(f.offset) + ", " + num(f.size) +
                                 "B, res::VertexFormat=" + num(static_cast<u32>(fmt.value())) + ")";
    if (f.offset != pr.offset_in_vertex) {
      return fail(reflected + " 与 " + declared +
                  " 不一致：偏移不同（顶点属性是紧凑累加的，offset_in_vertex 就是 shader 的期望值）");
    }
    if (f.size != pr.size_bytes) {
      return fail(reflected + " 与 " + declared + " 不一致：宽度不同");
    }
    if (f.scalar != kind.value()) {
      return fail(reflected + " 与 " + declared +
                  " 不一致：标量种类不同（例如 shader 是 uint 而 C++ 是 float —— 字节数相同、读数全是垃圾）");
    }
  }

  // e. stride 与 sizeof 必须一致。
  if (decl.size != stream->stride) {
    return fail("结构体 sizeof = " + num(decl.size) + "，但 shader 反射出的 stride = " +
                num(stream->stride) +
                "（历史上 PBR 管线用 48B stride 去读 36B 顶点，几何炸成尖刺且零报错）");
  }

  // f. 尾部填充与字段间填充：只允许 4 字节以内的"对齐洞"，且必须被显式声明。
  u32 expected_offset = 0;
  for (u32 i = 0; i < decl.field_count; ++i) {
    const FieldDecl& f = decl.fields[i];
    const std::string fname = f.name == nullptr ? std::string("<unnamed>") : std::string(f.name);
    if (f.offset != expected_offset) {
      return fail("字段 " + fname + " 的偏移是 " + num(f.offset) + "，但按声明推出来应当是 " +
                  num(expected_offset) + "（前一个字段 + 宽度 + padding）");
    }
    expected_offset = f.offset + f.size + f.padding_bytes;
  }
  if (expected_offset > decl.size || decl.size - expected_offset > 4) {
    return fail("结构体末尾有 " + num(decl.size - expected_offset) +
                " 字节未声明（只允许 <= 4 字节的尾部对齐填充；其余必须是真字段，"
                "否则 shader 读不到、C++ 也不会写）");
  }
  return Status::Ok_();
}

Status validate_vertex_layout(const EntryKey& key, u32 binding, const StructDecl& decl) {
  auto spec = find_vertex_input(key);
  if (!spec.ok()) {
    return Status(spec.status().code,
                  "reflect::validate_vertex_layout(" + describe_key(key) + "): " +
                      spec.status().message);
  }
  return validate_vertex_layout(*spec.value(), binding, decl);
}

// ---------------------------------------------------------------- 描述符校验

Status validate_descriptor_slots(const DescriptorSpec& spec,
                                 const std::vector<DescriptorSlot>& slots) {
  const std::string entry = describe_key(spec.key);
  auto fail = [&](const std::string& why) {
    return Status::Invalid("reflect::validate_descriptor_slots(" + entry + "): " + why);
  };
  std::string why;
  if (!resources::validate_descriptor_slots(slots, &why)) return fail(why);

  // 校验也必须走与 make_descriptor_slots **同一套**展开口径。
  //
  // 反例（本函数上一版就是这么错的）：期望槽位数按"绑定条数"算，于是
  // `uPrefiltered[5]`（1 条绑定、5 个元素）让 shader 侧算成 3、槽位表侧算成 7，
  // 直接报"数量不一致"。错在把事实（3 条声明）和产物（7 个槽位）混为一谈 ——
  // 校验器必须比较同一种东西，否则它对最复杂的 PBR 管线恒假。
  u32 expected_count = 0;
  for (u32 i = 0; i < spec.binding_count; ++i) {
    if (spec.bindings[i].count == 0) {
      return fail(std::string("绑定 ") + spec.bindings[i].name + " 的 count 为 0");
    }
    expected_count += spec.bindings[i].count;
  }
  if (expected_count != slots.size()) {
    return fail("shader 反射出的绑定展开后应为 " + num(expected_count) + " 个槽位，槽位表有 " +
                num(static_cast<u32>(slots.size())) +
                " 项 —— 数量不一致（数组是'1 条绑定 + count=N'，展开成 N 个连续 binding）");
  }

  std::set<u32> seen;
  for (u32 i = 0; i < spec.binding_count; ++i) {
    const DescriptorBinding& d = spec.bindings[i];
    if (d.set != 0) return fail(std::string("绑定 ") + d.name + " 在 set=" + num(d.set) + "，只支持 set=0");
    if (!seen.insert(d.binding).second) {
      return fail(std::string("绑定 ") + d.name + " 的 binding=" + num(d.binding) + " 重复");
    }
    const DescriptorKind want = d.is_cube ? DescriptorKind::Cube : DescriptorKind::Texture2D;
    // 逐个展开出的 binding 都要在槽位表里存在且逐项一致。
    for (u32 k = 0; k < d.count; ++k) {
      const u32 b = d.binding + k;
      // 校验的是"反射表 vs 槽位表"的一致性，而槽位表现在可以是多 set 的，
      // 所以这里必须带上 d.set —— 用单参数版本会在多 set 时走到断言分支。
      const DescriptorSlot* slot = resources::find_descriptor_slot_in_set(slots, d.set, b);
      if (slot == nullptr) {
        return fail("槽位表缺少 shader 声明的 binding=" + num(b) + "(" + d.name + "[" + num(k) + "])");
      }
      if (slot->kind != want) {
        return fail("binding=" + num(b) + "(" + d.name + ") 的种类不一致：shader 是 " +
                    (d.is_cube ? "Cube" : "Texture2D") + "，槽位表是 " +
                    (slot->kind == DescriptorKind::Cube ? "Cube" : "Texture2D"));
      }
      if (slot->stage_mask != d.stage_flags) {
        return fail("binding=" + num(b) + "(" + d.name + ") 的 stage_mask 不一致：shader=" +
                    num(d.stage_flags) + "，槽位表=" + num(slot->stage_mask));
      }
    }
  }
  return Status::Ok_();
}

Status validate_descriptor_slots(const EntryKey& key, const std::vector<DescriptorSlot>& slots) {
  auto spec = find_descriptors(key);
  if (!spec.ok()) {
    return Status(spec.status().code,
                  "reflect::validate_descriptor_slots(" + describe_key(key) + "): " +
                      spec.status().message);
  }
  return validate_descriptor_slots(*spec.value(), slots);
}

// ---------------------------------------------------------------- 跨入口一致性

Status check_push_constants_compatible(const EntryKey& a, const EntryKey& b) {
  auto sp_a = find_push_constants(a);
  if (!sp_a.ok()) {
    return Status(sp_a.status().code, "reflect::check_push_constants_compatible: " +
                                          sp_a.status().message);
  }
  auto sp_b = find_push_constants(b);
  if (!sp_b.ok()) {
    return Status(sp_b.status().code, "reflect::check_push_constants_compatible: " +
                                          sp_b.status().message);
  }
  const PushConstantSpec& pa = *sp_a.value();
  const PushConstantSpec& pb = *sp_b.value();
  const std::string ctx = "reflect::check_push_constants_compatible(" + describe_key(a) + ", " +
                          describe_key(b) + ")";

  // 尺寸不等也可能"兼容"吗？不能 —— 但**刻意不在这里判**。
  // sky 的 VS 4B / FS 64B 是合法的一对，把它们判成不兼容就是把合法形态说成错误。
  // 这个函数只回答"两个块看起来是不是同一份内存"，所以从**字段**比。
  //
  // 但零声明是特例：两边都 0 字段 → 都"没有 push constant"，视为同构。
  if (pa.field_count == 0 && pb.field_count == 0) return Status::Ok_();
  if (pa.field_count != pb.field_count) {
    return Status::Invalid(ctx + ": 字段数不同（" + describe_key(a) + " 有 " +
                           num(pa.field_count) + " 个，" + describe_key(b) + " 有 " +
                           num(pb.field_count) + " 个）—— 不是同一份内存布局");
  }
  for (u32 i = 0; i < pa.field_count; ++i) {
    const PushConstantField& fa = pa.fields[i];
    const PushConstantField& fb = pb.fields[i];
    const std::string where = ctx + ": 第 " + num(i + 1) + " 个字段";
    const std::string na = fa.name == nullptr ? "<unnamed>" : fa.name;
    const std::string nb = fb.name == nullptr ? "<unnamed>" : fb.name;
    if (na != nb) {
      return Status::Invalid(where + " 名字不同：" + describe_key(a) + " 是 '" + na + "'，" +
                             describe_key(b) + " 是 '" + nb + "'");
    }
    if (fa.offset != fb.offset) {
      return Status::Invalid(where + " '" + na + "' 的偏移不同：" + num(fa.offset) + " vs " +
                             num(fb.offset));
    }
    if (fa.size != fb.size) {
      return Status::Invalid(where + " '" + na + "' 的宽度不同：" + num(fa.size) + " vs " +
                             num(fb.size));
    }
  }
  return Status::Ok_();
}

namespace {

// 按语义键找流。找不到返回 nullptr。
const VertexStream* find_stream_by_semantic(const VertexInputSpec& spec, const char* cpu_struct) {
  for (u32 i = 0; i < spec.stream_count; ++i) {
    const VertexStream& s = spec.streams[i];
    const char* n = s.cpu_struct == nullptr ? "" : s.cpu_struct;
    if (std::strcmp(n, cpu_struct) == 0) return &s;
  }
  return nullptr;
}

}  // namespace

Status check_stream_set_consistency(const VertexInputSpec& a, const VertexInputSpec& b,
                                    bool strict) {
  const std::string ctx = "reflect::check_stream_set_consistency(" + describe_key(a.key) +
                          ", " + describe_key(b.key) + ")";
  // 零流 spec 是唯一豁免：几何按 vertexIndex 程序化生成，本来就没有流可比。
  if (a.stream_count == 0 && b.stream_count == 0) return Status::Ok_();
  if (a.stream_count == 0 || b.stream_count == 0) {
    return Status::Invalid(ctx + ": 一边零顶点流、一边有 " +
                           num(a.stream_count == 0 ? b.stream_count : a.stream_count) +
                           " 个流 —— 顶点契约的形态不同，不能互相替代");
  }

  // 语义键必须都非空：空键无法配对，静默跳过等于让这条检查对最该管的情况失效。
  for (const VertexInputSpec* s : {&a, &b}) {
    for (u32 i = 0; i < s->stream_count; ++i) {
      const char* n = s->streams[i].cpu_struct == nullptr ? "" : s->streams[i].cpu_struct;
      if (n[0] == '\0') {
        return Status::Invalid(ctx + ": " + describe_key(s->key) + " 的绑定 " +
                               num(s->streams[i].binding) +
                               " 没有 cpu_struct 语义键 —— 空键无法配对，"
                               "请在 L1 手写表里填上 C++ 结构体名");
      }
    }
  }

  // strict：流集必须完全相同（A 的每个流在 B 里都有，反之亦然）。
  if (strict && a.stream_count != b.stream_count) {
    return Status::Invalid(ctx + ": strict 要求流集完全相同，实际一边 " + num(a.stream_count) +
                           " 个流、一边 " + num(b.stream_count) + " 个");
  }

  for (u32 i = 0; i < a.stream_count; ++i) {
    const VertexStream& sa = a.streams[i];
    const VertexStream* sb = find_stream_by_semantic(b, sa.cpu_struct);
    if (sb == nullptr) {
      if (strict) {
        return Status::Invalid(ctx + ": strict 下 " + describe_key(b.key) + " 缺少语义流 '" +
                               sa.cpu_struct + "'");
      }
      continue;  // 非 strict：子集语义，B 可以没有这个流
    }
    const std::string where = ctx + ": 语义流 '" + sa.cpu_struct + "'";
    if (sa.stride != sb->stride) {
      return Status::Invalid(where + " 的 stride 不同：" + num(sa.stride) + " vs " +
                             num(sb->stride) + " —— 同一个 CPU 结构体喂两个入口，步长必须一致");
    }
    if (sa.instanced != sb->instanced) {
      return Status::Invalid(where + " 的 instanced 不同：" +
                             (sa.instanced ? "true" : "false") + " vs " +
                             (sb->instanced ? "true" : "false"));
    }
    if (sa.param_count != sb->param_count) {
      return Status::Invalid(where + " 的属性个数不同：" + num(sa.param_count) + " vs " +
                             num(sb->param_count));
    }
    for (u32 p = 0; p < sa.param_count; ++p) {
      const VertexInputParam& pa = sa.params[p];
      const VertexInputParam& pb = sb->params[p];
      const std::string pw = where + " 的第 " + num(p) + " 个属性";
      const std::string na = pa.name == nullptr ? "<unnamed>" : pa.name;
      const std::string nb = pb.name == nullptr ? "<unnamed>" : pb.name;
      if (na != nb) {
        return Status::Invalid(pw + " 名字不同：'" + na + "' vs '" + nb + "'");
      }
      if (pa.location != pb.location) {
        return Status::Invalid(pw + " '" + na + "' 的 location 不同：" + num(pa.location) +
                               " vs " + num(pb.location));
      }
      if (pa.vk_format != pb.vk_format) {
        return Status::Invalid(pw + " '" + na + "' 的 format 不同：" + num(pa.vk_format) +
                               " vs " + num(pb.vk_format) +
                               " —— 同一个 CPU 字段不能按两种格式解释");
      }
      if (pa.offset_in_vertex != pb.offset_in_vertex) {
        return Status::Invalid(pw + " '" + na + "' 的偏移不同：" + num(pa.offset_in_vertex) +
                               " vs " + num(pb.offset_in_vertex));
      }
      if (pa.size_bytes != pb.size_bytes) {
        return Status::Invalid(pw + " '" + na + "' 的宽度不同：" + num(pa.size_bytes) + " vs " +
                               num(pb.size_bytes));
      }
    }
  }
  return Status::Ok_();
}

Status check_stream_set_consistency(const EntryKey& a, const EntryKey& b, bool strict) {
  auto va = find_vertex_input(a);
  if (!va.ok()) {
    return Status(va.status().code,
                  "reflect::check_stream_set_consistency: " + va.status().message);
  }
  auto vb = find_vertex_input(b);
  if (!vb.ok()) {
    return Status(vb.status().code,
                  "reflect::check_stream_set_consistency: " + vb.status().message);
  }
  return check_stream_set_consistency(*va.value(), *vb.value(), strict);
}

// ---------------------------------------------------------------- 数据源适配层
//
// 把生成头（唯一权威）摊平成本文件消费的 ShaderEntrySpec。
// 具体设计理由见 shader_reflection_table.h 的文件头。

namespace detail {

namespace {

// 适配后的存储。**只构建一次**，之后只读。
//
// 指针稳定性是硬要求：`VertexInputSpec::streams` / `VertexStream::params` /
// `ShaderEntrySpec*` 都是裸指针，调用方会长期持有。所以这里所有 vector 都在
// push 完之后才取 data()，且外层 vector 用 reserve 定型 —— 详见下面的注释。
struct AdaptedEntry {
  // ★ spec 的三个子结构是 const 成员，只能聚合构造一次成型；且 memcpy/move 之外的
  //   赋值都被删除（C2280）。所以摊平过程中的中间数据放这里，最终的
  //   ShaderEntrySpec 在 BuildTable 末尾直接构造进 AdaptedTable::specs。
  EntryKey key{};
  const char* symbol = "";
  // push constant 的真值（生成头原样转发）。放在这里而不是在 spec 阶段回查生成头，
  // 是为了让 specs 的构造循环只依赖 AdaptedEntry —— 一个数据源、一遍遍历。
  u32 push_size = 0;
  u32 push_stage_flags = 0;
  std::vector<VertexInputParam> params;
  std::vector<VertexStream> streams;
  std::vector<DescriptorBinding> bindings;
  std::vector<UniformField> uniform_fields;  // 所有 binding 的成员表摊平存放
  std::vector<PushConstantField> push_fields;
};

struct AdaptedTable {
  std::vector<AdaptedEntry> entries;
  std::vector<ShaderEntrySpec> specs;
  bool built = false;
};

AdaptedTable& Table() {
  static AdaptedTable t;
  return t;
}

// 由生成头的一条 VertexAttribute 造 VertexInputParam。
//
// `no_binding` 一律 false：生成头**只输出真正进流的属性**（工具侧已按
// VaryingInput category 与流约定过滤）。系统值不进流这件事在工具侧是硬约束
// （见 mb_shader_tool.cpp 的 CollectVertexAttributes / ReflectVertexInputShapes），
// 消费端另有 looks_like_system_value 兜第二道。
VertexInputParam ToParam(const gen::VertexAttribute& a, u32 binding, bool instanced) {
  VertexInputParam p;
  p.name = a.name;
  p.location = a.location;
  p.vk_format = a.vk_format;
  p.offset_in_vertex = a.offset;
  p.size_bytes = a.size;
  p.binding = binding;
  p.instanced = instanced;
  p.no_binding = false;
  return p;
}

void BuildTable() {
  AdaptedTable& t = Table();
  if (t.built) return;

  // ★ reserve 到最终大小再逐个 push：外层 vector 一旦扩容，已经取出的
  //   `specs.data()` 与 `entries[i].spec` 地址全部失效。
  t.entries.reserve(gen::kEntryCount);

  // ★ ShaderEntrySpec 的 vertex_input / descriptors / push_constants 是 **const
  //   成员**，只能靠聚合初始化一次成型，不能先默认构造再赋值。所以这里先把
  //   三段数据各自备好，最后一步才构造 spec。
  t.entries.reserve(gen::kEntryCount);
  std::vector<ShaderEntrySpec> built;
  built.reserve(gen::kEntryCount);

  // 先按入口数把存储槽一次性开好（用 deque 语义的 entries，引用稳定）。
  for (const gen::Entry* g : gen::kEntries) {
    AdaptedEntry e;
    // ★ 不能写 `e.spec.key = ...`：`ShaderEntrySpec::vertex_input / descriptors /
    //   push_constants` 是 **const 成员**，一旦 spec 构造出来就再也改不了。
    //   （compile error C2678 / C3490，2026-11-14 真实踩到。）
    //   所以 key/symbol 先放旁路变量，最后一步用聚合初始化一次成型。
    e.key = EntryKey{g->source, g->entry, g->stage};
    e.symbol = g->symbol;
    e.push_size = g->push_size;
    e.push_stage_flags = g->push_stage_flags;

    // ---- 顶点流：先把所有属性摊平进一个连续数组，再按流切片段。
    u32 total_params = 0;
    for (u32 s = 0; s < g->stream_count; ++s) total_params += g->streams[s].attribute_count;
    e.params.reserve(total_params);
    for (u32 s = 0; s < g->stream_count; ++s) {
      const gen::VertexStream& gs = g->streams[s];
      for (u32 a = 0; a < gs.attribute_count; ++a) {
        e.params.push_back(ToParam(gs.attributes[a], gs.binding, gs.instanced));
      }
    }
    e.streams.reserve(g->stream_count);
    {
      size_t cursor = 0;
      for (u32 s = 0; s < g->stream_count; ++s) {
        const gen::VertexStream& gs = g->streams[s];
        VertexStream vs;
        vs.binding = gs.binding;
        vs.stride = gs.stride;
        vs.instanced = gs.instanced;
        // cpu_struct 由工具在烘焙时写进生成头（它手里有 CPU 结构体的字段形状，
        // 逐字段对账后才输出这个名字）。这里只转发，不再查任何手写表 ——
        // 旧表以 (binding,stride) 为键，而 stride 正是宽度算错时第一个变的量，
        // 那条自指的环已经拆掉（见 shader_reflection_table.h 的文件头）。
        vs.cpu_struct = gs.cpu_struct;
        vs.params = e.params.data() + cursor;
        vs.param_count = gs.attribute_count;
        cursor += gs.attribute_count;
        e.streams.push_back(vs);
      }
    }

    // ---- 描述符
    e.bindings.reserve(g->binding_count);
    // 成员表摊平进 e.uniform_fields（所有 binding 连续存放）。必须先 reserve 到
    // 最终总数：任何一次中途扩容都会让已经取出的 data() 指针失效。
    u32 total_fields = 0;
    for (u32 b = 0; b < g->binding_count; ++b) {
      total_fields += g->bindings[b].uniform_field_count;
    }
    e.uniform_fields.reserve(total_fields);
    // 第一遍：复制描述符与成员，并记下每个 binding 在摊平数组里的 (begin, count)。
    std::vector<std::pair<u32, u32>> field_ranges;
    field_ranges.reserve(g->binding_count);
    for (u32 b = 0; b < g->binding_count; ++b) {
      const gen::DescriptorBinding& gb = g->bindings[b];
      DescriptorBinding d;
      d.name = gb.name;
      d.set = gb.set;
      d.binding = gb.binding;
      d.descriptor_type = gb.descriptor_type;
      d.count = gb.count;
      d.stage_flags = gb.stage_flags;
      d.is_cube = gb.is_cube;
      // t26:别漏这个字段。适配层是逐个字段搬运的,少搬一个就静默回落成默认值 0,
      // 而 0 会让后端 write_uniform_buffer 的 range 下限校验整段跳过(见那里的
      // `uniform_block_bytes != 0` 判断)—— 于是防线还在、但永远不生效。
      // 这条漏搬正是 t26 第一次跑测试时 s.uniform_block_bytes==0 的原因。
      d.block_bytes = gb.block_bytes;
      const u32 field_begin = static_cast<u32>(e.uniform_fields.size());
      for (u32 f = 0; f < gb.uniform_field_count; ++f) {
        const gen::UniformField& gf = gb.uniform_fields[f];
        UniformField uf;
        uf.name = gf.name;
        uf.offset = gf.offset;
        uf.size = gf.size;
        e.uniform_fields.push_back(uf);
      }
      d.uniform_fields = nullptr;
      d.uniform_field_count = static_cast<u32>(e.uniform_fields.size()) - field_begin;
      field_ranges.emplace_back(field_begin, d.uniform_field_count);
      e.bindings.push_back(d);
    }
    // 第二遍：所有 push_back 完成之后才取 data()，回填每个 binding 的成员表指针。
    for (u32 b = 0; b < g->binding_count; ++b) {
      const u32 begin = field_ranges[b].first;
      const u32 count = field_ranges[b].second;
      e.bindings[b].uniform_fields = count == 0 ? nullptr : e.uniform_fields.data() + begin;
    }

    // ---- push constant
    e.push_fields.reserve(g->push_field_count);
    for (u32 f = 0; f < g->push_field_count; ++f) {
      const gen::PushConstantField& gf = g->push_fields[f];
      PushConstantField pf;
      pf.name = gf.name;
      pf.offset = gf.offset;
      pf.size = gf.size;
      e.push_fields.push_back(pf);
    }

    t.entries.push_back(std::move(e));
  }

  // 存储已定型（entries 不会再扩容），现在才能安全取 data() 并构造 const 成员的 spec。
  //
  // ★ 只能**聚合构造**，不能赋值：三个子结构是 const 成员，赋值运算符被删除
  //   （C2280）。所以这里直接 push 进 t.specs，不经过 AdaptedEntry::spec。
  // ★ 必须先把 t.specs.reserve 到最终大小 —— 公开 API 返回 `specs.data()`，
  //   中途扩容会让已返回的元素地址失效。
  t.specs.reserve(t.entries.size());
  for (const AdaptedEntry& e : t.entries) {
    t.specs.push_back(ShaderEntrySpec{
        e.key,
        e.symbol,
        VertexInputSpec{ e.key,
                         e.streams.empty() ? nullptr : e.streams.data(),
                         static_cast<u32>(e.streams.size()) },
        DescriptorSpec{ e.key,
                        e.bindings.empty() ? nullptr : e.bindings.data(),
                        static_cast<u32>(e.bindings.size()) },
        // push constant 的 size_bytes / stage_flags **必须原样转发生成头的值**。
        // 曾经这里留 0，结果 5 个 ShaderReflection 用例变红（期望 128 得到 0）：
        // 0 不是"让消费方去算"的中性值，它是一条假契约 —— 消费者读到 0 会认为
        // "本入口不声明 push constant"，从而漏建 push constant range。生成头里
        // 这两个字段是工具从 SPIR-V 的 OpTypeStruct 与 stage 实测出来的真值。
        PushConstantSpec{ e.key,
                          e.push_size,
                          e.push_stage_flags,
                          e.push_fields.empty() ? nullptr : e.push_fields.data(),
                          static_cast<u32>(e.push_fields.size()) },
    });
  }

  // reserve 已保证地址稳定；这里再校验一次条目数与生成头一致，防"少拷一条"的静默错误。
  if (t.specs.size() != t.entries.size()) {
    std::fprintf(stderr, "reflect 适配层：specs(%zu) 与 entries(%zu) 数量不符\n",
                 t.specs.size(), t.entries.size());
    std::abort();
  }

  t.built = true;
}

}  // namespace

const ShaderEntrySpec* AdaptedEntries() {
  BuildTable();
  return Table().specs.data();
}

std::uint32_t AdaptedEntryCount() {
  BuildTable();
  return static_cast<std::uint32_t>(Table().specs.size());
}

}  // namespace detail

}  // namespace magicblocks::resources::reflect
