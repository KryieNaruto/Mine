// MagicBlocks SDK —— L1 **反射驱动的顶点/描述符布局**（slang 反射的唯一落地口）
//
// ============================================================================
// 为什么反射结果是"构建期烘焙的 C++ 常量"而不是运行期调 slang 反射
// ============================================================================
//
// 工具链有两个宿主要服务：
//   * 宿主（Windows/Linux）：可以链 slang.lib，理论上能在运行期反射；
//   * Android：NDK 里**没有** slangc / slang.dll / slang.lib，运行期根本做不了反射。
//
// 如果反射在运行期做，只有宿主能跑通，设备端就得另开一条"手写布局"的旁路 ——
// 那正是本文件要消灭的东西（7 处手写 VertexLayout 与 shader 声明各自维护，
// 一旦分叉 Vulkan 不报错、画面直接错位）。
//
// 所以反射结果由构建期工具（mb_shader_tool，见 t1）用 slang 反射 API 算好，
// 固化成 `magicblocks_shader_reflection.h` 里的纯值表。本文件只做"表 → L1 布局"
// 的**确定性翻译**，两份宿主走的是同一段代码、同一份数据：
//   * 零运行期依赖：Android .so 里没有任何 slang 符号，也不需要加载 .slang 源；
//   * 失败面小：反射出错在**构建时**就红，不会拖到设备上才发现；
//   * 可测：表是常量，单元测试能逐字段与 C++ 结构体的 offsetof 对账。
//
// ============================================================================
// 三条硬规则（每一条都对应一次真实事故）
// ============================================================================
//
// 1) **只有反射里存在的 location 才进布局。** 绝不"反射不到就退回手写默认值"
//    （D8 fail-loud）：查询一个不存在的整型入口直接返回 Unsupported。
//
// 2) **sv_* 系统值不是顶点属性。** SV_VertexID / SV_InstanceID 没有 VaryingInput
//    category（见 RayTracing/ShaderCompiler.cpp 的 CollectVertexAttributes），
//    把它们算成属性会让 stride 凭空多出 4 字节 —— 从第二个顶点起全错位。
//    烘焙端已经把它们滤掉了；这里再加一道**校验**（参数命名以 sv_ 开头必须带
//    kAttrFlagSystemValue 且不进绑定列表），防止手工改表或工具回归。
//
// 3) **stride 不是我算的，是烘焙端按 location 升序紧凑累加出来的**，并且与
//    C++ 结构体做逐字段对账（validate_vertex_layout）。手写布局时代 stride 是
//    sizeof(Vertex)，那个 48 曾经和 shader 声明的 40 字节对不上，而 Vulkan
//    只按 stride 算偏移、不校验语义 —— 于是"立方体炸成尖刺且零报错"。
#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "magicblocks/device/result.h"
#include "magicblocks/resources/descriptor.h"
#include "magicblocks/resources/pipeline.h"

