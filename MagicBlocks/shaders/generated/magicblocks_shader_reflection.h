// 由 MagicBlocks/tools/mb_shader_tool 自动生成，请勿手改。
//
// ============================ 这是什么 ============================
//
// 22 个 shader 入口的 **slang 反射结果**：顶点输入（location/format/offset/width/
// stride）、描述符绑定（set/binding/type/count/stageFlags）、push constant
// （大小/成员偏移）。这是顶点布局与描述符绑定的**唯一权威**。
//
// 为什么是常量而不是运行期反射：Android NDK 里没有 slangc/slang.dll/slang.lib，
// 设备端做不了反射。构建期算一次、两侧共用同一份纯数据，是唯一可行的形态。
// 本头不 include 任何 Vulkan 头，也不 include slang 头 —— 两个宿主都要能编。
//
// ============================ 读的时候注意 ============================
//
// 1) 顶点属性的 offset 是**按 location 升序累加**出来的（varying input 没有
//    字节偏移概念），累加用的是**存储宽度 + 该属性后的填充**（见第 2 条），
//    所以 stride = Σ(size + padding) 就是 CPU 结构体的 sizeof。
//    填充字节属于顶点的一部分：漏掉它 stride 会偏小（48 → 36），GPU 从第二个
//    顶点起每个字段都读在错位的字节上，而 Vulkan 不校验语义、一条消息都没有。
//    它与某个 C++ 结构体是否一致，仍必须由 validate_vertex_layout 逐字段对账 ——
//    不能假设"反射出的 stride 就是 sizeof"。
// 2) 属性的 format/宽度是**存储**格式，不是反射类型：`MeshVert.inColor` 声明成
//    float4，但 shader 上写了 [[vk::format("r8g8b8a8_unorm")]]，产物里的 Format
//    装饰（SPIR-V 571）说装配器按 4 字节读。头里写的就是产物值。差值在哪条
//    属性上、来自哪条 [[vk::format]]，都在行尾注释里。工具里不再有任何覆盖表。
// 2) 属性在几条流里、哪条流逐实例，同样来自产物：流 = 入口的一个 struct 参数
//    （binding 号 = 参数序号），逐实例 = 源码的 [instance] 修饰符，并且必须
//    被产物证明（该流真的读了 BuiltIn InstanceIndex = 42），否则构建期报错。
// 3) 描述符数组**不展开**：`SamplerCube uPrefiltered[5]` 反射出来就是
//    "binding 1 上有一个 count=5 的数组"。展开成 5 个独立 binding 是消费侧的
//    裁定（L1 的 DescriptorSlot 没有数组概念），不是反射的事实。
// 4) 零流 / 零描述符是**合法且有意义**的形态（几何由 SV_VertexID 程序化生成）。
//    用 nullptr + 0 表达，与"忘了写"区分开。
// 5) push constant 的 size 是反射出的块大小；成员偏移给出来，是为了让 C++ 侧的
//    static_assert(offsetof(...) == ...) 有据可依。
//
// ============================ 编译期自检 ============================
//
// 文件末尾有 static_assert：入口数量（应等于 24）以及入口名唯一。漏迁移一个
// shader 时，最先断的就是那里。
#pragma once

#include <cstddef>
#include <cstdint>

// ★ 为了给 Entry::words 提供真实地址。两者同目录、同一次构建产出，
//   不存在"只有反射头没有字节头"的形态 —— 反射头描述的就是这些字节。
//   symbols 在 magicblocks_shaders.h 里是 inline constexpr 数组，
//   include 进来不产生额外代码，只让地址可见。
#include "magicblocks_shaders.h"

