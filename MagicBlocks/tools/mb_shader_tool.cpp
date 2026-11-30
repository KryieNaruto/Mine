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
//     一个 struct 参数 = 一条顶点流（binding 号 = 参数序）；逐实例标记取源码的
//     `[instance]` 修饰符，并由产物的 BuiltIn InstanceIndex 反证。
//     location 初值取 getBindingIndex()，随后**以 SPIR-V 产物为准**校正；
//     VkFormat 由 (标量种类, 分量数) 推，shader 上若有 `[[vk::format]]`
//     （产物里的 Format 装饰 571）则以它为准。
//     offset 由**按 location 升序累加存储宽度**得出（varying input 没有字节偏移
//     概念），stride = 累加总和。整条链上没有任何手写表，见"顶点存储格式"一节。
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

// ============================ t52-D5:CPU 结构体不再手抄 ============================
//
// 用户裁定（2026-11-17）：顶点来自 slang 反射，**顶点组装来自 CPU 侧人为 lambda**，
// 没有固定 48B。裁定之后，"CPU 结构体长什么样"这件事**只能有一个出处** ——
// 真实的 C++ 结构体定义本身。
//
// 改动前：本工具在 kCpuVertexStructs / kEntryCpuStruct 里手抄了 10 + 3 张表，
// 每张表都是一份"结构体的副本"：字段名、格式、宽度、填充、偏移全是手算的
// 字面量。结构体一改（加个字段、调个顺序、编译器插个洞），表不会跟着变，
// 而产物会变成错 stride / 错 offset —— Vulkan 零报错，几何从第二个顶点起错位。
// 本项目已经在 8..14 与 strokeRibbonVS 上各踩过一次同类事故。
//
// 改动后：**直接 include 真实的头文件**，用 `sizeof` / `offsetof` 取真值。
// 这些头在 G3 约束下"零 Vk*、零 <vulkan/...>"，host 侧不需要 Vulkan SDK 就能
// 编译（CMakeLists 给 mb_shader_tool 加了 include 目录）。
//
// 于是"新增一个自定义顶点格式不改结构体表"在编译期自动成立：
// 加一个 struct + 在下面 kCpuVertexStructs 里加**一行指针**即可，
// 不再需要手算任何字节数。
// ================================================================================
#include "magicblocks/primitives/batch.h"
#include "magicblocks/primitives/mesh.h"
#include "magicblocks/primitives/overlay2d.h"
#include "magicblocks/primitives/painter.h"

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
  // 该字段之后的填充字节（来自 CPU 结构体，见 CpuVertexField::storage_padding）。
  // 参与 stride 累加：stride = Σ (storage_size + storage_padding)。
  unsigned storage_padding = 0;
  const char* cpu_struct = nullptr;  // 该属性所在的 CPU 结构体名（kCpuVertexStructs）
  std::string stream_name;   // "v" / "i" —— 来自入口参数名前缀
  // offset 已被 CPU 结构体钉死（offsetof 抄来的真偏移，见 PlaceFieldAtCpuOffset）。
  // 为 true 时 FinalizeVertexStreams 不再用累加值覆盖它。
  bool offset_is_fixed = false;
};

struct VertexStream {
  unsigned binding = 0;
  unsigned stride = 0;
  bool instanced = false;
  std::vector<VertexParam> params;
  std::string name;   // 流名（"v" / "i"），取自入口参数名
};

struct UniformField {
  std::string name;
  unsigned offset = 0;
  unsigned size_bytes = 0;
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
  // UNIFORM_BUFFER 的成员表（名字/偏移/宽度）。其它描述符类型为空。
  // 反射来源：slang TypeLayoutReflection::getFieldByIndex + getOffset(Uniform)。
  // 消费侧用它做"C++ 结构体逐字段对账"，不再只能比总大小。
  std::vector<UniformField> uniform_fields;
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
// 顶点属性格式的字节宽度（VkFormat 数值 → 每顶点该属性占多少字节）。
// 与 include/magicblocks/resources/pipeline.h 的 vertex_format_size 同口径，
// 但这里按 VkFormat 分档：本工具只认这些（其余一律报错，不猜）。
// 漏写一档的代价是"工具说认不出格式"，不会静默放过错布局 —— 这个方向的错法是安全的。
unsigned FormatStorageByteSize(unsigned vk_format) {
  switch (vk_format) {
    // 8 位 × 4（归一化 ubyte4，颜色用）
    case 37:  return 4;    // R8G8B8A8_UNORM
    // 32 位整数/浮点的 1~4 分量
    case 98:  case 99:  case 100: return 4;    // R32_UINT / _SINT / _SFLOAT
    case 101: case 102: case 103: return 8;
    case 104: case 105: case 106: return 12;
    case 107: case 108: case 109: return 16;
    // 64 位
    case 110: case 114: case 118: return 8;
    case 111: case 115: case 119: return 16;
    case 112: case 116: case 120: return 24;
    case 113: case 117: case 121: return 32;
    // 16 位标量/向量（含 short/ushort/half 家族）。R16_* 一律 2 字节/分量。
    case 70: case 71: case 72: case 74: case 75: case 76:
    case 86: case 87: case 88: return 2;
    case 73: case 77: case 78: case 79: case 89: case 90: case 91: return 4;
    case 80: case 81: case 82: case 92: case 93: return 6;
    case 83: case 84: case 85: case 94: case 95: case 96: return 8;
    default:  return 0;
  }
}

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

// ---------------------------------------------------------------- 顶点流的分组与宽度
//
// ★ 手写的 StreamContract 表**已整份删除**（2026-11-14）。
//   它曾经承担三件事：顶点流的分组（binding）、stride、以及对单个属性的存储
//   覆盖（format / 宽度 / 字节偏移）。现在**三件事都有不用手抄的来源**：
//
//     binding  = 入口签名里第几个 varying 参数（ReflectVertexInputShapes）
//     offset   = 前面属性的存储宽度之和，按 location 升序累加
//     stride   = 累加总和
//     instanced= 产物里该参数是否真的读 InstanceIndex（ProveStreamStepRates）
//     属性格式 = 反射出的声明类型（`float3` → R32G32B32_SFLOAT 等）
//
// ★ 唯一一件**产物里根本没有**的事：`MeshVert.inColor` 的存储宽度
//
//   shader 里声明成 float4（采样器算颜色时用起来自然），CPU 侧 `Vertex.color`
//   是 4 字节的 uint8_t[4]。slang 只看得到 float4，反射出来是 16B；照抄这个
//   宽度，装配器会按 16 字节读 4 字节的颜色 —— 吃掉后面两个属性，而且 Vulkan
//   一句报错都没有。旧表就是为了补这个差值而存在的（`inColor@16`）。
//
//   本来最干净的做法是让 shader 自己声明（`[[vk::format("r8g8b8a8_unorm")]]`
//   → SPIR-V 的 Format 装饰 571）。**实测这个版本的 Slang 做不到**：
//     · `[[vk::format(...)]]`         → E31000 unknown attribute 'vk_format'
//     · `[format("rgba8")]`           → 不报错，但顶点输入上被忽略，无 Format 装饰
//     · `[[vk::format("R8G8B8A8_UNORM")]]` → 同上，产物里一条 571 都没有
//     · `[instance(N)]` / `[[vk::perInstance]]` → 前者只接受全局变量（E31002），
//                                       后者不存在（E31000）
//   （探针脚本的结论记录在 shaders/slang/common/types.slang 的注释里。）
//
//   所以这个差值**不在 shader 里**，它在**数据生产者**那里：往顶点缓冲里写字节
//   的是 CPU 结构体。工具因此不再声明任何覆盖，只如实输出反射宽度（=声明宽度）；
//   真正的对账发生在 L1 消费侧：
//     reflect::validate_vertex_layout(layout, cpu_struct) 逐字段比
//     offset / 宽度 / 数量 / 顺序，对不上就报错并指名字段。
//   这条路比旧表严格得多：旧表的失效方式是**静默的**（override_count 写错、
//   location 漂移后认不到，都会悄悄退回反射宽度），而"CPU 结构体才是字节真相"
//   这条不会错位 —— 它比的是**同一份字节**的两端，不是两份手抄的说明书。
//
//   宽度差值的落地方式见下面 kCpuVertexStructs：工具**声明每个 CPU 结构体的
//   真实字段宽度**（C++ 侧也从这里读），而不是为某个入口的某个 location 打补丁。
//
// ★ 与消费侧的分工：生成头只输出**进流**的属性（已按 VaryingInput 类别过滤），
//   offset/stride 按 location 升序累加，宽度取"声明宽度与 CPU 结构体宽度的
//   逐字段对账结果"。

// ---------------------------------------------------------------- CPU 顶点结构体
//
// 顶点属性的**字节宽度**真相不在 shader 里，在往顶点缓冲写字节的那个 C++ 结构体
// 里。所以工具的职责不是"猜一个宽度"，而是**把结构体的真实形状抄一次**，
// 然后拿反射出来的 (location 顺序, 声明类型) 与之逐字段对账：
//
//   · 对上了 → 输出结构体的宽度与由此推出的 offset/stride（装配器要的就是这些）；
//   · 对不上 → 硬失败，并说清是哪个字段、哪一侧怎么写的。
//
// 为什么这仍然不是"又一张手写表"：
//
//   旧表（已删除的 kStreamContracts）按 **(入口名, 参数名) 或 location** 认领覆盖，
//   是"给 shader 的产物打补丁"。它的失效方式是**静默的**：override_count 写错、
//   slangc 把 location 重排之后认不到 —— 都会悄悄退回反射宽度，于是 stride 少
//   几字节，每个顶点从第二个字段起错位，Vulkan 一句报错都没有。
//
//   这里换的是**另一侧的事实**：结构体本来有什么字段、每个字段几字节。它不在
//   shader 的产物里，改 shader 也不需要改它；反过来改结构体不同步，会在对账
//   那一步硬失败并指名字段，而不是静默把画面画错。宽度为 0 的属性（例如
//   `pixelRegressionVS` 那个只被顶点索引用到的占位输入）本来就没有 CPU 字段，
//   这里也如实写 0 —— 不编一个"看起来能用"的数。
//
// 为什么 C++ 侧也要包含本文件：结构体的**唯一**目的就是描述 C++ 结构体的字节
// 形状。让两边读同一份声明，改结构体时对账在编译期就红，不用等重新烘焙。
// （struct Vertex 在 src/android/scene_renderer.cpp 与 mobile 实现里被共用，
// 每个编译单元各存一份完整定义，靠 ODR 让它们必须一致 —— 不一致链接期就报错。）
struct CpuVertexField {
  const char* shader_name;   // 与反射出的属性名一致（`MeshVert.inColor` → "inColor"）
  // 该字段在**结构体实例里**的字节偏移（= offsetof(结构体, 字段)）。
  // 顶点属性的 VkVertexInputAttributeDescription::offset 就是这个值 —— 不是
  // "前面同名字段宽度之和"。两者只在结构体里相邻字段之间没有空洞时才相等；
  // StrokeVertex 的 color 前面就有 8 字节对齐洞（position 是 float[2] + _pad[2]），
  // 按宽度累加会得到 8，而真偏移是 16，GPU 从第二个顶点起整片错位。
  // 填 std::numeric_limits<unsigned>::max() 表示"按累加自动排"（见 Field()）。
  unsigned storage_offset;
  unsigned storage_format;   // 结构体里**真实**的字节格式（VkFormat）
  unsigned storage_width;    // 该字段自身占几个字节
  // 该字段之后、**下一个字段之前**的填充字节数（C++ 为对齐留的洞）。
  // 尾部填充也记在最后一个字段上 —— 于是
  //     stride = Σ (storage_width + storage_padding)
  // 就是结构体的 sizeof，不需要再单独抄一个 size 数字（抄了就会漂）。
  // 为什么 stride 必须**含填充**：stride 是"跨顶点跳几步"，结构体里的洞也是
  // 顶点的一部分；漏掉它 GPU 从第二个顶点起每个字段都读在错位的字节上，
  // 而 Vulkan 不校验语义、一条消息都没有。反过来若用 CPU 结构体的 sizeof 去
  // 卡 shader，那是**倒挂**：顶点格式的事实来源在 CPU 结构体这边（见上面那节）。
  unsigned storage_padding;

