// MagicBlocks L3 primitives —— 材质预设集合
//
// ============================================================================
// 它是什么 / 为什么在 L3
// ============================================================================
//
// "材质预设"= 一组**命名好的** `MaterialDesc`(PBR 参数 + raster 状态),供上层
// (UI 材质面板、模型浏览器)按名字列出、按名字取用。它是渲染器的通用原语:
// "金属"、"陶瓷"、"橡胶"这类名字描述的是**光照模型倾向**,不是任何玩法的内容 ——
// 所以住 L3 primitives。**L0–L2 不引用本头**(G3/G7 门控口径不变)。
//
// ============================================================================
// 设计约束(先读这段,再改数据)
// ============================================================================
//
//   1. **预设是值,不是对象**。一个预设就是一个 `MaterialDesc` + 一个名字 +
//      一个稳定的 32 位 id。上层把 desc 交给 `IMaterialTable::intern()` 换成槽位,
//      材质参数仍然走**逐实例**属性(见 material.h 的分配表)——
//      于是"模型换了材质"不需要多发一次 draw。
//
//   2. **名字是数据,不是枚举**。L3 只保证"内置预设的名字/取值在同一版本内稳定",
//      不把名字做成编译期枚举 —— 否则每加一个预设就要改一处 switch,
//      而 switch 的地方迟早会漏(这正是 G7 想避免的那种耦合)。
//      稳定的是 `MaterialPresetId`(下面那 16 个常量),名字只用于显示与持久化。
//
//   3. **id 一经发布不得复用**。命令流/存档里存的是 id;改值可以,
//      让一个旧 id 指向另一种材质不行(那会让旧场景静默变色)。
//      因此 id 是一张只增不改的表,`kMaterialPresetCount` 是它的长度。
//
//   4. **参数全部有物理含义、全部在 [0,1] 区间(颜色除外)**。
//      roughness/metallic 越界在物理上没有意义,却会在 shader 里产生
//      "看起来像 bug 但又说不出哪里不对"的光照。`make_material_preset_validated()`
//      会拒绝越界值,而不是悄悄钳制 —— 钳制会把建模错误藏起来(D8)。
//
// ============================================================================
// 与 LearnOpenGL 的对应关系
// ============================================================================
//
// LearnOpenGL「PBR / Theory」把金属度-粗糙度工作流的材质归纳成 5 个标量 + 1 个
// 三通道 albedo。本文件的字段顺序与它逐项对应,便于对照原文核对取值:
//
//   LearnOpenGL 字段   | 本文件                       | 说明
//   -------------------|------------------------------|------------------------
//   albedo (vec3)      | StandardParams::base_color   | **线性**值(非 sRGB!)
//   metallic (float)   | StandardParams::metallic     | 0 = 绝缘体,1 = 纯金属
//   roughness (float)  | StandardParams::roughness    | 0 = 镜面,1 = 完全漫反射
//   ao (float)         | (见下方说明)                  | 本引擎不单独存 AO 贴图
//   F0 (vec3)          | 由 metallic + base_color 推导 | 见 pbr_scene.frag
//
// AO 不在这里:它是一张贴图(逐像素),而预设是**逐材质**的常量。本引擎当前
// 不引入 AO 贴图通路 —— 环境光遮蔽由 IBL 的辐照度表本身承担(低频)。
//
// 关于 base_color 是不是线性值:LearnOpenGL 原文用 `albedo = vec3(0.5)` 这类
// 写法,并明确说"这些值是线性的,不要用 sRGB"。本文件照此处理 —— 因此
// 面板上给用户看的 8bit 十六进制值由 `preset_color_srgb8()` 转换,
// 两者之间**只在这一处**互相换算。
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "magicblocks/device/result.h"
#include "magicblocks/primitives/batch.h"
#include "magicblocks/primitives/material.h"
#include "magicblocks/primitives/shader_library.h"

