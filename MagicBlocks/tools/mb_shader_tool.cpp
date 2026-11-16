// mb_shader_tool —— MagicBlocks 的 Slang 构建期工具（编译 + 反射 + 代码生成）
//
// ============================================================================
// 这个工具解决什么问题
// ============================================================================
//
// 产品的两个宿主对 shader 的要求完全不同：
//
//   宿主（Windows/Linux）：可以在运行期链 slang.lib 做任何事情。
//   Android：NDK 里**没有** slangc / slang.dll / slang.lib。设备端根本没有
//            反射能力，也没有编译器。
//
// 如果反射放在运行期，就只有宿主跑得通，设备端必然要退回到"手写一份顶点布局
// 与描述符绑定"的旁路 —— 而手写布局正是本项目已经踩爆过的地方（PBR 管线按
// 48 字节步长读 36 字节的内置立方体顶点，Vulkan 一声不吭，几何炸成尖刺）。
//
// 所以本工具的定位是**把反射挪到构建期**：链 vulkan SDK 自带的 slang.dll，在
// 构建机上把 24 个 shader 入口编译成 SPIR-V 并反射出全部布局信息，一次性固化成
// 两个 C++ 头：
//
//   magicblocks_shaders.h             SPIR-V 字节（符号名 kFullscreenVS 等不变）
//   magicblocks_shader_reflection.h   反射出的顶点/描述符/push constant 契约
//
// 产物是**纯数据常量**，Android 侧只编译这两个头里的字面量，不链接任何 slang
// 符号 —— 这是"同一份反射数据、两侧共用"的唯一可行形态。
//
// 也因此：本工具**只在宿主编译**（见 CMakeLists 的 mb_shader_tool 目标），
// 交叉编译 Android 时它仍是宿主的可执行文件。
//
// ============================================================================
// 规则 A —— 输入与输出
// ============================================================================
//
// 命令行：
//   mb_shader_tool --out-shaders <路径> --out-reflection <路径> <源>...
//
// 每个 <源> 形如 `<相对路径>:<stage>:<入口名>`，例如
//   `slang/pbr_scene.vert.slang:vertex:main`
//
// 相对路径决定生成的 C++ 符号名。符号名推导沿用原 shaders/embed_shaders.py 的
// cpp_ident 规则：
//   `pbr_scene.vert.spv` → `kPbrSceneVS`
// 也就是取文件名（含 .vert/.frag 后缀）→ 去掉 .spv → 按 '.' 分段、每段首字母
// 大写 → 前面加 'k'。**这条规则不能改**：全仓库几十处引用这些符号名，改名
// 不会编译失败，会链接失败或者更糟 —— 链到另一个 shader 上。
//
// ============================================================================
// 规则 B —— 编译（进程内 Slang API）
// ============================================================================
//
//   * 全局会话只建一次：slang_createGlobalSession(SLANG_API_VERSION, &gs)。
//   * 会话按 target 建一次即可：.slang 的 stage 来自源码里的 [shader("...")]
//     属性，**不能**设 CompilerOptionName::Stage（设了会盖过源码属性）。
//   * ★ 矩阵布局必须让**产物装饰是 `ColMajor`**（对应枚举 SLANG_MATRIX_LAYOUT_ROW_MAJOR，
//     枚举名与装饰字面相反，见 init 处 §规则 B 的完整实测）。这在本项目里是
//     正确性前提而不是优化：所有 GPU 侧矩阵都是列主序（Mat4 的 m[col*4+row]），
//     选反了编译全绿、spirv-val 全绿、运行零报错，但世界矩阵被静默转置，
//     画面整体错位甚至整个消失（model-cli 曾因此输出纯背景图）。
//   * ★ Optimization = SLANG_OPTIMIZATION_LEVEL_HIGH（等价 slangc -O2）**必须开**：
//     不开的话 slang 默认 -O0，所有 map/dot 运算都退化成逐元素下标，移动端
//     片元成本直接翻倍；而且实测在 -O0 下访问全局常量缓冲会崩。
//   * VulkanUseEntryPointName 必须开：否则 OpEntryPoint 名字恒为 "main"，
//     与 VkPipelineShaderStageCreateInfo::pName 对不上，vkCreateGraphicsPipelines
//     直接失败且报错不指向这里。
//
// ============================================================================
// 规则 C —— 反射（这是本工具存在的理由，逐条都有实测依据）
// ============================================================================
//
// 走的都是 ProgramLayout（program->getLayout(0)）：
//
//   顶点输入：**入口点参数**里的 struct，逐字段递归。只有带 VaryingInput 类别
//     的字段才是顶点属性 —— SV_VertexID / SV_InstanceID 没有这个类别（把它们
//     算成属性会让 stride 凭空多 4 字节，从第二个顶点起全错位）。
//     location 取 getBindingIndex()，VkFormat 由 (标量种类, 分量数) 推。
//     offset 由**按 location 升序紧凑累加**得出（varying input 没有字节偏移
//     概念），stride = 累加总和。
//
//   描述符：**全局参数**（getParameterByIndex，文件作用域声明的东西属于模块
//     全局，不是入口点参数）。set = getBindingSpace()，binding = getBindingIndex()。
//     种类看 TypeLayout 的 Kind：ConstantBuffer/ShaderStorageBuffer 直接对应；
//     Resource 要看第一个 binding range 的 BindingType（Texture=2、Combined
//     Texture/Sampler=7 → VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER …）。
//     ★ 数组必须**先剥一层 Kind::Array**：`SamplerCube x[5]` 的变量本身是
//     Kind::Array，ElementCount 在那一层上；元素类型才是 Resource。只判变量
//     自身的 Kind 会把整个数组当成"未知类型"跳过。
//     ★ 数组长度**只**取 Array 那层的 getElementCount()。别用 ElementCount>1
//     兜底：对 Vector(float3) 它回 3（分量数）、对 Texture 回 0，会把 count
//     算成 3。
//     ★ 数组**不展开**成一个一个 binding：反射的事实就是"binding N 上有一个
//     长度为 5 的数组"，展开成 1..5 是消费侧的裁定，必须写进那张表 —— 一旦
//     反射数据被裁剪成"看起来方便的形状"，源与数据就再也分不清了。
//
//   push constant：全局参数里 Category == PushConstantBuffer 的那个。字段偏移用
//     getOffset(ParameterCategory::Uniform)，块大小用元素类型布局的 getSize()。
//     实测 pbr_scene 是 0/64/80，总 96 字节，与 C++ 侧 static_assert 一致。
//     ★ 矩阵报的 RowCount/ColumnCount 是**数学上的**（float4x4 → 4/4），与
//     SPIR-V 的 OpTypeMatrix %v4float 4 是同一件事；不是布局转置，别去"修正"。
//
// 反射拿不到 / 认不出的东西一律**报错退出**，不猜、不降级（降级在 shader 里
// 等于画面错误，而且没有任何报错）。
//
// ============================================================================
// 规则 D —— 生成的反射头长什么样
// ============================================================================
//
// 见 magicblocks_shader_reflection.h 的头部注释（由本工具写出）。要点：
//   * 纯 C++20，只 include <cstddef>/<cstdint>，不 include Vulkan，不 include
//     SDK 头 —— 它在 Android 侧也要能编。
//   * 具名常量而不是下标：每条入口有自己的 constexpr 对象，用 nullptr 表达
//     "零个"（零流 / 零描述符都是合法且有意义的形态，与"忘了写"区分开）。
//   * 每块数据上面都写出处（源文件名 + 行号不方便拿，用源文件名），便于人肉
//     核对与 code review。
// ============================================================================

#include <slang.h>
#include <slang-com-ptr.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <map>
#include <set>
#include <string>
#include <tuple>  // t26:模块级阶段位合并用 (模块,set,binding) 三元组当 map 键
#include <vector>