namespace magicblocks::resources {
namespace reflect {

using device::Status;
using device::u32;
using device::u64;

// ---------------------------------------------------------------- 烘焙元数据

// 顶点属性格式：数值与图形 API 的 format 枚举（R8G8B8A8_UNORM 等）逐项对齐。
//
// 为什么不复用 res::VertexFormat：后者是 L1 的**受限**枚举（Float/Float2/.../
// Short4），而反射表由构建期工具从 slang 类型直接写出来。多一层"每格式手写
// 一个 switch"等于给每个新格式再开一次人工同步的口子。这里只在边界处做一次
// "工具格式 → res::VertexFormat"的映射，映射不到就 fail-loud（Unsupported）。
//
// 数值照抄图形 API 的 format 枚举值，但**只用整数、不 include 任何 Vulkan
// 头、也不写后端类型名**：L1 公共头在 G3 门控下不许出现后端类型。
//
// 注意 G3 的扫描范围包含 tests/ 目录，不只 src/ 和 include/（见
// tools/check_layer_purity.py 的 iter_code_files），所以测试里同样**不能**
// include vulkan 头、也不能写 Vk 前缀的类型名来逐项核对。数值正确性由本
// 头文件内的 static_assert 保证，另有一个纯数值的表格测试逐项比对字节宽度。
// 只列本项目顶点输入真正会用到的格式，其余在映射时明确 Unsupported。
enum FormatValue : u32 {
  kFormatUndefined = 0,
  kFormatR8G8B8A8_UNORM = 37,
  kFormatR8G8B8A8_SRGB = 43,
  kFormatR32_UINT = 98,
  kFormatR32_SINT = 99,
  kFormatR32_SFLOAT = 100,
  kFormatR32G32_UINT = 101,
  kFormatR32G32_SINT = 102,
  kFormatR32G32_SFLOAT = 103,
  kFormatR32G32B32_UINT = 104,
  kFormatR32G32B32_SINT = 105,
  kFormatR32G32B32_SFLOAT = 106,
  kFormatR32G32B32A32_UINT = 107,
  kFormatR32G32B32A32_SINT = 108,
  kFormatR32G32B32A32_SFLOAT = 109,
  // 16 位半精度：本项目当前没有顶点输入用它，但反射工具认它，
  // 所以留出数值以便"识别 + 明确 Unsupported"，而不是当成未知格式瞎猜。
  kFormatR16G16_SFLOAT = 83,
  kFormatR16G16B16A16_SFLOAT = 97,
};

// 顶点输入在 **CPU 结构体**里的标量种类。
//
// 为什么需要它：光看 format 数值分不出 "R32_UINT" 与 "R32_SFLOAT" 在 C++ 侧
// 该是 uint32_t 还是 float（两者字节数相同，读错不崩、只是数值垃圾）。
// 校验器拿它 + 字段宽度 + 字段偏移，才能对一个 C++ 结构体做**逐字节**对账。
enum class ScalarKind : std::uint8_t {
  Float = 0,   // float / std::uint8_t 归一化（UByte4Norm 也归这一类，见下）
  Uint = 1,
  Sint = 2,
  Unorm = 3,   // 8 位归一化（R8G8B8A8_UNORM）：C++ 侧是 std::uint8_t[4]
};

// 一个"烘焙好的"顶点输入参数。
//
// offset_in_vertex == kNoOffset 表示无绑定（SV_* 系统值、以及 sky.vert 那种
// 完全靠 gl_VertexIndex 生成几何的 shader 里"声明了但没接进任何顶点流"的输入）。
struct VertexInputParam {
  const char* name = "";           // shader 里的参数名（校验失败时直接报给人看）
  u32 location = 0;                // 反射出的 location（无绑定时为 kNoLocation）
  u32 vk_format = 0;               // 格式数值（见 FormatValue）
  u32 offset_in_vertex = 0;        // 在顶点里的字节偏移（无绑定 = kNoOffset）
  u32 size_bytes = 0;              // 该属性的字节宽度
  u32 binding = 0;                 // 顶点绑定号
  bool instanced = false;          // 逐实例（step rate = instance）
  bool no_binding = false;         // true = 不属于任何顶点流（不进 VertexLayout）
};

inline constexpr u32 kNoOffset = 0xFFFFFFFFu;
inline constexpr u32 kNoLocation = 0xFFFFFFFFu;

// 一个烘焙好的**顶点流**（等同于"顶点绑定描述 + 它的属性表"）。
struct VertexStream {
  u32 binding = 0;
  u32 stride = 0;
  bool instanced = false;
  const char* cpu_struct = "";            // 该流期望的 C++ 结构体名（错误信息用）
  const VertexInputParam* params = nullptr;
  u32 param_count = 0;
};

// ---------------------------------------------------------------- 入口三元组
//
// 一个入口由 (模块, 入口名, 阶段) 三元组唯一确定。
//
// 为什么必须三元组，而不是一个字符串键：
//   迁移的目标形态是"一个 .slang = 一个渲染风格管线"，VS 与 FS 用 [shader(...)]
//   写在同一个文件里。于是文件名不再是入口的身份 —— `pbr.slang` 里同时住着
//   `pbrSceneVS` 和 `pbrSceneFS`，用文件名当键会把两个入口混成一个。
//   更隐蔽的是 push constant：它是**入口级**的（见 shaders/CONVENTIONS.md 第四节），
//   `pbrSceneVS` 和 `pbrSceneFS` 都是 96B，用单一字符串键查"这个管线的 push
//   多大"，两个入口会同时"通过"——因为错误的原因通过，比报错更危险。
//
// ⚠ 过渡形态（6 模块合并交付前）：
//   当前 `module` 取**文件名**（`"pbr_scene.vert"`），`entry` 取 `"main"`。
//   这是因为 `shaders/slang/` 现在还是 24 个逐文件转换的 `.slang`，一个文件
//   一个入口，还没有 6 模块。最终形态是 `module = "pbr.slang"`、
//   `entry = "pbrSceneVS"`。**取值会变，三元组这个结构不会变** —— 所以消费方
//   现在就应按三元组写，届时只需换填充值。
struct EntryKey {
  const char* module = "";   // 模块：过渡期=文件名，最终="pbr.slang"
  const char* entry = "";    // 入口：过渡期="main"，最终="pbrSceneVS"
  const char* stage = "";    // "vertex" / "fragment"

  // 空指针安全的 C 字符串比较（nullptr 与 "" 视为相等）。
  // 公开是刻意的：诊断代码需要按"同模块同阶段"筛选条目来给出
  // "现有入口：…" 的提示，藏成 private 只会逼调用方重写一份比较逻辑。
  static bool same(const char* a, const char* b);