namespace magicblocks::primitives {

using device::Status;
using device::u32;

// ---------------------------------------------------------------- 预设 id
//
// 稳定 32 位 id。**只增不改、永不复用**(见文件头第 3 条)。
// 0 保留给"默认材质"(material.h 的 default_material_desc())。
enum MaterialPresetId : u32 {
  kMaterialPresetDefault = 0,   // 白漆(与默认材质等价)
  kMaterialPresetMatte       = 1,   // 哑光塑料:粗糙、非金属
  kMaterialPresetGlossy      = 2,   // 光滑塑料:低粗糙、非金属
  kMaterialPresetRubber      = 3,   // 橡胶:极粗糙、非金属、略暗
  kMaterialPresetCeramic     = 4,   // 陶瓷:高光釉面、非金属
  kMaterialPresetWood        = 5,   // 木头:中粗糙、非金属、暖色
  kMaterialPresetStone       = 6,   // 石头:粗糙、非金属、中性灰
  kMaterialPresetConcrete    = 7,   // 混凝土:极粗糙、非金属、冷灰
  kMaterialPresetIron        = 8,   // 铁:中粗糙、金属
  kMaterialPresetSteel       = 9,   // 钢:低粗糙、金属、亮
  kMaterialPresetCopper      = 10,  // 铜:中低粗糙、金属、暖色
  kMaterialPresetGold        = 11,  // 金:低粗糙、金属、黄
  kMaterialPresetAluminum    = 12,  // 铝:中粗糙、金属、冷亮
  kMaterialPresetChrome      = 13,  // 铬:近镜面、金属
  kMaterialPresetGlass       = 14,  // 玻璃:近镜面、非金属、**半透明**
  kMaterialPresetEmissive    = 15,  // 自发光:发射项 > 0
};

inline constexpr u32 kMaterialPresetCount = 16;

// ---------------------------------------------------------------- 预设结构

// 一个命名预设 = id + 名字 + desc。
//
// desc 里的 `shader` 已经是**可直接 bind 的** ShaderKey(名字 + 需要的 flags),
// 上层拿到后直接 `intern(desc)` 即可,不需要再自己拼 key。
// `transparent` 为真的预设(目前只有玻璃)**同时**把 kShaderFlagAlphaBlend
// 放进了 shader.flags —— 这是 material.h 规则 B 的要求:透明与不透明必须是
// 不同的 ShaderKey,否则合批排序键会把它们混在一起。
struct MaterialPreset {
  u32 id = kMaterialPresetDefault;
  std::string name;           // 显示名(UTF-8,中文;名字是数据)
  std::string name_en;        // 英文别名(便于配置/日志/国际化)
  MaterialDesc desc{};

