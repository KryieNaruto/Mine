// MagicBlocks L3 primitives —— 材质预设集合的实现
//
// 数据表放在这里(而不是头文件):预设的取值是本文件的**实现细节**,
// 上层只按 id / 名字查询。这样以后想调一个预设的粗糙度,只需改这一处。
//
// 取值依据(不是随手填的数字,每一组都能对上真实材料的物理量):
//
//   材料        roughness   metallic   说明
//   ----------  ----------  ---------  ----------------------------------------
//   哑光塑料     0.85       0.0        注塑件表面的散射,几乎无镜面高光
//   光滑塑料     0.20       0.0        抛光亚克力/PC,有清晰但弱的高光
//   橡胶         0.95       0.0        炭黑填充橡胶,几乎全漫反射
//   陶瓷         0.10       0.0        釉层是电介质,高光窄而强(F0 ≈ 0.04)
//   木头         0.70       0.0        清漆薄,主要呈现木质纤维的漫反射
//   石头         0.80       0.0        未抛光石材,粗糙且中性
//   混凝土       0.90       0.0        比石头更粗糙、更冷
//   铁           0.45       1.0        轧制铁,金属基色的 albedo 兼作 F0
//   钢           0.15       1.0        抛光钢,高反射、近中性
//   铜           0.30       1.0        铜的 F0 偏暖(#C87533 近似)
//   金           0.12       1.0        金的 F0 偏黄(#FFC96B 近似)
//   铝           0.35       1.0        铝的 F0 冷亮(#D6D6D6 近似)
//   铬           0.05       1.0        电镀铬,接近完美镜面
//   玻璃         0.03       0.0        **半透明**(走 alpha blend 的 ShaderKey)
//   自发光       0.60       0.0        emissive = 1,做灯管/发光块
//
// 金属的 base_color 在 PBR 里就是 F0(把 albedo 当 F0 用是金属-粗糙度工作流的
// 标准做法,见 LearnOpenGL「PBR / Theory」的 metallic 定义),所以上面金属的颜色
// 取的是「该金属的反射色」而不是「漫反射色」—— 这两者不是一回事,
// 例如铜的漫反射偏橙红,而它的 F0 是偏暖的中等亮度黄铜色。
#include "magicblocks/primitives/material_presets.h"

#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