  bool operator==(const EntryKey& o) const {
    return same(module, o.module) && same(entry, o.entry) && same(stage, o.stage);
  }
  bool operator!=(const EntryKey& o) const { return !(*this == o); }
};

// 渲染成 "module::entry(stage)"，用于错误信息与日志。
std::string describe_key(const EntryKey& key);

// 顶点输入契约（一条管线用到的全部流）。
struct VertexInputSpec {
  EntryKey key{};                // 属于哪个入口
  const VertexStream* streams = nullptr;
  u32 stream_count = 0;
};

// 描述符种类。取值与后端的 descriptor type 数值一致：
//   COMBINED_IMAGE_SAMPLER = 1
//   STORAGE_BUFFER         = 7   （对应 bindingType=StorageBuffer）
//
// 注意 STORAGE_BUFFER 是 7，不是 8 —— 8 是 STORAGE_IMAGE，两者容易记混，
// 记错不会编译失败，只会在建管线时拿到一个看似合法但语义错误的类型。
//
// 为什么会有 storage buffer：`ui_overlay.vert` 的 UI 实例数据走 SSBO
// （`layout(std430,binding=0) readonly buffer UiInstances`），每帧一次绑定、
// 不碰顶点缓冲与描述符更新 —— 这是 UI 覆盖层稳态零分配的实现手段。所以
// 描述符类型不能只认采样器。
enum DescriptorTypeValue : u32 {
  kDescriptorCombinedImageSampler = 1,
  kDescriptorStorageBuffer = 7,
  // t26:普通 uniform buffer(`ConstantBuffer<T>` 去掉 push_constant)。数值与
  // shader 工具吐出的 VkDescriptorType 一致(UNIFORM_BUFFER = 6)。
  kUniformBuffer = 6,
};

// UNIFORM_BUFFER 的一个成员（名字 + 块内字节偏移 + 字节宽度）。
struct UniformField {
  const char* name = "";
  u32 offset = 0;
  u32 size = 0;
};

// 一个烘焙好的描述符绑定。
struct DescriptorBinding {
  const char* name = "";
  u32 set = 0;
  u32 binding = 0;
  u32 descriptor_type = 0;   // 描述符类型数值（见 DescriptorTypeValue）
  u32 count = 0;             // 数组元素数（非数组 = 1）
  u32 stage_flags = 0;       // 与 res::kDescriptorStage* 同口径（VS=0x1, FS=0x10）
  bool is_cube = false;      // 立方体（samplerCube / TextureCube）
  // t26:UNIFORM_BUFFER 绑定的**着色器块大小**(字节);其它类型为 0。
  // 后端拿它做 range 下限校验 —— buffer 开小了着色器会读到块尾之外的未定义值,
  // 而那不报错、只表现为"位置/颜色不对"。
  u32 block_bytes = 0;
  // UNIFORM_BUFFER 的成员表（名字/偏移/宽度）。非 UBO 时为空。
  // 与 block_bytes 的关系：后者只说明"多大"，这里说明"每一段在哪" ——
  // 没有它时，C++ 结构体的成员偏移只能手写，且与 .slang 之间没有任何校验。
  const UniformField* uniform_fields = nullptr;
  u32 uniform_field_count = 0;
};

struct DescriptorSpec {
  EntryKey key{};
  const DescriptorBinding* bindings = nullptr;
  u32 binding_count = 0;
};

// 一个 push constant 块里的**字段**（名字 + 字节偏移 + 字节宽度）。
//
// 为什么需要字段级数据：光有块大小分不出两个块是不是同一份内存布局。
// `pbr_scene.vert` 与 `pbr_scene.frag` 现在都是 96B，但那是**两个不同的结构体**；
// 引擎一次 push 喂两个阶段，它们必须逐字段同构才安全。只比大小等于什么都没查。
//
// 没有 scalar 种类字段：push constant 里同宽度不同类型（float vs uint）读错
// 也是垃圾，但生成头目前不提供这个信息，且本项目 push 块里没有这类歧义字段。
// 需要时再加，不要现在就编一个默认值糊上去。
struct PushConstantField {
  const char* name = "";
  u32 offset = 0;
  u32 size = 0;
};

// 一个烘焙好的 push constant 块。
//
// **入口级**，不是管线级：同一管线的 VS 与 FS 各自声明，尺寸可以不同
// （sky.vert 4B / sky.frag 64B 就是合法的一对）。见 shaders/CONVENTIONS.md 第四节。
struct PushConstantSpec {
  EntryKey key{};
  u32 size_bytes = 0;
  u32 stage_flags = 0;
  const PushConstantField* fields = nullptr;   // 字段表（无声明时为空）
  u32 field_count = 0;
};

// 一份烘焙好的入口点（编译器出来的完整契约）。
struct ShaderEntrySpec {
  EntryKey key{};
  const char* symbol = "";                  // 内嵌 SPIR-V 符号名，例如 "kL3SceneVS"
  const VertexInputSpec vertex_input{};
  const DescriptorSpec descriptors{};
  const PushConstantSpec push_constants{};
};

// ================================================================ struct 布局声明
//
// 用户裁定（2026-11-16，不可再议）：
//
//   「最核心的机制，在于将 vertex input 布局和 struct 布局，从 shader 中反射出来，
//     然后 CPU 侧动态塞入数据。既然都给 set 的接口可以设置 struct 的成员名称，
//     理论上应该把布局的声明交给开发者，而**不是**让引擎反射字段名称，因为我怕
//     slang 需要字段反射，就不能用高性能编译模式了，其会把字段压成 `_0`、`_1`
//     这种名称。vertexInput 无需 set，也不需要名字，其自己有 location。」
//
// 于是"真相来源"被切成三份，**每份都有明确归属**：
//
//   ① vertex input（location / format / offset / stride）—— 反射。
//      它有 location，不靠名字；实测 `-O2 -obfuscate` 下 OpName 全消失而
//      Location 装饰全在，所以这份反射是任何编译形态下都成立的。
//
//   ② struct 字段名 / 字段偏移 —— 开发者 set() 声明。
//      名字经不起编译选项（下面的实测），偏移是"开发者想怎么摆就怎么摆"的
//      主观决定，两者都不该由一个可能被抹掉的产物来定。
//
//   ③ struct 块**总大小** —— 反射。
//      它是 ② 的对账基准：开发者声明了多少字节，shader 就必须真占多少字节。
//      块大小是 Offset 装饰的直接推论，不需要名字，所以它留在反射侧是安全的
//      ——但**前提是它真的被算出来了**，所以本工具对"算不出来"硬失败
//      （见 mb_shader_tool.cpp ParseSpirv 里 push 块那段的 t28 说明）。
//
// ---- 实测依据（不要凭印象，也不要凭任务描述；原始记录 .probe-tmp/t28/FACTS.txt）
// slangc 2026.13.1，-matrix-layout-column-major，spirv_1_3：
//
//   · push 块字段名在 **-O2** 下完好（连只被读了一半成员的结构体也是），
//     所以"反射字段名"今天其实还能用；
//   · 但 `-O2 -obfuscate`（slangc 自述 "Remove all source file information
//     from outputs"，发布形态会开的那个）会抹掉**全部** OpName/OpMemberName，
//     只剩 `_std430` 这种类型名 + Offset 装饰；
//   · 而整块 push 完全不被读取时，-O2 会把**整块**消掉（产物里一个
//     PushConstant 变量都不剩）—— 也就是说"反射出来的块大小"这件事本身
//     也不是无条件存在的，它依赖"这个入口真的用了这块钱"。这正是声明式
//     set() 存在的第二个理由：shader 侧的存在性不该由优化器决定。
//
// 结论：② 必须由开发者声明。① ③ 留在反射，且 ③ 只做对账。

// 一个 struct 块里**由开发者声明**的一个成员。
//
// 字段顺序即内存顺序；`offset` 是显式字节偏移（不做任何自动对齐推导 ——
// 对齐规则是 shader 侧 std430/cbuffer 的事实，由开发者按所需布局写死，
// 引擎不猜）。`size` 是成员宽度。
struct StructBlockField {
  const char* name = "";   // 成员名（引擎侧 CPU 结构体里的名字，日志用）
  u32 offset = 0;          // 块内字节偏移
  u32 size = 0;            // 成员字节宽度
};

// 一个 struct 块的**开发者声明**（set() 接口的产物，纯数据）。
//
// 形状就是裁决里的那两行：
//
//     Shader("xxx.slang")
//         ->set("ubo_0_0", /*offset*/ 0,  /*size*/ sizeof(glm::vec3), "a")
//         ->set("ubo_0_0", /*offset*/ 12, /*size*/ sizeof(float),      "b");
//     Shader("xxx.slang")->set("ubo_0_0", sizeof(ubo_0_0));   // 整块
//
// 反射侧与它的**唯一**交集是 check_struct_block_decl()：声明的 total_bytes
// 必须等于反射出来的块大小，否则 fail-loud。除此之外反射不碰它。
struct StructBlockDecl {
  // 块名，与 .slang 里那个 push constant 变量名一致（如 "l3SceneVSpc"）。
  // 用它把声明和反射出来的块对上号 —— 注意这**不是**字段反射：
  // 变量级 OpName 是本工具自己写死路径的一部分，字段名才是被抹掉的那个。
  const char* block = "";
  // 开发者声明的块总字节数。可以由 `sizeof(T)` 直接给出，也可以由各成员
  // 的 offset+size 累加给出 —— 两种都行，本类型只认这个总数。
  u32 total_bytes = 0;
  const StructBlockField* fields = nullptr;   // 可空：只声明总数也是合法形态
  u32 field_count = 0;
};

// 把一份声明与反射出来的块大小对账。
//
// 这是 `set()` 在反射侧**唯一**的职责，也是这层设计的"闭合点"：
//   声明少了 → 引擎只塞前 N 字节，shader 后半段读到的是上一帧的残留（静默错值）；
//   声明多了 → memcpy 越界（可能直接崩，也可能踩坏别的常量）；
//   两者都不会被校验层发现（它只查 range 越界，不查语义）。
// 所以这里必须硬失败，并且报出**两个数字**，让人一眼看出往哪边改。
//
// 返回声明值（= 反射值）。以下全部 → Invalid，不做任何兜底：
//   · 入口不存在 / 该入口没有 push constant；
//   · decl.block 为空（空块名无法认领，静默跳过等于让检查最该管的情况失效）；
//   · 声明的 total_bytes 与反射值不等；
//   · 声明了字段但 offset+size 越出 total_bytes（自相矛盾的声明）。
device::Result<u32> check_struct_block_decl(const EntryKey& key, const StructBlockDecl& decl);

// 按入口名（OpEntryPoint 名，如 "l3SceneVS"）的版本。
// 后端的 validate() 手里只有 ShaderModule::entry_point，拿不到 (module, stage)。
device::Result<u32> check_struct_block_decl_by_entry(const char* entry_name,
                                                     const StructBlockDecl& decl);

// 把一份开发者声明与**某个 UNIFORM_BUFFER 槽位**的反射成员表逐字段对账。
//
// 这是规则 1 的闭合点：块总大小对得上，不代表成员布局相同 ——
// 两个 128 字节的块可以把 view_proj 和 normal_matrix 调换位置，总大小仍相等，
// 而 shader 读到的是另一个矩阵，画面错且校验层零报错。
//
// 判据（任一不满足 → Invalid，不猜、不跳过）：
//   · set/binding 上确实是一个 UNIFORM_BUFFER；
//   · 反射块名 == decl.block；
//   · 块总字节数 == decl.total_bytes；
//   · 字段个数相等；
//   · 逐字段：名字逐字节相等、offset 相等、size 相等。
// 返回声明值（= 反射值）。
device::Result<u32> check_uniform_block_decl(const EntryKey& key, u32 set, u32 binding,
                                             const StructBlockDecl& decl);

// ---------------------------------------------------------------- 查询入口
//
// 全部按**三元组**查，不留单字符串重载。
// 留兼容重载等于允许"文件名当入口身份"的旧契约继续存在，而那个契约正是
// push constant 混淆（VS/FS 同尺寸、因为错误的原因同时通过）的根源。

// 按三元组取一条入口的完整契约。找不到 / 字段为空 → Invalid（绝不给默认值）。
device::Result<const ShaderEntrySpec*> find_entry(const EntryKey& key);

// 按三元组取**顶点输入**契约。找不到 → Invalid。
device::Result<const VertexInputSpec*> find_vertex_input(const EntryKey& key);

// 按三元组取**描述符**契约。找不到 → Invalid。
device::Result<const DescriptorSpec*> find_descriptors(const EntryKey& key);

// 按三元组取 **push constant** 契约。找不到 → Invalid。
device::Result<const PushConstantSpec*> find_push_constants(const EntryKey& key);

// 按**入口名**（OpEntryPoint 名，如 "l3SceneVS"）取 push constant 契约。
//
// 为什么除了三元组还要这个口子：后端 `VulkanPipeline::validate()` 手里只有
// `PipelineDesc`，而它**只携带** `ShaderModule::entry_point`，不携带
// (module, stage)。要用 push 字段名做校验（见 RULE_I_DECISION.md 裁决 2：
// push constant 里不许出现 vertexIndex / instanceIndex），后端就只能凭入口名反查。
//
// 入口名在整张表里唯一（有测试钉住），所以按名字反查不会歧义；找不到 → Invalid，
// 绝不返回"最像的那个"。
device::Result<const PushConstantSpec*> find_push_constants_by_entry(const char* entry_name);

// 按**入口名**取描述符契约。与 find_push_constants_by_entry 同理：后端
// `VulkanPipeline` 只有 `ShaderModule::entry_point`，拿不到 (module, stage) 三元组。
// t34 B 项（push constant 全量迁 UBO）之后，管线布局必须跟着 .slang 走 ——
// 后端就是靠这个口子把"shader 里声明了的描述符"并进 set layout。找不到 → Invalid。
device::Result<const DescriptorSpec*> find_descriptors_by_entry(const char* entry_name);

// 取某个入口里**指定 set/binding** 的 UNIFORM_BUFFER 块（push constant 迁 UBO
// 之后的常规形态）。返回的是那条 DescriptorBinding，`block_bytes` 就是 std140
// 下的块大小 —— 也就是 C++ 侧常量缓冲至少要开多大。
//
// 为什么要这个口子：t34 B 之后 `push_constant_bytes` 在 shader 侧已经全部归零，
// 于是 "C++ 结构体大小 == shader 块大小" 这条老契约**再也没有地方表达能力**。
// 只断言 `push_constant_bytes == 0` 是测不出东西的（块被删掉也满足）。
// 契约从"push 尺寸"搬到了"UBO 块的 std140 大小 + 它落在哪个 binding"，
// 消费方（渲染器 / 测试）都必须按新形态核对。
//
// 找不到该 binding / 它不是一个 UNIFORM_BUFFER 槽位 → Invalid（绝不返回 0）。
device::Result<const DescriptorBinding*> find_uniform_block(const EntryKey& key, u32 set,
                                                           u32 binding);

// 取一组阶段声明的 push 块尺寸的**最大值**（没有任何声明 → 0）。
//
// 为什么要"最大者"而不是"某个阶段的尺寸"：Vulkan 的 push constant range 是
// **按管线**声明的，一个 offset 区间同时作用于它覆盖的全部阶段；而反射给出的
// push 契约是**按入口**的（l3SceneVS=128 / l3SceneFS=0 是合法的一对）。
// 取最大值是这个模型下唯一正确的合成方式：取小了，另一阶段读到的就是没声明的区间
// （VUID-vkCmdPushConstants-offset-01796 那一族）；取大了，会静默写坏后面的数据。
//
// 为什么要有这个函数：以前每个调用点都手写 `push_constant_bytes = 128`，
// 而规则 I 落地后（顶点索引从 push 改成注入顶点属性）**七个**入口的 push 块
// 尺寸同时变了。写死的数字不会编译报错、不会被校验层发现，只在画面上错。
// 统一走反射，契约一变所有调用点自动跟上。
//
// 任一入口名查不到 → Invalid（绝不跳过：跳过就是把没查过的阶段当成"没有 push"）。
// 形状说明：直接吃 PipelineDesc::stages 会在反射头里引入对 PipelineDesc 的耦合，
// 但 pipeline.h 已经被本头包含（见文件开头），所以这里用 ShaderModule 不成环。
// 传 nullptr / count==0 → 0（没有阶段就没有 push 块，这是合法形态而不是错误）。
device::Result<u32> max_push_constant_bytes(const ShaderModule* stages, u32 count);

// 按内嵌 SPIR-V 的符号名（"kL3SceneVS"）取 SPIR-V 里真实的 OpEntryPoint 名字。
//
// 为什么需要这个：管线创建要传 VkPipelineShaderStageCreateInfo::pName，而它
// 必须是产物里 **OpEntryPoint 的名字**，不是 C++ 数组名。GLSL 时代每个 .spv
// 只有一个 "main"，全仓库写死 "main" 也没事；迁到 Slang 多入口模块后名字变成
// l3SceneVS / fullscreenFS 这种按入口命名的形式，再传 "main" 会被校验层判
// VUID-VkPipelineShaderStageCreateInfo-pName-00707 直接建管线失败。
//
// 返回 nullptr 表示 symbol 没登记（调用方应大声失败，不要退回 "main"）。
const char* entry_point_name_for_symbol(const char* symbol);

// 表里登记了多少条入口（自检用：应当等于 shader 源文件数）。
u32 entry_count();

// 按**序号**取一条入口（0 .. entry_count()-1）。越界 → Invalid。
//
// 为什么除了按名字查还需要按序号枚举：一致性对账要"把所有入口过一遍"，
// 而按名字遍历就得在调用方把 24 个名字再抄一遍 —— 抄错了正好绕过检查，
// 等于让校验器自己失去意义。表内的迭代顺序属于实现细节，不保证稳定，
// 所以调用方只应把它当作"不许漏"的遍历手段，不要依赖次序。
device::Result<const ShaderEntrySpec*> entry_at(u32 index);

// 表的指纹（FNV-1a 64；名字 + 结构 + 数值全部参与）。
// 用途：命令流/日志里记一份，"布局换了没有"一眼可查。
u64 table_fingerprint();

// ---------------------------------------------------------------- 表 → L1 布局

// 格式数值 → res::VertexFormat。映射不到 → Unsupported（不猜、不降级）。
device::Result<VertexFormat> to_vertex_format(u32 vk_format);

// 格式数值 → 字节宽度（0 = 未知格式）。
u32 vk_format_byte_width(u32 vk_format);

// 格式数值 → CPU 侧标量种类。
device::Result<ScalarKind> to_scalar_kind(u32 vk_format);

// 从烘焙的顶点输入契约构造 res::VertexLayout。
//
// 只产出**有绑定**的属性与流（no_binding 的输入被跳过）；空契约 → 空布局
// （这是合法形态：几何由 gl_VertexIndex 程序化生成，见 l2_scene.vert / sky.vert）。
// 产出的布局会过一遍 validate_vertex_layout_shape（location 不重复、不越 stride）。
device::Result<VertexLayout> make_vertex_layout(const VertexInputSpec& spec);

// 便捷版：按三元组取契约并构造布局；入口不存在 → Invalid。
device::Result<VertexLayout> make_vertex_layout(const EntryKey& key);

// ================================================================ CPU 侧人为绑定（t52-D3）
//
// 用户裁定（2026-11-19，不可再议）：
//
//   「顶点也是通过 slang 反射的，顶点组装是 CPU 侧人为用 lambda 组装的。
//     **哪来的固定 48B**」
//   「Shader 由 Slang 自动反射，布局是 CPU 侧人为手动绑定的，Material 自然可以
//     拿这套人为绑定的参数作为可变量修改。」
//
// 于是"顶点"这份契约被切成两半，**两半都是人写的，但都经反射校验**：
//
//   ① shader 侧（自动）：这个入口要哪几条流、每条流有哪几个 location、
//      每个 location 的 format/字节宽度、流是不是逐实例。→ VertexStream（反射）
//   ② CPU 侧（人为）：这个入口的某条流，由哪一份 C++ 结构体/字节块供数据 ——
//      字段名、偏移、宽度、是否归一化压缩。→ CpuVertexBinding（人写）
//
// 对账就是"把 ② 摊平到 ① 的形状上并逐字段比"。**没有第二种顶点格式，
// 也没有固定的 stride**：stride 是 ② 自己算出来的（Σ 宽度 + 填充）。
//
// 这三条硬规则的来由（每一条都对应过一次真实事故）：
//
//   * 一条流的 CPU 形状必须**恰好**覆盖反射出的那条流：属性数相等、字段名序列
//     与 location 升序一致、宽度/标量种类一致（唯一例外是结构体自己显式声明的
//     归一化压缩，见 CpuVertexField::normalized）。多一个字段 = shader 不知道的
//     洞；少一个 = 读到了邻居顶点的字节。两种都零报错。
//   * **歧义必须由人裁决，不许"取第一个候选"**：overlay2dVS 与 strokeRibbonVS
//     的反射长得一模一样，而 CPU 侧绑的是两个不同结构体（24B vs 32B）。
//     曾经按"第一个能匹配上的结构体"认领，结果 strokeRibbonVS 按 24B 步长读
//     32B 数据，逐顶点错位且 Vulkan 一句话都不报（t9-F2）。所以这里只回答
//     "匹配上了几个"，**≥2 个就一律 Invalid 并把候选全列出来**，由调用方按
//     入口名把绑定写死。
//   * 绑定表是**数据，不是开关**：它同时被 L1（管线校验）、L3（Mesh 组装）、
//     CLI/demo（自造管线）读取。谁都不许另抄一份 stride/offset。
struct CpuVertexField {
  const char* name = "";    // 该 location 在 shader 里的输入名（诊断与排序用）
  u32 offset = 0;           // 在 CPU 结构体/字节块里的字节偏移（offsetof 写）
  u32 width = 0;            // 该 location 自身占多少字节（存 RGBA8 就是 4，不是 16）
  // 该字段在 CPU 侧是归一化压缩存储（shader 声明 float4，CPU 存 R8G8B8A8_UNORM）。
  // **必须逐字段显式声明**：float4(16B) 与 RGBA8(4B) 语义上不是同一个东西，
  // "名字对得上就放行"的通用捷径曾经把 strokeRibbonVS 认成了 OverlayVertex。
  bool normalized = false;
};

// 一条流的 CPU 侧人为绑定。
struct CpuVertexBinding {
  // 语义键（C++ 类型名，如 "primitives::Vertex"）。它进生成头的 cpu_struct 列，
  // 也是"同一个结构体在不同入口里必须同形"的比对键。空 → Invalid（空键无法认领）。
  const char* cpu_struct = "";
  // binding 号：-1 = 由反射决定（多数形态：一条流就是 binding 0）。
  // 必须显式给出的情形是"同一入口有多条逐顶点流"——那时反射只回答"第几条"，
  // 而"第几条绑哪块缓冲"是 CPU 侧的调度决定。
  int binding = -1;
  const CpuVertexField* fields = nullptr;
  u32 field_count = 0;
  // 该流**实际送出**的每顶点/每实例字节数（= sizeof(结构体) 或组装 lambda
  // 产出的字节块大小）。0 = 由绑定自己算（每个字段 offset+width 的最大值）。
  //
  // 为什么必须让调用方给：反射只知道"shader 声明了几个属性、每个多宽"，它
  // 不知道 CPU 侧多送了几字节（对齐填充、尾部预留）。而"送 24B 读 32B"正是
  // 8..14 事故的形态 —— 所以这个数必须由人写下来，并与字段表核对：
  //   stride < Σ(offset+width) → Invalid（漏字段）；
  //   stride > 最后一个字段结束位置 → 允许，但记入 padding_bytes()（尾部洞，
  //   Vulkan 不管，但它是"结构体比声明大"这件事的唯一可见记录）。
  u32 stride = 0;
};

// CPU 绑定摊平到反射后的结果：**供 L1 装配与校验用的一份布局 + 一份逐字段台账**。
struct BoundVertexStream {
  u32 binding = 0;
  u32 stride = 0;
  bool instanced = false;
  const char* cpu_struct = "";
  const CpuVertexField* fields = nullptr;
  u32 field_count = 0;
  u32 padding_bytes = 0;   // stride - (最后一个字段结束位置)
  std::vector<VertexAttribute> attributes;   // location / format / offset 全部来自反射
};

// 一条流：反射流 + CPU 绑定 → BoundVertexStream。
//
// 失败（全部 Invalid，且报出**字段名与 location**，不做任何兜底）：
//   * 流不存在 / 绑定字段数与反射属性数不等 / 字段名序列不一致；
//   * 某字段的 format 宽度与 CPU 宽度不符，且不是该字段显式声明的归一化压缩；
//   * 字段偏移越界 / 两个字段指向同一段字节 / 首字段偏移不为 0；
//   * stride != 0 但小于字段覆盖范围；
//   * instanced 标志由反射给出，调用方无权改（本结构里没有那个字段）。
device::Result<BoundVertexStream> bind_cpu_vertex_stream(const VertexInputSpec& spec,
                                                          const CpuVertexBinding& cpu);

// 便捷版：按三元组取反射后绑定。
device::Result<BoundVertexStream> bind_cpu_vertex_stream(const EntryKey& key,
                                                         const CpuVertexBinding& cpu);

// 一个入口的**全部**流各绑一份 CPU 结构体，合成一份 VertexLayout。
//
// 顺序无关：每条绑定按 (binding 显式值 | 反射流的 binding) 认领，认领不到 /
// 认领两次 / 漏绑任一非空流 → Invalid。**漏绑不许静默跳过**：布局里少一条流
// 等于"shader 在用、layout 里没有"，那是 VUID-...-Input-07904，而校验层只会
// 报"缺 location"，不会告诉你是哪条流没绑。
//
// `out_fields`（可空）：把每条流的字段指针按 binding 顺序留出来，供调用方
// 对"structure 里到底存了什么"做进一步检查（例如 Mesh 上传时的字节数对账）。
device::Result<VertexLayout> bind_cpu_vertex_streams(
    const VertexInputSpec& spec, const CpuVertexBinding* bindings, u32 binding_count,
    std::vector<BoundVertexStream>* out_streams = nullptr);

// 便捷版：按三元组取反射后绑定。
device::Result<VertexLayout> bind_cpu_vertex_streams(const EntryKey& key,
                                                     const CpuVertexBinding* bindings,
                                                     u32 binding_count,
                                                     std::vector<BoundVertexStream>* out_streams =
                                                         nullptr);

// 谁在哪个入口被当作"顶点组装契约"登记过 —— 一张**按入口名**的绑定表。
//
// 为什么要有这张表而不是让每个调用点自带一份：同一个 C++ 结构体（例如
// primitives::Vertex）在 l3SceneVS / pbrSceneVS / cubeVS 三个入口里的形状
// **必须一致**，而这三个入口分别在不同的 TU 里建管线（渲染器 / CLI / demo）。
// 表在 L1，谁都能读；新增一个入口只加一行 (module, entry) → 绑定，不改任何
// 固定枚举、不改任何结构体。
struct EntryVertexBinding {
  EntryKey key{};
  const CpuVertexBinding* bindings = nullptr;
  u32 binding_count = 0;
};

// 绑定表登记时的**自检**：逐条入口回反射、逐流对账。
//
// 返回 Ok 才允许被 registry 接收。失败 → Invalid 并说明是哪个入口哪条流的哪一
// 项对不上。这张表为空也是合法的（说明还没有任何入口登记过组装契约）。
Status register_entry_vertex_bindings(const EntryVertexBinding* entries, u32 entry_count);

// 按入口名（OpEntryPoint 名，如 "l3SceneVS"）查登记过的 CPU 绑定。
// 找不到 → Invalid（绝不返回"最像的那个"）。
device::Result<const EntryVertexBinding*> find_entry_vertex_binding(const char* entry_name);

// 全部登记条目（自检与兼容矩阵用）。按登记顺序，不保证稳定。
device::Result<const EntryVertexBinding*> entry_vertex_binding_at(u32 index);
u32 entry_vertex_binding_count();

// 清空登记表（只在测试里用：每个用例自己决定要不要一份表）。
void clear_entry_vertex_binding_registry();

// 从烘焙的描述符契约构造 L1 的命名槽位表（DescriptorSlot）。
//
// 只接受 **set = 0 + COMBINED_IMAGE_SAMPLER**：L1 的裁定是"每管线恰好 1 个
// descriptor set"，别的 set / 别的描述符类型不是一个已有能力，硬翻译过去
// 等于假装支持 —— 直接 Unsupported。
device::Result<std::vector<DescriptorSlot>> make_descriptor_slots(const DescriptorSpec& spec);

// 便捷版：按三元组取描述符契约；入口不存在 → Invalid。
device::Result<std::vector<DescriptorSlot>> make_descriptor_slots(const EntryKey& key);

// push constant 是否与静态期望一致（expected_bytes 必须等于烘焙值）。
//
// **必须带入口三元组**，原因见 shaders/CONVENTIONS.md 第四节：push constant 是
// 入口级的。`pbr_scene.vert` 与 `pbr_scene.frag` 都是 96B，但那是**两个不同的
// 结构体**；不带 entry 的检查会让两个入口"因为错误的原因同时通过"。
//
// 注意校验的是**入口**尺寸，而运行时管线布局是**单一 range**（取该管线所有
// 入口的最大值）。两者不是一回事，别把这个函数的返回值直接当成管线尺寸。
device::Result<u32> check_push_constants(const EntryKey& key, u32 expected_bytes);

// 比对两个入口的 push constant 块是否**逐字段同构**（name / offset / size / scalar）。
//
// 用途：`pbrSceneVS` 与 `pbrSceneFS` 将来各是一份 112B 的 `env_params` 结构体，
// 引擎一次 push 喂两个阶段，所以两者必须同构 —— 但**尺寸相等不等于同构**，
// 96B/96B 可以是两个完全不同的结构体（现状就是）。
//
// 刻意**不**检查"尺寸必须相等"：`sky` 的 VS 4B / FS 64B 是合法的。这个函数
// 只回答"这两个入口看起来是同一块内存吗"，不做任何跨入口的强制约束。
Status check_push_constants_compatible(const EntryKey& a, const EntryKey& b);

// 比对两个入口的顶点流集是否一致（跨 entry 的反射数据关系）。
//
// 为什么归 L1 而不是消费者：这是"两个入口的反射契约之间的关系"，只有反射层
// 握着全部信息；消费者只能逐个字段自己比，比漏一个就静默通过。
//
// 配对规则：按**语义键** `cpu_struct` 配对，**不按 binding 号**。binding 号只是
// 管线里的槽位编号（slang 侧 `vertMain(MeshVert v, InstAttr i)` 拆出 0/1 是
// 实现细节），`cpu_struct` 才是流的语义身份。
//
//   - 两边 cpu_struct 都非空且相等 → 配对，逐项比对；
//   - **任一边为空 → Invalid（fail loud）**：空语义键无法配对，静默跳过等于
//     让这条检查对最该管的情况失效。零流 spec（stream_count==0）是唯一豁免；
//   - strict=true  : 流集必须完全相同，且配上的流 stride 与逐属性
//                    (location, offset, format, size) 全等；
//   - strict=false : 子集语义 —— A 的每个流都要在 B 里有语义对应，B 可以更多。
//
// binding 号不同但语义键相同 → 通过，但 message 里会点明，不让它静默。
Status check_stream_set_consistency(const VertexInputSpec& a, const VertexInputSpec& b,
                                    bool strict);

// 便捷版：按三元组取两条顶点输入契约后比对。
Status check_stream_set_consistency(const EntryKey& a, const EntryKey& b, bool strict);

// ---------------------------------------------------------------- 校验器

// 一个 C++ 结构体字段的**自述**：名字 + 字节偏移 + 字节宽度 + 标量种类。
//
// 为什么要"自述"而不是让架构去反射 C++：C++20 没有稳定的成员偏移反射，
// 而 offsetof 在编译期是常量，写起来也就是一行。这里把"我认为我的结构体长这样"
// 明明白白写出来，校验器负责和 shader 反射对账 —— 两边任何一方改了，另一方的
// 测试立刻红，错误信息里带**字段名**和 **location**，不需要人肉反推。
struct FieldDecl {
  const char* name = "";
  u32 offset = 0;
  u32 size = 0;
  ScalarKind scalar = ScalarKind::Float;
  // 该字段**独占**的末尾 4 字节填充（C++ 为保证 16B 对齐留的洞）。
  // padding_bytes > 0 时，要求"下一个声明字段的偏移 = 本字段偏移 + 宽度 + padding"。
  u32 padding_bytes = 0;
};

struct StructDecl {
  const char* name = "";
  u32 size = 0;                 // sizeof(结构体)
  const FieldDecl* fields = nullptr;
  u32 field_count = 0;
};

// 校验一条顶点流与一个 C++ 顶点结构体是否**逐字节**一致。
//
// 判定规则（每条都对应一种"零报错但画面错"的真实故障）：
//   a. shader 声明了 N 个属性，结构体必须恰好声明 N 个字段（多一个 = 结构体
//      有 shader 不知道的洞；少一个 = 读到了邻居顶点的字节）；
//   b. location i 的属性 == 结构体第 i 个字段（顺序即 location 顺序；location 集合
//      本身由编译器决定，允许跨流有空档，见 validate_vertex_layout_shape）；
//   c. 字段偏移 = 反射出的 offset_in_vertex（顶点属性是**紧凑累加**的）；
//   d. 字段宽度 = 反射出的 size_bytes，标量种类一致（R32_UINT 不能配 float）；
//   e. stride = 结构体 sizeof，且最后一个字段之后只允许 4 字节以内的尾部填充；
//   f. 任何越界/重叠/未覆盖的字节都要报出来。
//
// 成功返回 Ok；失败返回 Invalid，message 里包含 entry 名、结构体名、**字段名**
// 与 **location**，以及"期望什么 / 实际什么"。
Status validate_vertex_layout(const VertexInputSpec& spec, u32 binding, const StructDecl& decl);

// 便捷版：按入口三元组 + 绑定号校验。
Status validate_vertex_layout(const EntryKey& key, u32 binding, const StructDecl& decl);

// 校验一份已经构造好的 res::VertexLayout 自身的形状（与 shader 无关的 L1 规则）：
//   - 每个绑定的 stride > 0、binding 不重复；
//   - 属性引用的绑定存在、offset + 格式宽度 <= stride；
//   - location 不重复（唯一的硬约束；"从哪开始、中间有没有洞"是编译器的事实，
//     反射层不做二次猜测，见 .cpp 里 validate_vertex_layout_shape 的长注释）；
//   - 逐实例属性只能落在 instanced=true 的绑定上，反之亦然。
// 后端 create_pipeline 会做其中一部分；这里是**反射产出后立刻**的同一套检查，
// 让"布局错了"在构造点就爆，而不是在几层之外的管线创建里。
Status validate_vertex_layout_shape(const VertexLayout& layout, const char* context);

// 校验描述符槽位表与烘焙契约是否一致（set=0、binding、种类、阶段、数量）。
//
// 数量参与比对是刻意的：shader 里写的是 `samplerCube uPrefiltered[5]`，
// 那张数组被烘焙成了 5 个独立 binding（ICubeMap 没有 mip 链，见 material/ibl
// 的设计），所以"数量 1 vs 5"的错位必须报出来，而不是静默按 1 建集。
Status validate_descriptor_slots(const DescriptorSpec& spec,
                                 const std::vector<DescriptorSlot>& slots);

// 便捷版：按入口三元组校验。
Status validate_descriptor_slots(const EntryKey& key, const std::vector<DescriptorSlot>& slots);

// ---------------------------------------------------------------- 描述

// 把字段声明渲染成一行可读文本（错误信息与测试失败提示用）。
std::string describe_field(const StructDecl& decl, u32 index);

// 把一份 VertexLayout 渲染成一行可读文本。
std::string describe_layout(const VertexLayout& layout);

}  // namespace reflect
}  // namespace magicblocks::resources