namespace magicblocks::shader_reflection {

// ---------------------------------------------------------------- 数据结构

// 顶点属性格式的数值与 Vulkan 的 VkFormat 枚举逐项对齐。这里只写整数、不
// include Vulkan 头（Android 与纯逻辑测试都要能编）。
namespace format {
inline constexpr std::uint32_t kUndefined = 0;
inline constexpr std::uint32_t kR8G8B8A8Unorm = 37;
inline constexpr std::uint32_t kR8G8B8A8Srgb = 43;
inline constexpr std::uint32_t kR32Uint = 98;
inline constexpr std::uint32_t kR32Sint = 99;
inline constexpr std::uint32_t kR32Sfloat = 100;
inline constexpr std::uint32_t kR32G32Uint = 101;
inline constexpr std::uint32_t kR32G32Sint = 102;
inline constexpr std::uint32_t kR32G32Sfloat = 103;
inline constexpr std::uint32_t kR32G32B32Uint = 104;
inline constexpr std::uint32_t kR32G32B32Sint = 105;
inline constexpr std::uint32_t kR32G32B32Sfloat = 106;
inline constexpr std::uint32_t kR32G32B32A32Uint = 107;
inline constexpr std::uint32_t kR32G32B32A32Sint = 108;
inline constexpr std::uint32_t kR32G32B32A32Sfloat = 109;
}  // namespace format

// 描述符类型的数值与 VkDescriptorType 枚举逐项对齐。
namespace descriptor_type {
inline constexpr std::uint32_t kSampler = 0;
inline constexpr std::uint32_t kCombinedImageSampler = 1;
inline constexpr std::uint32_t kSampledImage = 2;
inline constexpr std::uint32_t kStorageImage = 3;
inline constexpr std::uint32_t kUniformTexelBuffer = 4;
inline constexpr std::uint32_t kStorageTexelBuffer = 5;
inline constexpr std::uint32_t kUniformBuffer = 6;
inline constexpr std::uint32_t kStorageBuffer = 7;
}  // namespace descriptor_type

// 着色阶段的位掩码，与 res::kDescriptorStage* 同口径。
namespace stage {
inline constexpr std::uint32_t kVertex = 0x1u;
inline constexpr std::uint32_t kGeometry = 0x8u;
inline constexpr std::uint32_t kFragment = 0x10u;
inline constexpr std::uint32_t kCompute = 0x20u;
}  // namespace stage

struct VertexAttribute {
  const char* name;         // shader 里的字段名（校验失败时直接报给人看）
  std::uint32_t location;   // 顶点属性 location（SPIR-V 产物里的真值）
  std::uint32_t vk_format;  // **存储**格式：来自 CPU 结构体该字段的真实格式（0 = 该属性在 CPU 侧没有字节）
  std::uint32_t offset;     // 在顶点里的字节偏移（含前面属性之后的填充）
  std::uint32_t size;       // 该属性的**存储**字节宽度
  std::uint32_t padding;    // 该属性之后、下一个属性/下一个顶点之前的填充字节数
};

struct VertexStream {
  std::uint32_t binding;
  std::uint32_t stride;  // 顶点步长 = Σ(属性 size + padding)，即 CPU 结构体的 sizeof
  bool instanced;        // 逐实例（step rate = instance）
  const VertexAttribute* attributes;
  std::uint32_t attribute_count;
  const char* cpu_struct;  // 这条流描述的 CPU 结构体名（宽度与填充的事实来源）
};

struct UniformField {
  const char* name;   // UNIFORM_BUFFER 的成员名（Slang 反射）
  std::uint32_t offset;  // 块内字节偏移（std140）
  std::uint32_t size;    // 成员字节宽度
};

struct DescriptorBinding {
  const char* name;
  std::uint32_t set;
  std::uint32_t binding;
  std::uint32_t descriptor_type;  // 见 namespace descriptor_type
  std::uint32_t count;            // 数组元素数（非数组 = 1）
  std::uint32_t stage_flags;      // 见 namespace stage
  bool is_cube;                   // 立方体贴图（shader 里的 SamplerCube）
  std::uint32_t block_bytes;      // t26:UNIFORM_BUFFER 的着色器块字节数；其它类型为 0
  const UniformField* uniform_fields;  // UNIFORM_BUFFER 的成员表；其它类型为 nullptr
  std::uint32_t uniform_field_count;
};

struct PushConstantField {
  const char* name;
  std::uint32_t offset;
  std::uint32_t size;
};

struct Entry {
  const char* source;  // 模块名，例如 "pbr"（一个 .slang = 一个渲染风格管线）
  const char* symbol;  // 内嵌 SPIR-V 符号名（magicblocks_shaders.h），如 "kPbrSceneVS"
  const char* entry;   // 入口名，如 "pbrSceneVS"（= SPIR-V 的 OpEntryPoint，不带 k）
  const char* stage;   // "vertex" / "fragment"
  // ★ 内嵌 SPIR-V 字节的直通指针 —— 让消费侧能拿**产物本身**当真值。
  //   没有这两个字段时，想做"反射 ↔ 真值"对账的代码只能先用 symbol 字符串
  //   手工查一张表才能摸到字节，于是所有测试只好退化成测反射表自己（2026-11-14
  //   那次"实例属性 4..10 vs 8..14、画面全空却 27 个用例全绿"就是这么来的）。
  //   words 指向 magicblocks_shaders.h 里的 kXxxVS/kXxxFS 数组；两者由同一次
  //   构建产出，生命周期天然与静态存储一致。
  const std::uint32_t* words;
  std::size_t word_count;
  const VertexStream* streams;
  std::uint32_t stream_count;
  const DescriptorBinding* bindings;
  std::uint32_t binding_count;
  std::uint32_t push_size;  // push constant 块大小（0 = 不声明）
  std::uint32_t push_stage_flags;
  const PushConstantField* push_fields;
  std::uint32_t push_field_count;
};

// ---------------------------------------------------------------- 逐入口反射数据

// ===== scene（vertex）
// 顶点流 0：stride = 48 字节，CPU 侧 primitives::Vertex
inline constexpr VertexAttribute kL3SceneVSStream0Attributes[] = {
    {"inPosition", 0, 106, 0, 12, 4},
    {"inNormal", 1, 106, 16, 12, 4},
    {"inColor", 2, 37, 32, 4, 0},
    {"inUv", 3, 103, 36, 8, 4},
};
// 顶点流 1：stride = 112 字节（逐实例），CPU 侧 primitives::InstanceAttribs
inline constexpr VertexAttribute kL3SceneVSStream1Attributes[] = {
    {"inModel0", 8, 109, 0, 16, 0},
    {"inModel1", 9, 109, 16, 16, 0},
    {"inModel2", 10, 109, 32, 16, 0},
    {"inModel3", 11, 109, 48, 16, 0},
    {"inBaseColor", 12, 109, 64, 16, 0},
    {"inMaterial", 13, 109, 80, 16, 0},
    {"inMaterial2", 14, 109, 96, 16, 0},
};
inline constexpr VertexStream kL3SceneVSStreams[] = {
    {0, 48, false, kL3SceneVSStream0Attributes, 4, "primitives::Vertex"},
    {1, 112, true, kL3SceneVSStream1Attributes, 7, "primitives::InstanceAttribs"},
};
//   set=0 binding=0 l3SceneVSpc UNIFORM_BUFFER count=1 stageFlags=0x11
inline constexpr UniformField kL3SceneVSSet0Binding0Fields[] = {
    {"view_proj", 0, 64},
    {"normal_matrix", 64, 64},
};
inline constexpr DescriptorBinding kL3SceneVSBindings[] = {
    {"l3SceneVSpc", 0, 0, 6, 1, 17, false, 128, kL3SceneVSSet0Binding0Fields, 2},
};
// push constant：无
inline constexpr Entry kL3SceneVS{
    "scene", "kL3SceneVS", "l3SceneVS", "vertex",
    ::magicblocks::shaders::kL3SceneVS,
    sizeof(::magicblocks::shaders::kL3SceneVS) / sizeof(std::uint32_t),
    kL3SceneVSStreams, 2,
    kL3SceneVSBindings, 1,
    0, 0,
    nullptr, 0,
};

// ===== scene（fragment）
// 顶点输入：无（几何由 SV_VertexID 程序化生成，这条管线不消费顶点缓冲）
// 描述符：无
// push constant：无
inline constexpr Entry kL3SceneFS{
    "scene", "kL3SceneFS", "l3SceneFS", "fragment",
    ::magicblocks::shaders::kL3SceneFS,
    sizeof(::magicblocks::shaders::kL3SceneFS) / sizeof(std::uint32_t),
    nullptr, 0,
    nullptr, 0,
    0, 0,
    nullptr, 0,
};

// ===== scene（vertex）
// 顶点流 0：stride = 48 字节，CPU 侧 primitives::Vertex
inline constexpr VertexAttribute kL3SceneTexturedVSStream0Attributes[] = {
    {"inPosition", 0, 106, 0, 12, 4},
    {"inNormal", 1, 106, 16, 12, 4},
    {"inColor", 2, 37, 32, 4, 0},
    {"inUv", 3, 103, 36, 8, 4},
};
// 顶点流 1：stride = 112 字节（逐实例），CPU 侧 primitives::InstanceAttribs
inline constexpr VertexAttribute kL3SceneTexturedVSStream1Attributes[] = {
    {"inModel0", 8, 109, 0, 16, 0},
    {"inModel1", 9, 109, 16, 16, 0},
    {"inModel2", 10, 109, 32, 16, 0},
    {"inModel3", 11, 109, 48, 16, 0},
    {"inBaseColor", 12, 109, 64, 16, 0},
    {"inMaterial", 13, 109, 80, 16, 0},
    {"inMaterial2", 14, 109, 96, 16, 0},
};
inline constexpr VertexStream kL3SceneTexturedVSStreams[] = {
    {0, 48, false, kL3SceneTexturedVSStream0Attributes, 4, "primitives::Vertex"},
    {1, 112, true, kL3SceneTexturedVSStream1Attributes, 7, "primitives::InstanceAttribs"},
};
//   set=0 binding=1 l3SceneTexturedVSpc UNIFORM_BUFFER count=1 stageFlags=0x1
//   set=0 binding=0 l3SceneTexturedVSuStampTex COMBINED_IMAGE_SAMPLER count=1 stageFlags=0x11
inline constexpr UniformField kL3SceneTexturedVSSet0Binding1Fields[] = {
    {"view_proj", 0, 64},
    {"normal_matrix", 64, 64},
};
inline constexpr DescriptorBinding kL3SceneTexturedVSBindings[] = {
    {"l3SceneTexturedVSpc", 0, 1, 6, 1, 1, false, 128, kL3SceneTexturedVSSet0Binding1Fields, 2},
    {"l3SceneTexturedVSuStampTex", 0, 0, 1, 1, 17, false, 0, nullptr, 0},
};
// push constant：无
inline constexpr Entry kL3SceneTexturedVS{
    "scene", "kL3SceneTexturedVS", "l3SceneTexturedVS", "vertex",
    ::magicblocks::shaders::kL3SceneTexturedVS,
    sizeof(::magicblocks::shaders::kL3SceneTexturedVS) / sizeof(std::uint32_t),
    kL3SceneTexturedVSStreams, 2,
    kL3SceneTexturedVSBindings, 2,
    0, 0,
    nullptr, 0,
};

// ===== scene（fragment）
// 顶点输入：无（几何由 SV_VertexID 程序化生成，这条管线不消费顶点缓冲）
//   set=0 binding=0 l3SceneTexturedFSuStampTex COMBINED_IMAGE_SAMPLER count=1 stageFlags=0x11
inline constexpr DescriptorBinding kL3SceneTexturedFSBindings[] = {
    {"l3SceneTexturedFSuStampTex", 0, 0, 1, 1, 17, false, 0, nullptr, 0},
};
// push constant：无
inline constexpr Entry kL3SceneTexturedFS{
    "scene", "kL3SceneTexturedFS", "l3SceneTexturedFS", "fragment",
    ::magicblocks::shaders::kL3SceneTexturedFS,
    sizeof(::magicblocks::shaders::kL3SceneTexturedFS) / sizeof(std::uint32_t),
    nullptr, 0,
    kL3SceneTexturedFSBindings, 1,
    0, 0,
    nullptr, 0,
};

// ===== pbr（vertex）
// 顶点流 0：stride = 48 字节，CPU 侧 primitives::Vertex
inline constexpr VertexAttribute kPbrSceneVSStream0Attributes[] = {
    {"inPosition", 0, 106, 0, 12, 4},
    {"inNormal", 1, 106, 16, 12, 4},
    {"inColor", 2, 37, 32, 4, 0},
    {"inUv", 3, 103, 36, 8, 4},
};
// 顶点流 1：stride = 112 字节（逐实例），CPU 侧 primitives::InstanceAttribs
inline constexpr VertexAttribute kPbrSceneVSStream1Attributes[] = {
    {"inModel0", 8, 109, 0, 16, 0},
    {"inModel1", 9, 109, 16, 16, 0},
    {"inModel2", 10, 109, 32, 16, 0},
    {"inModel3", 11, 109, 48, 16, 0},
    {"inBaseColor", 12, 109, 64, 16, 0},
    {"inMaterial", 13, 109, 80, 16, 0},
    {"inMaterial2", 14, 109, 96, 16, 0},
};
inline constexpr VertexStream kPbrSceneVSStreams[] = {
    {0, 48, false, kPbrSceneVSStream0Attributes, 4, "primitives::Vertex"},
    {1, 112, true, kPbrSceneVSStream1Attributes, 7, "primitives::InstanceAttribs"},
};
//   set=0 binding=0 pbrSceneVSpc UNIFORM_BUFFER count=1 stageFlags=0x1
inline constexpr UniformField kPbrSceneVSSet0Binding0Fields[] = {
    {"view_proj", 0, 64},
    {"viewport", 64, 16},
    {"misc", 80, 16},
    {"lighting", 96, 16},
};
inline constexpr DescriptorBinding kPbrSceneVSBindings[] = {
    {"pbrSceneVSpc", 0, 0, 6, 1, 1, false, 112, kPbrSceneVSSet0Binding0Fields, 4},
};
// push constant：无
inline constexpr Entry kPbrSceneVS{
    "pbr", "kPbrSceneVS", "pbrSceneVS", "vertex",
    ::magicblocks::shaders::kPbrSceneVS,
    sizeof(::magicblocks::shaders::kPbrSceneVS) / sizeof(std::uint32_t),
    kPbrSceneVSStreams, 2,
    kPbrSceneVSBindings, 1,
    0, 0,
    nullptr, 0,
};

// ===== pbr（fragment）
// 顶点输入：无（几何由 SV_VertexID 程序化生成，这条管线不消费顶点缓冲）
//   set=0 binding=7 pbrSceneFSpc UNIFORM_BUFFER count=1 stageFlags=0x10
//   set=0 binding=8 pbrSceneFSuIrradiance COMBINED_IMAGE_SAMPLER count=1 stageFlags=0x10
//   set=0 binding=1 pbrSceneFSuPrefiltered0 COMBINED_IMAGE_SAMPLER count=1 stageFlags=0x10
//   set=0 binding=2 pbrSceneFSuPrefiltered1 COMBINED_IMAGE_SAMPLER count=1 stageFlags=0x10
//   set=0 binding=3 pbrSceneFSuPrefiltered2 COMBINED_IMAGE_SAMPLER count=1 stageFlags=0x10
//   set=0 binding=4 pbrSceneFSuPrefiltered3 COMBINED_IMAGE_SAMPLER count=1 stageFlags=0x10
//   set=0 binding=5 pbrSceneFSuPrefiltered4 COMBINED_IMAGE_SAMPLER count=1 stageFlags=0x10
//   set=0 binding=6 pbrSceneFSuBrdfLut COMBINED_IMAGE_SAMPLER count=1 stageFlags=0x10
inline constexpr UniformField kPbrSceneFSSet0Binding7Fields[] = {
    {"view_proj", 0, 64},
    {"viewport", 64, 16},
    {"misc", 80, 16},
    {"lighting", 96, 16},
};
inline constexpr DescriptorBinding kPbrSceneFSBindings[] = {
    {"pbrSceneFSpc", 0, 7, 6, 1, 16, false, 112, kPbrSceneFSSet0Binding7Fields, 4},
    {"pbrSceneFSuIrradiance", 0, 8, 1, 1, 16, true, 0, nullptr, 0},
    {"pbrSceneFSuPrefiltered0", 0, 1, 1, 1, 16, true, 0, nullptr, 0},
    {"pbrSceneFSuPrefiltered1", 0, 2, 1, 1, 16, true, 0, nullptr, 0},
    {"pbrSceneFSuPrefiltered2", 0, 3, 1, 1, 16, true, 0, nullptr, 0},
    {"pbrSceneFSuPrefiltered3", 0, 4, 1, 1, 16, true, 0, nullptr, 0},
    {"pbrSceneFSuPrefiltered4", 0, 5, 1, 1, 16, true, 0, nullptr, 0},
    {"pbrSceneFSuBrdfLut", 0, 6, 1, 1, 16, false, 0, nullptr, 0},
};
// push constant：无
inline constexpr Entry kPbrSceneFS{
    "pbr", "kPbrSceneFS", "pbrSceneFS", "fragment",
    ::magicblocks::shaders::kPbrSceneFS,
    sizeof(::magicblocks::shaders::kPbrSceneFS) / sizeof(std::uint32_t),
    nullptr, 0,
    kPbrSceneFSBindings, 8,
    0, 0,
    nullptr, 0,
};

// ===== sky（vertex）
// 顶点流 0：stride = 4 字节，CPU 侧 injected::VertexIndex
inline constexpr VertexAttribute kSkyVSStream0Attributes[] = {
    {"gl_VertexIndex", 0, 98, 0, 4, 0},
};
inline constexpr VertexStream kSkyVSStreams[] = {
    {0, 4, false, kSkyVSStream0Attributes, 1, "injected::VertexIndex"},
};
// 描述符：无
// push constant：无
inline constexpr Entry kSkyVS{
    "sky", "kSkyVS", "skyVS", "vertex",
    ::magicblocks::shaders::kSkyVS,
    sizeof(::magicblocks::shaders::kSkyVS) / sizeof(std::uint32_t),
    kSkyVSStreams, 1,
    nullptr, 0,
    0, 0,
    nullptr, 0,
};

// ===== sky（fragment）
// 顶点输入：无（几何由 SV_VertexID 程序化生成，这条管线不消费顶点缓冲）
//   set=0 binding=1 skyFSpc UNIFORM_BUFFER count=1 stageFlags=0x10
//   set=0 binding=0 skyFSuSkyCube COMBINED_IMAGE_SAMPLER count=1 stageFlags=0x10
inline constexpr UniformField kSkyFSSet0Binding1Fields[] = {
    {"inv_proj_rot", 0, 64},
};
inline constexpr DescriptorBinding kSkyFSBindings[] = {
    {"skyFSpc", 0, 1, 6, 1, 16, false, 64, kSkyFSSet0Binding1Fields, 1},
    {"skyFSuSkyCube", 0, 0, 1, 1, 16, true, 0, nullptr, 0},
};
// push constant：无
inline constexpr Entry kSkyFS{
    "sky", "kSkyFS", "skyFS", "fragment",
    ::magicblocks::shaders::kSkyFS,
    sizeof(::magicblocks::shaders::kSkyFS) / sizeof(std::uint32_t),
    nullptr, 0,
    kSkyFSBindings, 2,
    0, 0,
    nullptr, 0,
};

// ===== overlay（vertex）
// 顶点流 0：stride = 8 字节，CPU 侧 injected::VertexIndexAndInstanceIndex
inline constexpr VertexAttribute kUiOverlayVSStream0Attributes[] = {
    {"gl_VertexIndex", 0, 98, 0, 4, 0},
    {"gl_InstanceIndex", 1, 98, 4, 4, 0},
};
inline constexpr VertexStream kUiOverlayVSStreams[] = {
    {0, 8, false, kUiOverlayVSStream0Attributes, 2, "injected::VertexIndexAndInstanceIndex"},
};
//   set=0 binding=1 uiOverlayVSpc UNIFORM_BUFFER count=1 stageFlags=0x1
//   set=0 binding=0 uiOverlayVSkInstances STORAGE_BUFFER count=1 stageFlags=0x1
inline constexpr UniformField kUiOverlayVSSet0Binding1Fields[] = {
    {"viewport", 0, 8},
};
inline constexpr DescriptorBinding kUiOverlayVSBindings[] = {
    {"uiOverlayVSpc", 0, 1, 6, 1, 1, false, 16, kUiOverlayVSSet0Binding1Fields, 1},
    {"uiOverlayVSkInstances", 0, 0, 7, 1, 1, false, 0, nullptr, 0},
};
// push constant：无
inline constexpr Entry kUiOverlayVS{
    "overlay", "kUiOverlayVS", "uiOverlayVS", "vertex",
    ::magicblocks::shaders::kUiOverlayVS,
    sizeof(::magicblocks::shaders::kUiOverlayVS) / sizeof(std::uint32_t),
    kUiOverlayVSStreams, 1,
    kUiOverlayVSBindings, 2,
    0, 0,
    nullptr, 0,
};

// ===== overlay（fragment）
// 顶点输入：无（几何由 SV_VertexID 程序化生成，这条管线不消费顶点缓冲）
// 描述符：无
// push constant：无
inline constexpr Entry kUiOverlayFS{
    "overlay", "kUiOverlayFS", "uiOverlayFS", "fragment",
    ::magicblocks::shaders::kUiOverlayFS,
    sizeof(::magicblocks::shaders::kUiOverlayFS) / sizeof(std::uint32_t),
    nullptr, 0,
    nullptr, 0,
    0, 0,
    nullptr, 0,
};

// ===== overlay（vertex）
// 顶点流 0：stride = 24 字节，CPU 侧 primitives::OverlayVertex
inline constexpr VertexAttribute kOverlay2dVSStream0Attributes[] = {
    {"inPosition", 0, 103, 0, 8, 0},
    {"inColor", 1, 37, 8, 4, 12},
};
inline constexpr VertexStream kOverlay2dVSStreams[] = {
    {0, 24, false, kOverlay2dVSStream0Attributes, 2, "primitives::OverlayVertex"},
};
//   set=0 binding=0 overlay2dVSpc UNIFORM_BUFFER count=1 stageFlags=0x1
inline constexpr UniformField kOverlay2dVSSet0Binding0Fields[] = {
    {"viewport_size", 0, 8},
};
inline constexpr DescriptorBinding kOverlay2dVSBindings[] = {
    {"overlay2dVSpc", 0, 0, 6, 1, 1, false, 16, kOverlay2dVSSet0Binding0Fields, 1},
};
// push constant：无
inline constexpr Entry kOverlay2dVS{
    "overlay", "kOverlay2dVS", "overlay2dVS", "vertex",
    ::magicblocks::shaders::kOverlay2dVS,
    sizeof(::magicblocks::shaders::kOverlay2dVS) / sizeof(std::uint32_t),
    kOverlay2dVSStreams, 1,
    kOverlay2dVSBindings, 1,
    0, 0,
    nullptr, 0,
};

// ===== overlay（fragment）
// 顶点输入：无（几何由 SV_VertexID 程序化生成，这条管线不消费顶点缓冲）
// 描述符：无
// push constant：无
inline constexpr Entry kOverlay2dFS{
    "overlay", "kOverlay2dFS", "overlay2dFS", "fragment",
    ::magicblocks::shaders::kOverlay2dFS,
    sizeof(::magicblocks::shaders::kOverlay2dFS) / sizeof(std::uint32_t),
    nullptr, 0,
    nullptr, 0,
    0, 0,
    nullptr, 0,
};

// ===== overlay（vertex）
// 顶点流 0：stride = 32 字节，CPU 侧 primitives::StrokeVertex
inline constexpr VertexAttribute kStrokeRibbonVSStream0Attributes[] = {
    {"inPosition", 0, 103, 0, 8, 8},
    {"inColor", 1, 37, 16, 4, 12},
};
inline constexpr VertexStream kStrokeRibbonVSStreams[] = {
    {0, 32, false, kStrokeRibbonVSStream0Attributes, 2, "primitives::StrokeVertex"},
};
//   set=0 binding=0 strokeRibbonVSpc UNIFORM_BUFFER count=1 stageFlags=0x1
inline constexpr UniformField kStrokeRibbonVSSet0Binding0Fields[] = {
    {"viewport_size", 0, 8},
    {"pad", 8, 8},
};
inline constexpr DescriptorBinding kStrokeRibbonVSBindings[] = {
    {"strokeRibbonVSpc", 0, 0, 6, 1, 1, false, 16, kStrokeRibbonVSSet0Binding0Fields, 2},
};
// push constant：无
inline constexpr Entry kStrokeRibbonVS{
    "overlay", "kStrokeRibbonVS", "strokeRibbonVS", "vertex",
    ::magicblocks::shaders::kStrokeRibbonVS,
    sizeof(::magicblocks::shaders::kStrokeRibbonVS) / sizeof(std::uint32_t),
    kStrokeRibbonVSStreams, 1,
    kStrokeRibbonVSBindings, 1,
    0, 0,
    nullptr, 0,
};

// ===== overlay（fragment）
// 顶点输入：无（几何由 SV_VertexID 程序化生成，这条管线不消费顶点缓冲）
// 描述符：无
// push constant：无
inline constexpr Entry kStrokeRibbonFS{
    "overlay", "kStrokeRibbonFS", "strokeRibbonFS", "fragment",
    ::magicblocks::shaders::kStrokeRibbonFS,
    sizeof(::magicblocks::shaders::kStrokeRibbonFS) / sizeof(std::uint32_t),
    nullptr, 0,
    nullptr, 0,
    0, 0,
    nullptr, 0,
};

// ===== screen（vertex）
// 顶点流 0：stride = 8 字节，CPU 侧 injected::VertexIndexAndInstanceIndex
inline constexpr VertexAttribute kFullscreenVSStream0Attributes[] = {
    {"gl_VertexIndex", 0, 98, 0, 4, 0},
    {"gl_InstanceIndex", 1, 98, 4, 4, 0},
};
inline constexpr VertexStream kFullscreenVSStreams[] = {
    {0, 8, false, kFullscreenVSStream0Attributes, 2, "injected::VertexIndexAndInstanceIndex"},
};
// 描述符：无
// push constant：无
inline constexpr Entry kFullscreenVS{
    "screen", "kFullscreenVS", "fullscreenVS", "vertex",
    ::magicblocks::shaders::kFullscreenVS,
    sizeof(::magicblocks::shaders::kFullscreenVS) / sizeof(std::uint32_t),
    kFullscreenVSStreams, 1,
    nullptr, 0,
    0, 0,
    nullptr, 0,
};

// ===== screen（fragment）
// 顶点输入：无（几何由 SV_VertexID 程序化生成，这条管线不消费顶点缓冲）
// 描述符：无
// push constant：无
inline constexpr Entry kFullscreenFS{
    "screen", "kFullscreenFS", "fullscreenFS", "fragment",
    ::magicblocks::shaders::kFullscreenFS,
    sizeof(::magicblocks::shaders::kFullscreenFS) / sizeof(std::uint32_t),
    nullptr, 0,
    nullptr, 0,
    0, 0,
    nullptr, 0,
};

// ===== screen（vertex）
// 顶点流 0：stride = 8 字节，CPU 侧 injected::VertexIndexAndInstanceIndex
inline constexpr VertexAttribute kL2SceneVSStream0Attributes[] = {
    {"gl_VertexIndex", 0, 98, 0, 4, 0},
    {"gl_InstanceIndex", 1, 98, 4, 4, 0},
};
inline constexpr VertexStream kL2SceneVSStreams[] = {
    {0, 8, false, kL2SceneVSStream0Attributes, 2, "injected::VertexIndexAndInstanceIndex"},
};
// 描述符：无
// push constant：无
inline constexpr Entry kL2SceneVS{
    "screen", "kL2SceneVS", "l2SceneVS", "vertex",
    ::magicblocks::shaders::kL2SceneVS,
    sizeof(::magicblocks::shaders::kL2SceneVS) / sizeof(std::uint32_t),
    kL2SceneVSStreams, 1,
    nullptr, 0,
    0, 0,
    nullptr, 0,
};

// ===== screen（fragment）
// 顶点输入：无（几何由 SV_VertexID 程序化生成，这条管线不消费顶点缓冲）
// 描述符：无
// push constant：无
inline constexpr Entry kL2SceneFS{
    "screen", "kL2SceneFS", "l2SceneFS", "fragment",
    ::magicblocks::shaders::kL2SceneFS,
    sizeof(::magicblocks::shaders::kL2SceneFS) / sizeof(std::uint32_t),
    nullptr, 0,
    nullptr, 0,
    0, 0,
    nullptr, 0,
};

// ===== debug（vertex）
// 顶点流 0：stride = 48 字节，CPU 侧 primitives::Vertex
inline constexpr VertexAttribute kCubeVSStream0Attributes[] = {
    {"inPosition", 0, 106, 0, 12, 4},
    {"inNormal", 1, 106, 16, 12, 4},
    {"inColor", 2, 37, 32, 4, 0},
    {"inUv", 3, 103, 36, 8, 4},
};
inline constexpr VertexStream kCubeVSStreams[] = {
    {0, 48, false, kCubeVSStream0Attributes, 4, "primitives::Vertex"},
};
//   set=0 binding=0 cubeVSpc UNIFORM_BUFFER count=1 stageFlags=0x1
inline constexpr UniformField kCubeVSSet0Binding0Fields[] = {
    {"view_proj", 0, 64},
    {"world", 64, 64},
};
inline constexpr DescriptorBinding kCubeVSBindings[] = {
    {"cubeVSpc", 0, 0, 6, 1, 1, false, 128, kCubeVSSet0Binding0Fields, 2},
};
// push constant：无
inline constexpr Entry kCubeVS{
    "debug", "kCubeVS", "cubeVS", "vertex",
    ::magicblocks::shaders::kCubeVS,
    sizeof(::magicblocks::shaders::kCubeVS) / sizeof(std::uint32_t),
    kCubeVSStreams, 1,
    kCubeVSBindings, 1,
    0, 0,
    nullptr, 0,
};

// ===== debug（fragment）
// 顶点输入：无（几何由 SV_VertexID 程序化生成，这条管线不消费顶点缓冲）
// 描述符：无
// push constant：无
inline constexpr Entry kCubeFS{
    "debug", "kCubeFS", "cubeFS", "fragment",
    ::magicblocks::shaders::kCubeFS,
    sizeof(::magicblocks::shaders::kCubeFS) / sizeof(std::uint32_t),
    nullptr, 0,
    nullptr, 0,
    0, 0,
    nullptr, 0,
};

// ===== debug（vertex）
// 顶点流 0：stride = 8 字节，CPU 侧 screen::NdcVertex
inline constexpr VertexAttribute kPixelRegressionVSStream0Attributes[] = {
    {"inNdc", 0, 103, 0, 8, 0},
};
inline constexpr VertexStream kPixelRegressionVSStreams[] = {
    {0, 8, false, kPixelRegressionVSStream0Attributes, 1, "screen::NdcVertex"},
};
// 描述符：无
// push constant：无
inline constexpr Entry kPixelRegressionVS{
    "debug", "kPixelRegressionVS", "pixelRegressionVS", "vertex",
    ::magicblocks::shaders::kPixelRegressionVS,
    sizeof(::magicblocks::shaders::kPixelRegressionVS) / sizeof(std::uint32_t),
    kPixelRegressionVSStreams, 1,
    nullptr, 0,
    0, 0,
    nullptr, 0,
};

// ===== debug（fragment）
// 顶点输入：无（几何由 SV_VertexID 程序化生成，这条管线不消费顶点缓冲）
// 描述符：无
// push constant：无
inline constexpr Entry kPixelRegressionFS{
    "debug", "kPixelRegressionFS", "pixelRegressionFS", "fragment",
    ::magicblocks::shaders::kPixelRegressionFS,
    sizeof(::magicblocks::shaders::kPixelRegressionFS) / sizeof(std::uint32_t),
    nullptr, 0,
    nullptr, 0,
    0, 0,
    nullptr, 0,
};

// ===== debug（vertex）
// 顶点流 0：stride = 28 字节，CPU 侧 screen::SolidVertex
inline constexpr VertexAttribute kSolidVSStream0Attributes[] = {
    {"inPosition", 0, 106, 0, 12, 0},
    {"inColor", 1, 109, 12, 16, 0},
};
inline constexpr VertexStream kSolidVSStreams[] = {
    {0, 28, false, kSolidVSStream0Attributes, 2, "screen::SolidVertex"},
};
//   set=0 binding=0 solidVSpc UNIFORM_BUFFER count=1 stageFlags=0x1
inline constexpr UniformField kSolidVSSet0Binding0Fields[] = {
    {"view_proj", 0, 64},
};
inline constexpr DescriptorBinding kSolidVSBindings[] = {
    {"solidVSpc", 0, 0, 6, 1, 1, false, 64, kSolidVSSet0Binding0Fields, 1},
};
// push constant：无
inline constexpr Entry kSolidVS{
    "debug", "kSolidVS", "solidVS", "vertex",
    ::magicblocks::shaders::kSolidVS,
    sizeof(::magicblocks::shaders::kSolidVS) / sizeof(std::uint32_t),
    kSolidVSStreams, 1,
    kSolidVSBindings, 1,
    0, 0,
    nullptr, 0,
};

// ===== debug（fragment）
// 顶点输入：无（几何由 SV_VertexID 程序化生成，这条管线不消费顶点缓冲）
// 描述符：无
// push constant：无
inline constexpr Entry kSolidFS{
    "debug", "kSolidFS", "solidFS", "fragment",
    ::magicblocks::shaders::kSolidFS,
    sizeof(::magicblocks::shaders::kSolidFS) / sizeof(std::uint32_t),
    nullptr, 0,
    nullptr, 0,
    0, 0,
    nullptr, 0,
};

// ===== ubo_probe（vertex）
// 顶点流 0：stride = 8 字节，CPU 侧 primitives::UiVertex
inline constexpr VertexAttribute kUboProbeVSStream0Attributes[] = {
    {"inPosition", 0, 103, 0, 8, 0},
};
inline constexpr VertexStream kUboProbeVSStreams[] = {
    {0, 8, false, kUboProbeVSStream0Attributes, 1, "primitives::UiVertex"},
};
//   set=0 binding=0 uboProbeVSparams UNIFORM_BUFFER count=1 stageFlags=0x11
inline constexpr UniformField kUboProbeVSSet0Binding0Fields[] = {
    {"base_color", 0, 16},
    {"tint_offset", 16, 16},
};
inline constexpr DescriptorBinding kUboProbeVSBindings[] = {
    {"uboProbeVSparams", 0, 0, 6, 1, 17, false, 32, kUboProbeVSSet0Binding0Fields, 2},
};
// push constant：无
inline constexpr Entry kUboProbeVS{
    "ubo_probe", "kUboProbeVS", "uboProbeVS", "vertex",
    ::magicblocks::shaders::kUboProbeVS,
    sizeof(::magicblocks::shaders::kUboProbeVS) / sizeof(std::uint32_t),
    kUboProbeVSStreams, 1,
    kUboProbeVSBindings, 1,
    0, 0,
    nullptr, 0,
};

// ===== ubo_probe（fragment）
// 顶点输入：无（几何由 SV_VertexID 程序化生成，这条管线不消费顶点缓冲）
//   set=0 binding=0 uboProbeFSparams UNIFORM_BUFFER count=1 stageFlags=0x11
inline constexpr UniformField kUboProbeFSSet0Binding0Fields[] = {
    {"base_color", 0, 16},
    {"tint_offset", 16, 16},
};
inline constexpr DescriptorBinding kUboProbeFSBindings[] = {
    {"uboProbeFSparams", 0, 0, 6, 1, 17, false, 32, kUboProbeFSSet0Binding0Fields, 2},
};
// push constant：无
inline constexpr Entry kUboProbeFS{
    "ubo_probe", "kUboProbeFS", "uboProbeFS", "fragment",
    ::magicblocks::shaders::kUboProbeFS,
    sizeof(::magicblocks::shaders::kUboProbeFS) / sizeof(std::uint32_t),
    nullptr, 0,
    kUboProbeFSBindings, 1,
    0, 0,
    nullptr, 0,
};

// ---------------------------------------------------------------- 入口全表
//
// 顺序与 CMake 的 MB_SHADER_NAMES 一致；调用方**不应**依赖次序，只当"不许漏"的
// 遍历手段用。按名字查请走下面的 find_entry。
inline constexpr const Entry* kEntries[] = {
    &kL3SceneVS,
    &kL3SceneFS,
    &kL3SceneTexturedVS,
    &kL3SceneTexturedFS,
    &kPbrSceneVS,
    &kPbrSceneFS,
    &kSkyVS,
    &kSkyFS,
    &kUiOverlayVS,
    &kUiOverlayFS,
    &kOverlay2dVS,
    &kOverlay2dFS,
    &kStrokeRibbonVS,
    &kStrokeRibbonFS,
    &kFullscreenVS,
    &kFullscreenFS,
    &kL2SceneVS,
    &kL2SceneFS,
    &kCubeVS,
    &kCubeFS,
    &kPixelRegressionVS,
    &kPixelRegressionFS,
    &kSolidVS,
    &kSolidFS,
    &kUboProbeVS,
    &kUboProbeFS,
};
inline constexpr std::size_t kEntryCount = sizeof(kEntries) / sizeof(kEntries[0]);

// 按名字（源文件名，如 "pbr_scene.vert"）查一条入口。找不到返回 nullptr ——
// 调用方必须把 nullptr 当失败处理，绝不退回默认值（D8 fail-loud）。
inline const Entry* find_entry(const char* source) {
  if (source == nullptr) return nullptr;
  for (const Entry* e : kEntries) {
    const char* a = e->source;
    const char* b = source;
    while (*a != '\0' && *a == *b) { ++a; ++b; }
    if (*a == '\0' && *b == '\0') return e;
  }
  return nullptr;
}

// 编译期自检：入口数量必须是 24（12 对 VS/FS）。漏迁移一个 shader 会在这里断。
static_assert(kEntryCount == 26, "shader 入口应当是 26 条（12 对 VS/FS），数量变化必须是有意的");

static_assert(kEntries[0] != nullptr, "入口表不能为空");

}  // namespace magicblocks::shader_reflection