  // ---------------------------------------------------------------- 归一化压缩声明
  //
  // ★ 2026-11-14（t9-F2 修正）：这个字段取代了旧的 compression_ok() 通用捷径。
  //
  //   旧逻辑在"名字序列对得上"之后，允许任意 float4 声明匹配 R8G8B8A8_UNORM
  //   存储 —— 那是一条**纯靠名字放行**的通道，而 float4(16B) 与 RGBA8(4B)
  //   语义上并不是同一个东西。strokeRibbonVS 就是从这里漏进去的：
  //   它被认成了 primitives::OverlayVertex（stride 24、inColor@8），
  //   而 C++ 侧实际绑定的是 primitives::StrokeVertex（stride 32、color@16），
  //   颜色会从错位的字节读，逐顶点错文件 —— 与 8..14 事故同构。
  //
  //   现在：**允许压缩必须逐字段显式声明**。只有把 storage_is_normalized 设为
  //   true 的字段，才允许 shader 声明 float4 而 CPU 存 RGBA8。
  //   其余字段一律要求"声明格式 == 存储格式"，不做任何推断。
  //   这样"能压缩"是一个被写下来的事实，而不是匹配器猜出来的结果。
  bool storage_is_normalized;
};

// 便捷构造：绝大多数字段不是归一化压缩，用它省掉归一化那位。
// 偏移传 kAutoOffset 表示"就是前面字段宽度累加出来的位置"（结构体无空洞的常见情形）；
// 结构体里有对齐洞时**必须**把 offsetof 抄进来 —— 那是唯一说得清偏移的地方。
constexpr unsigned kAutoOffset = 0xFFFFFFFFu;

constexpr CpuVertexField Field(const char* name, unsigned format, unsigned width,
                               unsigned padding, unsigned offset = kAutoOffset) {
  return CpuVertexField{name, offset, format, width, padding, false};
}
// 归一化压缩字段的构造（shader 声明 float4、CPU 存 R8G8B8A8_UNORM）。
// t52-D5 之后只剩 StrokeVertex::inColor 一处真正使用它 —— 那是全仓唯一
// 一个 shader 声明 16B、CPU 只存 4B 的字段。保留这个构造是为了让"压缩"
// 这个事实始终显式写在调用点上，而不是从宽度差推出来。
constexpr CpuVertexField NormField(const char* name, unsigned width, unsigned padding,
                                   unsigned offset = kAutoOffset) {
  return CpuVertexField{name, offset, 37u /*R8G8B8A8_UNORM*/, width, padding, true};
}

struct CpuVertexStruct {
  const char* name;                    // C++ 类型名（报告与生成头里都用它）
  std::vector<CpuVertexField> fields;  // t52-D5：不再是指向静态数组的指针 + 计数
  // 字段数**恒等于 fields.size()**。保留这个成员是因为既有代码用它取上界十余处；
  // 它由构造函数从 vector 算出来，不可能与 vector 脱节。
  unsigned field_count = 0;