namespace {

// ---------------------------------------------------------------- 小工具

std::string ReadAll(const std::string& path, bool* ok) {
  std::ifstream in(path, std::ios::binary | std::ios::ate);
  if (!in) {
    *ok = false;
    return std::string();
  }
  const std::streamoff size = in.tellg();
  if (size < 0) {
    *ok = false;
    return std::string();
  }
  in.seekg(0, std::ios::beg);
  std::string text(static_cast<size_t>(size), '\0');
  if (size > 0 && !in.read(&text[0], size)) {
    *ok = false;
    return std::string();
  }
  *ok = true;
  return text;
}

// 内容没变就不动文件时间戳 —— 否则每次构建都会让下游重编整个库
bool WriteAllIfChanged(const std::string& path, const std::string& text) {
  {
    bool ok = false;
    const std::string old = ReadAll(path, &ok);
    if (ok && old == text) return true;
  }
  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  if (!out) return false;
  out.write(text.data(), static_cast<std::streamsize>(text.size()));
  return static_cast<bool>(out);
}

std::string BlobText(const Slang::ComPtr<slang::IBlob>& blob) {
  if (!blob || blob->getBufferSize() == 0) return std::string();
  return std::string(static_cast<const char*>(blob->getBufferPointer()), blob->getBufferSize());
}

std::string FileNameOf(const std::string& path) {
  const size_t slash = path.find_last_of("/\\");
  return slash == std::string::npos ? path : path.substr(slash + 1);
}

// 规则 A：与原 shaders/embed_shaders.py 的 cpp_ident 完全一致。
//   "pbr_scene.vert.spv" → "kPbrSceneVS"
// 这条规则不能改：符号名是全仓库几十处引用的契约。
std::string CppIdent(const std::string& fileName) {
  std::string base = fileName;
  const std::string suffix = ".spv";
  if (base.size() >= suffix.size() &&
      base.compare(base.size() - suffix.size(), suffix.size(), suffix) == 0) {
    base.resize(base.size() - suffix.size());
  }
  std::string result = "k";
  std::string part;
  auto flush = [&]() {
    if (part.empty()) return;
    result += static_cast<char>(std::toupper(static_cast<unsigned char>(part[0])));
    result += part.substr(1);
    part.clear();
  };
  for (char c : base) {
    if (c == '.') {
      flush();
    } else {
      part += (c == '-' ? '_' : c);
    }
  }
  flush();
  return result;
}

const char* StageText(SlangStage stage) {
  switch (stage) {
    case SLANG_STAGE_VERTEX: return "vertex";
    case SLANG_STAGE_FRAGMENT: return "fragment";
    case SLANG_STAGE_COMPUTE: return "compute";
    case SLANG_STAGE_GEOMETRY: return "geometry";
    default: return "unknown";
  }
}

bool StageFromText(const std::string& text, SlangStage* stage) {
  // 接受长名与文件扩展名短名两种拼写 —— CMake 里按扩展名取 stage 得到的是
  // "vert"/"frag"，而人写命令时习惯写 "vertex"/"fragment"，两种都认省得踩坑。
  if (text == "vertex" || text == "vert") { *stage = SLANG_STAGE_VERTEX; return true; }
  if (text == "fragment" || text == "frag") { *stage = SLANG_STAGE_FRAGMENT; return true; }
  if (text == "compute" || text == "comp") { *stage = SLANG_STAGE_COMPUTE; return true; }
  if (text == "geometry" || text == "geom") { *stage = SLANG_STAGE_GEOMETRY; return true; }
  return false;
}

// 与 MagicBlocks 的 res::kDescriptorStage* 同口径（VS=0x1, FS=0x10）
unsigned StageFlagsOf(SlangStage stage) {
  switch (stage) {
    case SLANG_STAGE_VERTEX: return 0x1u;
    case SLANG_STAGE_FRAGMENT: return 0x10u;
    case SLANG_STAGE_COMPUTE: return 0x20u;
    case SLANG_STAGE_GEOMETRY: return 0x8u;
    default: return 0u;
  }
}

// ---------------------------------------------------------------- 反射数据结构

struct VertexParam {
  std::string name;
  unsigned location = 0;
  unsigned vk_format = 0;
  unsigned offset = 0;
  unsigned size_bytes = 0;
  unsigned binding = 0;
  bool instanced = false;
  // 真实内存格式可能与 slang 看到的类型不同（见下面 MB_MESH_VERTEX 注释）
  unsigned storage_format = 0;
  unsigned storage_size = 0;
  std::string stream_name;   // "v" / "i" —— 来自入口参数名前缀
};

struct VertexStream {
  unsigned binding = 0;
  unsigned stride = 0;
  bool instanced = false;
  std::vector<VertexParam> params;
  std::string name;   // 流名（"v" / "i"），与约定表对齐
};

struct DescriptorBinding {
  std::string name;
  unsigned set = 0;
  unsigned binding = 0;
  unsigned descriptor_type = 0;   // VkDescriptorType 数值
  unsigned count = 1;
  unsigned stage_flags = 0;
  bool is_cube = false;
  int slang_binding_type = -1;    // slang::BindingType 原值（对账用）
  unsigned block_bytes = 0;       // t26:UNIFORM_BUFFER 的块大小；其它类型为 0
};

struct PushField {
  std::string name;
  unsigned offset = 0;
  unsigned size_bytes = 0;
  std::string type_text;   // "float4x4" 这类可读类型名（注释用）
};

struct EntryReflection {
  std::string rel_source;    // 命令行里给的相对路径（"slang/pbr_scene.vert.slang"）
  std::string source_name;   // 符号推导用（"pbr_scene.vert"）
  std::string symbol;        // "kPbrSceneVS"（C++ 标识符，指向 SPIR-V 字节数组）
  // 入口名（"pbrSceneVS"），**不带 k 前缀**。反射表的 EntryKey 三元组里用它，
  // 与 symbol 是两件事：symbol 是 C++ 变量名，entry 是 shader 里 [shader(...)] 的
  // 函数名。曾经把 symbol 当成 entry 写进反射头，于是 key 变成 {"sky","kSkyVS",...}，
  // 引擎按 "skyVS" 去查全部落空 —— 报错信息看起来还像"入口不存在"。
  std::string entry;
  std::string stage;         // "vertex"
  std::vector<VertexStream> streams;
  std::vector<DescriptorBinding> bindings;
  unsigned push_size = 0;
  unsigned push_stage_flags = 0;
  std::vector<PushField> push_fields;
  std::vector<unsigned> spirv_words;
};

// ---------------------------------------------------------------- 类型 → 文本

// VkFormat 数值（只列本项目会出现的 32/64 位 float/int 向量；与
// magicblocks/resources/shader_reflection.h 的 FormatValue 同口径）。
// 0 = 没有对应格式。
unsigned PickFormat(unsigned count, unsigned r, unsigned rg, unsigned rgb, unsigned rgba) {
  switch (count) {
    case 1: return r;
    case 2: return rg;
    case 3: return rgb;
    case 4: return rgba;
    default: return 0;
  }
}

unsigned ScalarToVkFormat(slang::TypeReflection::ScalarType scalar, unsigned count) {
  switch (scalar) {
    case slang::TypeReflection::Float32:
      return PickFormat(count, 100, 103, 106, 109);   // R32_SFLOAT .. R32G32B32A32_SFLOAT
    case slang::TypeReflection::Float64:
      return PickFormat(count, 110, 111, 112, 113);   // R64_SFLOAT ..
    case slang::TypeReflection::Int32:
      return PickFormat(count, 99, 102, 105, 108);    // R32_SINT ..
    case slang::TypeReflection::UInt32:
      return PickFormat(count, 98, 101, 104, 107);    // R32_UINT ..
    case slang::TypeReflection::Int64:
      return PickFormat(count, 114, 115, 116, 117);
    case slang::TypeReflection::UInt64:
      return PickFormat(count, 118, 119, 120, 121);
    default:
      return 0;
  }
}

unsigned ScalarByteWidth(slang::TypeReflection::ScalarType scalar) {
  switch (scalar) {
    case slang::TypeReflection::Float32:
    case slang::TypeReflection::Int32:
    case slang::TypeReflection::UInt32:
      return 4;
    case slang::TypeReflection::Float64:
    case slang::TypeReflection::Int64:
    case slang::TypeReflection::UInt64:
      return 8;
    default:
      return 0;
  }
}

const char* ScalarName(slang::TypeReflection::ScalarType scalar) {
  switch (scalar) {
    case slang::TypeReflection::Float32: return "float";
    case slang::TypeReflection::Float64: return "double";
    case slang::TypeReflection::Int32:   return "int";
    case slang::TypeReflection::UInt32:  return "uint";
    case slang::TypeReflection::Int64:   return "int64";
    case slang::TypeReflection::UInt64:  return "uint64";
    default:                             return "<?>";
  }
}

// 把布局类型渲染成 Slang 风格的短类型名（只用于生成注释，不参与任何布局判断）
std::string TypeText(slang::TypeLayoutReflection* layout) {
  if (!layout) return "<?>";
  switch (layout->getKind()) {
    case slang::TypeReflection::Kind::Scalar:
      return ScalarName(layout->getScalarType());
    case slang::TypeReflection::Kind::Vector: {
      const long n = static_cast<long>(layout->getColumnCount());
      return std::string(ScalarName(layout->getScalarType())) + std::to_string(n);
    }
    case slang::TypeReflection::Kind::Matrix: {
      return std::string(ScalarName(layout->getScalarType())) +
             std::to_string(static_cast<long>(layout->getRowCount())) + "x" +
             std::to_string(static_cast<long>(layout->getColumnCount()));
    }
    case slang::TypeReflection::Kind::Array:
      return TypeText(layout->getElementTypeLayout()) + "[" +
             std::to_string(static_cast<long>(layout->getElementCount())) + "]";
    case slang::TypeReflection::Kind::ConstantBuffer:
      return "ConstantBuffer<" + TypeText(layout->getElementTypeLayout()) + ">";
    case slang::TypeReflection::Kind::Resource: {
      if (layout->getBindingRangeCount() > 0) {
        // 与 BindingTypeToDescriptor 同一理由：按 BaseMask 取低位，
        // 否则 262（RAW_BUFFER|MUTABLE_FLAG）匹配不上任何 case。
        const unsigned base =
            static_cast<unsigned>(layout->getBindingRangeType(0)) & SLANG_BINDING_TYPE_BASE_MASK;
        switch (base) {
          case SLANG_BINDING_TYPE_TEXTURE: return "Texture";
          case SLANG_BINDING_TYPE_COMBINED_TEXTURE_SAMPLER: return "Sampler";
          case SLANG_BINDING_TYPE_MUTABLE_TETURE: return "RWTexture";
          case SLANG_BINDING_TYPE_RAW_BUFFER: return "StructuredBuffer";
          default: break;
        }
      }
      return "Resource";
    }
    case slang::TypeReflection::Kind::Struct: {
      const char* n = layout->getName();
      return (n && n[0]) ? std::string(n) : std::string("struct");
    }
    default:
      return "<?>";
  }
}

// ---------------------------------------------------------------- 顶点流约定
//
// ★ 为什么需要这份表，而不是"由反射算出来"
//
// 反射能给的是 location / 分量数 / 标量种类。它给不了三件事：
//
//  1) **分组**。Vulkan 的顶点绑定（binding）是管线状态，不是 shader 的语义。
//     一条绑定 = 一个 struct 参数。所以分组必须由 .slang 源码里"拆成几个参数"
//     来表达（见 mb_glsl2slang 的规则 V），反射只能按参数前缀回读。
//
//  2) **stride**。绑定步长含**填充字节**，属性偏移之和对不出来：
//       逐顶点流 48 = pos(12) + pad(4) + nrm(12) + pad(4) + color(4) + uv(8) + 尾部pad(4)
//       逐实例流 112 = model(64) + baseColor(16) + material(16) + material2(16)
//     属性偏移之和只有 44 / 100，比真实步长小。所以 stride 必须显式给定。
//
//  3) **真实内存格式**。GLSL 里 `layout(location=2) in vec4 inColor;` 配的是
//     CPU 侧的 ubyte4（归一化），但 slang 只看到 float4，报出来是 R32G32B32A32_SFLOAT。
//     这不是反射的错 —— shader 确实按 4 个浮点语义读。但内存里只有 4 个字节。
//     若照抄反射格式，正确的 48B 顶点会被判成错的。
//
// 因此：**反射给事实（location / 分量形状 / 偏移由约定推出），约定给步长与存储格式，
// 两者交叉校验**（下面 ValidateStream 会检查"所有属性都落在 stride 内且不重叠"）。
struct StreamContract {
  // 这条约定绑定的入口名（"strokeRibbonVS"）；"*" 表示任意入口。
  // 为什么必须绑入口：见 FindStreamContract 的注释 —— 两个 shader 可以声明
  // 逐字相同的顶点输入，却服务不同的 CPU 结构体，光看 shader 区分不出来。
  const char* entry_name;
  const char* stream_name;      // 入口参数名（.slang 里的形参名）
  const char* signature;        // 属性名序列，逗号分隔（"inPosition,inNormal"）—— 流形签名
  unsigned binding;
  unsigned stride;
  bool instanced;
  // 逐属性的存储覆盖：按 location 匹配。0 表示直接用反射格式。
  struct FormatOverride {
    unsigned location;
    unsigned vk_format;
    unsigned size_bytes;
    // 该属性在顶点内的**真实字节偏移**。kAutoOffset 表示"按前面的存储宽度累加"。
    //
    // 为什么偏移必须能单独指定，不能只靠累加：
    //   累加得到的是"前一个属性的结尾"，它只能表达**属性之前没有填充**的布局。
    //   而本项目的结构体里填充都在属性**之前**（为了对齐）：
    //     mesh   position[0,12) pad[12,16) normal[16,28) pad[28,32) color[32,36) uv[36,44) pad
    //     stroke position[0,8)  pad[8,16)   color[16,20)  pad2[20,32)
    //   拿 mesh 的 inColor(location 2) 举例：前面是 position(12)+normal(12)=24，
    //   累加只能得到 24，而它在结构体里真在偏移 32（两个 4B 对齐填充各让了 4）。
    //   以前是靠"顺手把 size_bytes 写成能凑出正确数字的值"糊过去的 —— 那是把
    //   格式字段当偏移字段用，改一个格式就会静默挪动另一个属性的位置。
    static constexpr unsigned kAutoOffset = 0xFFFFFFFFu;
    unsigned offset;   // kAutoOffset 或真实偏移
  };
  const FormatOverride* overrides;
  unsigned override_count;
};

// 本项目只有一条"真网格"流形（Model + Material 抽象）。
// 顶点流 48B：position(12) + pad(4) + normal(12) + pad(4) + color ubyte4(4) + uv(8) + 尾部 pad(4)
// 实例流 112B：model[16](64) + base_color(16) + material(16) + material2(16)
static const StreamContract::FormatOverride kMeshVertexOverrides[] = {
    // position：反射 12B，存 12B，偏移就是 0
    {0, 106 /* R32G32B32_SFLOAT */, 12, 0},
    // normal：偏移 16（mesh.h 在 position 后塞了 4B 填充，让 normal 落在 16B 边界）
    {1, 106 /* R32G32B32_SFLOAT */, 12, 16},
    // color：偏移 32（normal 后同样有 4B 填充）；shader 按 float4 读，内存里是 ubyte4
    {2, 37 /* R8G8B8A8_UNORM */, 4, 32},
    // uv：偏移 36，紧跟在 color 之后
    {3, 103 /* R32G32_SFLOAT */, 8, 36},
};

// overlay2d 顶点流的覆盖。
//
// 与笔迹的区别只在**位置**：OverlayVertex 里 color 紧贴 position（偏移 8，无前置
// 填充），所以这里显式写 8，和累加结果一致 —— 写出来是为了让两条 2D 流的描述
// 并排可读（一个 8 一个 16），而不是一个写死一个靠推。
//
// 格式必须覆盖成 R8G8B8A8_UNORM：shader 里声明的是 float4，而 CPU 只有 4 字节。
// 全仓四个消费点（l3_cli/main.cpp、grid_overlay.cpp、block_render.cpp）都用
// UByte4Norm@8，与这张表一致；若这里留着反射的 R32G32B32A32/16B，装配器会从
// 偏移 8 读 16 字节 —— 越界吃掉 _pad 与前一个顶点的尾巴。
static const StreamContract::FormatOverride kOverlayVertexOverrides[] = {
    {0, 103 /* R32G32_SFLOAT */, 8, 0},
    {1, 37 /* R8G8B8A8_UNORM */, 4, 8},
};

// 笔迹顶点流的覆盖：location 1 的真实存储位置是**偏移 16**，不是紧凑累加的 8。
//
// painter.h 的 StrokeVertex 为了让 color 落在 16B 边界上，在 position(8B) 之后
// 塞了 8 字节填充：
//   position[2]@0  _pad[2]@8  color(u8×4)@16  _pad2[3]@20   → 32B
// 若让 offset 按宽度累加会得到 8 —— 恰好是填充区，于是笔迹颜色恒为 0（黑），
// 填充里的垃圾被当成颜色读走。
//
// 注意 size_bytes 仍写 4（color 真实的 4 个字节），偏移由 offset 字段单独指定。
// 早先的做法是把 size_bytes 写成 16 来"凑"出位置，那等于声明"这个属性占 16 字节"，
// 装配器会多读 12 字节的填充 —— 虽然是错的原因，却碰巧得到了对的偏移。
// 现在两件事分开表达：占几个字节是 size_bytes，从哪开始是 offset。
static const StreamContract::FormatOverride kStrokeVertexOverrides[] = {
    {0, 103 /* R32G32_SFLOAT */, 8, 0},
    {1, 37 /* R8G8B8A8_UNORM */, 4, 16},
};

// solid.vert 的顶点流覆盖：shader 里 inColor 是 vec4，CPU 侧是 float[4]（16B），
// 宽度一致，无需覆盖；这条注释存在的意义是说明"不需要写的理由"，避免以后
// 有人照着 overlay2d 的样子多写一条。

// 约定按 **流形签名** 索引，不是按流名 —— 同名 `v` 在不同 shader 里宽度可以不同。
// 签名 = "属性名@反射字节宽度" 逗号序列。宽度参与签名，才能把
// solid.vert（vec3+vec4）与 overlay2d.vert（vec2+vec4）这两种同名属性序列分开。
static const StreamContract kStreamContracts[] = {
    // ---- Model+Material 网格流形（pbr_scene / l3_scene / l3_scene_textured）
    // override_count 必须等于 kMeshVertexOverrides 的元素个数（4）。
    // 早先这里误写成 1，只有 location 0（position）的覆盖生效，normal/color/uv
    // 纷纷退回"紧凑累加"得到 12/24/40 —— 与 mesh.h 里 48B 的
    // position@0 / normal@16 / color(ubyte4)@32 / uv@36 全部错位：
    //   · inColor 的 vk_format 还是 float4(R32G32B32A32)，装配器按 16B 读，
    //     却只从 24 开始 —— 读到的是 normal 的尾巴
    //   · 这正是"48B 步长 vs 实际布局"错位的另一半，和内置立方体 36B 那件事同源
    {"*", "v", "inPosition@12,inNormal@12,inColor@16,inUv@8", 0, 48, false, kMeshVertexOverrides,
     4},
    {"*",
     "i",
     "inModel0@16,inModel1@16,inModel2@16,inModel3@16,inBaseColor@16,inMaterial@16,inMaterial2@16",
     1, 112, true, nullptr, 0},

    // ---- 内置立方体（cube.vert）：直接给的 pos/normal/color，没有 uv 与实例数据。
    //      ★ 三个属性都是 vec3，每个 12B，所以这条流是 **36 字节** —— 正是那个
    //        跟 PBR 管线 48B 步长打架、导致几何炸开的经典数字。
    {"*", "v", "inPosition@12,inNormal@12,inColor@12", 0, 36, false, nullptr, 0},

    // ---- 纯色几何（solid.vert）：vec3 position(12) + vec4 color(16) = 28
    {"*", "v", "inPosition@12,inColor@16", 0, 28, false, nullptr, 0},

    // ---- 2D 图元（overlay2d.vert）：vec2 position(8) + vec4 color(16) = 24
    //      color@8 无前置填充；格式覆盖成 ubyte4norm，见 kOverlayVertexOverrides。
    {"overlay2dVS", "v", "inPosition@8,inColor@16", 0, 24, false, kOverlayVertexOverrides, 2},

    // ---- 笔迹（stroke_ribbon.vert）：**signature 与 overlay2d 相同**，见上。
    //   必须按入口名绑死，否则会被 overlay 那条吃掉（笔迹全黑、stride 错成 24）。
    //   32B = position@0 + pad@8 + color@16 + pad@20（painter.h 的 StrokeVertex）
    //   override_count = 2：position 与 color 都要显式给偏移，否则 color 会落到 8。
    {"strokeRibbonVS", "v", "inPosition@8,inColor@16", 0, 32, false, kStrokeVertexOverrides, 2},

    // ---- 像素回归（pixel_regression.vert）：单个 vec2 inNdc = 8
    {"*", "v", "inNdc@8", 0, 8, false, nullptr, 0},

    // ---- 规则 I 注入的索引流（见 mb_glsl2slang.cpp 文件头"规则 I"）
    //
    // 这些属性**不是** GLSL 源声明的，是转换器为了替掉 SV_VertexID/SV_InstanceID
    // 而注入的两个 uint 顶点属性。格式恒为 R32_UINT、每属性 4 字节、无填充，
    // 所以 stride = 属性个数 × 4，不需要 FormatOverride（反射的紧凑累加就是真值）。
    //
    // 为什么要按入口名写死而不用 "*"：签名 `gl_VertexIndex@4` 只有 4 字节，
    // 与 pixel_regression 的 `inNdc@8` 不会撞；但 `gl_VertexIndex@4,
    // gl_InstanceIndex@4` 这条 8B 流会被 fullscreen / l2_scene / ui_overlay
    // 三个入口共用 —— 目前它们的 CPU 侧形态相同（都是静态索引缓冲），
    // 所以暂可共用一条 "*"。一旦某个入口改用别的存储方式，必须拆开写死入口名。
    {"*", "v", "gl_VertexIndex@4", 0, 4, false, nullptr, 0},
    {"*", "v", "gl_VertexIndex@4,gl_InstanceIndex@4", 0, 8, false, nullptr, 0},

    // ---- t26 探针（ubo_probe.vert）：单个 vec2 inPosition = 8B
    //      signature 与 pixel_regression 的 `inNdc@8` **完全一样**（都是 8 字节 vec2），
    //      但 CPU 侧是两个不同的东西：pixel_regression 用静态索引缓冲画全屏三角，
    //      探针用一个 4 顶点 quad 的普通顶点缓冲。今天两者存储形态恰好相同（都是
    //      R32G32_SFLOAT、紧凑 8B），所以理论上 "*" 也能吃到；但这条仍然把
    //      入口名写死 —— 依据是表上方的规则原文：**两个 shader 声明逐字相同却
    //      服务不同的 CPU 结构体时必须各自登记**。探针的结构体是测试自己的
    //      float[2]，不是 pixel_regression 的 NdcVert，将来任一方加字段都不该
    //      静默影响另一方。
    {"uboProbeVS", "v", "inPosition@8", 0, 8, false, nullptr, 0},
};


bool HasVaryingInput(slang::VariableLayoutReflection* var) {
  if (!var) return false;
  for (unsigned c = 0; c < var->getCategoryCount(); ++c) {
    if (var->getCategoryByIndex(c) == slang::ParameterCategory::VaryingInput) return true;
  }
  return false;
}

// 把一个顶点输入参数摊平成属性候选（递归进 struct；系统值被过滤掉）。
// stream_name 来自入口参数名（"v" / "i"）—— 反射会保留 `<参数名>.<字段名>`，
// 这里显式记下来做分组依据，不依赖名字解析。
// 返回 false 表示遇到无法翻译的东西 —— 调用方报错，不降级。
bool CollectVertexAttributes(slang::VariableLayoutReflection* var, const std::string& stream_name,
                             std::vector<VertexParam>* out, std::string* error) {
  if (!var) return true;
  slang::TypeLayoutReflection* layout = var->getTypeLayout();
  if (!layout) return true;

  if (layout->getKind() == slang::TypeReflection::Kind::Struct) {
    for (unsigned i = 0; i < layout->getFieldCount(); ++i) {
      if (!CollectVertexAttributes(layout->getFieldByIndex(i), stream_name, out, error))
        return false;
    }
    return true;
  }

  // ★ 只有 VaryingInput 才是顶点属性。SV_VertexID / SV_InstanceID 没有这个类别。
  if (!HasVaryingInput(var)) return true;

  const unsigned count = static_cast<unsigned>(layout->getColumnCount());
  const unsigned format = ScalarToVkFormat(layout->getScalarType(), count);
  const unsigned width = ScalarByteWidth(layout->getScalarType());
  if (format == 0 || width == 0) {
    *error = std::string("顶点输入 '") + (var->getName() ? var->getName() : "?") +
             "' 的类型没有对应的 VkFormat（标量种类=" +
             std::to_string(static_cast<int>(layout->getScalarType())) + "，分量数=" +
             std::to_string(count) + "）";
    return false;
  }
  if (layout->getRowCount() > 1) {
    *error = std::string("顶点输入 '") + (var->getName() ? var->getName() : "?") +
             "' 是矩阵（占多个 location），本工具不处理";
    return false;
  }

  VertexParam p;
  p.name = var->getName() ? var->getName() : "?";
  // 反射给的是 "v.inNormal" 这种带参数前缀的名字，剥掉前缀只留字段名
  const size_t dot = p.name.find('.');
  if (dot != std::string::npos && dot + 1 < p.name.size()) p.name = p.name.substr(dot + 1);
  p.stream_name = stream_name;
  p.location = static_cast<unsigned>(var->getBindingIndex());
  p.vk_format = format;
  p.size_bytes = count * width;
  // 存储格式默认等于反射格式，后面由约定覆盖
  p.storage_format = format;
  p.storage_size = p.size_bytes;
  out->push_back(p);
  return true;
}

// 按约定交叉校验一条流：属性必须落在 stride 内、且互不重叠。
bool ValidateStream(const VertexStream& stream, std::string* error) {
  unsigned cursor = 0;
  for (const VertexParam& p : stream.params) {
    // 允许属性之间有填充（对齐），但不允许倒退或超出步长
    if (p.offset < cursor) {
      *error = "流 '" + stream.name + "' 的属性 '" + p.name + "' 偏移 " +
               std::to_string(p.offset) + " 与上一个属性重叠（上一个结束于 " +
               std::to_string(cursor) + "）";
      return false;
    }
    if (p.offset + p.storage_size > stream.stride) {
      *error = "流 '" + stream.name + "' 的属性 '" + p.name + "' 越过 stride：" +
               std::to_string(p.offset) + " + " + std::to_string(p.storage_size) + " > " +
               std::to_string(stream.stride);
      return false;
    }
    cursor = p.offset + p.storage_size;
  }
  if (stream.params.empty()) {
    *error = "流 '" + stream.name + "' 没有任何属性";
    return false;
  }
  return true;
}

// 按 (入口名, 参数名, 属性名@字节宽度 序列) 找约定。属性已按 location 升序排好。
//
// 签名里带上**宽度**是必须的：solid.vert 与 overlay2d.vert 的属性名序列完全一样
// （inPosition,inColor），但前者 vec3(12)+vec4(16)=28、后者 vec2(8)+vec4(16)=24。
// 只按名字匹配会让 28 那条把 24 的也吃掉 —— 这正是"看起来对、跑起来错"的坑。
//
// 签名里带上**入口名**同样是必须的，而且是后来补的：
//   overlay2d.vert 与 stroke_ribbon.vert 的顶点输入声明逐字相同
//   （float2 inPosition@8 + float4 inColor@16），参数名也都叫 `v`。
//   于是两者的 (参数名, 签名) 完全相等 —— 只按签名匹配时，先登记的 overlay
//   会把笔迹也吃掉，笔迹拿到 24B stride、color@8，颜色读成填充区。
//   两个 shader 唯一的区别是它们**服务不同的 CPU 结构体**，而 CPU 结构体
//   跟 shader 声明没有任何联系，推不出来 —— 只能显式绑定到入口。
//
// 用 `*` 当入口名表示"任意入口"，给真正只有一种流形的 shader 用，免得
// 每加一个用同样布局的 shader 就得点一次名。
const StreamContract* FindStreamContract(const std::string& entry_name, const std::string& name,
                                         const std::vector<VertexParam>& params) {
  std::string signature;
  for (size_t i = 0; i < params.size(); ++i) {
    if (i) signature += ",";
    signature += params[i].name + "@" + std::to_string(params[i].size_bytes);
  }
  // 两轮查找：先精确入口名，再 `*` 通配。
  //
  // 必须分两轮而不是一个循环：`*` 的条目排在精确条目之前（网格流形就是 `*`），
  // 单轮循环里先撞到 `*` 就会把精确条目永远挡住。
  for (const StreamContract& c : kStreamContracts) {
    if (signature != c.signature || name != c.stream_name) continue;
    if (c.entry_name != nullptr && entry_name == c.entry_name) return &c;
  }
  for (const StreamContract& c : kStreamContracts) {
    if (signature != c.signature || name != c.stream_name) continue;
    if (c.entry_name != nullptr && std::string(c.entry_name) == "*") return &c;
  }
  return nullptr;
}

// 规则 C + V：从入口点反射顶点输入，**按入口参数分组**，stride 取自约定表。
//
// 分成两步是**必须**的，因为 slangc 会改写 location（见 ReconcileVertexLocations）：
//   step 1（ReflectVertexInputShapes）：只拿"参数名 + 字段名 + 类型/字节宽度"，
//          不认 location，也不认流约定 —— 这些都与 location 无关。
//   step 2（ApplyStreamContracts）：location 被校正成 SPIR-V 真值**之后**，
//          再按 (入口名, 参数名, 属性签名) 找约定并赋 binding/stride/instanced。
//          约定里的 overrides 是按 location 认的，所以必须在校正之后做，
//          否则 location 一改，覆盖就全部认不到（沉默地退回紧凑累加）。
//
// 分组依据：.slang 里顶点输入被拆成多个 struct 参数（`MeshVert v` /
// `InstAttr i`），一个参数 = 一条 Vulkan 顶点绑定。反射会保留参数名（`v.inNormal`），
// 这里按参数分组，再按约定表赋予 binding / stride / instanced。
// 不再"把所有属性按 location 累加成一条流"—— 那会把实例属性也当逐顶点属性，
// 实例化彻底失效，而且步长对不上任何 C++ 结构体。
bool ReflectVertexInputShapes(slang::EntryPointReflection* entry,
                              std::vector<VertexStream>* streams, std::string* error) {
  for (unsigned i = 0; i < entry->getParameterCount(); ++i) {
    slang::VariableLayoutReflection* var = entry->getParameterByIndex(i);
    if (!var) continue;
    const char* raw = var->getName();
    const std::string param_name = raw ? raw : "";
    std::vector<VertexParam> params;
    if (!CollectVertexAttributes(var, param_name, &params, error)) return false;
    if (params.empty()) continue;   // 非 varying（SV_VertexID 等）的参数
    VertexStream stream;
    stream.name = param_name;
    stream.params = std::move(params);
    streams->push_back(std::move(stream));
  }
  for (VertexStream& s : *streams) {
    std::sort(s.params.begin(), s.params.end(),
              [](const VertexParam& a, const VertexParam& b) { return a.location < b.location; });
  }
  return true;
}

// step 2：location 已是 SPIR-V 真值，这时才认约定、赋 binding/stride/offset。
bool ApplyStreamContracts(const std::string& entry_name, std::vector<VertexStream>* streams,
                          std::string* error) {
  if (streams->empty()) return true;   // 零流是合法形态（几何由注入的序号属性生成）

  for (VertexStream& stream : *streams) {
    const StreamContract* contract = FindStreamContract(entry_name, stream.name, stream.params);
    if (!contract) {
      std::string signature;
      for (size_t k = 0; k < stream.params.size(); ++k) {
        if (k) signature += ",";
        signature += stream.params[k].name + "@" + std::to_string(stream.params[k].size_bytes);
      }
      *error = "入口 '" + entry_name + "' 的顶点输入流 '" + stream.name + "（属性序列 " +
               signature +
               "）没有对应的流约定。约定表见 mb_shader_tool.cpp 的 kStreamContracts；" +
               "新增流形时必须同步登记 —— stride 含填充字节、真实存储格式也可能与反射不同，" +
               "这两样都推不出来。注意约定是按 (入口名, 参数名, 属性序列) 三元组匹配的：" +
               "若两个 shader 声明逐字相同却服务不同的 CPU 结构体，必须各自登记一条并把 "
               "entry_name 写死，不能用 \"*\"";
      return false;
    }
    stream.binding = contract->binding;
    stream.stride = contract->stride;
    stream.instanced = contract->instanced;

    // offset：约定里给了就照用，没给才按前面的存储宽度累加。
    //
    // 为什么默认仍然是累加：绝大多数流形是紧凑的（cube 36B、solid 28B、
    // fullscreen 8B），这些真就是"上一个的结尾"；强制每条都写死偏移只是噪声。
    // 但只要结构体里有对齐填充，累加就必然算错 —— 那种流形必须在约定里写死。
    // ★ 这也正是 location 必须先校正成 SPIR-V 真值的原因：overrides 按 location
    //   认领，认不到就等于"这条流形没有 override"，累加结果直接错位（48B 那条
    //   bug 就是这么来的）。
    unsigned offset = 0;
    for (VertexParam& p : stream.params) {
      p.binding = contract->binding;
      p.instanced = contract->instanced;
      p.offset = offset;
      for (unsigned k = 0; k < contract->override_count; ++k) {
        if (contract->overrides[k].location != p.location) continue;
        p.storage_format = contract->overrides[k].vk_format;
        p.storage_size = contract->overrides[k].size_bytes;
        if (contract->overrides[k].offset != StreamContract::FormatOverride::kAutoOffset) {
          p.offset = contract->overrides[k].offset;
        }
      }
      // 累加基线上移到自己覆盖之后的位置 —— 下一个没写偏移的属性从"我的结尾"开始
      offset = p.offset + p.storage_size;
    }
    if (!ValidateStream(stream, error)) return false;
  }

  std::sort(streams->begin(), streams->end(),
            [](const VertexStream& a, const VertexStream& b) { return a.binding < b.binding; });
  return true;
}

// ---------------------------------------------------------------- 描述符反射

// ---------------------------------------------------------------- SPIR-V 绑定读取
//
// 为什么描述符/绑定要以 SPIR-V 为准，而不是只看 Slang 反射：
//
//   Slang 的 `ProgramLayout::getParameterCount()` 报的是**模块里声明过的全部资源**，
//   不按入口过滤。同一个 .slang 里 skyVS 和 skyFS 并存时，编 skyVS 得到的反射里
//   仍然能看到只有 skyFS 用的 `uSkyCube`。实测（build-slang/exp/probe_scope.cpp）：
//     pcVs / pcFs / uSkyCube / uOnlyFs 在两个入口的反射里**都在**。
//   C API 没有 isUsed 一类入口（grep slang.h 无命中），所以反射层拿不到这个信息。
//
//   而 SPIR-V 是**真正的产物**，驱动看到的就是它：skyVS 的模块里 0 个
//   DescriptorSet 装饰，skyFS 里恰好 1 个 `uSkyCube`。二者天然按入口过滤。
//
//   结论：**反射说 X、SPIR-V 说 Y 时，以 SPIR-V 为准**（口径分层见
//   shaders/CONVENTIONS.md 第一节：证据要落在产物层）。
//
// 注意 SPIR-V 版本会影响过滤手段：
//   1.4 起规范要求 `OpEntryPoint` 的接口列表列出该入口用到的所有全局变量；
//   1.3 及以前只要求 Input/Output。本项目钉在 1.3（见 InitSlang 里 profile 的说明），
//   所以**不能**只靠接口列表 —— 必须走数据流可达性分析。

struct SpirvBindingInfo {
  unsigned variable_id = 0;
  unsigned set = 0;
  unsigned binding = 0;
  unsigned storage_class = 0;   // SpvStorageClass：0=UniformConstant, 1=Input, …
};

// SPIR-V 常量（只列用到的，避免引入整个 spirv.hpp 头）
namespace spv {
constexpr unsigned kMagic = 0x07230203u;
constexpr unsigned kOpEntryPoint = 15u;
constexpr unsigned kOpFunction = 54u;
constexpr unsigned kOpFunctionCall = 57u;
constexpr unsigned kOpDecorate = 71u;
constexpr unsigned kOpVariable = 59u;
constexpr unsigned kOpName = 5u;
// ---- 只为算 push constant 块字节数而解析的类型/装饰指令
constexpr unsigned kOpTypeInt = 21u;
constexpr unsigned kOpTypeFloat = 22u;
constexpr unsigned kOpTypeVector = 23u;      // OpTypeVector <id> <comp type> <count>
constexpr unsigned kOpTypeMatrix = 24u;      // OpTypeMatrix <id> <column type> <count>
constexpr unsigned kOpTypeArray = 28u;       // OpTypeArray  <id> <elem type> <length const id>
constexpr unsigned kOpTypeStruct = 30u;      // OpTypeStruct <id> <member types...>
constexpr unsigned kOpTypePointer = 32u;     // OpTypePointer <id> <storage> <pointee type id>
constexpr unsigned kOpConstant = 43u;
constexpr unsigned kOpMemberDecorate = 72u;  // OpMemberDecorate <struct> <member> <dec> ...
constexpr unsigned kDecorationOffset = 35u;
constexpr unsigned kDecorationBinding = 33u;
constexpr unsigned kDecorationDescriptorSet = 34u;
constexpr unsigned kDecorationLocation = 30u;
constexpr unsigned kStorageClassUniformConstant = 0u;
// StorageClass=1 是 Input（顶点输入 / 片元输入 varying 都落这里）。
constexpr unsigned kStorageClassInput = 1u;
// SSBO 变量在 SPIR-V 里的存储类**不唯一**，这是本工具最容易被骗的一处。
// 依据 SPIR-V 1.5 规范的 StorageClass 枚举 + 实测（不是凭印象）：
//
//   2  Uniform        —— 只读 SSBO 落这里。GLSL 的 `readonly buffer UiInstances
//                        { vec4 kInstances[]; }` 经 Slang 编译，OpVariable 的
//                        storage class 实测就是 2，且它指向的 OpTypePointer 也是
//                        `OpTypePointer 38 2 9`（第 3 字 = 2）。
//                        ★ 2 是 **DescriptorType 的编号**，但 SPIR-V 的
//                          StorageClass 枚举里 2 同样是 Uniform —— 两个枚举
//                          恰好撞号，极易看错。判定依据只能是 OpVariable 第 3
//                          个操作数。
//   11 UniformConstant —— 也写作 0：采样器/纹理/纯 image 的存储类其实是 0。
//                        11 在 StorageClass 枚举里是 **UniformConstant 之外**的
//                        Image 系列之前的空位，这里**不要**用 11。
//   12 StorageBuffer   —— 可写 SSBO 落这里。
//
// 实测代价（2026-11-13）：ui_overlay.vert 的 kInstances 是 sc=2，而过滤条件只
// 收 {0} 时它被当"不存在"；补上 12 仍然收不到（它根本不是 12）。最终只剩
// "三方里两票对一票"才暴露出来：
//   反射层说 0 个绑定 / 生成头写"描述符：无"，
//   而消费侧手写表与 vulkan_ui_overlay.cpp 都写着 set0/binding0 STORAGE_BUFFER。
constexpr unsigned kStorageClassUniform = 2u;
constexpr unsigned kStorageClassStorageBuffer = 12u;
constexpr unsigned kStorageClassPushConstant = 9u;
}  // namespace spv

// 从 SPIR-V 二进制里读出"这个入口真正可达的描述符变量"。
//
// 算法（不依赖 OpEntryPoint 接口列表是否完整）：
//   1. 解析全部指令，建立三类索引：结果 id → (opcode, 操作数)、
//      id → 装饰、函数体范围（OpFunction … OpFunctionEnd）、
//      OpEntryPoint → 入口函数 id；
//   2. 从入口函数开始，沿 OpFunctionCall 递归，收集所有函数体内**引用到的 id**；
//   3. 这些 id 里出现过的 OpVariable 就是可达变量；
//   4. 只保留 UniformConstant 存储类（描述符）并带 DescriptorSet 装饰的。
//
// 交叉验证（调用方做）：与 Slang 反射的集合比较，
//   反射多报 → 记日志、以 SPIR-V 为准；反射少报 → 硬失败。
// SPIR-V 产物里的一个 push constant 块。
// name 来自 OpName（slang 里那个 `pc` 变量名），是跨"产物 ↔ 反射"认领的行身份。
struct SpirvPushBlock {
  // 块的 OpName（= slang 里那个 `pc` 变量名）。**只用于诊断输出**。
  //
  // t28 起它不再是任何判断的依据：字段名与偏移的真相来源交给了开发者的
  // `set()` 声明（见 include/magicblocks/resources/pipeline.h 的 StructBlockDecl
  // 与 shaders/CONVENTIONS.md §4.1），本工具只需要 `size`。
  // 名字仍然要收集，是因为出错信息里没有它就只能报"某块 8 字节"。
  std::string name;
  // 块的**末端字节数**（最后一个成员的 offset + 宽度，不向上取 16 对齐）。
  // 这是 struct 布局契约里唯一由反射提供的数字，也是最不可替代的那一个：
  // 字段名在 `-obfuscate` 下会消失（实测，见 CONVENTIONS.md §4.2），
  // 而块大小就是 Offset 装饰的直接推论，任何编译模式下都在。
  unsigned size = 0;
};

struct SpirvModule {
  // 结果 id → 指令（opcode + 全部操作数，含结果 id 与结果类型）
  std::map<unsigned, std::pair<unsigned, std::vector<unsigned>>> defs;
  // 变量 id → (DescriptorSet, Binding)；没有该装饰时缺省
  std::map<unsigned, std::pair<unsigned, unsigned>> decor_binding;
  // 变量 id → 存储类
  std::map<unsigned, unsigned> var_storage;
  // 变量 id → 名字（调试用）
  std::map<unsigned, std::string> names;
  // 入口名 → 入口函数 id
  std::map<std::string, unsigned> entry_funcs;
  // 函数 id → 该函数体（含被调函数）引用到的全部 id
  std::map<unsigned, std::vector<unsigned>> func_refs;
  // push constant 块（每个 StorageClass=PushConstant 的变量一条）。
  //
  // 为什么要从 SPIR-V 读而不是从反射读：一个模块里可以有多块 push constant
  // （sky.slang 同时有 4B 与 64B 两块），反射是模块级的，会把两块都列出来；
  // 而 SPIR-V 是按入口产出 的，产物里出现哪块就是哪个入口真的用了哪块。
  //
  // ★ name 是认领的**唯一判据**（来自 OpName），size 只是块的一个属性。
  //   曾经用 size 当判据，overlay.slang 的 uiOverlayVSpc / overlay2dVSpc 都是 8B,
  //   于是 overlay2dVS 被认成 uiOverlayVSpc，字段名报错 —— 详见 ReflectPushConstants。
  std::vector<SpirvPushBlock> push_constant_blocks;
  // 变量 id → Location 装饰值（顶点输入的 location 真值，见 ReconcileVertexLocations）
  std::map<unsigned, unsigned> decor_location;
};

bool ParseSpirv(const std::vector<unsigned>& words, SpirvModule* out, std::string* error) {
  if (words.size() < 5 || words[0] != spv::kMagic) {
    *error = "不是合法的 SPIR-V（magic 不匹配）";
    return false;
  }

  struct Range {
    unsigned func_id = 0;
    size_t begin = 0;
    size_t end = 0;
  };
  std::vector<Range> funcs;
  std::vector<std::pair<std::string, unsigned>> entry_points;
  // OpTypeStruct 类型 id → 成员类型 id 列表（算 push 块字节数用）
  std::map<unsigned, std::vector<unsigned>> struct_members;
  // 类型 id → 字节数（只覆盖标量/向量/矩阵/数组这类"叶子"，以及 struct 的递归结果）
  std::map<unsigned, unsigned> type_bytes;
  // struct 类型 id → {成员下标 → Offset 字节}
  std::map<unsigned, std::map<unsigned, unsigned>> member_offsets;
  // 常量 id → 整数值（数组长度用）
  std::map<unsigned, unsigned> const_values;

  size_t i = 5;
  while (i < words.size()) {
    const unsigned first = words[i];
    const unsigned opcode = first & 0xFFFFu;
    const unsigned wc = first >> 16;
    if (wc == 0 || i + wc > words.size()) {
      *error = "SPIR-V 指令长度非法（offset " + std::to_string(i) + "）";
      return false;
    }
    const unsigned* ops = &words[i + 1];
    const unsigned n = wc - 1;

    switch (opcode) {
      case spv::kOpEntryPoint:
        // OpEntryPoint <execution model> <entry id> <name...> <interface...>
        //
        // ★ 下标务必对清楚（这里踩过一次，症状是"skyVS 恰好对、skyFS 漏报"）：
        //   ops 指向 w[i+1]，所以
        //     ops[0] = execution model
        //     ops[1] = 入口函数 id      ← 取这个
        //     ops[2..] = 名字（0 填充到字边界），其后是接口变量 id
        //   曾误取 ops[2]，拿到的是名字首字（"s"=0x73 → 拼成一个巨大整数），
        //   于是 entry_funcs 里存了一个不存在的函数 id，可达性分析空转、
        //   一个描述符都收不到。注意 skyVS 恰好没有描述符，所以"看起来是对的"——
        //   **这正是必须先用已知答案样本验证的原因**。
        //
        // ★ 不要用名字做匹配：Slang 生成的名字带前缀（%entryPointParam_xxx），
        //   只有 id 是稳定的。
        if (n >= 2) {
          std::string name;
          bool done = false;
          for (unsigned k = 2; k < n && !done; ++k) {
            const unsigned w = ops[k];
            for (int b = 0; b < 4; ++b) {
              const char c = static_cast<char>((w >> (b * 8)) & 0xFF);
              if (c == '\0') { done = true; break; }
              name.push_back(c);
            }
          }
          entry_points.emplace_back(name, ops[1]);
        }
        break;
      case spv::kOpFunction:
        // OpFunction <result type> <result id> <function control> <function type>
        //
        // ★ 下标务必对清楚（踩过一次，症状是"SSBO 与图片纹理全部漏报"）：
        //   ops 指向 w[i+1]，所以
        //     ops[0] = result type      ← **不是**函数 id
        //     ops[1] = result id        ← 取这个
        if (n >= 2) {
          Range r;
          r.func_id = ops[1];
          r.begin = i;
          r.end = words.size();
          funcs.push_back(r);
        }
        break;
      case spv::kOpDecorate:
        // OpDecorate <target> <decoration> <operands...>
        if (n >= 2) {
          if (ops[1] == spv::kDecorationDescriptorSet && n >= 3) {
            out->decor_binding[ops[0]].first = ops[2];
          } else if (ops[1] == spv::kDecorationBinding && n >= 3) {
            out->decor_binding[ops[0]].second = ops[2];
          } else if (ops[1] == spv::kDecorationLocation && n >= 3) {
            // Location 同时用于顶点输入、顶点输出/片元输入的 varying，以及
            // HLSL 语义。这里**不区分用途**全部记下来，由调用方按"输入变量"
            // 自己筛 —— 解析层只负责如实反映产物。
            out->decor_location[ops[0]] = ops[2];
          }
        }
        break;
      case spv::kOpName:
        if (n >= 2) {
          std::string name;
          for (unsigned k = 1; k < n; ++k) {
            const unsigned w = ops[k];
            for (int b = 0; b < 4; ++b) {
              const char c = static_cast<char>((w >> (b * 8)) & 0xFF);
              if (c == '\0') break;
              name.push_back(c);
            }
          }
          out->names[ops[0]] = name;
        }
        break;
      case spv::kOpVariable:
        // OpVariable <result type> <result id> <storage class> [initializer]
        if (n >= 3) {
          out->var_storage[ops[1]] = ops[2];
          out->defs[ops[1]] = {opcode, std::vector<unsigned>(ops, ops + n)};
        }
        break;
      // ---- 下面几条只为"算 push constant 块的字节数"服务
      case spv::kOpTypeStruct: {
        // OpTypeStruct <result id> <member type id>...
        if (n >= 1) {
          std::vector<unsigned> members;
          for (unsigned k = 1; k < n; ++k) members.push_back(ops[k]);
          struct_members[ops[0]] = std::move(members);
        }
        break;
      }
      case spv::kOpMemberDecorate:
        // OpMemberDecorate <struct type> <member index> <decoration> <operands...>
        if (n >= 4 && ops[2] == spv::kDecorationOffset) {
          member_offsets[ops[0]][ops[1]] = ops[3];
        }
        break;
      case spv::kOpTypeInt:
        // OpTypeInt <result id> <width> <signedness>
        if (n >= 2) type_bytes[ops[0]] = ops[1] / 8u;
        break;
      case spv::kOpTypeFloat:
        // OpTypeFloat <result id> <width>
        if (n >= 2) type_bytes[ops[0]] = ops[1] / 8u;
        break;
      case spv::kOpTypeVector:
        // OpTypeVector <result id> <component type> <count>
        if (n >= 3) {
          const auto it = type_bytes.find(ops[1]);
          if (it != type_bytes.end()) type_bytes[ops[0]] = it->second * ops[2];
        }
        break;
      case spv::kOpTypeMatrix:
        // OpTypeMatrix <result id> <column type> <count>
        if (n >= 3) {
          const auto it = type_bytes.find(ops[1]);
          if (it != type_bytes.end()) type_bytes[ops[0]] = it->second * ops[2];
        }
        break;
      case spv::kOpTypeArray:
        // OpTypeArray <result id> <element type> <length constant id>
        if (n >= 3) {
          const auto it = type_bytes.find(ops[1]);
          const auto len = const_values.find(ops[2]);
          if (it != type_bytes.end() && len != const_values.end()) {
            type_bytes[ops[0]] = it->second * len->second;
          }
        }
        break;
      case spv::kOpTypePointer:
        // OpTypePointer <result id> <storage class> <pointee type id>
        //
        // ★ 这条**必须单独处理**，不能落进 default 分支。default 统一按
        //   `defs[ops[1]]` 建键（因为绝大多数指令的布局是
        //   `<result type> <result id> <...>`，result id 在 ops[1]），
        //   但 OpTypePointer / OpTypeStruct 这类**类型指令没有 result type 字段**，
        //   result id 在 ops[0]。落进 default 就会被存到 ops[1]（storage class
        //   的值，如 9）下，于是后面按 pointee 的 id 去查永远查不到。
        //   实测代价：所有入口 push constant 大小算成 0B，而**不报任何错**。
        if (n >= 3) {
          out->defs[ops[0]] = {opcode, std::vector<unsigned>(ops, ops + n)};
        }
        break;
      case spv::kOpConstant:
        // OpConstant <result type> <result id> <value...>（本项目只用到 32 位整数常量）
        if (n >= 3) const_values[ops[1]] = ops[2];
        break;
      default:
        // 其余指令：记下"结果 id → 操作数"，供可达性分析查引用
        if (n >= 2) {
          const unsigned result_id = ops[1];
          if (result_id != 0) out->defs[result_id] = {opcode, std::vector<unsigned>(ops, ops + n)};
        }
        break;
    }
    i += wc;
  }

  // 函数体范围：每个 OpFunction 到下一个 OpFunction / 文件末
  for (size_t k = 0; k < funcs.size(); ++k) {
    funcs[k].end = (k + 1 < funcs.size()) ? funcs[k + 1].begin : words.size();
  }

  for (const auto& ep : entry_points) out->entry_funcs[ep.first] = ep.second;

  // ---- push constant 块的字节数
  //
  // 只统计 PushConstant 存储类的变量：slangc 把 push 块声明在全局作用域，
  // 函数里不会再有。
  //
  // ★ 必须**多轮收敛**，不能单遍算。踩过的坑：SPIR-V 里 OpTypeStruct 可以
  //   出现在它的成员类型**之前** —— 实测 skyFS.spv 的指令顺序是
  //     OpTypeMatrix [16, 12, 4]     ← float4x4，id=16
  //     OpTypeStruct [5, 16]         ← 块类型 id=5，成员是 id 16
  //   （id 小的不一定先定义，id 是生成顺序不是定义顺序。）单遍扫描时处理到
  //   OpTypeStruct 还没有 type_bytes[16]，于是 extent=0 → push_size=0 →
  //   与任何反射候选都对不上 → 全部入口 push=0B。
  //   现在循环到不再有新尺寸产生为止（类型图无环，最多 N 轮）。
  std::map<unsigned, unsigned> type_bytes_local = type_bytes;
  bool grew = true;
  while (grew) {
    grew = false;
    for (const auto& kv : struct_members) {
      if (type_bytes_local.count(kv.first)) continue;
      const auto off_it = member_offsets.find(kv.first);
      if (off_it == member_offsets.end()) continue;
      unsigned extent = 0;
      bool complete = true;
      for (size_t m = 0; m < kv.second.size(); ++m) {
        const auto o = off_it->second.find(static_cast<unsigned>(m));
        if (o == off_it->second.end()) continue;
        const auto s = type_bytes_local.find(kv.second[m]);
        if (s == type_bytes_local.end()) { complete = false; break; }
        extent = std::max(extent, o->second + s->second);
      }
      if (!complete) continue;
      type_bytes_local[kv.first] = extent;
      grew = true;
    }
  }

  for (const auto& kv : out->var_storage) {
    if (kv.second != spv::kStorageClassPushConstant) continue;
    const auto def = out->defs.find(kv.first);
    if (def == out->defs.end() || def->second.second.size() < 2) continue;
    // ★ OpVariable 的 result type 是指针类型，必须解一层才知道块类型：
    //     OpTypePointer [17, 9, 5]  → result id=17, storage=9, pointee=5
    //     OpVariable    [17, 6, 9]  → result type=17, result id=6, storage=9
    //   `OpVariable` 存进 defs 的 ops 是 [17,6,9]，所以
    //     defs[6].second[0] = 17  ← 指针类型 id，正好是 OpTypePointer 的 defs 键
    //   再取 `defs[17] = [17,9,5]`，其中 **pops[2] = 5 才是 pointee**。
    unsigned type_id = def->second.second[0];
    const auto ptr = out->defs.find(type_id);
    if (ptr != out->defs.end() && ptr->second.first == spv::kOpTypePointer) {
      const std::vector<unsigned>& pops = ptr->second.second;
      // pops = [result id, storage class, pointee]（类型指令没有 result type 字段）
      if (pops.size() >= 3) type_id = pops[2];
    }
    // ★ 块大小必须是**算出来的**，不能是"缺省掉下去"的。t28 加。
    //
    // 老实现是 `if (sz == type_bytes_local.end()) continue;` —— 算不出来就
    // **静默跳过这块**。后果分两种，第二种更毒：
    //   · 模块里只有这一块 push → blocks 为空 → ReflectPushConstants 走
    //     `if (blocks.empty()) return true;`（"产物里没有 push 块"是合法形态，
    //     那时是对的）→ 入口被报成 push=0B，一个错都不报；
    //   · 模块里另有一块能算出来 → blocks.size()==1，但名字对不上 →
    //     报"反射对不上"，把**本工具算不出大小**伪装成"shader 与反射分歧"，
    //     排查方向直接指错。
    // 块大小是 struct 布局契约里**唯一由反射提供**的那一半（字段名/偏移交给
    // 开发者的 set 声明，见 pipeline.h 的 StructBlockDecl），它一旦静默变 0，
    // `set()` 声明的对账就变成"0 对 0 通过"。所以这里必须硬失败。
    const auto sz = type_bytes_local.find(type_id);
    if (sz == type_bytes_local.end()) {
      const auto nm_it = out->names.find(kv.first);
      *error = std::string("算不出 push constant 块的字节数：产物里的块是 `") +
               (nm_it != out->names.end() ? nm_it->second : std::string("<无 OpName>")) +
               "`（变量 id=" + std::to_string(kv.first) + "，块类型 id=" +
               std::to_string(type_id) +
               "）。块内至少有一个成员没有 Offset 装饰、或其类型宽度推导不出来 ——"
               "而这正是 `set()` 声明要对账的那个总数，不能当 0 处理。";
      return false;
    }
    // ★ 不要向上对齐到 16。
    //
    // 踩过的坑（2026-11-13）：这里曾写成 `(extent + 15) & ~15`，理由是
    // "std140 下 push 块整体按 vec4 对齐"。但 Slang 反射报的 `getSize()`
    // 是**实际末端字节数**，不是对齐后的大小：
    //     MbDrawParams { uint vertexIndex }  → 反射 4B，而对齐成 16B 就对不上；
    //     skyFSpc { float4x4 }               → 反射 64B，恰好是 16 的倍数才蒙对。
    // 对不上的后果是 `ReflectPushConstants` 判定"产物里没有这块"，把
    // 4B 的三个入口全部报成歧义错误。
    //
    // 现在两边都用"末端字节数"这个同一口径。
    //
    // ★ 但"末端字节数"只用来填 SpirvPushBlock::size —— 认领身份靠 name，见下。
    SpirvPushBlock block;
    block.size = sz->second;
    const auto nm = out->names.find(kv.first);
    if (nm != out->names.end()) block.name = nm->second;
    out->push_constant_blocks.push_back(block);
  }

  // 可达性：函数体内所有指令的操作数（含指令自己的结果 id）都算"被引用"。
  // 保守但正确 —— 多收进来的只会是不可达分支的变量，而 slangc 在 -O2 下不会留下
  // 真正不可达的资源引用；少收才是危险的，所以这里宁可宽。
  for (const Range& r : funcs) {
    std::vector<unsigned> refs;
    size_t j = r.begin;
    while (j < r.end) {
      const unsigned first = words[j];
      const unsigned opcode = first & 0xFFFFu;
      const unsigned wc = first >> 16;
      if (wc == 0 || j + wc > words.size()) break;
      const unsigned* ops = &words[j + 1];
      const unsigned n = wc - 1;
      if (opcode == spv::kOpFunction) {
        // OpFunction <result type> <result id> ...：结果 id 不算引用
        for (unsigned k = 0; k < n; ++k) {
          if (k != 1) refs.push_back(ops[k]);
        }
      } else {
        for (unsigned k = 0; k < n; ++k) refs.push_back(ops[k]);
      }
      j += wc;
    }
    out->func_refs[r.func_id] = std::move(refs);
  }

  return true;
}

// 从入口出发，沿 OpFunctionCall 递归，收集该入口可达的全部 id
void CollectReachable(const SpirvModule& mod, unsigned func_id, std::set<unsigned>* seen_funcs,
                      std::set<unsigned>* ids) {
  if (!seen_funcs->insert(func_id).second) return;
  const auto it = mod.func_refs.find(func_id);
  if (it == mod.func_refs.end()) return;
  for (const unsigned id : it->second) {
    ids->insert(id);
    const auto d = mod.defs.find(id);
    if (d != mod.defs.end() && d->second.first == spv::kOpFunctionCall) {
      // OpFunctionCall <result type> <result id> <callee> <args...>
      const std::vector<unsigned>& ops = d->second.second;
      if (ops.size() >= 3) CollectReachable(mod, ops[2], seen_funcs, ids);
    }
  }
}

// ---------------------------------------------------------------- 顶点输入 location 对账
//
// 为什么顶点输入的 location 必须从 SPIR-V 读，而不是信 Slang 反射：
//
//   **slangc 对多参数 vertex entry point 完全无视 `[[vk::location(N)]]`，
//     改为在"前面所有参数的 location 上界"之上按参数序号累积分配。**
//
//   实测（slangc 2026.13.1-1，`-target spirv -profile spirv_1_3`，本仓库
//   build-slang/_rootcheck/loc_exp.slang，三个用例每个都真跑过）：
//
//     单参数：  vsSingle(MeshVert v)                     → v.inPosition@0          ✓ 保真
//     双参数：  vsDouble(MeshVert v /*0..1*/, InstAttr i /*声明 4*/)
//                                                        → v.inPosition@0, i.inModel0@**6**   (2+4)
//     双参数：  vsDoubleHigh(MeshVert v /*0..1*/, InstAttr5 i /*声明 9*/)
//                                                        → v.inPosition@0, i.inModel0@**11**  (2+9)
//
//   规律因此**不是**"上界 + 序号"，而是"**累积基址 + 源码写的 location**"：
//     第 k 个参数的基址 = 前面所有参数声明用到的 location 跨度的总和，
//     该参数内每个字段的真实 location = 基址 + 源码里写的 location。
//   两个实验点（6=2+4、11=2+9）正是这么来的。参数字段数一变，漂移量就变，
//   所以**任何**按"源级 location"建的管线都是错的。
//
//   真实受害入口（本仓库实编确认）：l3SceneVS / l3SceneTexturedVS / pbrSceneVS
//   的 `InstAttr i` 从声明的 4..10 落到产物里的 8..14。引擎把 inBaseColor 填在
//   location 8，shader 在那里读的是 inModel0 → 模型矩阵四列全是垃圾 → 所有顶点
//   投影到屏幕外 → **一片空白，且没有任何 Vulkan 验证错误**（管线合法、提交合法）。
//
//   规则 I 注入的 `gl_VertexIndex` / `gl_InstanceIndex` 也走同一条路：它们排在
//   最后一个参数之后，所以在 scene/pbr 里声明 11/12、产物落到 15/16。
//   只有**单参数**模块（sky / overlay / screen / debug）位置保真 —— 但"保真"是
//   巧合，不是保证，所以本函数对**所有**入口一视同仁地对账，不搞特例。
//
// 与描述符那套（SpirvBindingsForEntry）取同一条口径：**SPIR-V 是产物真值**。
// 区别是顶点属性的名字在 SPIR-V 里是 `v.inNormal` 这种带参数前缀的 OpName，
// 而 Slang 反射给的是 `v.inNormal`（同样是带前缀），两边能直接对上 —— 所以这里
// **按名字配对**，不是按序号或按集合，这样"字段映射错位"能被精确抓出来。

// 一个入口在 SPIR-V 里的顶点输入：(参数名, 字段名, location)。
struct SpirvInputLocation {
  std::string param;    // "v" / "i"（OpName 里第一个 '.' 之前的部分）
  std::string field;    // "inNormal"（'.' 之后的部分）
  unsigned location = 0;
};

// 取某个入口可达的、StorageClass=Input 且带 Location 装饰的变量。
//
// ★ 只认 OpName 里**带 '.'** 的变量：那是 Slang 给入口参数字段生成的
//   `%v.inNormal`。builtin 输入（gl_VertexIndex 那种注入属性也会带 '.'，因为
//   它们同样是参数字段）与用户字段都满足这个形式；而手写的全局输入不会有。
//   这条判据比"看名字像不像"可靠 —— 它是 Slang 的代码生成约定。
bool CollectSpirvInputLocations(const SpirvModule& mod, const std::string& entry_name,
                                std::vector<SpirvInputLocation>* out, std::string* error) {
  const auto ep = mod.entry_funcs.find(entry_name);
  if (ep == mod.entry_funcs.end()) {
    *error = "SPIR-V 里找不到入口点 '" + entry_name + "'";
    return false;
  }
  std::set<unsigned> seen_funcs, ids;
  CollectReachable(mod, ep->second, &seen_funcs, &ids);

  for (const auto& kv : mod.decor_location) {
    const unsigned id = kv.first;
    if (!ids.count(id)) continue;
    const auto sc = mod.var_storage.find(id);
    if (sc == mod.var_storage.end() || sc->second != spv::kStorageClassInput) continue;
    const auto nm = mod.names.find(id);
    if (nm == mod.names.end()) continue;
    const std::string& full = nm->second;
    const size_t dot = full.find('.');
    if (dot == std::string::npos || dot + 1 >= full.size()) continue;
    SpirvInputLocation loc;
    loc.param = full.substr(0, dot);
    loc.field = full.substr(dot + 1);
    loc.location = kv.second;
    out->push_back(loc);
  }
  return true;
}

// 把 Slang 反射出来的 location 校正成 SPIR-V 的真实 location。
//
// 判定顺序（宁可硬失败，绝不静默取一个"看起来能用"的值）：
//   1. 每个反射属性都必须能在 SPIR-V 里按 (参数名, 字段名) 找到 —— 找不到就是
//      工具漏读，硬失败（同描述符"反射少报"的口径）。
//   2. SPIR-V 里有、反射里没有的字段 → 硬失败（工具漏读）。
//   3. location 不一致时，必须能由上面那条累积规则解释：
//        spirv_loc - refl_loc 对该参数**所有**字段必须是**同一个非零基址**。
//      是 → 按 SPIR-V 改写，并打一条 note（这是已知的 slangc 行为，不是 bug）。
//      否 → 硬失败，报"无法解释的 location 漂移"，交给人看 —— 那可能是另一种
//           未知 bug，静默采用会把新事故伪装成旧事故。
bool ReconcileVertexLocations(const SpirvModule& mod, const std::string& entry_name,
                              const std::string& rel_path, std::vector<VertexStream>* streams,
                              std::string* error) {
  std::vector<SpirvInputLocation> spirv_locs;
  if (!CollectSpirvInputLocations(mod, entry_name, &spirv_locs, error)) return false;

  // (参数名, 字段名) → location
  std::map<std::pair<std::string, std::string>, unsigned> spirv_by_name;
  for (const SpirvInputLocation& l : spirv_locs) {
    spirv_by_name[std::make_pair(l.param, l.field)] = l.location;
  }

  // 反射侧有几个属性、是否全部找到
  size_t refl_total = 0;
  for (const VertexStream& s : *streams) refl_total += s.params.size();
  std::set<std::pair<std::string, std::string>> matched;

  // 每个参数（= 一条流）的基址偏移，用来校验"同一个基址"这条判据
  std::map<std::string, unsigned> base_of_param;
  std::map<std::string, bool> base_known;

  for (VertexStream& stream : *streams) {
    for (VertexParam& p : stream.params) {
      const auto key = std::make_pair(p.stream_name, p.name);
      const auto it = spirv_by_name.find(key);
      if (it == spirv_by_name.end()) {
        *error = "顶点输入 location 对账失败 " + rel_path + " entry='" + entry_name +
                 "'：反射里的 '" + p.stream_name + "." + p.name +
                 "' 在 SPIR-V 产物里找不到对应的 Input 变量。工具漏读了，必须修工具。";
        return false;
      }
      matched.insert(key);
      const unsigned spirv_loc = it->second;
      const std::string& param = p.stream_name;
      if (spirv_loc == p.location) {
        if (!base_known.count(param)) {
          base_known[param] = true;
          base_of_param[param] = 0;   // 保真参数：基址 0
        }
        continue;
      }
      const unsigned delta = spirv_loc - p.location;
      if (!base_known.count(param)) {
        base_known[param] = true;
        base_of_param[param] = delta;
      } else if (base_of_param[param] != delta) {
        *error = "顶点输入 location 漂移无法用已知的 slangc 累积规则解释 " + rel_path +
                 " entry='" + entry_name + "' 参数='" + param + "'：'" + p.name + "' 源级 " +
                 std::to_string(p.location) + " → 产物 " + std::to_string(spirv_loc) +
                 "（偏移 " + std::to_string(delta) + "），但同参数内其它字段的偏移是 " +
                 std::to_string(base_of_param[param]) +
                 "。已知规则下同一参数的偏移必须一致 —— 这可能是另一种未知 bug，"
                 "请人工确认后再放行。";
        return false;
      }
      // 先把原值记进 note 用，稍后统一改写
      p.location = spirv_loc;
    }
  }

  // ★ 改 location 之后必须重新过一遍流约定认领：
  //   约定表的签名是 (属性名@字节宽度) 序列，不含 location，所以签名不变；
  //   但 override 是按 **location** 认的（见 kStreamContracts 的 overrides），
  //   location 一变，覆盖就认不到了。约定匹配必须在 ReconcileVertexLocations
  //   之后重做，见调用方。

  // SPIR-V 有、反射没有 → 工具漏读，硬失败
  for (const SpirvInputLocation& l : spirv_locs) {
    const auto key = std::make_pair(l.param, l.field);
    if (matched.count(key)) continue;
    *error = "顶点输入 location 对账失败 " + rel_path + " entry='" + entry_name +
             "'：SPIR-V 里有 '" + l.param + "." + l.field + "' (location " +
             std::to_string(l.location) +
             ")，但 Slang 反射里没有。工具漏读了，必须修工具。";
    return false;
  }

  // 把累积基址打出来 —— 这是"已知行为"的唯一凭证，出事故时靠它一眼看出
  for (const auto& kv : base_of_param) {
    if (kv.second == 0) continue;
    std::fprintf(stderr,
                 "note: %s entry='%s'：参数 '%s' 的顶点 location 被 slangc 累积规则整体后移 %u"
                 "（源级声明值不可信，已改用 SPIR-V 产物值）\n",
                 rel_path.c_str(), entry_name.c_str(), kv.first.c_str(), kv.second);
  }
  (void)refl_total;
  return true;
}

// 某个入口真正绑定的描述符（set/binding/storage class）
bool SpirvBindingsForEntry(const std::vector<unsigned>& words, const std::string& entry_name,
                           std::vector<SpirvBindingInfo>* out, std::string* error) {
  SpirvModule mod;
  if (!ParseSpirv(words, &mod, error)) return false;

  const auto ep = mod.entry_funcs.find(entry_name);
  if (ep == mod.entry_funcs.end()) {
    *error = "SPIR-V 里找不到入口点 '" + entry_name + "'";
    return false;
  }

  std::set<unsigned> seen_funcs, ids;
  CollectReachable(mod, ep->second, &seen_funcs, &ids);

  // 另一个来源：OpEntryPoint 的接口列表。1.4+ 是完整的，1.3 只含 Input/Output。
  // 两者的**并集**作为候选，这样不管产出哪个版本都不会漏。
  // OpEntryPoint 的操作数是 [exec model, entry id, name..., interface ids...]，
  // 名字占多少个字不确定，所以这里用"所有在该指令里出现的 id"保守取并集。
  // 简化：接口列表通常紧跟名字之后，这里直接把整条指令的操作数都试一遍，
  // 命中的 OpVariable 才会计入（非变量 id 在下面被过滤掉）。
  // —— 上面这条在 ParseSpirv 里没单独存，这里改为：可达性 + 全部全局变量中
  //    带存储类且未被任何函数体引用的情况，交由调用方交叉验证兜住。

  for (const auto& kv : mod.var_storage) {
    if (!ids.count(kv.first)) continue;
    // 只收描述符：UniformConstant（采样器/纹理）+ Uniform（只读 SSBO）+
    // StorageBuffer（可写 SSBO）。与上面交叉验证那段保持同一口径 —— 两处若不一致，
    // 就会出现"一处看得见、一处看不见"的 SSBO，正是 ui_overlay.vert 的
    // kInstances 被丢掉的成因。
    if (kv.second != spv::kStorageClassUniformConstant &&
        kv.second != spv::kStorageClassUniform &&
        kv.second != spv::kStorageClassStorageBuffer) {
      continue;
    }
    if (!mod.decor_binding.count(kv.first)) continue;               // 没有 set/binding 的不是描述符

    SpirvBindingInfo info;
    info.variable_id = kv.first;
    info.set = mod.decor_binding.at(kv.first).first;
    info.binding = mod.decor_binding.at(kv.first).second;
    info.storage_class = kv.second;
    out->push_back(info);
  }
  return true;
}

// slang::BindingType → VkDescriptorType。返回 0 = 不支持（调用方报错）。
//
// ★ 必须按 BaseMask 取低位再比，不能直接 `switch (type)`。
//   SlangBindingType 是**带标志位的位域**（vendor 头 slang.h:2305-2309）：
//     SLANG_BINDING_TYPE_RAW_BUFFER      = 6
//     SLANG_BINDING_TYPE_MUTABLE_FLAG    = 0x100
//     SLANG_BINDING_TYPE_MUTABLE_RAW_BUFFER = 6 | 0x100 = 262
//     SLANG_BINDING_TYPE_BASE_MASK       = 0x00FF
//   而 `enum class BindingType` 里 MutableRawBuffer 的值**就是 262**，不是"6 加一个
//   可忽略的标志"。写 `case MutableRawBuffer:` 看着像覆盖了可变版本，实际上只匹
//   配 262 这一个精确值；一旦 Slang 把别的位（例如未来的扩展位）也置上，就会静默
//   落进 default → 返回 0。
//   实测代价：ui_overlay.vert 的 `RWStructuredBuffer<float4> kInstances` 反射出
//   bindingRangeType=262，被这里判成"不支持"，紧接着 `descriptor == 0` 分支……
//   本该报错，但那个变量**先**在上游被别的判据跳过了，于是整条绑定消失，生成头
//   写成"描述符：无"，而渲染侧 vulkan_ui_overlay.cpp 明明绑着 set0/binding0 的
//   STORAGE_BUFFER。三方两票对一票，工具是错的那方。
//   取低位后 6 与 262 都会规约成 RAW_BUFFER → 7 (STORAGE_BUFFER)，语义也才对：
//   只读/可写 SSBO 在 Vulkan 里都是 STORAGE_BUFFER，区别只在 SPIR-V 的访问修饰。
unsigned BindingTypeToDescriptor(slang::BindingType type) {
  const unsigned base = static_cast<unsigned>(type) & SLANG_BINDING_TYPE_BASE_MASK;
  switch (base) {
    case SLANG_BINDING_TYPE_TEXTURE:                  return 2;   // SAMPLED_IMAGE
    case SLANG_BINDING_TYPE_COMBINED_TEXTURE_SAMPLER: return 1;   // COMBINED_IMAGE_SAMPLER
    case SLANG_BINDING_TYPE_MUTABLE_TETURE:           return 3;   // STORAGE_IMAGE
    case SLANG_BINDING_TYPE_TYPED_BUFFER:             return 4;   // UNIFORM_TEXEL_BUFFER
    case SLANG_BINDING_TYPE_MUTABLE_TYPED_BUFFER:     return 5;   // STORAGE_TEXEL_BUFFER
    case SLANG_BINDING_TYPE_RAW_BUFFER:               return 7;   // STORAGE_BUFFER
    default:                                          return 0;
  }
}

bool ReflectDescriptors(slang::ProgramLayout* program, SlangStage stage,
                        std::vector<DescriptorBinding>* out, std::string* error) {
  const unsigned stage_flags = StageFlagsOf(stage);
  for (unsigned i = 0; i < program->getParameterCount(); ++i) {
    slang::VariableLayoutReflection* var = program->getParameterByIndex(i);
    if (!var) continue;
    const slang::ParameterCategory category = var->getCategory();
    // push constant 单独处理；varying 不是描述符
    if (category == slang::ParameterCategory::PushConstantBuffer) continue;
    if (category == slang::ParameterCategory::VaryingInput ||
        category == slang::ParameterCategory::VaryingOutput) {
      continue;
    }

    slang::TypeLayoutReflection* layout = var->getTypeLayout();
    if (!layout) continue;

    // ★ 先剥数组：`SamplerCube x[5]` 的变量本身是 Array，长度在这一层上。
    unsigned count = 1;
    if (layout->getKind() == slang::TypeReflection::Kind::Array) {
      count = static_cast<unsigned>(layout->getElementCount());
      layout = layout->getElementTypeLayout();
      if (!layout) continue;
    }

    unsigned descriptor = 0;
    int binding_type = -1;
    bool is_cube = false;
    switch (layout->getKind()) {
      // ★ Ordinary 类别里可能混着模块级 `static const` 全局常量（例如 kPi、
      //   kCorners[6]、kLightDir）—— 它们被折进常量、根本不是显存资源，不会占用
      //   任何 binding，必须**跳过**而不是报错。
      case slang::TypeReflection::Kind::Scalar:
      case slang::TypeReflection::Kind::Vector:
      case slang::TypeReflection::Kind::Matrix:
      case slang::TypeReflection::Kind::Struct:
      case slang::TypeReflection::Kind::None:
        continue;
      case slang::TypeReflection::Kind::ConstantBuffer:
        descriptor = 6;   // UNIFORM_BUFFER
        break;
      case slang::TypeReflection::Kind::ShaderStorageBuffer:
        descriptor = 7;   // STORAGE_BUFFER
        break;
      case slang::TypeReflection::Kind::SamplerState:
        descriptor = 0;   // SAMPLER
        break;
      case slang::TypeReflection::Kind::Resource: {
        if (layout->getBindingRangeCount() == 0) {
          *error = std::string("描述符 '") + (var->getName() ? var->getName() : "?") +
                   "' 是 Resource 但没有 binding range，无法判定种类";
          return false;
        }
        binding_type = static_cast<int>(layout->getBindingRangeType(0));
        descriptor = BindingTypeToDescriptor(layout->getBindingRangeType(0));
        // 立方体贴图：SamplerCube 在 API 层仍然是 CombinedTextureSampler，
        // 只能看反射出的资源形状。形状里高位是 array/feedback 等标志位，
        // 必须先用 BASE_SHAPE_MASK 取出基础形状再比较。
        if ((layout->getResourceShape() & SLANG_RESOURCE_BASE_SHAPE_MASK) == SLANG_TEXTURE_CUBE) {
          is_cube = true;
        }
        break;
      }
      default:
        *error = std::string("描述符 '") + (var->getName() ? var->getName() : "?") +
                 "' 的 TypeLayout Kind=" + std::to_string(static_cast<int>(layout->getKind())) +
                 " 无法翻译成 VkDescriptorType";
        return false;
    }
    if (descriptor == 0) {
      *error = std::string("描述符 '") + (var->getName() ? var->getName() : "?") +
               "' 的 slang BindingType=" + std::to_string(binding_type) +
               " 没有对应的 VkDescriptorType";
      return false;
    }

    DescriptorBinding b;
    b.name = var->getName() ? var->getName() : "?";
    b.set = static_cast<unsigned>(var->getBindingSpace());
    b.binding = static_cast<unsigned>(var->getBindingIndex());
    b.descriptor_type = descriptor;
    b.count = count;
    b.stage_flags = stage_flags;
    b.slang_binding_type = binding_type;
    b.is_cube = is_cube;
    // t26:UNIFORM_BUFFER 的**块大小**。这里取的是 element TypeLayout 的 getSize(),
    // 与 push constant 块大小同一口径(见本文件上方 push 反射的说明)。
    //
    // 为什么要给出去:绑定的 buffer 比块小的时候着色器读越界 → **不报错**,
    // 只表现为"位置偏了半格/颜色不对"。后端拿这个数做 range 下限校验。
    // 非 UBO 保持 0(采样器/SSBO 无此概念)。
    if (descriptor == 6) {
      // ★ 与上面 push constant 反射**同一条规则**(见那块的长注释):块大小要从
      //   `ConstantBuffer<T>` 的**元素**类型布局取。直接对外层 layout 调 getSize()
      //   拿到的是"这个描述符变量本身有多大",实测报 0 —— 而 0 会让后端的 range
      //   下限校验整段跳过(判据是 block_bytes != 0),于是那道防线变成空壳。
      //   这正是"字段存在 ≠ 字段有值"的坑:反射头里 block_bytes 一列看着有,
      //   值是 0,后端与测试都不报错。
      slang::TypeLayoutReflection* block = layout;
      if (block->getKind() == slang::TypeReflection::Kind::ConstantBuffer) {
        block = block->getElementTypeLayout();
      }
      if (block != nullptr) {
        b.block_bytes = static_cast<unsigned>(block->getSize());
      }
    }
    out->push_back(b);
  }
  return true;
}

// ---------------------------------------------------------------- push constant 反射
//
// ★ 必须按**入口可达性**筛，不能见一个 push 块就用。
//
// 事故记录（2026-11-13，被 18 入口回归实测抓到）：一段 .slang 里可以有多个
// `[[vk::push_constant]]` 块（sky.slang 同时有 skyVSmbDrawParams 4B 与
// skyFSpc 64B），而 `ProgramLayout` 反映的是**整个模块**，`getParameterCount()`
// 会把两个块都列出来。老实现遇到第一个就 `return true`，于是
//   · skyFS 报 push=4B（拿到了 VS 的 draw params）
//   · skyVS 报 push=4B（碰巧对）
// 结果引擎按 4B 去建 pipeline layout，天空盒的 inv_proj_rot 根本传不进去。
//
// 正确判据：这个 push 块在**当前入口的 SPIR-V 产物**里是否以
// Variable(StorageClass=PushConstant) 的形式真实出现。与描述符用的是同一份证据
// （SPIR-V 才是驱动真正看到的东西），不引入第二套判据。
bool ReflectPushConstants(slang::ProgramLayout* program, SlangStage stage, EntryReflection* entry,
                          const std::vector<SpirvPushBlock>& blocks, std::string* error) {
  (void)error;
  // 整个模块里可能有多块，逐个看；取"在当前入口 SPIR-V 里真实出现的那块"。
  //
  // ★ 判据只能是**变量名**，不能是字节大小。
  //
  //   踩过的坑（2026-11-14，规则 I 改载体收尾时撞到，代价是一整轮测试全红）：
  //   原实现拿"块大小是否在 SPIR-V 里出现过"来认领候选。overlay.slang 里有三块
  //   push：`uiOverlayVSpc`(float2 viewport)、`overlay2dVSpc`(float2 viewport_size)、
  //   `strokeRibbonVSpc`(float2 viewport_size + float2 pad)。前两块**都是 8 字节**。
  //   于是编译 overlay2dVS 时产物里只有一块 8B，循环按大小取第一个对上的候选，拿到
  //   的是 `uiOverlayVSpc` —— 字段名被报成 `viewport`，而源码里是 `viewport_size`。
  //   下游 `shader_reflection_table.h` 的逐字段比对立刻炸，但那只是**症状**：真正
  //   错的是"用大小当身份"。同大小的块彼此不可区分，这就是判据失效。
  //
  //   正确的身份来源：SPIR-V 的 `OpName` 给每个 PushConstant 存储类变量留了名字，
  //   反射的 `var->getName()` 给的是同一个名字（都是 slang 里那个 `pc` 变量名）。
  //   名字在模块内唯一，是**真身份**；大小只是它的一个属性。
  //   实测（slangc overlay.slang -entry ...）：
  //     overlay2dVS → OpName id=7 "overlay2dVSpc"
  //     uiOverlayVS → OpName id=15 "uiOverlayVSpc"
  //   名字对不上就是真分歧，直接报错，不做任何"最像的那个"兜底。
  std::vector<slang::VariableLayoutReflection*> candidates;
  for (unsigned i = 0; i < program->getParameterCount(); ++i) {
    slang::VariableLayoutReflection* var = program->getParameterByIndex(i);
    if (!var || var->getCategory() != slang::ParameterCategory::PushConstantBuffer) continue;
    candidates.push_back(var);
  }
  if (candidates.empty()) return true;   // 没有 push constant 是合法形态

  // ★ SPIR-V 里**一个 push 块都没有** ⇒ 当前入口就是不用 push constant。
  //   这是权威结论，直接返回，**不许**用"只有一个反射候选"去兜底。
  //
  //   踩过的坑（2026-11-13，规则 I 改载体时撞到）：sky.slang 里只有 skyFS 声明了
  //   `skyFSpc`（float4x4 = 64B），skyVS 完全不用它。但 `ProgramLayout` 是**模块级**
  //   的，会把这个 FS 的块也列进 VS 的候选；旧逻辑在"产物里没 push + 候选恰好只有
  //   一个"时退回到 `candidates[0]`，于是 skyVS 被报成 **push=64B**。
  //   后果很硬：生成的反射头让引擎以为 skyVS 要 64B push，而 SPIR-V 里根本没有，
  //   验证层会报 push constant range 不匹配；更隐蔽的是后续所有按 push_size 做的
  //   布局/断言全部建立在错误数值上。
  //   判别："反射多报"必须让位于"产物"，这是本项目贯穿始终的口径
  //   （见文件头"描述符以 SPIR-V 为准"）。大小兜底逻辑只适用于产物**确实**有块的情形。
  if (blocks.empty()) return true;

  // 在当前入口的产物里找 PushConstant 存储类变量，按 OpName 拿名字，再回反射里按
  // 同名认领。名字对不上 ⇒ 真分歧，报错退出（不猜）。
  if (blocks.size() != 1) {
    *error = "入口 " + entry->entry + " 的产物里有 " + std::to_string(blocks.size()) +
             " 块 push constant，规则 P/I 要求每入口至多一块（模块 " + entry->rel_source + "）";
    return false;
  }
  const std::string& want_name = blocks[0].name;

  slang::VariableLayoutReflection* chosen = nullptr;
  for (slang::VariableLayoutReflection* var : candidates) {
    const char* nm = var->getName();
    if (nm && want_name == nm) { chosen = var; break; }
  }
  if (!chosen) {
    std::string have;
    for (slang::VariableLayoutReflection* var : candidates) {
      const char* nm = var->getName();
      have += (have.empty() ? "" : ", ") + std::string(nm ? nm : "?");
    }
    *error = "push constant 反射对不上：产物里是 `" + want_name + "`，反射候选只有 {" + have +
             "}（模块 " + entry->rel_source + "）。判据是变量名而非大小 —— 同 size 的块不可区分。";
    return false;
  }

  slang::TypeLayoutReflection* layout = chosen->getTypeLayout();
  if (!layout) return true;
  slang::TypeLayoutReflection* element = layout;
  if (layout->getKind() == slang::TypeReflection::Kind::ConstantBuffer) {
    element = layout->getElementTypeLayout();
  }
  if (!element) return true;

  // ★ 大小以**产物**为准，不以反射为准（两者本该一致，不一致时产物赢）。
  //   反射的 element->getSize() 是按默认布局规则算的，而 SPIR-V 里的块已经按
  //   会话的 defaultMatrixLayoutMode（InitSlang 里设成 COLUMN_MAJOR，见下）+
  //   std430 定死；引擎建 VkPushConstantRange 必须用后者，否则验证层报
  //   "size ... exceeds the range"。
  //
  //   注意标志名与 SPIR-V 装饰字面是**反向**的（实测，详见 shaders/CONVENTIONS.md 2.1）：
  //     本工具走 API：SLANG_MATRIX_LAYOUT_COLUMN_MAJOR → 产物里是 OpMemberDecorate ... RowMajor；
  //     slangc  -matrix-layout-column-major        → 也是 RowMajor（与 API 同向）；
  //     slangc  -matrix-layout-row-major           → ColMajor。
  //   所以看到产物是 RowMajor 并不代表"用了行主序"，别按装饰字面反推标志。
  entry->push_size = blocks[0].size;
  entry->push_stage_flags = StageFlagsOf(stage);
  for (unsigned f = 0; f < element->getFieldCount(); ++f) {
    slang::VariableLayoutReflection* field = element->getFieldByIndex(f);
    if (!field) continue;
    PushField pf;
    pf.name = field->getName() ? field->getName() : "?";
    pf.offset = static_cast<unsigned>(field->getOffset(slang::ParameterCategory::Uniform));
    pf.size_bytes = static_cast<unsigned>(field->getTypeLayout()->getSize());
    pf.type_text = TypeText(field->getTypeLayout());
    entry->push_fields.push_back(pf);
  }
  return true;
}

// ---------------------------------------------------------------- Slang 会话

// 全局会话 / 会话都是进程级单例：一个构建要编 24 个入口，重建会话没必要。
Slang::ComPtr<slang::IGlobalSession> g_global;
Slang::ComPtr<slang::ISession> g_session;

bool InitSlang(std::string* error) {
  if (SLANG_FAILED(slang_createGlobalSession(SLANG_API_VERSION, g_global.writeRef())) || !g_global) {
    *error = "slang_createGlobalSession 失败：找不到 slang.dll（确认 Vulkan SDK 的 Bin 在 PATH 上）";
    return false;
  }

  slang::TargetDesc target = {};
  target.format = SLANG_SPIRV;
  // ★ SPIR-V 版本必须钉在 1.3：默认目标的默认版本是 1.4，而 MagicBlocks 的 Vulkan
  //   设备/驱动按 1.1 语义创建，validation layer 会直接拒收：
  //     "Invalid SPIR-V binary version 1.4 for target environment SPIR-V 1.3"
  //   ——vkCreateShaderModule 失败，整条管线建不起来。这条只在**运行期**才炸，
  //   生成工具自己是感觉不到的，所以在这里显式钉住，别依赖默认值。
  target.profile = g_global->findProfile("spirv_1_3");
  if (!target.profile) {
    *error = "找不到 spirv_1_3 profile（slang 版本过旧？）";
    return false;
  }

  slang::CompilerOptionEntry options[2] = {};
  options[0].name = slang::CompilerOptionName::VulkanUseEntryPointName;
  options[0].value.kind = slang::CompilerOptionValueKind::Int;
  options[0].value.intValue0 = 1;
  // ★ 规则 B：必须开 -O2 等价优化（实测 -O0 慢一个档，且访问全局常量缓冲会崩）
  options[1].name = slang::CompilerOptionName::Optimization;
  options[1].value.kind = slang::CompilerOptionValueKind::Int;
  options[1].value.intValue0 = SLANG_OPTIMIZATION_LEVEL_HIGH;

  slang::SessionDesc desc = {};
  desc.targets = &target;
  desc.targetCount = 1;
  // ★ 规则 B：矩阵布局必须让 **SPIR-V 装饰 = ColMajor**。
  //
  //   本项目的 CPU 侧 `Mat4` 是 `m[col*4+row]`（见 primitives/types.h:110-119，
  //   注释写明"为什么列主"），也就是第 c 列的 4 个 float 连续存放。
  //   `ColMajor` 装饰正好让驱动按这个方向解释那段内存；`RowMajor` 会让驱动
  //   把同一段内存按"前 4 个 float 是第 1 行"来读 —— 即**隐式转置**。
  //
  //   ---- 为什么这里必须写 ROW_MAJOR 这个"反直觉"的名字 ----
  //   slang 的 `SLANG_MATRIX_LAYOUT_COLUMN_MAJOR` / `-matrix-layout-column-major`
  //   产出的 SPIR-V 装饰是 `RowMajor`，与名字字面**相反**（slangc 2026.13.1 实测，
  //   见 shaders/CONVENTIONS.md §2.1 的对照表）。于是"想要 ColMajor 装饰"就必须
  //   选 `SLANG_MATRIX_LAYOUT_ROW_MAJOR`。判据用**装饰字面 / 运行时像素**，
  //   不要用枚举名。
  //
  //   ---- 这段历史：一个被"字节级可复现"掩盖了整整一轮的真 bug ----
  //   2026-11-14 之前这里写的是 COLUMN_MAJOR（⇒ 产物 RowMajor），CONVENTIONS.md
  //   §2.1 还专门论证"RowMajor 就是 column-major 的正确产物"。**那份论证只证明
  //   "产物能被命令复现"，从未证明"产物与 CPU 数据同向"** —— 复现性把一个错误
  //   当作基线反复确认了 7 个入口。
  //
  //   违反后会看到什么（全程零报错，这就是它活得久的原因）：
  //     · slangc / spirv-val / vkCreateGraphicsPipelines / 校验层 **一条错都不报**：
  //       RowMajor 与 ColMajor 的字节数与 MatrixStride 完全相同，装饰本身合法，
  //       校验层不检查"这段内存到底是谁写的、按哪个方向写的"。
  //     · 画面：`magicblocks-model-cli` 对全部 5 个模型输出**逐字节相同的纯背景图**
  //       （691678B，SHA256 前缀 FB8DECAF），exit=0、had_draw=true、vk-ERROR=0。
  //       转置后的透视投影把所有顶点推到裁剪体之外，一个像素都不剩。
  //     · 轴对齐的方块（l3-cli 的 4 个格子）**看起来正常**，因为对称几何在转置
  //       下仍落在屏幕内 —— 于是"l3 能出图"被误读成"矩阵没问题"。
  //
  //   实测证据（.probe-tmp/drawprobe.cpp，同一份网格与相机）：
  //     · 出厂 RowMajor 产物 + CPU 列主序数据      → 非背景像素 0 / 76800
  //     · 本行改成 ROW_MAJOR（产物 ColMajor）     → 非背景像素 7313 / 76800（兔子可见）
  //     · 出厂产物 + CPU 侧手工转置 view_proj     → 7313 / 76800，PNG 与上一行
  //                                                 **SHA256 完全相同**（59E5EBC8…）
  //   后两种做法数学等价，但只有改这里才是修根因；转置 CPU 数据是用数据补偿
  //   一个错误装饰，下一个新增的矩阵字段会再次踩同一个坑。
  desc.defaultMatrixLayoutMode = SLANG_MATRIX_LAYOUT_ROW_MAJOR;
  desc.compilerOptionEntries = options;
  desc.compilerOptionEntryCount = 2;

  if (SLANG_FAILED(g_global->createSession(desc, g_session.writeRef())) || !g_session) {
    *error = "slang createSession 失败";
    return false;
  }
  return true;
}

// ---------------------------------------------------------------- 单条入口的编译 + 反射

struct Request {
  std::string rel_path;     // "slang/pbr_scene.vert.slang"（或绝对路径）
  std::string abs_path;
  std::string source_root;  // --source-root，仅用于把注释里的路径缩成仓库相对路径
  SlangStage stage = SLANG_STAGE_VERTEX;
  std::string entry;
};

bool ProcessEntry(const Request& req, EntryReflection* out, std::string* error) {
  bool ok = false;
  const std::string source = ReadAll(req.abs_path, &ok);
  if (!ok) {
    *error = "读不到源文件: " + req.abs_path;
    return false;
  }

  Slang::ComPtr<slang::IBlob> diag;
  const std::string module_name = FileNameOf(req.rel_path);

  // path 参数用 .slang 结尾：Slang 靠扩展名判定源语言。
  // 这里必须传**绝对路径**（req.abs_path），不能用仓库相对路径 req.rel_path：
  // 模块形态下 .slang 之间有 `#include "common/types.slang"` 这种同目录相对包含，
  // Slang 是按传入 path 的所在目录去解析它的。传相对路径时基准是进程工作目录
  // （构建时是 build 目录），于是六个模块里引用 common/types.slang 的两个
  // （scene / pbr）会报 E15300 include file not found，其余四个"碰巧"能过。
  // ★ 不设 CompilerOptionName::Stage —— .slang 的 stage 来自源码 [shader("...")]。
  Slang::ComPtr<slang::IModule> module(
      g_session->loadModuleFromSourceString(module_name.c_str(), req.abs_path.c_str(),
                                            source.c_str(), diag.writeRef()));
  if (!module) {
    const std::string text = BlobText(diag);
    *error = "编译失败 " + req.rel_path + ":\n" + (text.empty() ? "(无诊断输出)" : text);
    return false;
  }

  Slang::ComPtr<slang::IEntryPoint> entry_point;
  {
    const SlangResult res = module->findEntryPointByName(req.entry.c_str(), entry_point.writeRef());
    if (SLANG_FAILED(res) || !entry_point) {
      *error = "找不到入口点 '" + req.entry + "'（.slang 要求函数上有 [shader(\"...\")] 属性）in " +
               req.rel_path;
      return false;
    }
  }

  Slang::ComPtr<slang::IComponentType> program;
  {
    slang::IComponentType* components[2] = {module.get(), entry_point.get()};
    const SlangResult res =
        g_session->createCompositeComponentType(components, 2, program.writeRef(), diag.writeRef());
    if (SLANG_FAILED(res) || !program) {
      const std::string text = BlobText(diag);
      *error = "createCompositeComponentType 失败 " + req.rel_path + ":\n" + text;
      return false;
    }
  }

  Slang::ComPtr<slang::IBlob> code;
  {
    const SlangResult res = program->getEntryPointCode(0, 0, code.writeRef(), diag.writeRef());
    if (SLANG_FAILED(res) || !code || code->getBufferSize() == 0) {
      const std::string text = BlobText(diag);
      *error = "生成 SPIR-V 失败 " + req.rel_path + ":\n" + (text.empty() ? "(无诊断输出)" : text);
      return false;
    }
  }

  Slang::ComPtr<slang::IBlob> reflect_diag;
  slang::ProgramLayout* layout = program->getLayout(0, reflect_diag.writeRef());
  if (!layout) {
    *error = "反射失败（getLayout 返回空） " + req.rel_path + ":\n" + BlobText(reflect_diag);
    return false;
  }

  // 入口点自己那一层 layout：.slang 的 stage 是源码属性给的，这里问回来做校验
  slang::EntryPointReflection* entry = nullptr;
  if (layout->getEntryPointCount() > 0) entry = layout->getEntryPointByIndex(0);
  if (!entry) entry = layout->findEntryPointByName(req.entry.c_str());
  if (!entry) {
    *error = "反射里找不到入口点 '" + req.entry + "'（ProgramLayout->getEntryPointCount=" +
             std::to_string(layout->getEntryPointCount()) + "） " + req.rel_path;
    return false;
  }
  if (entry->getStage() != req.stage) {
    *error = "入口点 '" + req.entry + "' 的 stage 是 " + StageText(entry->getStage()) +
             "，但命令行声明的是 " + StageText(req.stage) + "（" + req.rel_path + "）";
    return false;
  }

  // 源文件去掉 .slang 后缀 = 文件名（"pbr_scene.vert" 或模块名 "pbr"）。
  //
  // ★ 符号名必须由**入口名**推出，不能只用文件名。
  //
  // 历史：per-file 时代一个 .slang 只对应一个入口，文件名就够唯一，于是
  // `symbol = CppIdent(file + ".spv")` 得到 kPbrSceneVS，全仓库几十处引用
  // 都依赖这个拼法。迁移成 6 个模块后，一个文件里有 2~6 个入口，
  // 文件名不再唯一 —— `sky.slang` 的 VS 和 FS 都会得到 `kSky`，
  // 生成的 `magicblocks_shaders.h` 里同名数组定义两遍，直接编译不过。
  //
  // 现在的规则（也是 captain 认可的命名法）：
  //     符号 = "k" + CppIdent(入口名)
  //   例：skyVS → kSkyVS，l3SceneTexturedFS → kL3SceneTexturedFS，
  //       pbrSceneVS → kPbrSceneVS。
  //   入口名本身已经是"模块 + 用途 + stage"的完整拼写，天然唯一；
  //   旧符号（kPbrSceneVS 那一批）与新符号的对照表由本工具输出，
  //   一次性交付给引擎侧改引用。
  {
    std::string logical = FileNameOf(req.rel_path);
    const std::string suffix = ".slang";
    if (logical.size() >= suffix.size() &&
        logical.compare(logical.size() - suffix.size(), suffix.size(), suffix) == 0) {
      logical.resize(logical.size() - suffix.size());
    }
    out->source_name = logical;
    // 注释里的路径要能一眼对回仓库：CMake 传进来的是绝对路径（保证增量构建的
    // DEPENDS 精确），这里把 source_root 前缀去掉，还原成仓库相对路径。
    out->rel_source = req.rel_path;
    if (!req.source_root.empty() && out->rel_source.size() > req.source_root.size() &&
        out->rel_source.compare(0, req.source_root.size(), req.source_root) == 0) {
      std::string rest = out->rel_source.substr(req.source_root.size());
      while (!rest.empty() && (rest[0] == '/' || rest[0] == '\\')) rest.erase(0, 1);
      if (!rest.empty()) out->rel_source = rest;
    }
    // 入口名 → C++ 标识符。CppIdent 会补上 "k" 前缀并做首字母大写。
    out->symbol = CppIdent(req.entry + ".spv");
    out->entry = req.entry;   // 反射表三元组用，不带 k 前缀
  }
  out->stage = StageText(entry->getStage());

  if (req.stage == SLANG_STAGE_VERTEX) {
    if (!ReflectVertexInputShapes(entry, &out->streams, error)) {
      *error = *error + "（" + req.rel_path + "）";
      return false;
    }
    // ★ 流约定**不能**在这里认 —— location 还是源级值，而 overrides 按 location
    //   认领。等下面 location 被校正成 SPIR-V 真值之后再认，见 ReconcileVertexLocations。
  }
  if (!ReflectDescriptors(layout, req.stage, &out->bindings, error)) {
    *error = *error + "（" + req.rel_path + "）";
    return false;
  }

  // ★ 交叉验证：Slang 反射 vs SPIR-V 实际可达的绑定。
  //
  // 为什么必须做（口径分层见 shaders/CONVENTIONS.md 第一节：证据落在产物层）：
  //   `ProgramLayout::getParameterCount()` 报的是**模块里声明过的全部资源**，
  //   不按入口过滤。同一 .slang 里 vs/fs 并存时，编 vs 的反射里仍能看到只有 fs
  //   用的描述符（实测见 build-slang/exp/probe_scope.cpp）。SPIR-V 不会——驱动
  //   看不到的变量根本不会出现在产物里。
  //
  // ★ 口径分层（数字各有单一权威来源，不要混用）：
  //   SPIR-V 层：3 个绑定（3 条 OpDecorate Binding：b0 / b1 / b6）——**产物事实**。
  //             `uPrefiltered[5]` 在 SPIR-V 里是**一个** OpTypeArray 变量 + Binding 1。
  //   L1 槽位层：7 个槽位（消费侧把 uPrefiltered 1→5 展开成 b1..b5，再加 b0、b6）。
  //   本工具**只报 SPIR-V 层**。一旦按消费侧需求展开，工具就退化回"二手描述"，
  //   正是我们改用 SPIR-V 要摆脱的东西。归一化留在 L1，别挪进来。
  //
  // ★ 比较在**变量级**而不是槽位级：
  //   比 (name, set, binding) 三元组集合。若按条目数比，反射 count=5 与 SPIR-V
  //   1 个变量会因"数量恰好凑巧相等"而通过——那不是验证，是巧合。
  //   count 只做**一致性**检查：反射 count=N 时 SPIR-V 侧该变量应是长度 N 的数组。
  //
  // ★ 两个方向的报告策略不同，因为危害不同：
  //   反射**少报** → **永远硬失败**。少报 = 工具漏读，比多报危险得多。
  //   反射**多报** → 以 SPIR-V 为准。但多报"几乎必然发生"（跨入口污染是常态），
  //     天天打日志等于没有日志，所以只在**真的产生分歧**时才报：
  //       · 去掉的名字在 SPIR-V 里**完全找不到** → 说明两边真分歧了，打日志；
  //       · 名字在 SPIR-V 里有、只是别的入口在用 → 跨入口污染，静默过滤。
  //     判据是"SPIR-V 里有没有这个名字"，不是数量。
  std::vector<SpirvPushBlock> push_blocks_in_spirv;
  {
    const unsigned word_count = static_cast<unsigned>(code->getBufferSize() / 4);
    const unsigned* words = static_cast<const unsigned*>(code->getBufferPointer());

    SpirvModule spirv_mod;
    std::string spirv_error;
    if (!ParseSpirv(std::vector<unsigned>(words, words + word_count), &spirv_mod, &spirv_error)) {
      *error = "解析 SPIR-V 失败 " + req.rel_path + ": " + spirv_error;
      return false;
    }

    // ★ 顶点输入 location 以 SPIR-V 为准（slangc 会按累积规则改写多参数入口的
    //   location，详见 ReconcileVertexLocations 顶部的实测记录）。对账通过后
    //   再认流约定 —— 约定的 overrides 按 location 认领，必须先校正后认领。
    if (req.stage == SLANG_STAGE_VERTEX) {
      if (!ReconcileVertexLocations(spirv_mod, req.entry, req.rel_path, &out->streams, error)) {
        return false;
      }
      if (!ApplyStreamContracts(req.entry, &out->streams, error)) {
        *error = *error + "（" + req.rel_path + "）";
        return false;
      }
    }

    std::vector<SpirvBindingInfo> reachable;
    {
      const auto ep = spirv_mod.entry_funcs.find(req.entry);
      if (ep == spirv_mod.entry_funcs.end()) {
        *error = "SPIR-V 里找不到入口点 '" + req.entry + "'（" + req.rel_path + "）";
        return false;
      }
      std::set<unsigned> seen_funcs, ids;
      CollectReachable(spirv_mod, ep->second, &seen_funcs, &ids);
      for (const auto& kv : spirv_mod.var_storage) {
        if (!ids.count(kv.first)) continue;
        // ★ 描述符变量只出现在这三种存储类里，**三种都要收**：
        //     UniformConstant (0)  —— 采样器/纹理（CombinedImageSampler）、纯 image
        //     Uniform        (11)  —— 只读 SSBO（见上面 kStorageClassUniform 注释）
        //     StorageBuffer  (12)  —— 可写 SSBO
        // 漏收的代价：看上去就是"SPIR-V 里没有这个描述符"，
        //   (1) 下面"反射少报 → 硬失败"永远不触发（压根没把它算进去），
        //   (2) 再下面"反射多报 → 以 SPIR-V 为准"反而把**真实存在**的绑定删掉。
        // 实测代价：ui_overlay.vert 的 kInstances 就这样被静默丢掉，生成头里
        // 写着"描述符：无"。是 L1 对账测试抓出来的 —— 这正是"反射层与消费侧各自
        // 持有独立证据"的价值所在。
        // PushConstant(9)/Input(1)/Output(3)/Private(6)/Function(7) 不在此列。
        // 下面还要求必须有 Binding 装饰，所以真正的 push constant 块（无 Binding
        // 装饰）不会被误收成描述符。
        if (kv.second != spv::kStorageClassUniformConstant &&
            kv.second != spv::kStorageClassUniform &&
            kv.second != spv::kStorageClassStorageBuffer) {
          continue;
        }
        const auto db = spirv_mod.decor_binding.find(kv.first);
        if (db == spirv_mod.decor_binding.end()) continue;
        SpirvBindingInfo info;
        info.variable_id = kv.first;
        info.set = db->second.first;
        info.binding = db->second.second;
        info.storage_class = kv.second;
        reachable.push_back(info);
      }
    }

    // 变量级三元组：(name, set, binding)。SPIR-V 侧的名字从 OpName 取。
    auto spirv_name_of = [&](unsigned id) -> std::string {
      const auto it = spirv_mod.names.find(id);
      return it == spirv_mod.names.end() ? std::string() : it->second;
    };
    // SPIR-V 有、反射没有 → 硬失败
    for (const SpirvBindingInfo& b : reachable) {
      bool found = false;
      for (const DescriptorBinding& r : out->bindings) {
        if (r.set == b.set && r.binding == b.binding) { found = true; break; }
      }
      if (!found) {
        *error = "反射少报描述符 " + req.rel_path + " entry='" + req.entry + "'：SPIR-V 里有 " +
                 spirv_name_of(b.variable_id) + " (set=" + std::to_string(b.set) +
                 ", binding=" + std::to_string(b.binding) +
                 ")，但 Slang 反射里没有。工具漏读了，必须修工具。";
        return false;
      }
    }

    // 反射有、SPIR-V 没有 → 以 SPIR-V 为准
    std::vector<DescriptorBinding> kept;
    std::vector<std::string> real_divergence;   // SPIR-V 里连名字都找不到的
    std::vector<std::string> cross_entry;       // 名字存在、只是别的入口在用
    for (const DescriptorBinding& r : out->bindings) {
      bool reachable_here = false;
      for (const SpirvBindingInfo& b : reachable) {
        if (b.set == r.set && b.binding == r.binding) { reachable_here = true; break; }
      }
      if (reachable_here) { kept.push_back(r); continue; }

      // 该名字在 SPIR-V 里存在吗（任何入口/任何绑定）？
      bool name_exists = false;
      for (const auto& nkv : spirv_mod.names) {
        if (nkv.second == r.name) { name_exists = true; break; }
      }
      const std::string desc =
          r.name + "(set=" + std::to_string(r.set) + ",binding=" + std::to_string(r.binding) + ")";
      (name_exists ? cross_entry : real_divergence).push_back(desc);
    }
    if (!real_divergence.empty()) {
      std::string list;
      for (size_t i = 0; i < real_divergence.size(); ++i) {
        if (i) list += ", ";
        list += real_divergence[i];
      }
      std::fprintf(stderr,
                   "warning: %s entry='%s'：反射里的 %s 在 SPIR-V 产物里完全没有，"
                   "按 SPIR-V 丢弃（说明反射与产物真的分歧了，值得查）\n",
                   req.rel_path.c_str(), req.entry.c_str(), list.c_str());
    }
    // 跨入口污染是常态，静默过滤（否则日志天天刷屏 = 等于没有日志）
    (void)cross_entry;

    // ★ 再按 (set, binding) 去重：同一个描述符位置只有**一个**描述符，这是
    //   Vulkan 的硬约束，不是可选项。
    //
    //   为什么会出现"两条都指向同一个位置"：一个 .slang 里 VS 与 FS 各自声明了
    //   同名的 `uStampTex`（源文件里就是这样，两个 stage 各一份），模块模式下
    //   为了消歧义给它们加了入口前缀 —— `l3SceneTexturedVSuStampTex` 和
    //   `l3SceneTexturedFSuStampTex`。Slang 反射按**变量**报，于是报 2 条；
    //   而 SPIR-V 里这个入口只可达 set0/binding0 一份。上面的 set+binding 过滤
    //   对两条都判"可达"，于是双双保留，生成的头里出现两条同名同位置的绑定，
    //   下游按 binding 建管线会重复、按数量对账会失败。
    //
    //   保留哪一条：优先保留名字与 SPIR-V 里 OpName 一致的那条（那是产物真身，
    //   也是驱动/调试器里会看到的名字）；都不一致就保留先出现的那条。
    //   这不会掩盖"两个不同描述符撞了同一个 binding"这种真错误 —— 那种情况
    //   两条的 descriptor_type/count 通常不同，或者 SPIR-V 侧本来就不可达，
    //   会走上面的告警/失败分支。
    if (kept.size() > 1) {
      std::map<std::pair<unsigned, unsigned>, size_t> by_slot;   // (set,binding) → kept 下标
      std::vector<DescriptorBinding> unique;
      std::vector<bool> replaced(kept.size(), false);
      for (size_t i = 0; i < kept.size(); ++i) unique.push_back(kept[i]);
      for (size_t i = 0; i < kept.size(); ++i) {
        const auto slot = std::make_pair(kept[i].set, kept[i].binding);
        auto it = by_slot.find(slot);
        if (it == by_slot.end()) {
          by_slot.emplace(slot, i);
          continue;
        }
        // 撞位置了：谁能对上 SPIR-V 的 OpName 就留谁
        const size_t prev = it->second;
        bool cur_named = false, prev_named = false;
        for (const auto& nkv : spirv_mod.names) {
          if (nkv.second == kept[i].name) cur_named = true;
          if (nkv.second == kept[prev].name) prev_named = true;
        }
        if (cur_named && !prev_named) {
          replaced[prev] = true;
          unique[prev] = kept[i];
          std::fprintf(stderr,
                       "note: %s entry='%s'：set=%u/binding=%u 反射报了两条（%s 与 %s），"
                       "按 SPIR-V 产物名保留 %s\n",
                       req.rel_path.c_str(), req.entry.c_str(), kept[i].set, kept[i].binding,
                       kept[prev].name.c_str(), kept[i].name.c_str(), kept[i].name.c_str());
        } else {
          replaced[i] = true;
          std::fprintf(stderr,
                       "note: %s entry='%s'：set=%u/binding=%u 反射报了两条（%s 与 %s），"
                       "保留 %s\n",
                       req.rel_path.c_str(), req.entry.c_str(), kept[i].set, kept[i].binding,
                       kept[prev].name.c_str(), kept[i].name.c_str(), kept[prev].name.c_str());
        }
      }
      std::vector<DescriptorBinding> deduped;
      for (size_t i = 0; i < unique.size(); ++i) {
        if (!replaced[i]) deduped.push_back(unique[i]);
      }
      kept = std::move(deduped);
    }

    // ★ 阶段位合并**不在这里做**。这里只能看到"本入口 SPIR-V 可达"的绑定，
    //   而 UBO 的典型形态是 VS 与 FS 各自只有一条、看不见对方 —— 在这里合并
    //   等于什么都没并。真正的合并在 main() 里、全部入口处理完之后，
    //   键是 (模块, set, binding)。见那段的长注释。

    if (kept.size() != out->bindings.size()) out->bindings = std::move(kept);

    // 供后面的 push constant 反射按**变量名**认领"当前入口用的是哪一块"
    push_blocks_in_spirv = spirv_mod.push_constant_blocks;
  }

  if (!ReflectPushConstants(layout, req.stage, out, push_blocks_in_spirv, error)) {
    *error = *error + "（" + req.rel_path + "）";
    return false;
  }

  // ---------------------------------------------------------------- 规则 I 契约断言
  //
  // 背景（真实事故，2026-11-13）：规则 I 把 `gl_VertexIndex` / `gl_InstanceIndex`
  // 从"硬件免费提供"改成了"从 push constant 读"。这个改动本身是有必要的
  // （`SV_VertexID` 会引入 `OpCapability DrawParameters`，SwiftShader 直接报
  // `Unsupported capability 4427`，管线创建失败）**但它把失败模式从编译期错误
  // 变成了静默的纯色画面**：
  //
  //   引擎侧 sky.cpp 从没填过 vertexIndex → 恒为 0 → 天空盒三个顶点全取到
  //   (-1,-1) → 三角形退化 → 只有清屏色。没有报错、没有验证层告警，
  //   表现为 `Sky.BackgroundIsNotSolidColor` 断言 distinct_colors == 1。
  //
  // 所以这里做**构建期**兜底：只要某个入口的 push constant 里出现了
  // `vertexIndex`（规则 I 的标志），就要求它同时满足
  //   ① 该入口确实声明了 push constant 块；
  //   ② 该字段的偏移 + 大小不超过 push 块大小（布局自洽）。
  // 这两条能拦住"生成器算错布局"这一类错误。至于"引擎忘了填"，
  // 由反射表暴露的 push_size / push_fields 让 C++ 侧能 static_assert —— 见
  // magicblocks_shader_reflection.h 的 kXxxPushBytes 常量。
  {
    bool needs_draw_params = false;
    bool has_vertex_index = false;
    unsigned vertex_index_end = 0;
    for (const PushField& f : out->push_fields) {
      if (f.name == "vertexIndex") {
        has_vertex_index = true;
        vertex_index_end = f.offset + f.size_bytes;
      }
    }
    if (has_vertex_index) {
      needs_draw_params = true;
      if (out->push_size == 0) {
        *error = "规则 I 契约违例：" + req.rel_path + " entry='" + req.entry +
                 "' 的 push constant 里有 vertexIndex，但反射出的 push 块大小为 0";
        return false;
      }
      if (vertex_index_end > out->push_size) {
        *error = "规则 I 契约违例：" + req.rel_path + " entry='" + req.entry +
                 "' 的 vertexIndex 越过 push 块边界（结束于 " +
                 std::to_string(vertex_index_end) + "，块大小 " + std::to_string(out->push_size) +
                 "）";
        return false;
      }
    }
    (void)needs_draw_params;
  }

  const unsigned word_count = static_cast<unsigned>(code->getBufferSize() / 4);
  const unsigned* words = static_cast<const unsigned*>(code->getBufferPointer());
  out->spirv_words.assign(words, words + word_count);
  return true;
}

// ---------------------------------------------------------------- 生成 magicblocks_shaders.h

std::string GenerateShadersHeader(const std::vector<EntryReflection>& entries) {
  std::string text;
  text += "// 由 MagicBlocks/tools/mb_shader_tool 自动生成，请勿手改。\n";
  text += "//\n";
  text += "// 内容：24 个 shader 入口的 SPIR-V 字节（slang 编译产物）。\n";
  text += "// 符号名 = CppIdent(入口名) + Size，一个 .slang 模块里的多入口天然互不冲突：\n";
  text += "//   scene.slang 的 l3SceneVS / l3SceneTexturedVS → kL3SceneVS / kL3SceneTexturedVS\n";
  text += "//   pbr.slang 的 pbrSceneFS                 → kPbrSceneFS\n";
  text += "// 引擎侧几十处引用依赖这些符号名，改名等于改契约（见迁移对照表）。\n";
  text += "//\n";
  text += "// 要改 shader：改 shaders/slang/*.slang（或它的 GLSL 源），重新构建即可。\n";
  text += "#pragma once\n";
  text += "#include <cstddef>\n";
  text += "#include <cstdint>\n";
  text += "\n";
  text += "namespace magicblocks::shaders {\n";
  text += "\n";
  for (const EntryReflection& e : entries) {
    text += "// " + e.rel_source + " (" + std::to_string(e.spirv_words.size() * 4) + " bytes, " +
            e.stage + ")\n";
    text += "alignas(4) inline const std::uint32_t " + e.symbol + "[] = {\n";
    for (size_t i = 0; i < e.spirv_words.size(); i += 8) {
      text += "    ";
      for (size_t j = i; j < e.spirv_words.size() && j < i + 8; ++j) {
        char buf[16];
        std::snprintf(buf, sizeof(buf), "0x%08xu", e.spirv_words[j]);
        text += buf;
        // 逗号只在这里补：之前在外面又补了一个 ",\n"，行尾就变成 "u, ," ——
        // 语法错误，但只在真正编 C++ 时才炸（生成工具本身感觉不到），必须靠全量构建兜住。
        if (j + 1 < e.spirv_words.size()) text += ", ";
      }
      text += "\n";
    }
    text += "};\n";
    text += "inline constexpr std::size_t " + e.symbol + "Size = sizeof(" + e.symbol + ");\n";
    text += "\n";
  }
  text += "}  // namespace magicblocks::shaders\n";
  return text;
}

// ---------------------------------------------------------------- 生成 magicblocks_shader_reflection.h

const char* DescriptorTypeName(unsigned type) {
  switch (type) {
    case 0: return "VK_DESCRIPTOR_TYPE_SAMPLER";
    case 1: return "VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER";
    case 2: return "VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE";
    case 3: return "VK_DESCRIPTOR_TYPE_STORAGE_IMAGE";
    case 4: return "VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER";
    case 5: return "VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER";
    case 6: return "VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER";
    case 7: return "VK_DESCRIPTOR_TYPE_STORAGE_BUFFER";
    default: return "?";
  }
}

// 把 "pbr_scene.vert" 变成 "Pbr_sceneVert"（只用于拼 C++ 常量名）
std::string PascalIdent(const std::string& source_name) {
  std::string result;
  std::string part;
  auto flush = [&]() {
    if (part.empty()) return;
    result += static_cast<char>(std::toupper(static_cast<unsigned char>(part[0])));
    result += part.substr(1);
    part.clear();
  };
  for (char c : source_name) {
    if (c == '.') {
      flush();
    } else {
      part += (c == '-' ? '_' : c);
    }
  }
  flush();
  return result;
}

// 反射头里的"注释用"描述符类型名（只出现在注释里，不影响代码）
const char* DescriptorTypeComment(unsigned type) {
  switch (type) {
    case 0: return "SAMPLER";
    case 1: return "COMBINED_IMAGE_SAMPLER";
    case 2: return "SAMPLED_IMAGE";
    case 3: return "STORAGE_IMAGE";
    case 4: return "UNIFORM_TEXEL_BUFFER";
    case 5: return "STORAGE_TEXEL_BUFFER";
    case 6: return "UNIFORM_BUFFER";
    case 7: return "STORAGE_BUFFER";
    default: return "?";
  }
}

// 小写十六进制（stageFlags 之类的短数值，注释里用）
std::string ToHex(unsigned value) {
  char buf[16];
  std::snprintf(buf, sizeof(buf), "%x", value);
  return std::string(buf);
}

std::string GenerateReflectionHeader(const std::vector<EntryReflection>& entries) {
  // ★ 具名常量必须按**入口**唯一，不能按源文件/模块唯一。
  //
  // 事故（2026-11-13，模块化之后才暴露）：迁移成 6 个 .slang 模块后，
  // `source_name` 是模块名（"sky"），一个模块里有 skyVS + skyFS 两个入口，
  // 于是 `kSkyPushFields` 被定义两次 —— 生成的头文件直接编译不过（重定义）。
  // per-file 时代一个文件一个入口，恰好没暴露，这是"模块化"的连带缺陷。
  //
  // 唯一的真来源是 `symbol`（已由入口名推出，入口级唯一）。
  // 下面两个函数**必须**成对使用，否则"逐入口数据"段和"入口全表"段会
  // 各自引用不同的名字（曾经就是这样：全表还在用 kSky，定义处已是
  // kSkyVS/kSkyFS，链接期全是"未声明的标识符"）。
  auto EntryIdRaw = [](const EntryReflection& e) -> std::string {
    std::string id = e.symbol;
    if (!id.empty() && (id[0] == 'k' || id[0] == 'K')) id.erase(0, 1);
    return id;
  };
  auto EntryId = [&EntryIdRaw](const EntryReflection& e) -> std::string {
    const std::string raw = EntryIdRaw(e);
    return raw.empty() ? ("K" + PascalIdent(e.source_name)) : ("k" + raw);
  };

  std::string t;

  // ---- 文件头：把"这是什么/为什么是常量/读的时候注意什么"写全
  static const char* kHeader[] = {
      "// 由 MagicBlocks/tools/mb_shader_tool 自动生成，请勿手改。",
      "//",
      "// ============================ 这是什么 ============================",
      "//",
      "// 22 个 shader 入口的 **slang 反射结果**：顶点输入（location/format/offset/width/",
      "// stride）、描述符绑定（set/binding/type/count/stageFlags）、push constant",
      "// （大小/成员偏移）。这是顶点布局与描述符绑定的**唯一权威**。",
      "//",
      "// 为什么是常量而不是运行期反射：Android NDK 里没有 slangc/slang.dll/slang.lib，",
      "// 设备端做不了反射。构建期算一次、两侧共用同一份纯数据，是唯一可行的形态。",
      "// 本头不 include 任何 Vulkan 头，也不 include slang 头 —— 两个宿主都要能编。",
      "//",
      "// ============================ 读的时候注意 ============================",
      "//",
      "// 1) 顶点属性的 offset 是**按 location 升序紧凑累加**出来的（varying input 没有",
      "//    字节偏移概念），stride = 累加总和。它与某个 C++ 结构体是否一致，必须由",
      "//    validate_vertex_layout 逐字段对账 —— 不能假设\"反射出的 stride 就是 sizeof\"。",
      "// 2) 描述符数组**不展开**：`SamplerCube uPrefiltered[5]` 反射出来就是",
      "//    \"binding 1 上有一个 count=5 的数组\"。展开成 5 个独立 binding 是消费侧的",
      "//    裁定（L1 的 DescriptorSlot 没有数组概念），不是反射的事实。",
      "// 3) 零流 / 零描述符是**合法且有意义**的形态（几何由 SV_VertexID 程序化生成）。",
      "//    用 nullptr + 0 表达，与\"忘了写\"区分开。",
      "// 4) push constant 的 size 是反射出的块大小；成员偏移给出来，是为了让 C++ 侧的",
      "//    static_assert(offsetof(...) == ...) 有据可依。",
      "//",
      "// ============================ 编译期自检 ============================",
      "//",
      "// 文件末尾有 static_assert：入口数量（应等于 24）以及入口名唯一。漏迁移一个",
      "// shader 时，最先断的就是那里。",
      "#pragma once",
      "",
      "#include <cstddef>",
      "#include <cstdint>",
      "",
      "// ★ 为了给 Entry::words 提供真实地址。两者同目录、同一次构建产出，",
      "//   不存在\"只有反射头没有字节头\"的形态 —— 反射头描述的就是这些字节。",
      "//   symbols 在 magicblocks_shaders.h 里是 inline constexpr 数组，",
      "//   include 进来不产生额外代码，只让地址可见。",
      "#include \"magicblocks_shaders.h\"",
      "",
      "namespace magicblocks::shader_reflection {",
      "",
      "// ---------------------------------------------------------------- 数据结构",
      "",
      "// 顶点属性格式的数值与 Vulkan 的 VkFormat 枚举逐项对齐。这里只写整数、不",
      "// include Vulkan 头（Android 与纯逻辑测试都要能编）。",
      "namespace format {",
      "inline constexpr std::uint32_t kUndefined = 0;",
      "inline constexpr std::uint32_t kR8G8B8A8Unorm = 37;",
      "inline constexpr std::uint32_t kR8G8B8A8Srgb = 43;",
      "inline constexpr std::uint32_t kR32Uint = 98;",
      "inline constexpr std::uint32_t kR32Sint = 99;",
      "inline constexpr std::uint32_t kR32Sfloat = 100;",
      "inline constexpr std::uint32_t kR32G32Uint = 101;",
      "inline constexpr std::uint32_t kR32G32Sint = 102;",
      "inline constexpr std::uint32_t kR32G32Sfloat = 103;",
      "inline constexpr std::uint32_t kR32G32B32Uint = 104;",
      "inline constexpr std::uint32_t kR32G32B32Sint = 105;",
      "inline constexpr std::uint32_t kR32G32B32Sfloat = 106;",
      "inline constexpr std::uint32_t kR32G32B32A32Uint = 107;",
      "inline constexpr std::uint32_t kR32G32B32A32Sint = 108;",
      "inline constexpr std::uint32_t kR32G32B32A32Sfloat = 109;",
      "}  // namespace format",
      "",
      "// 描述符类型的数值与 VkDescriptorType 枚举逐项对齐。",
      "namespace descriptor_type {",
      "inline constexpr std::uint32_t kSampler = 0;",
      "inline constexpr std::uint32_t kCombinedImageSampler = 1;",
      "inline constexpr std::uint32_t kSampledImage = 2;",
      "inline constexpr std::uint32_t kStorageImage = 3;",
      "inline constexpr std::uint32_t kUniformTexelBuffer = 4;",
      "inline constexpr std::uint32_t kStorageTexelBuffer = 5;",
      "inline constexpr std::uint32_t kUniformBuffer = 6;",
      "inline constexpr std::uint32_t kStorageBuffer = 7;",
      "}  // namespace descriptor_type",
      "",
      "// 着色阶段的位掩码，与 res::kDescriptorStage* 同口径。",
      "namespace stage {",
      "inline constexpr std::uint32_t kVertex = 0x1u;",
      "inline constexpr std::uint32_t kGeometry = 0x8u;",
      "inline constexpr std::uint32_t kFragment = 0x10u;",
      "inline constexpr std::uint32_t kCompute = 0x20u;",
      "}  // namespace stage",
      "",
      "struct VertexAttribute {",
      "  const char* name;         // shader 里的字段名（校验失败时直接报给人看）",
      "  std::uint32_t location;   // 顶点属性 location",
      "  std::uint32_t vk_format;  // 见 namespace format",
      "  std::uint32_t offset;     // 在顶点里的字节偏移",
      "  std::uint32_t size;       // 该属性的字节宽度",
      "};",
      "",
      "struct VertexStream {",
      "  std::uint32_t binding;",
      "  std::uint32_t stride;  // 顶点步长（反射按 location 升序紧凑累加得出）",
      "  bool instanced;        // 逐实例（step rate = instance）",
      "  const VertexAttribute* attributes;",
      "  std::uint32_t attribute_count;",
      "};",
      "",
      "struct DescriptorBinding {",
      "  const char* name;",
      "  std::uint32_t set;",
      "  std::uint32_t binding;",
      "  std::uint32_t descriptor_type;  // 见 namespace descriptor_type",
      "  std::uint32_t count;            // 数组元素数（非数组 = 1）",
      "  std::uint32_t stage_flags;      // 见 namespace stage",
      "  bool is_cube;                   // 立方体贴图（shader 里的 SamplerCube）",
      "  std::uint32_t block_bytes;      // t26:UNIFORM_BUFFER 的着色器块字节数；其它类型为 0",
      "};",
      "",
      "struct PushConstantField {",
      "  const char* name;",
      "  std::uint32_t offset;",
      "  std::uint32_t size;",
      "};",
      "",
      "struct Entry {",
      "  const char* source;  // 模块名，例如 \"pbr\"（一个 .slang = 一个渲染风格管线）",
      "  const char* symbol;  // 内嵌 SPIR-V 符号名（magicblocks_shaders.h），如 \"kPbrSceneVS\"",
      "  const char* entry;   // 入口名，如 \"pbrSceneVS\"（= SPIR-V 的 OpEntryPoint，不带 k）",
      "  const char* stage;   // \"vertex\" / \"fragment\"",
      "  // ★ 内嵌 SPIR-V 字节的直通指针 —— 让消费侧能拿**产物本身**当真值。",
      "  //   没有这两个字段时，想做\"反射 ↔ 真值\"对账的代码只能先用 symbol 字符串",
      "  //   手工查一张表才能摸到字节，于是所有测试只好退化成测反射表自己（2026-11-14",
      "  //   那次\"实例属性 4..10 vs 8..14、画面全空却 27 个用例全绿\"就是这么来的）。",
      "  //   words 指向 magicblocks_shaders.h 里的 kXxxVS/kXxxFS 数组；两者由同一次",
      "  //   构建产出，生命周期天然与静态存储一致。",
      "  const std::uint32_t* words;",
      "  std::size_t word_count;",
      "  const VertexStream* streams;",
      "  std::uint32_t stream_count;",
      "  const DescriptorBinding* bindings;",
      "  std::uint32_t binding_count;",
      "  std::uint32_t push_size;  // push constant 块大小（0 = 不声明）",
      "  std::uint32_t push_stage_flags;",
      "  const PushConstantField* push_fields;",
      "  std::uint32_t push_field_count;",
      "};",
      "",
  };
  for (const char* line : kHeader) {
    t += line;
    t += "\n";
  }

  // ---- 每条入口的具名表
  t += "// ---------------------------------------------------------------- 逐入口反射数据\n";
  t += "\n";
  for (const EntryReflection& e : entries) {
    const std::string id = EntryIdRaw(e);
    t += "// ===== " + e.source_name + "（" + e.stage + "）\n";

    if (e.streams.empty()) {
      t += "// 顶点输入：无（几何由 SV_VertexID 程序化生成，这条管线不消费顶点缓冲）\n";
    } else {
      for (size_t s = 0; s < e.streams.size(); ++s) {
        const VertexStream& st = e.streams[s];
        t += "// 顶点流 " + std::to_string(st.binding) + "：stride = " +
             std::to_string(st.stride) + " 字节" + (st.instanced ? "（逐实例）" : "") + "\n";
        t += "inline constexpr VertexAttribute k" + id + "Stream" + std::to_string(s) +
             "Attributes[] = {\n";
        for (const VertexParam& p : st.params) {
          // 用**存储**格式与宽度：inColor 反射是 float4/16B，内存里是 ubyte4/4B
          std::string note;
          if (p.storage_format != p.vk_format) {
            note = "  // 反射类型 " + std::to_string(p.vk_format) + "/" +
                   std::to_string(p.size_bytes) + "B，按流约定存为 " +
                   std::to_string(p.storage_format) + "/" + std::to_string(p.storage_size) + "B";
          }
          t += "    {\"" + p.name + "\", " + std::to_string(p.location) + ", " +
               std::to_string(p.storage_format) + ", " + std::to_string(p.offset) + ", " +
               std::to_string(p.storage_size) + "}," + note + "\n";
        }
        t += "};\n";
      }
      t += "inline constexpr VertexStream k" + id + "Streams[] = {\n";
      for (size_t s = 0; s < e.streams.size(); ++s) {
        const VertexStream& st = e.streams[s];
        t += "    {" + std::to_string(st.binding) + ", " + std::to_string(st.stride) + ", " +
             (st.instanced ? "true" : "false") + ", k" + id + "Stream" + std::to_string(s) +
             "Attributes, " + std::to_string(st.params.size()) + "},\n";
      }
      t += "};\n";
    }

    if (e.bindings.empty()) {
      t += "// 描述符：无\n";
    } else {
      for (const DescriptorBinding& b : e.bindings) {
        t += "//   set=" + std::to_string(b.set) + " binding=" + std::to_string(b.binding) + " " +
             b.name + " " + DescriptorTypeComment(b.descriptor_type) +
             " count=" + std::to_string(b.count) +
             " stageFlags=0x" + ToHex(b.stage_flags) + "\n";
      }
      t += "inline constexpr DescriptorBinding k" + id + "Bindings[] = {\n";
      for (const DescriptorBinding& b : e.bindings) {
        t += "    {\"" + b.name + "\", " + std::to_string(b.set) + ", " +
             std::to_string(b.binding) + ", " + std::to_string(b.descriptor_type) + ", " +
             std::to_string(b.count) + ", " + std::to_string(b.stage_flags) + ", " +
             (b.is_cube ? "true" : "false") + ", " + std::to_string(b.block_bytes) + "},\n";
      }
      t += "};\n";
    }

    if (e.push_fields.empty()) {
      t += "// push constant：无\n";
    } else {
      t += "// push constant：" + std::to_string(e.push_size) + " 字节，stageFlags=0x" +
           ToHex(e.push_stage_flags) + "\n";
      for (const PushField& f : e.push_fields) {
        t += "//   +" + std::to_string(f.offset) + " " + f.name + " : " + f.type_text + "（" +
             std::to_string(f.size_bytes) + " 字节）\n";
      }
      t += "inline constexpr PushConstantField k" + id + "PushFields[] = {\n";
      for (const PushField& f : e.push_fields) {
        t += "    {\"" + f.name + "\", " + std::to_string(f.offset) + ", " +
             std::to_string(f.size_bytes) + "},\n";
      }
      t += "};\n";
    }

    t += "inline constexpr Entry k" + id + "{\n";
    t += "    \"" + e.source_name + "\", \"" + e.symbol + "\", \"" + e.entry + "\", \"" + e.stage +
         "\",\n";
    // ★ 真值直通：指向 magicblocks_shaders.h 里的同名数组与它的字数。
    //   e.symbol 就是 "kPbrSceneVS" 这种数组名，直接当标识符用。
    //   字数按 word（32bit）算 —— 消费侧解析 SPIR-V 是按 word 走的，
    //   给字节数还得每处除 4，除错了（或忘了除）就是读到半条指令。
    t += "    ::magicblocks::shaders::" + e.symbol + ",\n";
    t += "    sizeof(::magicblocks::shaders::" + e.symbol + ") / sizeof(std::uint32_t),\n";
    if (e.streams.empty()) {
      t += "    nullptr, 0,\n";
    } else {
      t += "    k" + id + "Streams, " + std::to_string(e.streams.size()) + ",\n";
    }
    if (e.bindings.empty()) {
      t += "    nullptr, 0,\n";
    } else {
      t += "    k" + id + "Bindings, " + std::to_string(e.bindings.size()) + ",\n";
    }
    t += "    " + std::to_string(e.push_size) + ", " + std::to_string(e.push_stage_flags) + ",\n";
    if (e.push_fields.empty()) {
      t += "    nullptr, 0,\n";
    } else {
      t += "    k" + id + "PushFields, " + std::to_string(e.push_fields.size()) + ",\n";
    }
    t += "};\n";
    t += "\n";
  }

  // ---- 全表 + 自检
  t += "// ---------------------------------------------------------------- 入口全表\n";
  t += "//\n";
  t += "// 顺序与 CMake 的 MB_SHADER_NAMES 一致；调用方**不应**依赖次序，只当\"不许漏\"的\n";
  t += "// 遍历手段用。按名字查请走下面的 find_entry。\n";
  t += "inline constexpr const Entry* kEntries[] = {\n";
  for (const EntryReflection& e : entries) {
    // ★ 必须与上面"逐入口反射数据"段用**同一个** id 推导规则。
    //   曾经这里还留着旧的 `PascalIdent(e.source_name)`（模块名），
    //   于是全表引用 kSky / kScreen / kOverlay —— 而上面定义的是
    //   kSkyVS / kSkyFS / kScreenFullscreenVS …，链接期全是"未声明的标识符"。
    //   抽成 EntryId() 一个函数，两边不可能再漂移。
    t += "    &" + EntryId(e) + ",\n";
  }
  t += "};\n";
  t += "inline constexpr std::size_t kEntryCount = sizeof(kEntries) / sizeof(kEntries[0]);\n";
  t += "\n";
  t += "// 按名字（源文件名，如 \"pbr_scene.vert\"）查一条入口。找不到返回 nullptr ——\n";
  t += "// 调用方必须把 nullptr 当失败处理，绝不退回默认值（D8 fail-loud）。\n";
  t += "inline const Entry* find_entry(const char* source) {\n";
  t += "  if (source == nullptr) return nullptr;\n";
  t += "  for (const Entry* e : kEntries) {\n";
  t += "    const char* a = e->source;\n";
  t += "    const char* b = source;\n";
  t += "    while (*a != '\\0' && *a == *b) { ++a; ++b; }\n";
  t += "    if (*a == '\\0' && *b == '\\0') return e;\n";
  t += "  }\n";
  t += "  return nullptr;\n";
  t += "}\n";
  t += "\n";
  t += "// 编译期自检：入口数量必须是 24（12 对 VS/FS）。漏迁移一个 shader 会在这里断。\n";
  t += "static_assert(kEntryCount == 26, \"shader 入口应当是 26 条（12 对 VS/FS），数量变化必须是有意的\");\n";
  t += "\n";
  t += "static_assert(kEntries[0] != nullptr, \"入口表不能为空\");\n";
  t += "\n";
  t += "}  // namespace magicblocks::shader_reflection\n";
  return t;
}

// ---------------------------------------------------------------- 入口

int Usage() {
  std::fprintf(stderr,
               "用法: mb_shader_tool --out-shaders <头> --out-reflection <头> "
               "<相对路径>:<stage>:<入口名> ...\n"
               "  stage ∈ {vertex, fragment}\n"
               "  例: slang/pbr_scene.vert.slang:vertex:main\n");
  return 2;
}

// 拆 "slang/x.slang:vertex:main" —— 用最后一个 ':' 之前的最后一个 ':' 分，
// 这样 Windows 盘符（C:\...）不会干扰。
bool ParseRequest(const std::string& spec, const std::string& source_root, Request* out,
                  std::string* error) {
  const size_t second = spec.rfind(':');
  if (second == std::string::npos) {
    *error = "规格缺 ':' 分隔: " + spec;
    return false;
  }
  const size_t first = spec.rfind(':', second - 1);
  if (first == std::string::npos || first >= second) {
    *error = "规格缺 ':' 分隔: " + spec;
    return false;
  }
  out->rel_path = spec.substr(0, first);
  const std::string stage_text = spec.substr(first + 1, second - first - 1);
  out->entry = spec.substr(second + 1);
  if (!StageFromText(stage_text, &out->stage)) {
    *error = "认不出的 stage '" + stage_text + "'（只支持 vertex / fragment）";
    return false;
  }
  // 相对路径按 source_root 解析；已经是绝对路径就原样用
  const bool absolute = out->rel_path.size() >= 2 &&
                        std::isalpha(static_cast<unsigned char>(out->rel_path[0])) &&
                        out->rel_path[1] == ':';
  out->abs_path = absolute ? out->rel_path : (source_root + "/" + out->rel_path);
  out->source_root = source_root;
  return true;
}

}  // namespace