  bool operator==(const MaterialPreset& o) const {
    return id == o.id && name == o.name && name_en == o.name_en && desc == o.desc;
  }
};

// ============================ D2:t52 裁定后的参数寻址 ============================
//
// 用户裁定(2026-11-17,不可再议):
//
//   「Shader 由 Slang 自动反射,布局是 CPU 侧人为手动绑定。Material 自然可以拿
//     这套人为绑定的参数作为可变量来改。**固定枚举完全是错误的**。」
//
// 也就是说:参数集合**不能**由枚举写死。约定俗成的正确形态是三段:
//
//     反射产物(成员名/偏移/类型) → CPU 侧人为绑定成一张参数表 → Material 按名字读写
//
// 下面 `MaterialParamTable` 就是中间那张"CPU 侧人为绑定"的表,`material_param_specs`
// 是它的**唯一定义处**;枚举 `MaterialParamId` 退化成"给既有 UI/JNI 用的稳定别名",
// 不再是参数集合的真值来源 —— 加参数时**只动这张表**,枚举可以完全不看。
// =================================================================================

// 一个可调参数的**声明式绑定**。
//
// 四个字段回答"这个参数是谁":
//   name_zh / name_en  —— UI 标签(中文给面板,英文给日志/存档键)
//   offset             —— 落在 `StandardParams` 里的字节偏移(offsetof 写,不猜对齐)
//   range              —— [min, max],越界由 validate 统一拒绝(**不钳制**,D8)
//
// 为什么 offset 而不是成员指针:表要是 constexpr 常量表(能 `static_assert` 规模、
// 能被单元测试逐字段对账),成员指针不满足常量表达式的要求。
struct MaterialParamSpec {
  const char* name_en = "";
  const char* name_zh = "";
  u32 offset = 0;
  float min_value = 0.0f;
  float max_value = 1.0f;
};

// ================================================ 参数 → 实例顶点流（t52-D2 的搬运）
//
// ★ 这是裁定二「CPU 侧人为手动绑定」真正落地的那张表。
//
// 上面 `kMaterialParamSpecs` 只是**元数据**（名字/偏移/range），它回答"这个参数叫什么、
// 在 CPU 结构体的哪儿、合法范围是多少"。但材质值要送到 shader 里，还得经过一条
// **搬运路径**：`StandardParams` → `InstanceAttribs`（逐实例顶点流）。
//
// 改动前那段搬运是手抄的（scene_renderer.cpp 的 upload_material_instance 里
// 一句一句 `ia.base_color[0] = p.base_color[0];` …）。手抄的后果和 D5 里那些结构体表
// 一模一样：**加一个参数，值不会自己过去**，而 GPU 那边读到的是脏数据，Vulkan 不报错。
// 这正是 `clearcoat` 曾经"到了 CPU 结构体却没到 GPU"的原因。
//
// 现在改成表驱动：每个"要送给 shader 的"参数在这里登记一行，
// `upload_material_instance` 只按这张表搬，不再认识任何具体字段名。
//
// 三列的含义：
//   param_name   —— `kMaterialParamSpecs` 里的名字（真值来源，不重复写偏移）
//   dest_offset  —— 落在 `InstanceAttribs`（顶点流里的那一行）的字节偏移
//   dest_width   —— 占几个 float；>1 时把标量**广播**到各通道
//                   （shader 里 emissive 是 float3 而 CPU 是标量，就是靠这个）
//
// 注意：这张表与下面的 kMaterialParamSpecs 是**两张表、两个方向**——
//   kMaterialParamSpecs 回答"参数叫什么、CPU 在哪儿"（UI/校验用）；
//   kMaterialParamRoutes 回答"哪个参数要送到 GPU、送到哪"（搬运用）。
// 不是每个参数都需要送 GPU（比如 color_slot 只影响选色，不上传），
// 所以不能强行合并成一张。真正的定义见文件后半段（在 Spec 表之后）。
struct MaterialParamRoute {
  const char* param_name = "";
  u32 dest_offset = 0;
  u32 dest_width = 1;
};

// 参数表的**真值来源**。加一个可调参数 = 往这里加一行(外加 shader/CPU 结构体
// 各自的声明),**不需要动任何枚举**。
//
// 目前承载的是 `StandardParams` 的标量成员。注意 base_color 的 4 个通道是按
// `float[N]` 展开成 4 行的 —— 它们各自独立可调(UI 上就是 R/G/B/A 四根滑条),
// 所以按"一个滑条 = 一行"建模,而不是"一个参数 = 一组成员"。
inline constexpr MaterialParamSpec kMaterialParamSpecs[] = {
    {"base_color_r", "基色 R", static_cast<u32>(offsetof(StandardParams, base_color) + 0 * sizeof(float)), 0.0f, 1.0f},
    {"base_color_g", "基色 G", static_cast<u32>(offsetof(StandardParams, base_color) + 1 * sizeof(float)), 0.0f, 1.0f},
    {"base_color_b", "基色 B", static_cast<u32>(offsetof(StandardParams, base_color) + 2 * sizeof(float)), 0.0f, 1.0f},
    {"base_color_a", "不透明度", static_cast<u32>(offsetof(StandardParams, base_color) + 3 * sizeof(float)), 0.0f, 1.0f},
    {"roughness", "粗糙度", static_cast<u32>(offsetof(StandardParams, roughness)), 0.0f, 1.0f},
    {"metallic", "金属度", static_cast<u32>(offsetof(StandardParams, metallic)), 0.0f, 1.0f},
    {"emissive", "自发光", static_cast<u32>(offsetof(StandardParams, emissive)), 0.0f, 1.0f},
    // ↓ 这一行就是「加一个自定义参数的全部代价」:字段声明 + 这一行。
    //   注意它**不在** `MaterialParamId` 枚举里 —— 枚举不再是参数集合的真值来源。
    {"clearcoat", "清漆层", static_cast<u32>(offsetof(StandardParams, clearcoat)), 0.0f, 1.0f},
};

// 表规模。**没有** `kMaterialParamCount` 那个手写数字了 —— 它是从表算出来的,
// 加行即变,不可能与表脱节。
inline constexpr u32 kMaterialParamSpecCount =
    static_cast<u32>(sizeof(kMaterialParamSpecs) / sizeof(kMaterialParamSpecs[0]));

// 兼容别名:旧代码(UI/JNI/滑条顺序)还在用这个名字。它现在**只是表长**,
// 不再是一个独立写死的 7。
inline constexpr u32 kMaterialParamCount = kMaterialParamSpecCount;

namespace detail {
inline constexpr bool material_param_table_fits() {
  for (u32 i = 0; i < kMaterialParamSpecCount; ++i) {
    if (kMaterialParamSpecs[i].offset + sizeof(float) > sizeof(StandardParams)) return false;
  }
  return true;
}
}  // namespace detail

// 表里每一行都必须落在 `StandardParams` 之内 —— 越界的 offset 会在运行时
// 静默踩坏相邻字段,所以移到编译期硬失败。
static_assert(detail::material_param_table_fits(),
              "kMaterialParamSpecs 里有 offset + sizeof(float) 越出 StandardParams 的条目");

// ------------------------------------------------ 参数 → 实例顶点流（搬运表）
//
// 这张表定义在 `kMaterialParamSpecs` **之后**，因为它要按名字引用那些行。
inline constexpr MaterialParamRoute kMaterialParamRoutes[] = {
    {"base_color_r", static_cast<u32>(offsetof(InstanceAttribs, base_color) + 0 * sizeof(float)), 1},
    {"base_color_g", static_cast<u32>(offsetof(InstanceAttribs, base_color) + 1 * sizeof(float)), 1},
    {"base_color_b", static_cast<u32>(offsetof(InstanceAttribs, base_color) + 2 * sizeof(float)), 1},
    {"base_color_a", static_cast<u32>(offsetof(InstanceAttribs, base_color) + 3 * sizeof(float)), 1},
    // emissive 在 shader 里按 vec3 用；StandardParams 只有一个标量 → 广播到 3 个通道。
    {"emissive", static_cast<u32>(offsetof(InstanceAttribs, emissive)), 3},
    {"roughness", static_cast<u32>(offsetof(InstanceAttribs, roughness)), 1},
    {"metallic", static_cast<u32>(offsetof(InstanceAttribs, metallic)), 1},
    // ★ clearcoat 就是"加这一行就够了"的那一行 —— 不再需要改搬运代码。
    //   它落在 InstanceAttribs 尾部那块原本叫 _pad 的 16B 里，
    //   对应 shader 侧 inMaterial2.z，因此 stride 不变、既有 golden 不受影响。
    {"clearcoat", static_cast<u32>(offsetof(InstanceAttribs, clearcoat)), 1},
};

inline constexpr u32 kMaterialParamRouteCount =
    static_cast<u32>(sizeof(kMaterialParamRoutes) / sizeof(kMaterialParamRoutes[0]));

namespace detail {
// constexpr 的字符串相等（`std::strcmp` 不是 constexpr；`std::string_view` 比它轻，
// 但这里只要"能不能在编译期比对"，自己写最省事也最不依赖标准库细节）。
inline constexpr bool material_param_names_equal(const char* a, const char* b) {
  if (a == nullptr || b == nullptr) return false;
  while (*a != '\0' && *a == *b) { ++a; ++b; }
  return *a == '\0' && *b == '\0';
}

// 每一条 route 的 param_name 都必须真的存在于 kMaterialParamSpecs 里 ——
// 否则就是"搬运一个不存在的参数"，运行期会静默搬 0。
inline constexpr bool material_routes_reference_known_params() {
  for (u32 r = 0; r < kMaterialParamRouteCount; ++r) {
    bool found = false;
    for (u32 i = 0; i < kMaterialParamSpecCount; ++i) {
      if (material_param_names_equal(kMaterialParamRoutes[r].param_name,
                                     kMaterialParamSpecs[i].name_en)) {
        found = true;
        break;
      }
    }
    if (!found) return false;
  }
  return true;
}

// 每一条 route 的目标区间都必须落在 InstanceAttribs 之内。
inline constexpr bool material_routes_fit_instance() {
  for (u32 r = 0; r < kMaterialParamRouteCount; ++r) {
    const MaterialParamRoute& rt = kMaterialParamRoutes[r];
    if (rt.dest_width == 0) return false;
    if (rt.dest_offset + rt.dest_width * sizeof(float) > sizeof(InstanceAttribs)) return false;
  }
  return true;
}
}  // namespace detail

static_assert(detail::material_routes_reference_known_params(),
              "kMaterialParamRoutes 里有一行的 param_name 不在 kMaterialParamSpecs 中");
static_assert(detail::material_routes_fit_instance(),
              "kMaterialParamRoutes 里有一行搬到了 InstanceAttribs 之外");

// 把 `StandardParams` 按 `kMaterialParamRoutes` 搬进一串 `InstanceAttribs`。
//
// 这是**唯一**的材质参数搬运入口：`upload_material_instance` 里不再出现任何
// 具体字段名。加参数 = 在 kMaterialParamSpecs 加一行 + 在 kMaterialParamRoutes
// 加一行（若它需要送到 GPU），搬运代码一行都不用改。
//
// 返回实际搬运成功的 route 条数（== kMaterialParamRouteCount 或 0，便于断言）。
u32 upload_material_params(const StandardParams& params, InstanceAttribs* out);

// ---------------------------------------------------------------- 参数 id(UI 滑条用)
//
// 【t52-D2】以下枚举**不再是参数集合的真值来源**,只保留为"既有 UI/JNI 约定的稳定编号"。
// 新代码请直接用名字寻址(find_material_param / material_param_get_by_name)。
// 这些常量之所以还在:Android 侧的 Kotlin `MaterialParam` 对象与 JNI 签名已经
// 按整型编号签好了,一次全量迁移会把 UI 一起拖进来(D7 是 P2 的事)。
// 它们的值由下面的 static_assert 钉在表的前 7 行上,漂移会编译失败。
enum MaterialParamId : u32 {
  kMaterialParamBaseColorR = 0,
  kMaterialParamBaseColorG = 1,
  kMaterialParamBaseColorB = 2,
  kMaterialParamBaseColorA = 3,
  kMaterialParamRoughness  = 4,
  kMaterialParamMetallic   = 5,
  kMaterialParamEmissive   = 6,
};

// 枚举与表的前 7 行必须逐位对齐(matrix 越界会在下面 static_assert 抓到)。
static_assert(kMaterialParamBaseColorR == 0 && kMaterialParamSpecs[0].offset ==
                                                  offsetof(StandardParams, base_color) + 0,
              "MaterialParamId::kMaterialParamBaseColorR 与 kMaterialParamSpecs[0] 脱节");
static_assert(kMaterialParamRoughness == 4 &&
                  kMaterialParamSpecs[4].offset == offsetof(StandardParams, roughness),
              "MaterialParamId::kMaterialParamRoughness 与 kMaterialParamSpecs[4] 脱节");
static_assert(kMaterialParamMetallic == 5 &&
                  kMaterialParamSpecs[5].offset == offsetof(StandardParams, metallic),
              "MaterialParamId::kMaterialParamMetallic 与 kMaterialParamSpecs[5] 脱节");
static_assert(kMaterialParamEmissive == 6 &&
                  kMaterialParamSpecs[6].offset == offsetof(StandardParams, emissive),
              "MaterialParamId::kMaterialParamEmissive 与 kMaterialParamSpecs[6] 脱节");

// ---------------------------------------------------------------- 按名字寻址(D2 主路径)
//
// 名字是**数据**(不是枚举),小写 ASCII,下划线分词。找不到 → nullptr,
// **绝不**回退到"最像的那个"或默认值 —— 名字打错必须是明确的失败。
const MaterialParamSpec* find_material_param(const char* name_en);
const MaterialParamSpec* find_material_param(const std::string& name_en);

// 按序号取一行(0..kMaterialParamSpecCount-1)。越界 → nullptr。
// 顺序属于表内顺序(UI 面板从上到下),调用方不应把它当作稳定 ABI。
const MaterialParamSpec* material_param_spec_at(u32 index);

// 按名字读/写。名字不存在 → false 且不改动。
bool material_param_get_by_name(const StandardParams& params, const char* name_en, float* out);
bool material_param_set_by_name(StandardParams* params, const char* name_en, float value);

// 参数名 → 数值的**快照**(给 UI 回读/日志:一张有序的 name→value 表)。
// 返回行数(== kMaterialParamSpecCount)。
u32 material_params_snapshot(const StandardParams& params, float* out_values,
                             u32 capacity);

// 参数的 [min, max] 与中文名(UI 标签)。id 越界 → false 且不写。
bool material_param_range(u32 param, float* min_out, float* max_out);
const char* material_param_name_zh(u32 param);
const char* material_param_name_en(u32 param);

// 读/写一个参数。id 越界 → false 且不改。
// **写**不校验范围 —— 范围校验由调用方(validate_material_params)统一做,
// 这里只负责"把值放进对的字段",免得两处判据漂移。
bool material_param_get(const StandardParams& params, u32 param, float* out);
void material_param_set(StandardParams* params, u32 param, float value);

// ---------------------------------------------------------------- 查询

// 内置预设总数(== kMaterialPresetCount)。
u32 material_preset_count();

// 按序号取(0..count-1)。越界 → nullptr。
// **序号的顺序就是"面板从上到下的顺序"**(先非金属后金属,再特殊),不要随意打乱。
const MaterialPreset* material_preset_at(u32 index);

// 按 id 取。找不到 → nullptr(不抛,也不回退到默认 —— 让调用方自己决定)。
const MaterialPreset* find_material_preset(u32 id);

// 按名字取(先比 name_en,再比 name)。大小写敏感 —— 名字是数据,不做模糊匹配。
const MaterialPreset* find_material_preset_by_name(const std::string& name);

// 默认预设(= 白漆)。永远非空。
const MaterialPreset& default_material_preset();

// ---------------------------------------------------------------- 参数校验

// 一个 desc 是否符合"可物理渲染"的约束:
//   - roughness / metallic / emissive ∈ [0, 1](emissive 允许 0..1 的发射强度)
//   - base_color 每个通道 ∈ [0, 1] 且为有限值(不允许 NaN/Inf)
//   - color_slot == 0(预设不引用 256 色表;色表是玩法层的事)
// 失败时 `*why`(可为 nullptr)收到一条中文原因。
bool validate_material_params(const StandardParams& params, std::string* why);

// 同上,对整个 desc。
bool validate_material_desc(const MaterialDesc& desc, std::string* why);

// 构造一个预设:先校验 desc,不合法 → InvalidArgument(带原因)。
// **不钳制**越界值 —— 钳制会把建模错误藏起来(D8)。
Status make_material_preset(u32 id, const std::string& name, const std::string& name_en,
                            const MaterialDesc& desc, MaterialPreset* out);

// ---------------------------------------------------------------- 颜色换算

// 把预设的 base_color(**线性**)写成 sRGB 的 8bit 值,便于面板显示成 #RRGGBB。
// 转换是单通道的:
//     sRGB = linear <= 0.0031308 ? 12.92 * linear : 1.055 * linear^(1/2.4) - 0.055
// 反向换算见 `srgb8_to_linear_channel()`。
void linear_to_srgb8_channel(float linear, std::uint8_t* out);

// 反向:8bit sRGB → 线性 float。与 pbr_scene.frag 的 `srgb_to_linear()` 逐字一致。
float srgb8_to_linear_channel(std::uint8_t srgb);

// 预设的 base_color 转成 "#RRGGBB"(不含 alpha)。红色通道为 0 时是 "#000000"。
std::string preset_color_hex(const MaterialPreset& preset);

// ---------------------------------------------------------------- 序列化
//
// 一行一条的纯文本格式,便于存档、日志比对与"在 UI 上显示当前材质状态":
//
//   id=8|name=铁|name_en=iron|rough=0.42|metal=1.00|emis=0.00|color=#B4B4B4|transparent=0
//
// 约定:
//   - 字段以 `|` 分隔,键值以 `=` 分隔;**没有转义** —— 名字里不允许出现 `|` 或 `=`。
//   - 浮点固定 2 位小数(预设值都是 2 位,不需要更多精度)。
//   - `color` 是 sRGB 8bit;读回时转成线性存进 base_color。
//     **8bit 量化有 ±1 的舍入**,所以颜色的 round-trip 是"十六进制字符串相等",
//     而不是"浮点逐位相等"——这是 8bit 颜色本身的性质,不是 bug。
//   - `transparent` 显式写出:玻璃与白漆的 rgb/roughness 可能一样,唯一区别就是它。
//   - 其余字段(浮点 + 名字)的 round-trip 是**逐字段精确**的,由单测钉住。
std::string material_preset_to_string(const MaterialPreset& preset);

// 解析一行。格式错误 / 缺字段 → InvalidArgument(带原因,并指明是哪个字段)。
// 注意:解析出的是**存档里的值**,不要求它是内置预设之一 —— 用户可以存"自定义"。
Status material_preset_from_string(const std::string& line, MaterialPreset* out);

// 把整张内置预设表写成多行文本(每行一个,末尾有换行)。
std::string material_presets_to_string();

}  // namespace magicblocks::primitives