  CpuVertexStruct(const char* n, std::vector<CpuVertexField> f)
      : name(n), fields(std::move(f)), field_count(static_cast<unsigned>(fields.size())) {}
};

// ---------------------------------------------------------------- CPU 结构体台账（t52-D5）
//
// ★ 下面**没有一张手抄的字段表**。每个 CPU 结构体都由一个函数生成：
//   字段名 = shader 侧的 input 名（这是反射与 CPU 之间的**唯一**绑定点，
//   必须人写 —— 名字没法从 C++ 结构体推出来）；
//   偏移 / 宽度 / 填充 = `offsetof` / `sizeof` 从**真实头文件**算出来。
//
//   所以"结构体里有洞""尾部有多少填充""某个成员实际几个字节"这三件事
//   既不需要人记账，也不可能记错。

namespace mbv = magicblocks::primitives;

// 下面每个函数返回**基于真实头文件**的台账。偏移全部来自 offsetof。
//
// 注意这些不再是 `constexpr` 数组：std::vector 是运行期构造的（工具在构建期
// 跑一次，这点开销无所谓），换来的是"永远跟结构体同步"。

std::vector<CpuVertexField> MeshVertexFields() {
  using V = mbv::Vertex;
  std::vector<CpuVertexField> f;
  const auto push = [&](const char* name, unsigned fmt, unsigned width, unsigned off) {
    f.push_back(Field(name, fmt, width, 0u));
    f.back().storage_offset = off;
  };
  push("inPosition", 106u /*R32G32B32_SFLOAT*/, 12u, static_cast<unsigned>(offsetof(V, position)));
  push("inNormal", 106u, 12u, static_cast<unsigned>(offsetof(V, normal)));
  // ★ inColor 在这条流的**反射**里是 float4(16B)，而 CPU 侧 Vertex::color 是
  //   RGBA8(4B) —— 所以它是归一化压缩，必须用 NormField 显式声明。
  //   （这里曾经被我误写成普通 Field：普通字段要求"声明格式 == 存储格式"，
  //    于是 fmt=37/w=4 与反射的 fmt=109/w=16 对不上，整条流认领失败。
  //    压缩这件事是**必须写下来**的事实，正是 t9-F2 那条教训。）
  f.push_back(NormField("inColor", static_cast<unsigned>(sizeof(V::color)), 0u,
                        static_cast<unsigned>(offsetof(V, color))));
  push("inUv", 103u /*R32G32_SFLOAT*/, 8u, static_cast<unsigned>(offsetof(V, uv)));
  // 尾部填充 = sizeof(V) - (uv 结束)。用真实 sizeof 算，不写字面量。
  const unsigned uv_off = static_cast<unsigned>(offsetof(V, uv));
  f.back().storage_padding = static_cast<unsigned>(sizeof(V)) - uv_off -
                             static_cast<unsigned>(sizeof(V::uv));
  // 中间洞：每个字段后到下一个字段前的填充。
  for (std::size_t i = 0; i + 1 < f.size(); ++i) {
    const unsigned end = f[i].storage_offset + f[i].storage_width;
    f[i].storage_padding = f[i + 1].storage_offset - end;
  }
  return f;
}

std::vector<CpuVertexField> InstanceAttribsFields() {
  using A = mbv::InstanceAttribs;
  std::vector<CpuVertexField> f;
  const auto push = [&](const char* name, unsigned off) {
    f.push_back(Field(name, 109u /*R32G32B32A32_SFLOAT*/, 16u, 0u));
    f.back().storage_offset = off;
  };
  // model 是 float[16]，shader 侧拆成 4 条 vec4 location。
  const unsigned m = static_cast<unsigned>(offsetof(A, model));
  push("inModel0", m + 0u);
  push("inModel1", m + 16u);
  push("inModel2", m + 32u);
  push("inModel3", m + 48u);
  // base_color[4] → inBaseColor（16B，一个 vec4，正好整块）。
  push("inBaseColor", static_cast<unsigned>(offsetof(A, base_color)));
  // inMaterial 覆盖 emissive[3] + roughness（16B span），
  // inMaterial2 覆盖 metallic + _pad[3]（16B span）。两条各从 emissive/metallic 起算。
  push("inMaterial", static_cast<unsigned>(offsetof(A, emissive)));
  push("inMaterial2", static_cast<unsigned>(offsetof(A, metallic)));
  return f;
}

std::vector<CpuVertexField> OverlayVertexFields() {
  using O = mbv::OverlayVertex;
  std::vector<CpuVertexField> f;
  f.push_back(Field("inPosition", 103u /*R32G32_SFLOAT*/, 8u, 0u));
  f.back().storage_offset = static_cast<unsigned>(offsetof(O, position));
  // ★ 第二个真正的压缩点：overlay2dVS 的 inColor 反射为 16B（float4），
  //   而 CPU 侧 OverlayVertex::color 是 uint8_t[4] = 4B。宽度由 sizeof 得出。
  f.push_back(NormField("inColor", static_cast<unsigned>(sizeof(O::color)), 0u,
                        static_cast<unsigned>(offsetof(O, color))));
  // 中间洞（color 结束 → 结构体结束由 _pad[3] 填满，共 24B）。
  const unsigned end = f.back().storage_offset + f.back().storage_width;
  f.back().storage_padding = static_cast<unsigned>(sizeof(O)) - end;
  return f;
}

// UiVertex：全仓**没有**头文件定义它（只有 kEntryCpuStruct 里那条书面绑定）。
// 所以它的形状只能留在这张工具表里 —— 这是 D5 之后唯一一处"没有头文件可查"
// 的 CPU 结构体，注释保留原样，避免后来人以为漏改了。
std::vector<CpuVertexField> UiOverlayVertexFields() {
  return {Field("inPosition", 103u, 8u, 0u)};
}

std::vector<CpuVertexField> StrokeVertexFields() {
  using S = mbv::StrokeVertex;
  std::vector<CpuVertexField> f;
  f.push_back(Field("inPosition", 103u, 8u, 0u));
  f.back().storage_offset = static_cast<unsigned>(offsetof(S, position));
  // ★ 第三个压缩点：shader 声明 float4 inColor(16B)，CPU 存 RGBA8(4B)，
  //   color 从 offsetof == 16 起。宽度 4 来自 sizeof(S::color)，不是字面量。
  f.push_back(NormField("inColor", static_cast<unsigned>(sizeof(S::color)), 0u,
                        static_cast<unsigned>(offsetof(S, color))));
  // 中间洞：position 结束 → color 开始（_pad[2] 的 8 字节）。
  const unsigned pos_end = f[0].storage_offset + f[0].storage_width;
  f[0].storage_padding = f[1].storage_offset - pos_end;
  // 尾部填充：color 结束 → sizeof（_pad2[3] 的 12 字节）。
  f[1].storage_padding =
      static_cast<unsigned>(sizeof(S)) - f[1].storage_offset - f[1].storage_width;
  return f;
}

// 规则 I 注入的索引属性：几何由 SV_VertexID 程序化生成，CPU 侧没有任何顶点缓冲，
// 这两个输入由装配器直接给出。所以它们是**唯一**一种"宽度存在但不在任何结构体
// 里"的属性 —— 4 字节 uint，偏移按 location 顺序累加（0 和 4）。
std::vector<CpuVertexField> InjectedIndexFields() {
  return {Field("gl_VertexIndex", 98u /*R32_UINT*/, 4u, 0u)};
}

std::vector<CpuVertexField> InjectedIndexInstanceFields() {
  return {Field("gl_VertexIndex", 98u, 4u, 0u), Field("gl_InstanceIndex", 98u, 4u, 0u)};
}

// 屏幕空间顶点输入：pixelRegressionVS 的单个 vec2 inNdc（8B R32G32）。
std::vector<CpuVertexField> ScreenSpaceNdcFields() {
  return {Field("inNdc", 103u /*R32G32_SFLOAT*/, 8u, 0u)};
}

// solid.vert：位置 vec3 + 颜色 vec4（颜色在 CPU 侧也是 float4，不压缩）。
// ★ 属性名与 OverlayVertex 完全相同（inPosition/inColor），靠**声明格式**区分：
//   这里 R32G32B32(12B) + R32G32B32A32(16B)，OverlayVertex 是 R32G32(8B) + 16B。
std::vector<CpuVertexField> SolidVertexFields() {
  std::vector<CpuVertexField> f;
  f.push_back(Field("inPosition", 106u /*R32G32B32_SFLOAT*/, 12u, 0u));
  f.back().storage_offset = 0u;
  f.push_back(Field("inColor", 109u, 16u, 0u));
  f.back().storage_offset = 12u;
  return f;
}

std::vector<CpuVertexField> L2SceneVertexFields() {
  return {Field("inPosition", 103u /*R32G32_SFLOAT*/, 8u, 0u)};
}

// cubeVS 的顶点流（debug.slang）：4 属性 / 48B —— 与 primitives::Vertex 完全同形。
//
// ★ 历史上这里是**第二种顶点格式**（3 属性 / 36B / float 颜色），随 cube.vert
//   一起存在，和 primitives::Vertex（48B、归一化 RGBA8 颜色、带 uv）并存。
//   两种格式一旦错配（缓冲区按 36B 铺、管线按 48B 读），Vulkan 零报错、几何
//   从第二个顶点起全部错位炸成尖刺 —— 这正是本项目踩爆过的那个类。
//
// ★ 现在统一掉了：cube 的 CPU 顶点就是 primitives::Vertex（48B）。
//     · src/android/scene_renderer.h  using Vertex = prim::Vertex;
//     · src/cube_demo/main.cpp        struct Vertex（48B，static_assert 钉住）
//   所以 cubeVS 不再有独立条目 —— 它直接由 "primitives::Vertex" 认领。
//   若将来有人把 cube.vert 改回 3 属性，MatchCpuVertexStruct 会因属性个数
//   4≠3 立刻硬失败（而不是静默错位），这是期望行为。
inline std::vector<CpuVertexStruct> kCpuVertexStructs = {
    // ★ t52-D5：下面每一条的字段台账都**由真实头文件算出**（见上方各 Field 函数），
    //   这里只剩下"名字 → 生成函数"的一行指针。加一个自定义顶点格式 =
    //   写一个 struct + 这里加一行 + 那个 struct 自己的 Field 函数。
    {"primitives::Vertex", MeshVertexFields()},
    {"primitives::InstanceAttribs", InstanceAttribsFields()},
    {"primitives::OverlayVertex", OverlayVertexFields()},
    {"primitives::UiVertex", UiOverlayVertexFields()},
    {"primitives::StrokeVertex", StrokeVertexFields()},
    {"screen::NdcVertex", ScreenSpaceNdcFields()},
    {"screen::L2SceneVertex", L2SceneVertexFields()},
    {"screen::SolidVertex", SolidVertexFields()},
    // 规则 I：几何由 SV_VertexID 生成，CPU 侧没有结构体（装配器直接给索引）。
    {"injected::VertexIndex", InjectedIndexFields()},
    {"injected::VertexIndexAndInstanceIndex", InjectedIndexInstanceFields()},
};

// ---------------------------------------------------------------- 入口 → CPU 结构体
//
// ★ 2026-11-14（t9-F2）：**歧义消解必须写下来，不能让匹配器猜。**
//
//   为什么需要这张表：overlay.slang 里 overlay2dVS 与 strokeRibbonVS 的顶点输入
//   在反射层面长得一模一样 ——
//       overlay2dVS    : float2 inPosition@0 + float4 inColor@1
//       strokeRibbonVS : float2 inPosition@0 + float4 inColor@1
//   而 C++ 侧它们绑定的是**两个不同结构体**：
//       overlay2dVS    → primitives::OverlayVertex（24B，color 是 float4 @8）
//       strokeRibbonVS → primitives::StrokeVertex （32B，color 是 RGBA8 @16）
//   光看反射分辨不出来。旧代码在这种情况下"取第一个候选"，于是 strokeRibbonVS
//   被认成 OverlayVertex —— stride 24/颜色@8 vs 真值 32/16，逐顶点错位。
//
//   所以：**每个顶点入口绑定哪个 CPU 结构体，是一条必须写下来的事实**
//   （依据是 C++ 侧的 vb.stride / a.offset 调用点，见各条注释）。
//   MatchCpuVertexStruct 只在唯一命中时自动认领；一旦出现多个候选，
//   必须靠这张表裁决，表里也没有就硬失败并列出全部候选，绝不猜。
//
//   新增顶点入口时：如果它的反射能唯一匹配到一个结构体，不用改这里；
//   如果它和别的入口撞了形状，就必须在这里写一行 —— 那是"消费方到底绑了谁"
//   的唯一书面记录。
struct EntryCpuStructBinding {
  const char* module;    // Slang 模块名（与 CMakeLists 里的 .slang 文件同名）
  const char* entry;     // 入口符号名
  const char* cpu_struct;
};

inline constexpr EntryCpuStructBinding kEntryCpuStruct[] = {
    // l3_cli/main.cpp:1526 `vb.stride = sizeof(mbp::OverlayVertex)`，
    // :393 `a.offset = 8; // OverlayVertex::color 的偏移`
    {"overlay", "overlay2dVS", "primitives::OverlayVertex"},
    // l3_cli/main.cpp:443 `vb.stride = sizeof(mbp::StrokeVertex)`，
    // :461 `a.offset = 16; // StrokeVertex::color 的偏移`
    // tests/msaa_pixel_shared.h:251/268 同样
    {"overlay", "strokeRibbonVS", "primitives::StrokeVertex"},
    // ---- t26 的 UBO 探针（ubo_probe.vert：`in vec2 inPosition`，8B vec2）----
    // 形状与 primitives::UiVertex 和 screen::L2SceneVertex 完全相同，必须书面裁决。
    //
    // 消费方：tests/magicblocks_l1_descriptor_test.cpp 的 draw_ubo_probe_frame，
    // 顶点是一份局部的 `const float quad[]`（6 个 vec2 = 48B），既不是 UiVertex
    // 也不是 L2SceneVertex。但两者都是"紧凑 8B vec2、无填充"，与那份 float[2]
    // 逐字节同形，stride/offset 完全一致 —— 这里登记哪个都不影响产物数值。
    //
    // 选 primitives::UiVertex 而不是 screen::L2SceneVertex 的依据是**出处**：
    //   · primitives::UiVertex 对应 include/magicblocks/primitives/overlay.h 里
    //     真实存在的 struct UiVertex（float2 position），有 header 可查；
    //   · screen::L2SceneVertex 只在本文件的 kCpuVertexStructs 里有一份形状描述，
    //     全仓没有任何 header 定义它（grep 只命中本文件 + 一份文档）。
    // 换句话说：拿"没有类型定义的名字"去认领一条真实顶点流，等于给自己造一个
    // 查不到出处的真值来源。宁可绑到有 header 的那个。
    {"ubo_probe", "uboProbeVS", "primitives::UiVertex"},
};

// 查入口的书面绑定；没有声明返回 nullptr。
const char* DeclaredCpuStructFor(const std::string& module, const std::string& entry) {
  for (const EntryCpuStructBinding& b : kEntryCpuStruct) {
    if (module == b.module && entry == b.entry) return b.cpu_struct;
  }
  return nullptr;
}

// 一个顶点参数（= 一条流的成员顺序）在 C++ 侧对应哪个结构体。
//
// ★ 2026-11-14（t9-F2 修正）：这里过去有「先精确、再允许压缩」的两级兜底，
//   任何一级命中就直接 return 第一个候选。那个"取第一个"是**真 bug 的入口**：
//   strokeRibbonVS 的输入是 `float2 inPosition + float4 inColor`，它与
//   primitives::OverlayVertex（inPosition R32G32 8B + inColor R32G32B32A32 16B）
//   名字序列和声明格式**完全相等**，于是被认成了 OverlayVertex（stride 24）；
//   而 C++ 侧这个入口实际绑的是 primitives::StrokeVertex（stride 32，
//   color@16 RGBA8）。生成头因此输出了错的结构体名与 stride —— 和 8..14
//   事故同构：拿"反射能匹配上的结构体"当契约真值，而不是拿"消费方真实绑定
//   的结构体"当真值。着色器读颜色会从 offset 8 拿，逐顶点错位。
//
//   现在的判据：
//     - **格式必须精确相等**，只有两种例外，且都必须由结构体那边**显式写下来**：
//         1. `storage_width == 0` 的占位输入（CPU 侧没有字节，例如
//            pixelRegressionVS 的 inNdc）；
//         2. `storage_is_normalized` 的归一化压缩字段（shader 声明 float4，
//            CPU 存 R8G8B8A8_UNORM，用 NormField 构造）。
//       旧的通用 compression_ok() 捷径（"名字对得上就让 float4 匹配 RGBA8"）
//       整条删除 —— 那是本次真 bug 的入口。`float4`(16B) 与 `RGBA8`(4B)
//       语义上不是同一个东西，能"凑巧匹配"说明判据不够硬，不是灵活性。
//     - **候选必须唯一**。先把所有候选全收集起来，命中 ≥2 个就硬失败，
//       把每个候选的结构体名与字段序列全部列出来交给调用方报错。
//       绝不取第一个：两个候选都说得通时，唯一的正确做法是人来裁决。
//     - 命中 0 个同样返回 nullptr，由调用方报"找不到结构体"。
//
// 认领不到/认领到多个都硬失败，比"静默按名字认错结构体"有用得多：错认会让
// stride 与 offset 一起漂，而 Vulkan 根本不校验语义。
const CpuVertexStruct* MatchCpuVertexStruct(const std::vector<VertexParam>& params,
                                            const char* declared_cpu_struct,
                                            std::string* error) {
  if (params.empty()) return nullptr;

  auto names_match = [&](const CpuVertexStruct& s) {
    if (s.field_count != params.size()) return false;
    for (unsigned i = 0; i < s.field_count; ++i) {
      if (params[i].name != s.fields[i].shader_name) return false;
    }
    return true;
  };
  auto format_equal = [&](const CpuVertexField& f, const VertexParam& p) {
    // 宽度 0 = 占位输入（该属性在 CPU 结构体里没有字节，例如 pixelRegressionVS
    // 那个只被顶点索引用到的 inNdc）。它没有格式可言，任何声明都配得上 ——
    // 但仍要求名字对得上（由 names_match 保证），并且 ApplyCpuStructWidths
    // 会把它如实压成 0 宽度输出。
    if (f.storage_width == 0u) return true;
    if (f.storage_format == p.vk_format && f.storage_width == p.size_bytes) return true;
    // 归一化压缩：**必须由字段自己显式声明**（NormField），不从名字推断。
    // shader 里声明 float4(16B)、CPU 里存 R8G8B8A8_UNORM(4B) —— 这是合法组合，
    // 但只有在结构体那边写下来才算数。
    if (f.storage_is_normalized && p.vk_format == 109u /*R32G32B32A32_SFLOAT*/) {
      return true;
    }
    return false;
  };
  auto describe = [](const CpuVertexStruct& s) {
    std::string out = s.name;
    out += " = {";
    for (unsigned i = 0; i < s.field_count; ++i) {
      if (i != 0) out += ", ";
      out += s.fields[i].shader_name;
      out += "(fmt=";
      out += std::to_string(s.fields[i].storage_format);
      out += ", width=";
      out += std::to_string(s.fields[i].storage_width);
      out += ")";
    }
    out += "}";
    return out;
  };

  // 一次性收集全部精确候选，不做任何"命中了就收工"的提前返回。
  const CpuVertexStruct* hits[16];
  unsigned hit_count = 0;
  for (const CpuVertexStruct& s : kCpuVertexStructs) {
    if (!names_match(s)) continue;
    bool exact = true;
    for (unsigned i = 0; i < s.field_count; ++i) {
      if (!format_equal(s.fields[i], params[i])) { exact = false; break; }
    }
    if (!exact) continue;
    if (hit_count < sizeof(hits) / sizeof(hits[0])) hits[hit_count] = &s;
    ++hit_count;
  }

  if (hit_count == 0) return nullptr;
  if (hit_count == 1) return hits[0];

  // —— 多个候选：只接受**写下来的**绑定（kEntryCpuStruct），否则硬失败。——
  if (declared_cpu_struct != nullptr && declared_cpu_struct[0] != '\0') {
    for (unsigned i = 0; i < hit_count && i < sizeof(hits) / sizeof(hits[0]); ++i) {
      if (std::strcmp(hits[i]->name, declared_cpu_struct) == 0) {
        // 书面声明与反射一致：声明命中了候选之一，放行。
        return hits[i];
      }
    }
    // 声明了，但那个结构体不在候选里 —— 声明与反射矛盾，同样硬失败：
    // 这时候既不能信声明（它匹配不上），也不能回退去猜候选。
    *error = "kEntryCpuStruct 声明该入口绑定 '" + std::string(declared_cpu_struct) +
             "'，但这份反射匹配到的候选里没有它：\n";
    for (unsigned i = 0; i < hit_count && i < sizeof(hits) / sizeof(hits[0]); ++i) {
      *error += "      - " + describe(*hits[i]) + "\n";
    }
    *error +=
        "  书面声明与反射互相矛盾时不能任选一边：要么改反射（shader 的顶点输入），"
        "要么改 kEntryCpuStruct（C++ 侧真正绑定的结构体），二者必须对上。";
    return nullptr;
  }

  *error = "顶点参数序列 {";
  for (std::size_t i = 0; i < params.size(); ++i) {
    if (i != 0) *error += ", ";
    *error += params[i].name;
    *error += "(fmt=";
    *error += std::to_string(params[i].vk_format);
    *error += ", width=";
    *error += std::to_string(params[i].size_bytes);
    *error += ")";
  }
  *error += "} 同时匹配到 " + std::to_string(hit_count) +
            " 个 CPU 结构体，且该入口没有书面绑定，无法裁决：\n";
  const unsigned shown = hit_count < sizeof(hits) / sizeof(hits[0])
                             ? hit_count
                             : static_cast<unsigned>(sizeof(hits) / sizeof(hits[0]));
  for (unsigned i = 0; i < shown; ++i) {
    *error += "      - " + describe(*hits[i]) + "\n";
  }
  *error +=
      "  两个（或多个）结构体与这份反射都说得通时，取第一个就是**猜**：猜错的"
      "结果是 stride 与各属性 offset 同时漂，而 Vulkan 不校验语义，症状只会是"
      "画面错位（8..14 事故就是这么来的）。请把这份绑定**写下来** ——"
      "在 kEntryCpuStruct 里加一行 (module, entry, cpu_struct)，依据是 C++ 侧"
      "真正绑定的 vb.stride / a.offset 调用点；或改 CPU 结构体字段格式使候选唯一。";
  return nullptr;
}

// 把第 i 个字段放到它在结构体里的真实偏移上，并校验该偏移与"前一字段结束位置
// + 填充"的算术一致 —— 两处写法互相印证，任一处抄错都在这里红。
//
// 为什么偏移不能靠累加：VkVertexInputAttributeDescription::offset 是"该属性在
// 顶点缓冲（= CPU 结构体实例）里的字节偏移"。累加只在"结构体里相邻字段之间没有
// 空洞"时等于它。StrokeVertex 的 color 前面有 8 字节对齐洞，累加得 8、真值是 16，
// GPU 会从 position 尾部当颜色读 —— 逐顶点错位，且 Vulkan 不校验语义。
bool PlaceFieldAtCpuOffset(std::vector<VertexParam>* params, unsigned index,
                           const CpuVertexField& f, std::string* error) {
  if (index >= params->size()) {
    *error = "CPU 结构体字段数超出反射属性数（内部错误）";
    return false;
  }
  VertexParam& p = (*params)[index];
  if (f.storage_offset == kAutoOffset) {
    // 没有显式偏移：沿用"前面的字段排完就是我"（无空洞结构体的情形）。
    // 真正的累加在 FinalizeVertexStreams 里做，这里不动。
    return true;
  }
  // 显式偏移与"前一字段结束 + 填充"必须一致 —— 两处写法互相印证，
  // 任一处把结构体形状抄错，这里就红。注意 storage_padding 是**该字段之后**
  // 到下一字段之前的洞，所以这一项必须在跳过 auto-offset 分支**之后**算。
  if (index > 0) {
    const VertexParam& prev = (*params)[index - 1];
    const unsigned expected = prev.offset + prev.storage_size + prev.storage_padding;
    if (expected != f.storage_offset) {
      *error = "'" + p.name + "' 的显式偏移 " + std::to_string(f.storage_offset) +
               " 与前一字段结束位置 + 填充 = " + std::to_string(expected) +
               " 对不上。偏移与填充是同一条链上的数，抄错一处这里就会红。";
      return false;
    }
  } else if (f.storage_offset != 0u) {
    *error = "首字段 '" + p.name + "' 的偏移必须为 0，声明成了 " +
             std::to_string(f.storage_offset);
    return false;
  }
  p.offset = f.storage_offset;
  p.offset_is_fixed = true;
  return true;
}

// 把反射出的格式宽度换成 CPU 结构体的真实宽度，并逐字段对账。
//
// `entry_symbol` 是入口符号名（`l3SceneVS` / `strokeRibbonVS` …）。它只用来做
// 一件事：当同一份反射同时匹配到多个 CPU 结构体时，按 kEntryCpuStruct 里
// **写下来的**绑定消歧。没有声明就硬失败 —— 见 MatchCpuVertexStruct 的注释。
//
// 对账内容：字段数、字段名序列（由 MatchCpuVertexStruct 保证）、以及每个字段
// "shader 声明类型"与"结构体真实格式"的**标量种类**必须一致 ——
//   float3 ↔ R32G32B32_SFLOAT        种类相同（Float）
//   float4 ↔ R8G8B8A8_UNORM          种类不同（Float vs Unorm），这是**允许**的
//                                    组合：颜色在着色器里按 0..1 用，CPU 里存
//                                     4 字节归一化，这正是需要覆盖宽度的情形
//   float3 ↔ R8G8B8A8_UNORM          分量数都对不上 → 报错
// 宽度不同但标量种类/分量数都对不上时一律报错，绝不"取最小值"糊过去。
bool ApplyCpuStructWidths(std::vector<VertexStream>* streams, const std::string& module,
                          const std::string& entry_symbol, std::string* error) {
  const char* declared = DeclaredCpuStructFor(module, entry_symbol);
  for (VertexStream& stream : *streams) {
    std::sort(stream.params.begin(), stream.params.end(),
              [](const VertexParam& a, const VertexParam& b) { return a.location < b.location; });
    std::string match_error;
    const CpuVertexStruct* cpu = MatchCpuVertexStruct(stream.params, declared, &match_error);
    if (cpu == nullptr) {
      if (!match_error.empty()) {
        // 歧义（多个候选都说得通）—— MatchCpuVertexStruct 已经把候选列全了，
        // 这里只补上"是哪条流"，绝不替人挑一个。
        *error = "顶点流 '" + stream.name + "' 的 " + match_error;
        return false;
      }
      std::string names;
      for (const VertexParam& p : stream.params) {
        if (!names.empty()) names += ", ";
        names += p.name;
      }
      *error = "顶点参数 '" + stream.name + "' 的属性序列 {" + names +
               "} 在 kCpuVertexStructs 里找不到对应的 CPU 结构体。顶点属性的字节"
               "宽度只有 CPU 结构体说得清（shader 声明宽度不等于存储宽度），所以"
               "新增一条顶点流时必须在 kCpuVertexStructs 里补上结构体形状 —— "
               "那是事实来源，不是覆盖表。";
      return false;
    }
    // ★ 结构体一旦认领，字节偏移就**由结构体决定**，不再由"前面属性的宽度累加"决定。
    //
    //   为什么必须这样：Vulkan 顶点属性的 `offset` 语义是"这条属性在顶点缓冲
    //   （= CPU 结构体实例）里的字节偏移"，不是"在 shader 输入声明列表里的位次"。
    //   按宽度累加只在一个前提下等于前者 —— 结构体里每两个相邻字段之间没有空洞。
    //   StrokeVertex 恰好坏了这个前提：
    //       struct StrokeVertex { float position[2]; float _pad[2];
    //                             uint8_t color[4];  float _pad2[3]; };
    //   position 占 0..7，紧跟着 8 字节对齐填充，color 在 **16**。
    //   累加出来的 8 会让 GPU 从 position 的尾部当颜色读（每顶点错位 8 字节，
    //   和 8..14 事故同一类），而 Vulkan 只按 offset 取字节、不校验语义 ——
    //   一条 validation 消息都不会有。
    //
    //   结构体里每个字段"前一个字段结束后到本字段开始"的空洞就是 storage_padding
    //   （kCpuVertexStructs 那边由 offsetof 抄下来的），所以这里是纯算术，
    //   不需要任何新表。逐顶点流的最大 offset+宽度+尾填充 = sizeof(结构体)。

    // —— 第一遍：宽度与填充先落地 ——
    // 偏移必须**用完第一遍的全部宽度**之后才算：offset(i) 是
    // offset(i-1) + width(i-1) + padding(i-1)，三个数都得先是对的。
    // 曾经把偏移与宽度挤在同一遍里，于是算 inColor 的偏移时 inPosition 的
    // storage_padding 还是初值 0，累加得 8 而真值是 16 —— 这次是校验器把它拦住了
    // （校验器是对的），但顺序本身是错的，必须分成两遍。
    bool any_width_changed = false;
    for (unsigned i = 0; i < cpu->field_count; ++i) {
      VertexParam& p = stream.params[i];
      const CpuVertexField& f = cpu->fields[i];
      p.cpu_struct = cpu->name;
      if (f.storage_width == 0) {
        // 0 宽 = 该字段在 CPU 侧没有字节（占位输入，见 kScreenSpacePlaceholderFields）。
        // 生成头会输出 0 宽度，消费侧就不会为它造装配进流。
        p.storage_format = 0;
        p.storage_size = 0;
        p.storage_padding = 0;
        continue;
      }
      const unsigned decl_width = p.size_bytes;
      p.storage_format = f.storage_format;
      p.storage_size = f.storage_width;
      p.storage_padding = f.storage_padding;
      if (decl_width != f.storage_width) {
        any_width_changed = true;
        // 宽度不同只允许一种情形：4 分量 float（声明）↔ 归一化 RGBA8（存储）。
        // 颜色是唯一这么用的字段——着色器里按 0..1 的 vec4 用，CPU 里存 4 字节。
        // 其余任何宽度差异都说明结构体形状写错了，直接报错而不是取最小值糊过去。
        const bool allowed_compression = p.vk_format == 109u /*R32G32B32A32_SFLOAT*/ &&
                                        f.storage_format == 37u /*R8G8B8A8_UNORM*/ &&
                                        f.storage_width == 4u;
        if (!allowed_compression) {
          *error = "顶点参数 '" + stream.name + "' 的字段 '" + p.name + "'：shader 声明宽度 " +
                   std::to_string(decl_width) + " 字节（VkFormat " + std::to_string(p.vk_format) +
                   "），CPU 结构体 " + cpu->name + " 里是 " + std::to_string(f.storage_width) +
                   " 字节（VkFormat " + std::to_string(f.storage_format) +
                   "）。宽度不同只允许 'float4 ↔ 归一化 RGBA8' 这一种压缩，"
                   "其余差异说明结构体形状写错了。";
          return false;
        }
      }
    }
    (void)any_width_changed;

    // —— 第二遍：偏移落地（此时上游的宽度与填充都是定值）——
    for (unsigned i = 0; i < cpu->field_count; ++i) {
      std::string offset_error;
      if (!PlaceFieldAtCpuOffset(&stream.params, i, cpu->fields[i], &offset_error)) {
        *error = "顶点流 '" + stream.name + "' 的字段 '" + stream.params[i].name + "'：" +
                 offset_error;
        return false;
      }
    }
  }
  return true;
}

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

// 定一条属性的存储宽度。调用时机与顺序有关，见 FinalizeVertexStreams 的注释：
// 这里执行时 `storage_format` 还只是"反射格式"的副本，真正的 `[[vk::format]]`
// 覆盖要等 ReconcileVertexLocations 读到 SPIR-V 的 Format 装饰后才落地。
//
// 所以这里只做**能被反射独自判定**的那部分：宽度必须是本项目顶点格式表里
// 认识的一档、且格式与字节宽度自洽。格式与宽度的最终对账在
// ReconcileVertexLocations 里做（那里同时能看到 SPIR-V 的第二个来源）。
bool ValidateAttributeStorage(const VertexParam& p, std::string* error) {
  if (p.vk_format == 0) {
    *error = "顶点属性 '" + p.name + "' 没有可用格式";
    return false;
  }
  if (p.storage_format == 0) {
    *error = "顶点属性 '" + p.name + "' 没有可用存储格式";
    return false;
  }
  const unsigned size = FormatStorageByteSize(p.storage_format);
  if (size == 0) {
    *error = "顶点属性 '" + p.name + "' 的存储格式 " + std::to_string(p.storage_format) +
             " 不在本工具的顶点格式表里（不认识这个格式就无法确认存储宽度）";
    return false;
  }
  if (size != p.storage_size) {
    *error = "顶点属性 '" + p.name + "' 的存储格式宽度 " + std::to_string(size) +
             " 与记录宽度 " + std::to_string(p.storage_size) + " 不一致";
    return false;
  }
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

// 规则 C：从入口点反射顶点输入，**按入口参数分组**，binding/stride 全部由反射推出。
//
// 分组依据：.slang 里顶点输入被拆成多个 struct 参数（`MeshVert v` / `InstAttr i`），
// 一个参数 = 一条 Vulkan 顶点绑定，binding 号 = 参数在入口签名里的序号。
// 反射会保留参数名（`v.inNormal`），这里按参数分组。
// 不再"把所有属性按 location 累加成一条流"—— 那会把实例属性也当逐顶点属性，
// 实例化彻底失效，而且步长对不上任何 C++ 结构体。
//
// ★ 为什么这里不再查任何表
//
//   旧实现把"binding / stride / instanced / 每属性存储格式与偏移"写成一张
//   手写表，按 (入口名, 参数名, 属性序列) 认领。那是 slangc 会重排 location
//   那件事的**下游补丁**：表里的 override 按 location 认领，location 一漂就
//   静默退回反射格式，48B 顶点流的那次错位就是这么来的。
//
//   现在每个量都有一个不用手抄的来源：
//     binding    = 参数序号（入口签名里第几个 varying 参数）
//     instanced  = 产物里该参数是否真的读 InstanceIndex（ProveStreamStepRates）；
//                  这个 Slang 版本没有能给顶点输入声明 step rate 的修饰符，
//                  读实例号是唯一既写得出又证得出的事实（理由见那段注释）
//     stride     = 本流所有属性 offset+存储宽度 的最大值（按 location 升序累加）
//     offset     = 前面属性的存储宽度之和（varying input 没有字节偏移概念）
//     存储格式   = SPIR-V 的 Format 装饰（`[[vk::format]]`）优先，否则反射格式；
//                  这一列的详细理由见上面"顶点存储格式"一节。
//   于是"新增一个流形要同步改工具里的表"这件事**根本不存在了**。
bool ReflectVertexInputShapes(slang::EntryPointReflection* entry,
                              std::vector<VertexStream>* streams, std::string* error) {
  unsigned next_binding = 0;
  for (unsigned i = 0; i < entry->getParameterCount(); ++i) {
    slang::VariableLayoutReflection* var = entry->getParameterByIndex(i);
    if (!var) continue;
    const char* raw = var->getName();
    const std::string param_name = raw ? raw : "";
    std::vector<VertexParam> params;
    if (!CollectVertexAttributes(var, param_name, &params, error)) return false;
    if (params.empty()) continue;   // 非 varying（SV_VertexID 等）的参数

    // ★ instanced 在这里**不下结论**：它由产物的 InstanceIndex 证明得出
    //   （见 ProveStreamStepRates）。原因见那段注释 —— 这个 Slang 版本没有能给
    //   顶点输入声明 step rate 的修饰符，唯一的事实来源就是 "shader 有没有真的
    //   读实例号"。临时按逐顶点填，证明阶段会覆盖。
    const bool instanced = false;

    VertexStream stream;
    stream.name = param_name;
    stream.binding = next_binding++;
    stream.instanced = instanced;
    for (VertexParam& p : params) {
      p.binding = stream.binding;
      p.instanced = instanced;
      ValidateAttributeStorage(p, error);
      if (!error->empty()) return false;
    }
    stream.params = std::move(params);
    streams->push_back(std::move(stream));
  }
  return true;
}

// 把一条流定稿：按 location 排序、累加偏移、算 stride，并做交叉校验。
//
// 调用时机：location 与存储格式都已经是 SPIR-V 真值之后（见 ReconcileVertexLocations）。
// 这里**只做算术与校验**，不认任何表 —— 表的坑见 ReflectVertexInputShapes 的注释。
bool FinalizeVertexStreams(std::vector<VertexStream>* streams, std::string* error) {
  if (streams->empty()) return true;   // 零流是合法形态（几何由注入的序号属性生成）

  for (VertexStream& stream : *streams) {
    // location 是全局编号（实例流可能从 8 开始），但流内必须严格递增：
    // 顶点属性的字节顺序就是 location 顺序，顺序一乱，offset 与字段的对应关系就没了。
    std::sort(stream.params.begin(), stream.params.end(),
              [](const VertexParam& a, const VertexParam& b) { return a.location < b.location; });

    unsigned offset = 0;
    for (VertexParam& p : stream.params) {
      // 结构体里带洞的字段已经由 ApplyCpuStructWidths 钉在真实偏移上
      // （offsetof 抄过来的），这里不能再用累加值把它覆盖掉。
      if (p.offset_is_fixed) {
        offset = p.offset + p.storage_size + p.storage_padding;
        continue;
      }
      p.offset = offset;
      offset = p.offset + p.storage_size + p.storage_padding;
    }
    // stride = 最后一个属性的结尾（含该属性后的填充）。
    //
    // ★ 填充必须算进 stride：填充字节**属于顶点**，是它让下一个字段/下一个顶点
    //   落在对齐边界上。漏掉填充时 stride 会偏小（例如 48 → 36），GPU 从第二个
    //   顶点起每个字段都读在错位的字节上 —— Vulkan 按 stride 算偏移、不校验语义，
    //   一条 validation 消息都没有。填充字节的来源是 CPU 结构体声明
    //   （kCpuVertexStructs 里的 storage_padding，那里用 offsetof/sizeof 写），
    //   不是这里凭空猜的：没有 CPU 结构体的流（注入索引、屏幕空间占位）填充恒为 0。
    stream.stride = offset;
    if (!ValidateStream(stream, error)) return false;
  }

  // 绑定号必须在整条管线里唯一（VkVertexInputBindingDescription 是数组，重复 =
  // 后写的覆盖先写的，驱动不报错）。
  std::set<unsigned> seen;
  for (const VertexStream& s : *streams) {
    if (!seen.insert(s.binding).second) {
      *error = "顶点流 binding " + std::to_string(s.binding) + " 重复";
      return false;
    }
  }
  std::sort(streams->begin(), streams->end(),
            [](const VertexStream& a, const VertexStream& b) { return a.binding < b.binding; });
  return true;
}

// 绝对位置断言：把「流从第几个 location 开始」钉成可判定的等式。
//
// ★ 为什么需要它（它挡的是哪一类事故）
//
//   上面的校验都只保证**相对**自洽：流内 location 递增、属性不重叠、stride 覆盖
//   到最后一个属性。这些条件在「整条流整体平移」时**全部仍然成立** ——
//   而整体平移恰恰是最容易发生、也最难从画面上倒推的故障：
//
//     l3SceneVS(MeshVert v, InstAttr i) 声明时写的是 0..3 + 4..10，
//     slangc 按参数顺序累积，产物实际是 0..3 + **8..14**。
//     引擎若按 4..10 填实例数据，shader 读 8..14 → model 矩阵是邻位垃圾 →
//     所有顶点被投影到画面外 → **空图**。管线创建成功、提交成功、验证层一句话
//     都不报（偏移合法，只是语义错位）。
//
//   相对校验对此完全无感：实例流内部依然是连续的 7 个属性，stride 也依然
//   覆盖得下 —— 只是它落在了错误的位置。所以必须有一条**绝对**的约束。
//
// ★ 断言的两条等式（以及它们为什么成立）
//
//   A. 逐顶点流的起点 == 0
//      Vulkan 里顶点属性由 (binding, location) 定位，location 是 shader 声明的
//      编号，与「第几条流」无关。但本项目的约定是：**第一个 varying 参数承载
//      几何数据（位置/法线…），它必须从 location 0 开始**。否则顶点缓冲按
//      offset 0 喂数据，而 shader 从 location N 读，第一个属性就错位。
//      这不是「编译器恰好这样做」的经验规则，是本工程的契约（见
//      shaders/CONVENTIONS.md）。
//
//   B. 逐实例流起点 == 「顶点流属性个数」+ 「slangc 累积重排的位移量」
//
//      ⚠️ 这里有一条**实测纠正**，必须写清楚，否则下一个人会照着直觉把等式
//         写成「实例流起点 == 顶点流属性个数」那条错的：
//
//        直觉版本：l3SceneVS 顶点流 4 个属性 → 实例流从 location 4 开始。
//        产物事实：实例流从 location **8** 开始（0..3 + 8..14）。
//
//      为什么是 8：slangc 编多参数 vertex entry 时，按「该参数之前所有参数的
//      字段数」**累加**基址，而不是接着上一个参数的末尾。`MeshVert v` 有 4 个
//      字段 → `InstAttr i` 的基址被推到 4，而源码里 `[[vk::location(4)]]` 起的
//      声明值再加 4，于是 7 个字段整体落到 8..14。位移量 = 前面参数字段数，
//      **不是常量**。
//
//      所以「起点 == 顶点属性个数」在那次事故里恰好是把**错的**值当成对的：
//      引擎若真按 4 填实例数据、shader 读 8..14，就是"模型矩阵读到邻位垃圾、
//      所有顶点投影到画面外、空图且零报错"。
//
//      真正成立的是**相对关系**：实例流起点 ≥ 顶点流属性个数（它只会被往后推，
//      不会被往前挪），且两者之间不允许有**别的流**占用。等式 A（顶点流从 0
//      开始）+ 流间不重叠 + 起点 ≥ 顶点属性个数，三条合起来才能同时挡住
//      "整体前移（喂错位置）"与"整体后移（读到未定义的洞）"两个方向。
//
//      ★ 第二条纠正（变异实测，三次才定稿）：下界「起点 ≥ 顶点属性个数」是**假门**，
//        而「首尾相接 == 顶点流末位 + 1」会**把正确产物判红**。
//
//          · 下界版：把产物起点人为 8 → 4（正是那次事故的形态），判据 `4 < 4` 为
//            false，照旧通过 —— 4..7 这一整段"整体前移"全部溜得过去。
//          · 首尾相接版：产物末位是 3、+1 = 4，而真实起点是 8 → 正确产物被误杀。
//            中间 4..7 那道缝是 slangc 累积行为的确定性结果，不是错误。
//
//      最终等式（见函数体 ④）把 slangc 的累积位移算进去：
//        实例流起点 == 顶点流末位 + 1 + 该参数的累积位移
//      位移由 ReconcileVertexLocations 用「SPIR-V 产物 location − 反射声明
//      location」实测得出（本项目 l3SceneVS 为 4），不是我手填的常量：
//        8 == 3 + 1 + 4 ✓    4 == 3 + 1 + 4 ✗    9 == 3 + 1 + 4 ✗
//      这才是有判别力、且不会误杀正确产物的判据。
bool AssertAbsoluteStreamPositions(const std::string& entry_name, const std::string& rel_path,
                                   std::vector<VertexStream>* streams,
                                   const std::map<std::string, unsigned>& param_shift,
                                   std::string* error) {
  if (streams->size() < 2) return true;   // 零流/单流：没有实例流位置可言

  // 已经按 binding 排好，binding = 参数序号，所以 [0] 就是第一个 varying 参数。
  const VertexStream& vstream = (*streams)[0];
  unsigned vertex_attr_count = 0;
  unsigned instanced_count = 0;
  unsigned instanced_start = 0;
  unsigned vertex_start = 0;
  unsigned vertex_last_loc = 0;
  for (size_t s = 0; s < streams->size(); ++s) {
    const VertexStream& st = (*streams)[s];
    if (!st.instanced) {
      vertex_attr_count += static_cast<unsigned>(st.params.size());   // 属性个数，不是流数
      // 流内已按 location 升序排过（见 FinalizeVertexStreams），back() 就是最大 location。
      if (!st.params.empty() && st.params.back().location > vertex_last_loc) {
        vertex_last_loc = st.params.back().location;
      }
      continue;
    }
    ++instanced_count;
    // 流内已按 location 升序，front() 就是该流的最小 location = 它的起点。
    instanced_start = st.params.empty() ? 0u : st.params.front().location;
  }
  if (!vstream.params.empty()) vertex_start = vstream.params.front().location;

  if (vstream.instanced) {
    *error = "入口 '" + entry_name + "'（" + rel_path + "）的第一个顶点参数 '" + vstream.name +
             "' 被判定为逐实例流。逐实例数据不能承担顶点坐标（顶点位置无从取值），"
             "第一个 varying 参数必须是逐顶点几何数据。";
    return false;
  }
  // ---- 等式 A：逐顶点流必须从 location 0 开始 ----
  if (vertex_start != 0u) {
    *error = "入口 '" + entry_name + "'（" + rel_path + "）的逐顶点流 '" + vstream.name +
             "' 起点是 location " + std::to_string(vertex_start) +
             "，但绝对位置契约要求从 0 开始。顶点缓冲按 offset 0 喂第一个属性，"
             "shader 从 location " + std::to_string(vertex_start) +
             " 读 → 第一个属性就错位，而 Vulkan 不校验语义、一条消息都不报。";
    return false;
  }
  if (instanced_count > 1) {
    *error = "入口 '" + entry_name + "'（" + rel_path + "）有 " +
             std::to_string(instanced_count) +
             " 条逐实例流，但绝对位置断言只定义了「一条实例流紧接顶点流之后」这一种形态。"
             "新增实例流时必须先重新论证位置契约，不能放宽断言糊过去。";
    return false;
  }
  // ---- 等式 B：实例流起点 == 顶点流末位后紧跟「累积基址位移」 ----
  //
  // ★ 这个判据是三次变异实测逼出来的，写下推导过程，别再走回头路：
  //
  //   事实（产物 + 源码对照，见 shaders/slang/common/types.slang）：
  //     MeshVert 声明 location 0..3（4 个字段）
  //     InstAttr 声明 location 4..10（7 个字段）
  //     产物     顶点 0..3，实例 **8..14**
  //
  //   ① 直觉版「实例流起点 == 顶点属性个数 == 4」——**错的**，且错得最危险：
  //      它把事故值当成了正确值（引擎按 4 填、shader 读 8..14 → 空图零报错）。
  //
  //   ② 下界版 `>= 顶点属性个数` —— 变异实测（起点 8 → 4）**没红**：4 < 4 为
  //      false，照旧通过。4..7 整段错位全溜过去，是个假门。
  //
  //   ③ 相等版 `== 顶点流末位 + 1`（首尾相接）—— **把正确的产物判红了**：
  //      末位 3，+1 = 4，真实起点 8。说明中间 4..7 那道缝是 slangc 的确定性
  //      行为，不是错误，"首尾相接"不是契约。
  //
  //   ④ 现在这条：起点 == 顶点流末位 + 1 + **参数累积位移**。
  //      位移来自 ReconcileVertexLocations 用「SPIR-V 产物 location − 反射声明
  //      location」实测出来、并已校验过"同一参数内所有字段偏移一致"的那个值
  //      （base_of_param）。它不是你我能手填的常量：产物变了它就跟着变，
  //      所以这条等式对"整体前移/后移"有真正的判别力。
  //
  //      8 == 3 + 1 + 4 ✓（正确产物通过）
  //      4 == 3 + 1 + 4 ✗（起点被前移 4 → 报错，正是那次事故的形态）
  //      9 == 3 + 1 + 4 ✗（起点被后移 1 → 报错，读到未定义内容）
  {
    unsigned inst_param_shift = 0;
    bool shift_known = true;
    for (const VertexStream& st : *streams) {
      if (!st.instanced) continue;
      const auto it = param_shift.find(st.name);
      if (it == param_shift.end()) {
        shift_known = false;
        break;
      }
      inst_param_shift = it->second;
    }
    if (instanced_count == 1 && shift_known) {
      const unsigned expected_start = vertex_last_loc + 1u + inst_param_shift;
      if (instanced_start != expected_start) {
        std::string actual;
        for (const VertexStream& st : *streams) {
          if (st.params.empty()) continue;
          actual += "\n    流 binding=" + std::to_string(st.binding) + "（参数 '" + st.name +
                    "'，" + (st.instanced ? "逐实例" : "逐顶点") + "）覆盖 location " +
                    std::to_string(st.params.front().location) + ".." +
                    std::to_string(st.params.back().location) + "，" +
                    std::to_string(st.params.size()) + " 个属性";
        }
        *error =
            "入口 '" + entry_name + "'（" + rel_path + "）的逐实例流从 location " +
            std::to_string(instanced_start) + " 开始，但按产物的绝对位置契约应当是 " +
            std::to_string(expected_start) + "（顶点流末位 " + std::to_string(vertex_last_loc) +
            " + 1 + 该参数的累积位移 " + std::to_string(inst_param_shift) + "）。" + actual +
            "\n  这条断言防的是「整条流被整体前移/后移」：相对校验（流内 location 递增、"
            "属性不重叠、stride 覆盖得住）在整体平移时**全部仍然成立**，而症状是实例数据"
            "整体错位（模型矩阵读到邻位垃圾 → 所有顶点投影到画面外 → 空图且零报错）。"
            "\n  ⚠ 别把它简化成「实例流起点 == 顶点属性个数」：那条会把 8 误判成 4，"
            "正是历史事故里写错的判据；也别简化成「>= 属性个数」的下界 —— 实测 8→4 时"
            "4 < 4 为 false，照旧通过，是个假门。";
        return false;
      }
    }
  }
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
// BuiltIn = 30（与 Location 同值，是两个不同的装饰编号空间里的巧合，别合并）。
// 只关心 BuiltIn 42 = InstanceIndex：它是"这条顶点流是逐实例的"在产物里的唯一凭证，
// 见 ProveStreamStepRates。
constexpr unsigned kDecorationBuiltIn = 30u;
constexpr unsigned kDecorationBuiltInInstanceIndex = 42u;
// Format = 571。Slang 把 `[[vk::format("r8g8b8a8_unorm")]]` 落成这个装饰，
// 数值就是 Vulkan 的 VkFormat（37 = R8G8B8A8_UNORM）。
// 它是**顶点输入的存储格式**这个事实在产物里的唯一凭证 —— 反射给的是 shader
// 声明类型推出来的格式（float4 → 109），声明与存储不同时只有它能说清楚。
constexpr unsigned kDecorationFormat = 571u;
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
  // 变量 id → Format 装饰值（= VkFormat 数值）。只有写了 `[[vk::format(...)]]`
  // 的输入变量才有；没有就是"存储格式 == 声明类型推出来的格式"。
  std::map<unsigned, unsigned> decor_format;
  // 变量 id → BuiltIn 装饰值（30 = DecorationBuiltIn）
  std::map<unsigned, unsigned> decor_builtin;
  // struct 类型 id → {成员下标 → BuiltIn 值}（HLSL 风格的系统值成员）
  std::map<unsigned, std::map<unsigned, unsigned>> member_builtin;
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
          } else if (ops[1] == spv::kDecorationFormat && n >= 3) {
            // Format 装饰只出现在 OpVariable（顶点输入）或 struct 成员上。
            // 本项目只给变量写 [[vk::format]]，所以按变量 id 记。
            out->decor_format[ops[0]] = ops[2];
          } else if (ops[1] == spv::kDecorationBuiltIn && n >= 3) {
            out->decor_builtin[ops[0]] = ops[2];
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
        } else if (n >= 4 && ops[2] == spv::kDecorationBuiltIn) {
          out->member_builtin[ops[0]][ops[1]] = ops[3];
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

// 一个入口在 SPIR-V 里的顶点输入：(参数名, 字段名, location, 存储格式)。
struct SpirvInputLocation {
  std::string param;    // "v" / "i"（OpName 里第一个 '.' 之前的部分）
  std::string field;    // "inNormal"（'.' 之后的部分）
  unsigned location = 0;
  // Format 装饰值（= VkFormat 数值）。0 = 该输入没有 `[[vk::format]]`，
  // 也就是"存储格式 == 由声明类型推出来的格式"。
  unsigned storage_format = 0;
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
    const auto fmt = mod.decor_format.find(id);
    if (fmt != mod.decor_format.end()) loc.storage_format = fmt->second;
    out->push_back(loc);
  }
  return true;
}

// ---------------------------------------------------------------- 实例数据的产物证明
//
// ★ 为什么要额外证明一次"这条流真的是逐实例的"
//
//   binding / stride / offset / 存储格式 都能从反射与 SPIR-V 直接读出来，唯独
//   **"这条流每实例步进一次"是 CPU 侧喂数据的方式**（VkVertexInputBindingDescription
//   的 inputRate = INSTANCE），顶点装配器根本看不见它 —— 同一个顶点缓冲，按
//   INSTANCE 读还是按 VERTEX 读，产出的 SPIR-V 一个字都不差。
//
//   2026-11-14 的事故恰好落在这里：shader 把 inModel0 等当成逐实例属性读，
//   引擎却把它当逐顶点属性喂 —— 一个实例的模型矩阵被当成"每个顶点一份"，
//   所有顶点读到同一个矩阵的垃圾列，画面全空、零报错。
//   那次靠人把手写表按入口名绑死来兜（"overlay 与 stroke 声明逐字相同，
//   只能按入口区分"）—— 那不是事实来源，只是补丁。
//
// ★ 那"声明"写在哪？（这条是本工具能不用表的前提，必须先说清楚）
//
//   本来最自然的位置是 shader 里的一条修饰符。实测（slangc 2026.13.1）**没有**：
//     · `SlangModifierID` 只有 shared / no_diff / static / const / export /
//       extern / differentiable / mutating / in / out / inout —— **没有 Instance**，
//       所以 `var->findModifier(...)` 这条路不存在；
//     · `[instance(N)]` 属性确实存在，但它只接受在全局变量上（资源绑定用），
//       写在入口参数或 struct 字段上都是 E31002 invalid attribute placement；
//     · `[[vk::perInstance]]` 不存在（E31000 unknown attribute）；
//     · 把顶点输入写成模块级全局变量也不行：Slang 会把它收进 GlobalParams
//       常量块（实测 OpDecorate %globalParams Binding 0），根本不是 Input 存储类。
//
//   能写、且编译器会真的按它取值的东西只剩一件：**SV_InstanceID /
//   gl_InstanceIndex**。这也正是 Vulkan 规范要求逐实例数据必须做的事
//   （没有实例号，shader 无法区分实例）。所以判据就落在产物里：
//
//     · 逐实例流（反射出的入口参数）→ 该参数在产物里必须真的读 InstanceIndex；
//     · 逐顶点流 → 不该读。
//   两者互斥，且**两句话都能被 SPIR-V 证实或证伪**，不需要任何表参与。
//
//   为什么不能只凭"参数排第 2 个就是实例流"（位置约定）：那又是一条手写规则，
//   而且它证不出"shader 真的按实例取值"。位置约定的失效方式与旧表一模一样 ——
//   静默（参数顺序一换就全错，没人报错）。
//
//   SPIR-V 里的判据（30 = DecorationBuiltIn，42 = InstanceIndex）：
//     变量本身被装饰，或它的 struct 类型成员被 OpMemberDecorate 装饰。
//   这两条合起来覆盖 HLSL 风格（`uint i : SV_InstanceID`）与 GLSL 风格
//   （`gl_InstanceIndex`）。常量见 namespace spv。
bool SpirvReadsInstanceIndex(const SpirvModule& mod, unsigned var_id) {
  const auto dec = mod.decor_builtin.find(var_id);
  if (dec != mod.decor_builtin.end() && dec->second == spv::kDecorationBuiltInInstanceIndex) {
    return true;
  }
  const auto var = mod.defs.find(var_id);
  if (var == mod.defs.end() || var->second.first != spv::kOpVariable) return false;
  // OpVariable <result type> <result id> <storage class>：result type = ops[0]
  if (var->second.second.empty()) return false;
  const unsigned type_id = var->second.second[0];
  const auto members = mod.member_builtin.find(type_id);
  if (members == mod.member_builtin.end()) return false;
  for (const auto& kv : members->second) {
    if (kv.second == spv::kDecorationBuiltInInstanceIndex) return true;
  }
  return false;
}

// 证明（或否证）每条流的 step rate 与产物**不矛盾**。
//
// ★ 这个证明能说什么、不能说什么（边界必须写清楚，否则就成了假绿）
//
//   能证明（产物直接给出）：
//     · 某条流读了 InstanceIndex → 它**一定**是逐实例的。
//       逐顶点的数据读实例号毫无意义（同一个实例的所有顶点会拿到同一个值），
//       那说明作者本来就要按实例取值 —— 它必须是 INPUT_RATE_INSTANCE。
//     · 两条流都读 InstanceIndex → 与"本项目只有一条实例流"的约定冲突，报错。
//
//   不能证明（产物里根本没有这个信息）：
//     · "逐实例流没有读 InstanceIndex"。Vulkan 允许逐实例缓冲里的数据被
//       **每个顶点**读取 —— 一个实例的模型矩阵，它的 4 个顶点都读同一份，
//       这正是本项目 l3SceneVS/pbrSceneVS 的形态（它们只读 i.inModel0..3，
//       从不读实例号；每实例一次步进是 CPU 侧 inputRate 决定的）。
//       所以"没读实例号"**不能**推出"这条流是逐顶点的"，也不能据此报错 ——
//       报了就是把正确管线挡在门外（实测：l3SceneVS 就被这条误判过）。
//
//   于是这里做成**不对称**的：
//     读了实例号 → 必须是逐实例流（否则报错，产物证伪了声明）；
//     没读实例号 → 无法证明也无法否证，交给下面的"位置"去定，并且**不报错**。
//
//   位置在这里的作用被压缩到最小：一个入口最多只有一条逐实例流，而逐实例流
//   不可能是第一个 varying 参数（第一个参数一定是逐顶点的位置/法线等几何数据，
//   实例数据不可能承担顶点坐标）。所以：
//     第一个 varying 参数 = 逐顶点（永久）；
//     其余参数 = 逐实例**仅当**它们其中之一读了 InstanceIndex，
//                或它们恰好只有一个（那就是实例数据的位置）。
//   这不是"手写表"：表是"入口名 → 一组固定数值"，改 shader 就要改表；
//   这里是"从参数签名与产物推出的结论"，加 shader 自动成立。
bool ProveStreamStepRates(const SpirvModule& mod, const std::string& entry_name,
                          const std::string& rel_path, std::vector<VertexStream>* streams,
                          std::string* error) {
  if (streams->empty()) return true;   // 零流：没有实例化可言

  const auto ep = mod.entry_funcs.find(entry_name);
  if (ep == mod.entry_funcs.end()) {
    *error = "SPIR-V 里找不到入口点 '" + entry_name + "'（" + rel_path + "）";
    return false;
  }
  std::set<unsigned> seen_funcs, ids;
  CollectReachable(mod, ep->second, &seen_funcs, &ids);

  // 产物里读 InstanceIndex 的那些输入变量，按 OpName 的 `参数名.字段名` 前缀
  // 归属到入口参数。Slang 给顶点输入起的名字就是 `<参数名>.<字段名>`，
  // 而 `gl_InstanceIndex` 这种内建没有 '.' —— 它不属于任何参数，正好被排除。
  std::set<std::string> streams_reading_instance_index;
  for (const auto& kv : mod.names) {
    const unsigned id = kv.first;
    if (!ids.count(id)) continue;
    const auto sc = mod.var_storage.find(id);
    if (sc == mod.var_storage.end() || sc->second != spv::kStorageClassInput) continue;
    const std::string& full = kv.second;
    const size_t dot = full.find('.');
    if (dot == std::string::npos || dot == 0) continue;
    if (!SpirvReadsInstanceIndex(mod, id)) continue;
    streams_reading_instance_index.insert(full.substr(0, dot));
  }

  // streams 已经按 binding 排好；binding = 参数序号，所以第一个就是入口的
  // 第一个 varying 参数（逐顶点几何，见上面的论证）。
  const size_t first = 0;
  for (size_t s = 1; s < streams->size(); ++s) {
    VertexStream& stream = (*streams)[s];
    // 读了实例号 → 铁定逐实例；没读 → 无法证明，按位置约定当实例流。
    stream.instanced = true;
  }
  (*streams)[first].instanced = false;

  // 第一条流读了实例号 → 产物证伪了"逐顶点"这个位置约定，报错。
  if (streams_reading_instance_index.count((*streams)[first].name) != 0) {
    *error = "入口 '" + entry_name + "'（" + rel_path + "）的第一个顶点参数 '" +
             (*streams)[first].name +
             "' 在产物里读了 InstanceIndex，说明它取的是逐实例数据，但它被当成逐顶点流"
             "（binding 0，inputRate = VERTEX）。逐实例数据必须放在第一个参数之后的参数里 ——"
             "否则顶点坐标无从取值。请调整入口签名。";
    return false;
  }
  if (streams_reading_instance_index.size() > 1) {
    *error = "入口 '" + entry_name + "'（" + rel_path + "）有 " +
             std::to_string(streams_reading_instance_index.size()) +
             " 组顶点输入在产物里读了 InstanceIndex。每条流 = 一个 VkVertexInputBinding，"
             "本项目只有一条逐实例流，请确认 shader 参数划分。";
    return false;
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
//
// ★ 存储宽度**不在这里校正**。本来想读 SPIR-V 的 Format 装饰（`[[vk::format]]`
//   → 装饰 571）来让 shader 自己声明 inColor 是 ubyte4，但实测这个版本的 Slang
//   不产生这条装饰（结论与探针记录见上面"顶点流的分组与宽度"一节）。
//   所以工具的立场是：**如实输出反射宽度**，一个字节都不猜、不补、不覆盖。
//   "声明宽度 != CPU 存储宽度"这种落差由 L1 的 validate_vertex_layout 与数据
//   生产者的结构体对账 —— 那是同一份字节的两端，不是两份手抄的说明书。
bool ReconcileVertexLocations(const SpirvModule& mod, const std::string& entry_name,
                              const std::string& rel_path, std::vector<VertexStream>* streams,
                              std::map<std::string, unsigned>* param_shift, std::string* error) {
  std::vector<SpirvInputLocation> spirv_locs;
  if (!CollectSpirvInputLocations(mod, entry_name, &spirv_locs, error)) return false;

  // (参数名, 字段名) → location
  std::map<std::pair<std::string, std::string>, unsigned> spirv_by_name;
  // (参数名, 字段名) → Format 装饰值（0 = 没写 [[vk::format]]）
  std::map<std::pair<std::string, std::string>, unsigned> spirv_format;
  for (const SpirvInputLocation& l : spirv_locs) {
    const auto key = std::make_pair(l.param, l.field);
    spirv_by_name[key] = l.location;
    spirv_format[key] = l.storage_format;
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
        // ★ 这里**不是**工具漏读，而是这个版本 Slang 的既定行为：无人读取的顶点
        //   输入会被优化掉，产物里根本没有。
        //
        //   实测（.probe-tmp/probe.cpp，同一份 debug.slang，只改 cubeVS 的 body）：
        //     · `output.vColor = v.inColor.rgb;`          → 产物里只有 location 0/1/2，
        //                                                   `v.inUv` 一条 OpName 都没有；
        //     · `... + float3(v.inUv, 1.0)`               → 立刻出现
        //                                                   `OpName %v_inUv "v.inUv"` +
        //                                                   `OpDecorate ... Location 3`。
        //     乘 0 也算"没读"（常量折叠后照样消失）。
        //
        //   这条行为对"反射生成契约"是**决定性**的，所以必须在这里 fail-loud 而不是
        //   自作聪明地补一条：顶点布局是管线级契约，不是"这个入口恰好读了什么"。
        //   一旦允许缺项，cube 管线的 stride 会变成 40、模型管线是 48，两条管线
        //   共用同一份 48 字节顶点缓冲 —— 从第二个顶点起全错位，而 Vulkan 零报错。
        //   （旧的手写表恰恰是这么"兜住"的：它替 shader 声明了它没用到的属性，
        //     于是这个缺口从来没被发现过。）
        //
        //   正确写法是在 shader 里真的消费该属性（本例：cube.frag 不读 uv，
        //   但顶点契约要求它存在，`inColor.rgb + float3(inUv, 1.0)` 之类一行即可）。
        *error = "顶点输入 location 对账失败 " + rel_path + " entry='" + entry_name +
                 "'：反射里的 '" + p.stream_name + "." + p.name +
                 "' 在 SPIR-V 产物里不存在 —— 这个顶点输入没有被 shader 读取，"
                 "被 Slang 优化掉了（实测：无人读取的 varying input 不产生 OpVariable）。"
                 "顶点布局是管线级契约，缺项会让 stride 与共用同一份顶点缓冲的其它管线"
                 "错位，且 Vulkan 不报错。请在 shader 里真正消费该属性后重新烘焙。";
        return false;
      }
      matched.insert(key);

      // ---- 存储格式
      //
      // ★ 这里**曾经**想读 SPIR-V 的 Format 装饰（`[[vk::format]]` → 装饰 571）
      //   来定存储宽度，让 shader 自己声明 inColor 是 ubyte4。实测这个版本的
      //   Slang 根本不产生 Format 装饰（探针结论见上面"顶点流的分组与宽度"一节），
      //   所以这条路被删掉了，不留半截 —— 留一个"读不到就退回反射值"的分支，
      //   等于让人以为写了 `[[vk::format]]` 有用。
      //
      //   现在的分工：工具如实输出反射宽度（=声明宽度），真正的字节宽度由
      //   数据生产者（CPU 结构体）承担，两侧在 L1 的 validate_vertex_layout
      //   逐字段对账。见"顶点流的分组与宽度"一节。
      if (p.vk_format == 0) {
        *error = "顶点输入 '" + p.stream_name + "." + p.name + "' 在 " + rel_path + " entry='" +
                 entry_name + "' 上没有可用的格式";
        return false;
      }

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

  // ★ 这里**没有**"改完 location 再重新认一遍覆盖表"这一步了。
  //   存储格式只来自 shader 自己的 `[[vk::format]]`（见上面 ReflectVertexInputShapes
  //   与上面函数头注释），而 Format 装饰与 location 是两件互不影响的事实 ——
  //   location 被 slangc 整体后移，存储格式不会跟着变。旧实现里那张按 location
  //   认领的覆盖表正因为"先改 location 再认表"而埋了一个静默失败点。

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
  if (param_shift != nullptr) *param_shift = base_of_param;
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
        // 成员表：顶层成员的 name / offset / size。嵌套结构体只记顶层一项
        // （对账也按顶层做；要逐层展开是另一件事，不在这里糊）。
        for (unsigned f = 0; f < block->getFieldCount(); ++f) {
          slang::VariableLayoutReflection* field = block->getFieldByIndex(f);
          if (field == nullptr) continue;
          UniformField uf;
          uf.name = field->getName() != nullptr ? field->getName() : "?";
          uf.offset = static_cast<unsigned>(
              field->getOffset(slang::ParameterCategory::Uniform));
          uf.size_bytes = static_cast<unsigned>(field->getTypeLayout()->getSize());
          b.uniform_fields.push_back(uf);
        }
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
    // ★ 这里只拿到"候选流"：location 还是源级值、存储格式还是反射值。
    //   真正的定稿要等下面的 SPIR-V 对账（ReconcileVertexLocations +
    //   FinalizeVertexStreams + ProveStreamStepRates）。**没有**任何表要在这里认领。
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

    // ★ 顶点输入的五件事全部落定，顺序不能反：
    //   1) ReconcileVertexLocations —— 用 SPIR-V 的真 location 与 Format 装饰校正
    //      （slangc 会按累积规则改写多参数入口的 location，详见其顶部实测记录）；
    //   2) ApplyCpuStructWidths    —— 把"反射声明宽度"换成"CPU 结构体真实宽度"，
    //      并逐字段对账（shader 声明 float4 ≠ 存储 4 字节，见 kCpuVertexStructs）；
    //   3) FinalizeVertexStreams   —— 有了真 location 与真存储宽度，才能按序累加
    //      offset、算 stride（位置决定字节顺序，顺序错了 offset 就没意义）；
    //   4) ProveStreamStepRates    —— 用产物的 BuiltIn InstanceIndex 证明逐实例判定；
    //   5) AssertAbsoluteStreamPositions —— 步长判定出来之后，才能断言"逐顶点流起点
    //      == 0、逐实例流起点 == 顶点流末位 + 1 + 累积位移"。必须排在 4) 之后：那一步
    //      才把 instanced 标志定下来，排在前面会读到临时值；位移来自 1)。
    if (req.stage == SLANG_STAGE_VERTEX) {
      // 参数累积位移（slangc 把参数按"前面参数的字段数"整体后推的量），由
      // ReconcileVertexLocations 实测得出，供最后的绝对位置断言使用。
      std::map<std::string, unsigned> param_shift;
      if (!ReconcileVertexLocations(spirv_mod, req.entry, req.rel_path, &out->streams,
                                    &param_shift, error)) {
        return false;
      }
      // kEntryCpuStruct 的 module 列写成不带扩展名的模块名（"overlay"），
      // 而 module_name 是 loadModuleFromSourceString 用的文件名（"overlay.slang"），
      // 这里剥掉 .slang 再查表，保证两边用的是同一把键。
      std::string module_key = module_name;
      if (module_key.size() > 6 && module_key.compare(module_key.size() - 6, 6, ".slang") == 0) {
        module_key.resize(module_key.size() - 6);
      }
      if (!ApplyCpuStructWidths(&out->streams, module_key, req.entry, error)) {
        *error = *error + "（" + req.rel_path + "）";
        return false;
      }
      if (!FinalizeVertexStreams(&out->streams, error)) {
        *error = *error + "（" + req.rel_path + "）";
        return false;
      }
      if (!ProveStreamStepRates(spirv_mod, req.entry, req.rel_path, &out->streams, error)) {
        return false;
      }
      if (!AssertAbsoluteStreamPositions(req.entry, req.rel_path, &out->streams, param_shift,
                                         error)) {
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
  // （`SV_VertexID` 会引入 `OpCapability DrawParameters`，部分驱动直接报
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
      "// 1) 顶点属性的 offset 是**按 location 升序累加**出来的（varying input 没有",
      "//    字节偏移概念），累加用的是**存储宽度 + 该属性后的填充**（见第 2 条），",
      "//    所以 stride = Σ(size + padding) 就是 CPU 结构体的 sizeof。",
      "//    填充字节属于顶点的一部分：漏掉它 stride 会偏小（48 → 36），GPU 从第二个",
      "//    顶点起每个字段都读在错位的字节上，而 Vulkan 不校验语义、一条消息都没有。",
      "//    它与某个 C++ 结构体是否一致，仍必须由 validate_vertex_layout 逐字段对账 ——",
      "//    不能假设\"反射出的 stride 就是 sizeof\"。",
      "// 2) 属性的 format/宽度是**存储**格式，不是反射类型：`MeshVert.inColor` 声明成",
      "//    float4，但 shader 上写了 [[vk::format(\"r8g8b8a8_unorm\")]]，产物里的 Format",
      "//    装饰（SPIR-V 571）说装配器按 4 字节读。头里写的就是产物值。差值在哪条",
      "//    属性上、来自哪条 [[vk::format]]，都在行尾注释里。工具里不再有任何覆盖表。",
      "// 2) 属性在几条流里、哪条流逐实例，同样来自产物：流 = 入口的一个 struct 参数",
      "//    （binding 号 = 参数序号），逐实例 = 源码的 [instance] 修饰符，并且必须",
      "//    被产物证明（该流真的读了 BuiltIn InstanceIndex = 42），否则构建期报错。",
      "// 3) 描述符数组**不展开**：`SamplerCube uPrefiltered[5]` 反射出来就是",
      "//    \"binding 1 上有一个 count=5 的数组\"。展开成 5 个独立 binding 是消费侧的",
      "//    裁定（L1 的 DescriptorSlot 没有数组概念），不是反射的事实。",
      "// 4) 零流 / 零描述符是**合法且有意义**的形态（几何由 SV_VertexID 程序化生成）。",
      "//    用 nullptr + 0 表达，与\"忘了写\"区分开。",
      "// 5) push constant 的 size 是反射出的块大小；成员偏移给出来，是为了让 C++ 侧的",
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
      "  std::uint32_t location;   // 顶点属性 location（SPIR-V 产物里的真值）",
      "  std::uint32_t vk_format;  // **存储**格式：来自 CPU 结构体该字段的真实格式"
      "（0 = 该属性在 CPU 侧没有字节）",
      "  std::uint32_t offset;     // 在顶点里的字节偏移（含前面属性之后的填充）",
      "  std::uint32_t size;       // 该属性的**存储**字节宽度",
      "  std::uint32_t padding;    // 该属性之后、下一个属性/下一个顶点之前的填充字节数",
      "};",
      "",
      "struct VertexStream {",
      "  std::uint32_t binding;",
      "  std::uint32_t stride;  // 顶点步长 = Σ(属性 size + padding)，即 CPU 结构体的 sizeof",
      "  bool instanced;        // 逐实例（step rate = instance）",
      "  const VertexAttribute* attributes;",
      "  std::uint32_t attribute_count;",
      "  const char* cpu_struct;  // 这条流描述的 CPU 结构体名（宽度与填充的事实来源）",
      "};",
      "",
      "struct UniformField {",
      "  const char* name;   // UNIFORM_BUFFER 的成员名（Slang 反射）",
      "  std::uint32_t offset;  // 块内字节偏移（std140）",
      "  std::uint32_t size;    // 成员字节宽度",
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
      "  const UniformField* uniform_fields;  // UNIFORM_BUFFER 的成员表；其它类型为 nullptr",
      "  std::uint32_t uniform_field_count;",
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
        // 每条流标注它描述的 CPU 结构体：这是"宽度从哪来"的可读凭证，
        // 也是消费侧 validate_vertex_layout 要拿来对账的那一侧的名字。
        const char* cpu_name = st.params.empty() ? nullptr : st.params[0].cpu_struct;
        t += "// 顶点流 " + std::to_string(st.binding) + "：stride = " +
             std::to_string(st.stride) + " 字节" + (st.instanced ? "（逐实例）" : "") +
             (cpu_name == nullptr ? std::string() : std::string("，CPU 侧 ") + cpu_name) + "\n";
        t += "inline constexpr VertexAttribute k" + id + "Stream" + std::to_string(s) +
             "Attributes[] = {\n";
        for (const VertexParam& p : st.params) {
          // 宽度是 **CPU 结构体的真实宽度**（kCpuVertexStructs 逐字段对账后写入），
          // 不是 slang 看到的声明类型宽度：`MeshVert.inColor` 声明成 float4（16B），
          // CPU 里是 4 字节归一化 RGBA8 —— 照抄 16 就是"从第二个字段起全错位且零报错"。
          // 旧的手写覆盖表已整份删除，宽度现在只有一个来源。
          t += "    {\"" + p.name + "\", " + std::to_string(p.location) + ", " +
               std::to_string(p.storage_format) + ", " + std::to_string(p.offset) + ", " +
               std::to_string(p.storage_size) + ", " + std::to_string(p.storage_padding) + "},\n";
        }
        t += "};\n";
      }
      t += "inline constexpr VertexStream k" + id + "Streams[] = {\n";
      for (size_t s = 0; s < e.streams.size(); ++s) {
        const VertexStream& st = e.streams[s];
        // cpu_struct 是"这条流的宽度从哪来"的凭证，直接写进表里 —— 消费侧不再
        // 按 (binding,stride) 猜，也不会因为 stride 一改就认不出来。
        const std::string cpu_name =
            st.params.empty() || st.params[0].cpu_struct == nullptr
                ? std::string("nullptr")
                : "\"" + std::string(st.params[0].cpu_struct) + "\"";
        t += "    {" + std::to_string(st.binding) + ", " + std::to_string(st.stride) + ", " +
             (st.instanced ? "true" : "false") + ", k" + id + "Stream" + std::to_string(s) +
             "Attributes, " + std::to_string(st.params.size()) + ", " + cpu_name + "},\n";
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
      for (const DescriptorBinding& b : e.bindings) {
        if (b.uniform_fields.empty()) continue;
        const std::string arr = "k" + id + "Set" + std::to_string(b.set) + "Binding" +
                                std::to_string(b.binding) + "Fields";
        t += "inline constexpr UniformField " + arr + "[] = {\n";
        for (const UniformField& f : b.uniform_fields) {
          t += "    {\"" + f.name + "\", " + std::to_string(f.offset) + ", " +
               std::to_string(f.size_bytes) + "},\n";
        }
        t += "};\n";
      }
      t += "inline constexpr DescriptorBinding k" + id + "Bindings[] = {\n";
      for (const DescriptorBinding& b : e.bindings) {
        t += "    {\"" + b.name + "\", " + std::to_string(b.set) + ", " +
             std::to_string(b.binding) + ", " + std::to_string(b.descriptor_type) + ", " +
             std::to_string(b.count) + ", " + std::to_string(b.stage_flags) + ", " +
             (b.is_cube ? "true" : "false") + ", " + std::to_string(b.block_bytes) + ", " +
             (b.uniform_fields.empty()
                  ? std::string("nullptr, 0")
                  : ("k" + id + "Set" + std::to_string(b.set) + "Binding" +
                     std::to_string(b.binding) + "Fields, " +
                     std::to_string(b.uniform_fields.size()))) + "},\n";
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