int main(int argc, char** argv) {
  std::string out_shaders;
  std::string out_reflection;
  std::string source_root = ".";
  std::vector<std::string> specs;

  for (int i = 1; i < argc; ++i) {
    const std::string arg = argv[i];
    auto need = [&](const char* what) -> bool {
      if (i + 1 >= argc) {
        std::fprintf(stderr, "错误: %s 需要一个参数\n", what);
        return false;
      }
      return true;
    };
    if (arg == "--out-shaders") {
      if (!need("--out-shaders")) return 2;
      out_shaders = argv[++i];
    } else if (arg == "--out-reflection") {
      if (!need("--out-reflection")) return 2;
      out_reflection = argv[++i];
    } else if (arg == "--source-root") {
      if (!need("--source-root")) return 2;
      source_root = argv[++i];
    } else if (arg == "-h" || arg == "--help") {
      return Usage();
    } else {
      specs.push_back(arg);
    }
  }

  if (out_shaders.empty() || out_reflection.empty() || specs.empty()) {
    return Usage();
  }

  std::string error;
  if (!InitSlang(&error)) {
    std::fprintf(stderr, "错误: %s\n", error.c_str());
    return 1;
  }

  // 先把全部入口处理完，再写文件：任何一个失败都不落半成品
  std::vector<EntryReflection> results;
  std::vector<std::string> failures;
  for (const std::string& spec : specs) {
    Request req;
    std::string parse_error;
    if (!ParseRequest(spec, source_root, &req, &parse_error)) {
      failures.push_back(parse_error);
      continue;
    }
    EntryReflection entry;
    std::string entry_error;
    if (!ProcessEntry(req, &entry, &entry_error)) {
      failures.push_back(entry_error);
      continue;
    }
    results.push_back(std::move(entry));
  }

  if (!failures.empty()) {
    for (const std::string& f : failures) {
      std::fprintf(stderr, "错误: %s\n", f.c_str());
    }
    std::fprintf(stderr, "共 %zu 个入口失败（成功 %zu 个），未写出任何产物\n", failures.size(),
                 results.size());
    return 1;
  }

  // ---------------------------------------------------------------- 模块级阶段位合并(t26)
  //
  // 为什么必须在**全部入口处理完**之后做，而不能在 ProcessEntry 里做：
  //
  //   一个 .slang 模块的 VS 与 FS 是**分别**处理的，各自只看到自己 SPIR-V 里
  //   可达的那些绑定。同一个 UBO 块被两个阶段同时读时（`ProbeParams` 就是这样：
  //   VS 读 tint_offset 做几何偏移、FS 读 base_color 上色），
  //     uboProbeVS 的反射得到 stageFlags = 0x1  (VERTEX)
  //     uboProbeFS 的反射得到 stageFlags = 0x10 (FRAGMENT)
  //   两条都在 set0/binding0，但**在各自入口里是唯一一条** —— 于是
  //   ProcessEntry 内部那轮 "(set,binding) 去重" 一次都进不去（各自 size()==1）。
  //
  //   后果是 layout 里出现两套互相矛盾的 stageFlags，谁先建就被谁定死，校验层报
  //     VUID-VkGraphicsPipelineCreateInfo-layout-07988
  //   "shader [VERTEX] uses descriptor [Set 0, Binding 0] (UNIFORM_BUFFER)
  //    but the stageFlags was VK_SHADER_STAGE_FRAGMENT_BIT"
  //   而 vkCreateGraphicsPipelines 常常照样成功 —— 本项目反复踩的那一类：
  //   校验层报了、驱动放过了、画面只是"数据不对"，而"数据不对"最容易被当成
  //   着色器算式写错去查。
  //
  //   合并的键是 (模块名, set, binding)：同一个 .slang 里同一位置的描述符，
  //   对 Vulkan 就是**一个** layout binding，阶段可见性只能是各阶段的并集。
  //   跨模块（scene vs pbr）不合并 —— 它们是各自独立的 pipeline layout。
  {
    std::map<std::tuple<std::string, unsigned, unsigned>, unsigned> merged;
    for (const EntryReflection& e : results) {
      for (const DescriptorBinding& b : e.bindings) {
        merged[std::make_tuple(e.source_name, b.set, b.binding)] |= b.stage_flags;
      }
    }
    for (EntryReflection& e : results) {
      for (DescriptorBinding& b : e.bindings) {
        const auto it = merged.find(std::make_tuple(e.source_name, b.set, b.binding));
        if (it == merged.end() || it->second == b.stage_flags) continue;
        std::fprintf(stderr,
                     "note: %s entry='%s'：set=%u/binding=%u 的 stageFlags 由 0x%x 并到 0x%x"
                     "（同一块被同模块的多个阶段读取，Vulkan 一个 (set,binding) 只能有一份）\n",
                     e.source_name.c_str(), e.entry.c_str(), b.set, b.binding, b.stage_flags,
                     it->second);
        b.stage_flags = it->second;
      }
    }
  }

  if (!WriteAllIfChanged(out_shaders, GenerateShadersHeader(results))) {
    std::fprintf(stderr, "错误: 写不了 %s\n", out_shaders.c_str());
    return 1;
  }
  if (!WriteAllIfChanged(out_reflection, GenerateReflectionHeader(results))) {
    std::fprintf(stderr, "错误: 写不了 %s\n", out_reflection.c_str());
    return 1;
  }

  // 摘要：一眼能看出编了什么、多大、有哪些绑定
  std::printf("[mb_shader_tool] slang %s，%zu 个入口\n", g_global->getBuildTagString(),
              results.size());
  for (const EntryReflection& e : results) {
    std::printf("  %-28s %-8s spirv=%zuB push=%uB streams=%zu bindings=%zu\n",
                e.source_name.c_str(), e.stage.c_str(), e.spirv_words.size() * 4, e.push_size,
                e.streams.size(), e.bindings.size());
  }
  return 0;
}