namespace magicblocks::primitives {

namespace {

// 造一个预设的表项。参数顺序与 CommonParams 字段一致,便于逐行核对。
struct PresetSeed {
  u32 id;
  const char* name;
  const char* name_en;
  float r, g, b;      // base_color 线性 RGB(alpha 恒 1)
  float roughness;
  float metallic;
  float emissive;
  bool transparent;
};

// 表序 = 面板显示顺序:先非金属材料,再金属,最后特殊(玻璃/自发光)。
const PresetSeed kSeeds[kMaterialPresetCount] = {
    {kMaterialPresetDefault,    "白漆",   "white",     1.00f, 1.00f, 1.00f, 0.50f, 0.0f, 0.00f, false},
    {kMaterialPresetMatte,      "哑光塑料", "matte",     0.78f, 0.78f, 0.80f, 0.85f, 0.0f, 0.00f, false},
    {kMaterialPresetGlossy,     "光滑塑料", "glossy",    0.90f, 0.90f, 0.92f, 0.20f, 0.0f, 0.00f, false},
    {kMaterialPresetRubber,     "橡胶",   "rubber",    0.10f, 0.10f, 0.11f, 0.95f, 0.0f, 0.00f, false},
    {kMaterialPresetCeramic,    "陶瓷",   "ceramic",   0.94f, 0.94f, 0.92f, 0.10f, 0.0f, 0.00f, false},
    {kMaterialPresetWood,       "木头",   "wood",      0.42f, 0.26f, 0.14f, 0.70f, 0.0f, 0.00f, false},
    {kMaterialPresetStone,      "石头",   "stone",     0.55f, 0.54f, 0.52f, 0.80f, 0.0f, 0.00f, false},
    {kMaterialPresetConcrete,   "混凝土", "concrete",  0.48f, 0.49f, 0.50f, 0.90f, 0.0f, 0.00f, false},
    {kMaterialPresetIron,       "铁",     "iron",      0.56f, 0.57f, 0.58f, 0.45f, 1.0f, 0.00f, false},
    {kMaterialPresetSteel,      "钢",     "steel",     0.72f, 0.73f, 0.75f, 0.15f, 1.0f, 0.00f, false},
    {kMaterialPresetCopper,     "铜",     "copper",    0.78f, 0.46f, 0.20f, 0.30f, 1.0f, 0.00f, false},
    {kMaterialPresetGold,       "金",     "gold",      1.00f, 0.79f, 0.42f, 0.12f, 1.0f, 0.00f, false},
    {kMaterialPresetAluminum,   "铝",     "aluminum",  0.84f, 0.84f, 0.86f, 0.35f, 1.0f, 0.00f, false},
    {kMaterialPresetChrome,     "铬",     "chrome",    0.92f, 0.93f, 0.95f, 0.05f, 1.0f, 0.00f, false},
    {kMaterialPresetGlass,      "玻璃",   "glass",     0.92f, 0.96f, 0.98f, 0.03f, 0.0f, 0.00f, true},
    {kMaterialPresetEmissive,   "自发光", "emissive",  1.00f, 0.85f, 0.35f, 0.60f, 0.0f, 1.00f, false},
};

// 由种子造 desc。
MaterialDesc build_desc(const PresetSeed& s) {
  MaterialDesc d;
  // PBR 主体一律用 std_pbr + 法线(光照需要法线);透明预设加 alpha blend 标志。
  std::uint32_t flags = kShaderFlagVertexNormal;
  if (s.transparent) flags |= kShaderFlagAlphaBlend;
  d.shader = make_shader_key(shader_names::kStandardPbr, flags);
  d.params.base_color[0] = s.r;
  d.params.base_color[1] = s.g;
  d.params.base_color[2] = s.b;
  d.params.base_color[3] = 1.0f;
  d.params.roughness = s.roughness;
  d.params.metallic = s.metallic;
  d.params.emissive = s.emissive;
  d.params.color_slot = 0;
  // 剔除:实体默认背面剔除;玻璃要两面都看得见,所以不剔除。
  d.raster.cull = s.transparent ? CullMode::None : CullMode::Back;
  d.raster.primitive = PrimitiveType::TriangleList;
  d.raster.depth_test = true;
  // 透明不写深度:否则玻璃会挡住它后面的东西(经典 alpha 排序错误)。
  d.raster.depth_write = !s.transparent;
  d.raster.blend = s.transparent;
  d.transparent = s.transparent;
  return d;
}

// 预设表在首次访问时构建一次(纯值,无外部依赖)。
const MaterialPreset* presets() {
  static const std::vector<MaterialPreset> table = [] {
    std::vector<MaterialPreset> v;
    v.reserve(kMaterialPresetCount);
    for (const PresetSeed& s : kSeeds) {
      MaterialPreset p;
      p.id = s.id;
      p.name = s.name;
      p.name_en = s.name_en;
      p.desc = build_desc(s);
      v.push_back(std::move(p));
    }
    return v;
  }();
  return table.data();
}

std::size_t preset_total() {
  presets();  // 确保表已构建
  return static_cast<std::size_t>(kMaterialPresetCount);
}

// 把 float 写成 2 位小数(不依赖 locale —— 用 snprintf 的 C locale 行为)。
// std::snprintf 受当前 locale 影响,而本进程可能改了 locale(千分位/小数点)，
// 所以这里手写:整数部分 + 两位小数,彻底避开 locale。
std::string format2(float v) {
  if (!std::isfinite(v)) return "nan";
  const bool neg = v < 0.0f;
  double a = neg ? -static_cast<double>(v) : static_cast<double>(v);
  // 四舍五入到 0.01
  long long scaled = static_cast<long long>(a * 100.0 + 0.5);
  long long whole = scaled / 100;
  long long frac = scaled % 100;
  std::string s;
  if (neg) s.push_back('-');
  s += std::to_string(whole);
  s.push_back('.');
  if (frac < 10) s.push_back('0');
  s += std::to_string(frac);
  return s;
}

// 解析 2 位(或任意位)小数。不接受空串/纯符号。
bool parse_float_strict(const std::string& text, float* out) {
  if (text.empty()) return false;
  const char* begin = text.c_str();
  char* end = nullptr;
  const double v = std::strtod(begin, &end);
  if (end == begin) return false;
  if (end == nullptr || *end != '\0') return false;
  if (!std::isfinite(v)) return false;
  *out = static_cast<float>(v);
  return true;
}

// "#RRGGBB" → 三个 8bit。大小写都接受,也接受不带 '#' 的 6 位。
bool parse_hex_color(const std::string& text, std::uint8_t rgb[3]) {
  std::string s = text;
  if (!s.empty() && s[0] == '#') s.erase(0, 1);
  if (s.size() != 6) return false;
  for (char c : s) {
    if (!std::isxdigit(static_cast<unsigned char>(c))) return false;
  }
  for (int i = 0; i < 3; ++i) {
    const char pair[3] = {s[static_cast<std::size_t>(i) * 2],
                          s[static_cast<std::size_t>(i) * 2 + 1], '\0'};
    rgb[i] = static_cast<std::uint8_t>(std::strtol(pair, nullptr, 16));
  }
  return true;
}

// 在 [0,1] 且有限。
bool unit_range(float v) { return std::isfinite(v) && v >= 0.0f && v <= 1.0f; }

// 按**字节偏移**读写 `StandardParams` 里的一个 float(t52-D2 的表驱动基础)。
//
// 为什么走偏移而不是成员指针:参数表是 `constexpr` 常量表,成员指针不是
// 常量表达式能稳定携带的东西;而 offset 由 `offsetof` 在编译期算出,
// 表里存的就是它。偏移的正确性由 material_presets.h 的 static_assert 兜底。
//
// 用 `unsigned char*` + memcpy 而不是 `float*` 强转:`StandardParams` 里有
// `std::uint32_t color_slot`,把任意偏移的字节当 float 取址在严格别名规则下
// 是未定义行为。memcpy 在 Release 下会被编译器优化成单条 mov。
float read_float_at(const StandardParams& params, u32 offset) {
  float v = 0.0f;
  std::memcpy(&v, reinterpret_cast<const unsigned char*>(&params) + offset, sizeof(float));
  return v;
}

void write_float_at(StandardParams& params, u32 offset, float value) {
  std::memcpy(reinterpret_cast<unsigned char*>(&params) + offset, &value, sizeof(float));
}

}  // namespace

// ---------------------------------------------------------------- 参数 id
//
// 【t52-D2】下面的实现全部**表驱动**:没有一处 `switch (param)`,也没有一处
// 手写参数个数。参数集合的真值来源是 `kMaterialParamSpecs`(material_presets.h),
// 加一个参数只往表里加一行 —— 这五个函数自动跟上,不会再出现
// "枚举加了、range 表忘了" 这类四层漂移。

bool material_param_range(u32 param, float* min_out, float* max_out) {
  const MaterialParamSpec* spec = material_param_spec_at(param);
  if (spec == nullptr) return false;
  // 曾经这里写死 [0,1](注释理由是"全部参数都是归一化量")。现在范围是**每行自带**的
  // 数据,emissive 之类将来要放宽时改表即可,不必再改函数体。
  if (min_out) *min_out = spec->min_value;
  if (max_out) *max_out = spec->max_value;
  return true;
}

const char* material_param_name_zh(u32 param) {
  const MaterialParamSpec* spec = material_param_spec_at(param);
  return spec != nullptr ? spec->name_zh : "";
}

const char* material_param_name_en(u32 param) {
  const MaterialParamSpec* spec = material_param_spec_at(param);
  return spec != nullptr ? spec->name_en : "";
}

bool material_param_get(const StandardParams& params, u32 param, float* out) {
  if (out == nullptr) return false;
  const MaterialParamSpec* spec = material_param_spec_at(param);
  if (spec == nullptr) return false;
  *out = read_float_at(params, spec->offset);
  return true;
}

void material_param_set(StandardParams* params, u32 param, float value) {
  if (params == nullptr) return;
  const MaterialParamSpec* spec = material_param_spec_at(param);
  if (spec == nullptr) return;
  write_float_at(*params, spec->offset, value);
}

// ---------------------------------------------------------------- 按名字寻址(D2 主路径)

const MaterialParamSpec* material_param_spec_at(u32 index) {
  if (index >= kMaterialParamSpecCount) return nullptr;
  return &kMaterialParamSpecs[index];
}

const MaterialParamSpec* find_material_param(const char* name_en) {
  if (name_en == nullptr || name_en[0] == '\0') return nullptr;
  for (u32 i = 0; i < kMaterialParamSpecCount; ++i) {
    // 逐字节比:strcmp 在这里是安全的(两边都是 NUL 结尾的 C 串),
    // 但用显式循环能让"空名字不匹配任何行"这条契约一眼可见。
    const char* a = kMaterialParamSpecs[i].name_en;
    const char* b = name_en;
    while (*a != '\0' && *a == *b) { ++a; ++b; }
    if (*a == '\0' && *b == '\0') return &kMaterialParamSpecs[i];
  }
  return nullptr;
}

const MaterialParamSpec* find_material_param(const std::string& name_en) {
  return find_material_param(name_en.c_str());
}

bool material_param_get_by_name(const StandardParams& params, const char* name_en, float* out) {
  if (out == nullptr) return false;
  const MaterialParamSpec* spec = find_material_param(name_en);
  if (spec == nullptr) return false;
  *out = read_float_at(params, spec->offset);
  return true;
}

bool material_param_set_by_name(StandardParams* params, const char* name_en, float value) {
  if (params == nullptr) return false;
  const MaterialParamSpec* spec = find_material_param(name_en);
  if (spec == nullptr) return false;
  write_float_at(*params, spec->offset, value);
  return true;
}

u32 material_params_snapshot(const StandardParams& params, float* out_values, u32 capacity) {
  if (out_values == nullptr || capacity < kMaterialParamSpecCount) return 0;
  for (u32 i = 0; i < kMaterialParamSpecCount; ++i) {
    out_values[i] = read_float_at(params, kMaterialParamSpecs[i].offset);
  }
  return kMaterialParamSpecCount;
}

// ---------------------------------------------------------------- 参数 → 实例顶点流
//
// 裁定二的落地：材质值怎么到 GPU，由 `kMaterialParamRoutes` 决定，
// **不再由这段代码里出现的字段名决定**。
//
// 这段函数不认识任何具体参数 —— 它只做三件事：
//   ① 按名字在 kMaterialParamSpecs 里查到该参数在 StandardParams 的偏移；
//   ② 读出来；
//   ③ 按 route 的 dest_offset / dest_width 写进 InstanceAttribs（宽度 >1 时广播）。
//
// 于是"加一个参数"在搬运这一侧的全部代价 = 表里加一行。这正是不再手抄的意义：
// 手抄版本里漏掉一个字段，编译器不会报错、Vulkan 不会报错，只会画错。
u32 upload_material_params(const StandardParams& params, InstanceAttribs* out) {
  if (out == nullptr) return 0;
  u32 written = 0;
  for (u32 r = 0; r < kMaterialParamRouteCount; ++r) {
    const MaterialParamRoute& route = kMaterialParamRoutes[r];
    const MaterialParamSpec* spec = find_material_param(route.param_name);
    // static_assert 已经保证每条 route 都指向真实参数，这里只是防御性返回。
    if (spec == nullptr) continue;
    const float v = read_float_at(params, spec->offset);
    unsigned char* dest = reinterpret_cast<unsigned char*>(out) + route.dest_offset;
    for (u32 c = 0; c < route.dest_width; ++c) {
      std::memcpy(dest + c * sizeof(float), &v, sizeof(float));
    }
    ++written;
  }
  return written;
}

// ---------------------------------------------------------------- 查询

u32 material_preset_count() { return static_cast<u32>(preset_total()); }

const MaterialPreset* material_preset_at(u32 index) {
  if (index >= material_preset_count()) return nullptr;
  return &presets()[index];
}

const MaterialPreset* find_material_preset(u32 id) {
  if (id == kMaterialPresetDefault) return &presets()[0];
  const u32 n = material_preset_count();
  for (u32 i = 0; i < n; ++i) {
    if (presets()[i].id == id) return &presets()[i];
  }
  return nullptr;
}

const MaterialPreset* find_material_preset_by_name(const std::string& name) {
  const u32 n = material_preset_count();
  // 先比英文名(精确),再比中文名 —— 英文名是程序侧常用的键,给它优先级。
  for (u32 i = 0; i < n; ++i) {
    if (presets()[i].name_en == name) return &presets()[i];
  }
  for (u32 i = 0; i < n; ++i) {
    if (presets()[i].name == name) return &presets()[i];
  }
  return nullptr;
}

const MaterialPreset& default_material_preset() { return presets()[0]; }

// ---------------------------------------------------------------- 校验

bool validate_material_params(const StandardParams& params, std::string* why) {
  auto fail = [&](const std::string& m) {
    if (why) *why = m;
    return false;
  };
  for (int i = 0; i < 4; ++i) {
    if (!unit_range(params.base_color[i])) {
      return fail("base_color[" + std::to_string(i) + "]=" + format2(params.base_color[i]) +
                  " 必须在 [0,1] 内且为有限值");
    }
  }
  if (!unit_range(params.roughness)) {
    return fail("roughness=" + format2(params.roughness) + " 必须在 [0,1] 内");
  }
  if (!unit_range(params.metallic)) {
    return fail("metallic=" + format2(params.metallic) + " 必须在 [0,1] 内");
  }
  if (!unit_range(params.emissive)) {
    return fail("emissive=" + format2(params.emissive) + " 必须在 [0,1] 内");
  }
  if (params.color_slot != 0) {
    return fail("color_slot=" + std::to_string(params.color_slot) +
                " 必须为 0(色表是玩法层的事,预设不引用色表)");
  }
  return true;
}

bool validate_material_desc(const MaterialDesc& desc, std::string* why) {
  if (!desc.shader.valid()) {
    if (why) *why = "shader 无效(name_hash == 0)";
    return false;
  }
  if (!validate_material_params(desc.params, why)) return false;
  // 规则 B(material.h):透明必须体现在 ShaderKey 上,
  // 否则合批排序键会把透明与不透明混在一起 —— 这是个只有"看起来偶发闪烁"
  // 才会暴露的错误,所以在构造期就拦掉。
  const bool flag = (desc.shader.flags & kShaderFlagAlphaBlend) != 0;
  if (desc.transparent != flag) {
    if (why) {
      *why = std::string("transparent=") + (desc.transparent ? "true" : "false") +
             " 与 shader.flags 的 kShaderFlagAlphaBlend(" + (flag ? "有" : "无") +
             ") 不一致 —— 透明必须是不同的 ShaderKey(material.h 规则 B)";
    }
    return false;
  }
  return true;
}

Status make_material_preset(u32 id, const std::string& name, const std::string& name_en,
                            const MaterialDesc& desc, MaterialPreset* out) {
  if (out == nullptr) return Status::Invalid("make_material_preset: out 为空");
  if (name.empty()) return Status::Invalid("make_material_preset: name 为空");
  if (name_en.empty()) return Status::Invalid("make_material_preset: name_en 为空");
  // 序列化格式用 '|' 与 '=' 分隔 → 名字里不能出现它们(否则 round-trip 会坏)。
  for (const std::string* s : {&name, &name_en}) {
    if (s->find('|') != std::string::npos || s->find('=') != std::string::npos) {
      return Status::Invalid("make_material_preset: 名字 \"" + *s +
                             "\" 含 '|' 或 '='，会破坏序列化格式");
    }
  }
  std::string why;
  if (!validate_material_desc(desc, &why)) {
    return Status::Invalid("make_material_preset: " + why);
  }
  MaterialPreset p;
  p.id = id;
  p.name = name;
  p.name_en = name_en;
  p.desc = desc;
  *out = std::move(p);
  return Status::Ok_();
}

// ---------------------------------------------------------------- 颜色换算

void linear_to_srgb8_channel(float linear, std::uint8_t* out) {
  if (out == nullptr) return;
  if (!std::isfinite(linear)) linear = 0.0f;
  if (linear < 0.0f) linear = 0.0f;
  if (linear > 1.0f) linear = 1.0f;
  const double l = static_cast<double>(linear);
  const double s = (l <= 0.0031308) ? (12.92 * l) : (1.055 * std::pow(l, 1.0 / 2.4) - 0.055);
  double c = s * 255.0 + 0.5;
  if (c < 0.0) c = 0.0;
  if (c > 255.0) c = 255.0;
  *out = static_cast<std::uint8_t>(c);
}

float srgb8_to_linear_channel(std::uint8_t srgb) {
  // 与 pbr_scene.frag 的 srgb_to_linear() 逐字一致(指数 2.4 / 断点 0.04045)。
  const double c = static_cast<double>(srgb) / 255.0;
  const double l = (c <= 0.04045) ? (c / 12.92) : std::pow((c + 0.055) / 1.055, 2.4);
  return static_cast<float>(l);
}

std::string preset_color_hex(const MaterialPreset& preset) {
  std::uint8_t rgb[3] = {0, 0, 0};
  for (int i = 0; i < 3; ++i) linear_to_srgb8_channel(preset.desc.params.base_color[i], &rgb[i]);
  static const char kHex[] = "0123456789ABCDEF";
  std::string s = "#";
  for (int i = 0; i < 3; ++i) {
    s.push_back(kHex[(rgb[i] >> 4) & 0xF]);
    s.push_back(kHex[rgb[i] & 0xF]);
  }
  return s;
}

// ---------------------------------------------------------------- 序列化

std::string material_preset_to_string(const MaterialPreset& preset) {
  const StandardParams& p = preset.desc.params;
  std::string s;
  s += "id=" + std::to_string(preset.id);
  s += "|name=" + preset.name;
  s += "|name_en=" + preset.name_en;
  s += "|rough=" + format2(p.roughness);
  s += "|metal=" + format2(p.metallic);
  s += "|emis=" + format2(p.emissive);
  s += "|color=" + preset_color_hex(preset);
  // transparent 必须一起写出去:玻璃与白漆的 rgb/roughness **可能完全一样**,
  // 唯一区别就是这个标志(以及由它派生的 ShaderKey/raster)。漏写会让
  // round-trip 把玻璃读成不透明的白板。
  s += std::string("|transparent=") + (preset.desc.transparent ? "1" : "0");
  return s;
}

Status material_preset_from_string(const std::string& line, MaterialPreset* out) {
  if (out == nullptr) return Status::Invalid("material_preset_from_string: out 为空");
  if (line.empty()) return Status::Invalid("material_preset_from_string: 输入为空");

  // 先按 '|' 切段,再按第一个 '=' 切键值(值里允许出现 '=' 之外的任何字符)。
  struct Field {
    std::string key;
    std::string value;
  };
  std::vector<Field> fields;
  std::size_t pos = 0;
  while (pos <= line.size()) {
    const std::size_t bar = line.find('|', pos);
    const std::string seg =
        (bar == std::string::npos) ? line.substr(pos) : line.substr(pos, bar - pos);
    if (!seg.empty()) {
      const std::size_t eq = seg.find('=');
      if (eq == std::string::npos) {
        return Status::Invalid("material_preset_from_string: 段 \"" + seg +
                               "\" 里没有 '='（格式应为 key=value）");
      }
      fields.push_back(Field{seg.substr(0, eq), seg.substr(eq + 1)});
    }
    if (bar == std::string::npos) break;
    pos = bar + 1;
  }
  if (fields.empty()) return Status::Invalid("material_preset_from_string: 没有任何字段");

  // 取值(缺失即报错,不给默认值 —— 静默补默认会让存档损坏变成"看不出问题")。
  auto get = [&](const char* key, std::string* dst) -> Status {
    for (const Field& f : fields) {
      if (f.key == key) {
        *dst = f.value;
        return Status::Ok_();
      }
    }
    return Status::Invalid(std::string("material_preset_from_string: 缺少字段 \"") + key + "\"");
  };

  std::string id_s, name, name_en, rough_s, metal_s, emis_s, color_s, transp_s;
  if (auto st = get("id", &id_s); !st.ok()) return st;
  if (auto st = get("name", &name); !st.ok()) return st;
  if (auto st = get("name_en", &name_en); !st.ok()) return st;
  if (auto st = get("rough", &rough_s); !st.ok()) return st;
  if (auto st = get("metal", &metal_s); !st.ok()) return st;
  if (auto st = get("emis", &emis_s); !st.ok()) return st;
  if (auto st = get("color", &color_s); !st.ok()) return st;
  if (auto st = get("transparent", &transp_s); !st.ok()) return st;

  // id
  char* id_end = nullptr;
  const long id_v = std::strtol(id_s.c_str(), &id_end, 10);
  if (id_end == id_s.c_str() || id_end == nullptr || *id_end != '\0' || id_v < 0) {
    return Status::Invalid("material_preset_from_string: id=\"" + id_s + "\" 不是合法整数");
  }

  float rough = 0, metal = 0, emis = 0;
  if (!parse_float_strict(rough_s, &rough)) {
    return Status::Invalid("material_preset_from_string: rough=\"" + rough_s + "\" 不是合法数字");
  }
  if (!parse_float_strict(metal_s, &metal)) {
    return Status::Invalid("material_preset_from_string: metal=\"" + metal_s + "\" 不是合法数字");
  }
  if (!parse_float_strict(emis_s, &emis)) {
    return Status::Invalid("material_preset_from_string: emis=\"" + emis_s + "\" 不是合法数字");
  }

  std::uint8_t rgb[3] = {0, 0, 0};
  if (!parse_hex_color(color_s, rgb)) {
    return Status::Invalid("material_preset_from_string: color=\"" + color_s +
                           "\" 不是 #RRGGBB");
  }

  // 颜色是 sRGB8 → 线性;这里用同一套换算,所以 write→parse→write 会得到**
  // 几乎**相同的十六进制值(8bit 量化有 ±1 的舍入,这是 8bit 颜色本身的性质)。
  StandardParams p;
  for (int i = 0; i < 3; ++i) p.base_color[i] = srgb8_to_linear_channel(rgb[i]);
  p.base_color[3] = 1.0f;
  p.roughness = rough;
  p.metallic = metal;
  p.emissive = emis;

  // 透明标志:从名字反查内置预设可以知道,但那太脆弱(用户可能存自定义名字)。
  // 所以序列化里显式带上 `transparent=0|1`,由它决定 ShaderKey/raster 的派生 ——
  // 这样 write → parse → 逐字段相等是**精确**的(单测钉住)。
  bool transparent = false;
  if (transp_s == "1" || transp_s == "true") {
    transparent = true;
  } else if (transp_s == "0" || transp_s == "false") {
    transparent = false;
  } else {
    return Status::Invalid("material_preset_from_string: transparent=\"" + transp_s +
                           "\" 必须是 0/1（或 false/true）");
  }

  MaterialDesc d;
  std::uint32_t flags = kShaderFlagVertexNormal;
  if (transparent) flags |= kShaderFlagAlphaBlend;
  d.shader = make_shader_key(shader_names::kStandardPbr, flags);
  d.params = p;
  d.raster.cull = transparent ? CullMode::None : CullMode::Back;
  d.raster.depth_test = true;
  d.raster.depth_write = !transparent;
  d.raster.blend = transparent;
  d.transparent = transparent;

  std::string why;
  if (!validate_material_desc(d, &why)) {
    return Status::Invalid("material_preset_from_string: " + why);
  }

  MaterialPreset preset;
  preset.id = static_cast<u32>(id_v);
  preset.name = name;
  preset.name_en = name_en;
  preset.desc = d;
  *out = std::move(preset);
  return Status::Ok_();
}

std::string material_presets_to_string() {
  std::string s;
  const u32 n = material_preset_count();
  s.reserve(static_cast<std::size_t>(n) * 96u);
  for (u32 i = 0; i < n; ++i) {
    s += material_preset_to_string(presets()[i]);
    s.push_back('\n');
  }
  return s;
}

}  // namespace magicblocks::primitives
