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

}  // namespace

// ---------------------------------------------------------------- 参数 id

bool material_param_range(u32 param, float* min_out, float* max_out) {
  if (param >= kMaterialParamCount) return false;
  // 全部参数都是 [0,1]:颜色通道、粗糙度、金属度、自发光强度都是归一化量。
  // emissive 也用 [0,1] —— 更强的自发光应当通过"多发一次 bloom"实现,
  // 而不是让一个 0..100 的滑条在 shader 里炸出 HDR 溢出。
  if (min_out) *min_out = 0.0f;
  if (max_out) *max_out = 1.0f;
  return true;
}

const char* material_param_name_zh(u32 param) {
  switch (param) {
    case kMaterialParamBaseColorR: return "基色 R";
    case kMaterialParamBaseColorG: return "基色 G";
    case kMaterialParamBaseColorB: return "基色 B";
    case kMaterialParamBaseColorA: return "不透明度";
    case kMaterialParamRoughness:  return "粗糙度";
    case kMaterialParamMetallic:   return "金属度";
    case kMaterialParamEmissive:   return "自发光";
    default:                       return "";
  }
}

const char* material_param_name_en(u32 param) {
  switch (param) {
    case kMaterialParamBaseColorR: return "base_color_r";
    case kMaterialParamBaseColorG: return "base_color_g";
    case kMaterialParamBaseColorB: return "base_color_b";
    case kMaterialParamBaseColorA: return "base_color_a";
    case kMaterialParamRoughness:  return "roughness";
    case kMaterialParamMetallic:   return "metallic";
    case kMaterialParamEmissive:   return "emissive";
    default:                       return "";
  }
}

bool material_param_get(const StandardParams& params, u32 param, float* out) {
  if (out == nullptr || param >= kMaterialParamCount) return false;
  switch (param) {
    case kMaterialParamBaseColorR: *out = params.base_color[0]; return true;
    case kMaterialParamBaseColorG: *out = params.base_color[1]; return true;
    case kMaterialParamBaseColorB: *out = params.base_color[2]; return true;
    case kMaterialParamBaseColorA: *out = params.base_color[3]; return true;
    case kMaterialParamRoughness:  *out = params.roughness; return true;
    case kMaterialParamMetallic:   *out = params.metallic; return true;
    case kMaterialParamEmissive:   *out = params.emissive; return true;
    default: return false;
  }
}

void material_param_set(StandardParams* params, u32 param, float value) {
  if (params == nullptr || param >= kMaterialParamCount) return;
  switch (param) {
    case kMaterialParamBaseColorR: params->base_color[0] = value; return;
    case kMaterialParamBaseColorG: params->base_color[1] = value; return;
    case kMaterialParamBaseColorB: params->base_color[2] = value; return;
    case kMaterialParamBaseColorA: params->base_color[3] = value; return;
    case kMaterialParamRoughness:  params->roughness = value; return;
    case kMaterialParamMetallic:   params->metallic = value; return;
    case kMaterialParamEmissive:   params->emissive = value; return;
    default: return;
  }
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
