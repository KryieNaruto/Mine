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

#include <cstdint>
#include <string>
#include <vector>

#include "magicblocks/device/result.h"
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

// ---------------------------------------------------------------- 参数 id(UI 滑条用)
//
// 材质面板上的每个滑条对应一个参数。为什么要有 id 而不是让 UI 直接写
// `params.roughness = x`:UI 层(Kotlin/JNI)拿不到 C++ 结构体的偏移,
// 只能传"要改哪个参数"的编号。把编号定义在这里,两边就有一份共同的真值表,
// 加参数时不会出现"UI 改了 A、引擎改的是 B"。
enum MaterialParamId : u32 {
  kMaterialParamBaseColorR = 0,
  kMaterialParamBaseColorG = 1,
  kMaterialParamBaseColorB = 2,
  kMaterialParamBaseColorA = 3,
  kMaterialParamRoughness  = 4,
  kMaterialParamMetallic   = 5,
  kMaterialParamEmissive   = 6,
};

inline constexpr u32 kMaterialParamCount = 7;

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
