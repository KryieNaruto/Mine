// MagicBlocks L3 材质预设集合单测（纯 CPU）。
//
// 覆盖口径（每条都对应 material_presets.h 里写明的一条契约）：
//   1. 表结构：16 个预设、id 唯一且连续、名字唯一、默认预设存在且等价于默认材质；
//   2. 参数合法性：所有内置预设的 roughness/metallic/emissive/color 都在 [0,1]；
//      金属类 metallic==1、非金属类 metallic==0（防"表里抄错一行"）；
//   3. ShaderKey：全部是 std_pbr + kShaderFlagVertexNormal；透明预设必须**同时**
//      带 kShaderFlagAlphaBlend（material.h 规则 B）；
//   4. raster：透明不写深度、不剔除、开 blend（否则玻璃会挡后面的东西）；
//   5. 校验函数：越界 / NaN / color_slot != 0 / transparent 与 flag 不一致 → 拒绝；
//   6. 颜色换算：linear↔sRGB 单调、端点精确、与 shader 常量一致；
//   7. 序列化：write→parse→逐字段相等（含 transparent），坏输入逐类报错；
//   8. 与 IMaterialTable 联动：预设 desc 可 intern，同预设两次 intern 去重命中。
#include <gtest/gtest.h>

#include <cmath>
#include <set>
#include <string>
#include <vector>

#include "magicblocks/primitives/material.h"
#include "magicblocks/primitives/material_presets.h"
#include "magicblocks/primitives/shader_library.h"

namespace mbp = magicblocks::primitives;
namespace dev = magicblocks::device;

namespace {

// 判断一个预设是否是"金属类"（表里 metallic == 1 的那 6 个）。
bool is_metal_preset(mbp::u32 id) {
  return id == mbp::kMaterialPresetIron || id == mbp::kMaterialPresetSteel ||
         id == mbp::kMaterialPresetCopper || id == mbp::kMaterialPresetGold ||
         id == mbp::kMaterialPresetAluminum || id == mbp::kMaterialPresetChrome;
}

}  // namespace

// ---------------------------------------------------------------- 1. 表结构

TEST(MaterialPresets, TableHasExpectedCount) {
  EXPECT_EQ(mbp::material_preset_count(), mbp::kMaterialPresetCount);
  EXPECT_EQ(mbp::material_preset_count(), 16u);
  for (mbp::u32 i = 0; i < mbp::material_preset_count(); ++i) {
    ASSERT_NE(mbp::material_preset_at(i), nullptr) << "序号 " << i << " 应有预设";
  }
  EXPECT_EQ(mbp::material_preset_at(mbp::material_preset_count()), nullptr) << "越界应为空指针";
}

TEST(MaterialPresets, IdsAreUniqueAndCoverRange) {
  std::set<mbp::u32> ids;
  for (mbp::u32 i = 0; i < mbp::material_preset_count(); ++i) {
    const mbp::MaterialPreset* p = mbp::material_preset_at(i);
    ASSERT_NE(p, nullptr);
    EXPECT_TRUE(ids.insert(p->id).second) << "id " << p->id << " 重复（命令流会指向错的材质）";
  }
  // id 连续从 0 开始：这样存档里可以按 id 直接索引。
  for (mbp::u32 i = 0; i < mbp::kMaterialPresetCount; ++i) {
    EXPECT_TRUE(ids.count(i) != 0) << "缺少 id=" << i;
  }
}

TEST(MaterialPresets, NamesAreUniqueAndNonEmpty) {
  std::set<std::string> zh, en;
  for (mbp::u32 i = 0; i < mbp::material_preset_count(); ++i) {
    const mbp::MaterialPreset* p = mbp::material_preset_at(i);
    ASSERT_NE(p, nullptr);
    EXPECT_FALSE(p->name.empty()) << "id=" << p->id;
    EXPECT_FALSE(p->name_en.empty()) << "id=" << p->id;
    EXPECT_TRUE(zh.insert(p->name).second) << "中文名重复：" << p->name;
    EXPECT_TRUE(en.insert(p->name_en).second) << "英文名重复：" << p->name_en;
    // 序列化用 '|' 和 '=' 分隔，名字里出现会破坏 round-trip。
    EXPECT_EQ(p->name.find('|'), std::string::npos) << p->name;
    EXPECT_EQ(p->name.find('='), std::string::npos) << p->name;
    EXPECT_EQ(p->name_en.find('|'), std::string::npos) << p->name_en;
    EXPECT_EQ(p->name_en.find('='), std::string::npos) << p->name_en;
  }
}

TEST(MaterialPresets, DefaultPresetMatchesDefaultMaterial) {
  const mbp::MaterialPreset& d = mbp::default_material_preset();
  EXPECT_EQ(d.id, mbp::kMaterialPresetDefault);
  EXPECT_EQ(mbp::find_material_preset(mbp::kMaterialPresetDefault), &d);
  // 默认预设是白漆：参数与默认材质一致（shader 不同——默认材质是 unlit，
  // 预设是 pbr，这是有意为之：面板上的材质一律按 PBR 渲染）。
  const mbp::MaterialDesc def = mbp::default_material_desc();
  EXPECT_EQ(d.desc.params.base_color[0], def.params.base_color[0]);
  EXPECT_EQ(d.desc.params.base_color[1], def.params.base_color[1]);
  EXPECT_EQ(d.desc.params.base_color[2], def.params.base_color[2]);
}

// ---------------------------------------------------------------- 查询

TEST(MaterialPresets, FindByIdAndName) {
  for (mbp::u32 i = 0; i < mbp::material_preset_count(); ++i) {
    const mbp::MaterialPreset* p = mbp::material_preset_at(i);
    ASSERT_NE(p, nullptr);
    EXPECT_EQ(mbp::find_material_preset(p->id), p) << p->name;
    EXPECT_EQ(mbp::find_material_preset_by_name(p->name), p) << p->name;
    EXPECT_EQ(mbp::find_material_preset_by_name(p->name_en), p) << p->name_en;
  }
  // 找不到 → nullptr（不抛、不回退到默认）
  EXPECT_EQ(mbp::find_material_preset(9999), nullptr);
  EXPECT_EQ(mbp::find_material_preset_by_name("不存在的材质"), nullptr);
  EXPECT_EQ(mbp::find_material_preset_by_name(""), nullptr);
}

TEST(MaterialPresets, NameLookupIsCaseSensitive) {
  // 名字是数据，不做模糊匹配 —— 大小写不同就是找不到。
  EXPECT_EQ(mbp::find_material_preset_by_name("Iron"), nullptr);
  EXPECT_NE(mbp::find_material_preset_by_name("iron"), nullptr);
}

// ---------------------------------------------------------------- 2. 参数合法性

TEST(MaterialPresets, AllBuiltinPresetsArePhysicallyValid) {
  for (mbp::u32 i = 0; i < mbp::material_preset_count(); ++i) {
    const mbp::MaterialPreset* p = mbp::material_preset_at(i);
    ASSERT_NE(p, nullptr);
    std::string why;
    EXPECT_TRUE(mbp::validate_material_params(p->desc.params, &why))
        << p->name << " 参数非法：" << why;
    EXPECT_TRUE(mbp::validate_material_desc(p->desc, &why))
        << p->name << " desc 非法：" << why;
    // alpha 恒为 1（预设不带逐预设透明度；要半透明走 transparent 标志）。
    EXPECT_FLOAT_EQ(p->desc.params.base_color[3], 1.0f) << p->name;
    EXPECT_EQ(p->desc.params.color_slot, 0u) << p->name;
  }
}

TEST(MaterialPresets, MetalPresetsHaveFullMetallicAndDielectricsHaveNone) {
  for (mbp::u32 i = 0; i < mbp::material_preset_count(); ++i) {
    const mbp::MaterialPreset* p = mbp::material_preset_at(i);
    ASSERT_NE(p, nullptr);
    if (is_metal_preset(p->id)) {
      EXPECT_FLOAT_EQ(p->desc.params.metallic, 1.0f) << p->name << " 是金属，metallic 必须为 1";
    } else {
      EXPECT_FLOAT_EQ(p->desc.params.metallic, 0.0f) << p->name << " 是电介质，metallic 必须为 0";
    }
  }
}

TEST(MaterialPresets, RoughnessOrderingReflectsMaterialCharacter) {
  // 定性检查（防"表里抄错一行"）：
  //   铬（近镜面）< 钢 < 混凝土（最粗糙）
  const mbp::MaterialPreset* chrome = mbp::find_material_preset(mbp::kMaterialPresetChrome);
  const mbp::MaterialPreset* steel = mbp::find_material_preset(mbp::kMaterialPresetSteel);
  const mbp::MaterialPreset* concrete = mbp::find_material_preset(mbp::kMaterialPresetConcrete);
  ASSERT_NE(chrome, nullptr);
  ASSERT_NE(steel, nullptr);
  ASSERT_NE(concrete, nullptr);
  EXPECT_LT(chrome->desc.params.roughness, steel->desc.params.roughness);
  EXPECT_LT(steel->desc.params.roughness, concrete->desc.params.roughness);
  // 橡胶比木头更粗糙
  const mbp::MaterialPreset* rubber = mbp::find_material_preset(mbp::kMaterialPresetRubber);
  const mbp::MaterialPreset* wood = mbp::find_material_preset(mbp::kMaterialPresetWood);
  ASSERT_NE(rubber, nullptr);
  ASSERT_NE(wood, nullptr);
  EXPECT_GT(rubber->desc.params.roughness, wood->desc.params.roughness);
}

TEST(MaterialPresets, OnlyEmissivePresetGlows) {
  for (mbp::u32 i = 0; i < mbp::material_preset_count(); ++i) {
    const mbp::MaterialPreset* p = mbp::material_preset_at(i);
    ASSERT_NE(p, nullptr);
    if (p->id == mbp::kMaterialPresetEmissive) {
      EXPECT_GT(p->desc.params.emissive, 0.0f) << "自发光预设应有发射项";
    } else {
      EXPECT_FLOAT_EQ(p->desc.params.emissive, 0.0f) << p->name << " 不应发光";
    }
  }
}

// ---------------------------------------------------------------- 3. ShaderKey

TEST(MaterialPresets, AllPresetsUseStandardPbrWithNormal) {
  const mbp::ShaderKey pbr =
      mbp::make_shader_key(mbp::shader_names::kStandardPbr, mbp::kShaderFlagVertexNormal);
  for (mbp::u32 i = 0; i < mbp::material_preset_count(); ++i) {
    const mbp::MaterialPreset* p = mbp::material_preset_at(i);
    ASSERT_NE(p, nullptr);
    EXPECT_EQ(p->desc.shader.name_hash, pbr.name_hash) << p->name << " 必须是 std_pbr";
    EXPECT_TRUE((p->desc.shader.flags & mbp::kShaderFlagVertexNormal) != 0)
        << p->name << " 必须要求法线（PBR 光照需要）";
  }
}

TEST(MaterialPresets, TransparentPresetUsesDistinctShaderKey) {
  // material.h 规则 B：透明与不透明必须是**不同的** ShaderKey，
  // 否则合批排序键会把它们混在一起，表现为偶发闪烁。
  const mbp::MaterialPreset* glass = mbp::find_material_preset(mbp::kMaterialPresetGlass);
  const mbp::MaterialPreset* white = mbp::find_material_preset(mbp::kMaterialPresetDefault);
  ASSERT_NE(glass, nullptr);
  ASSERT_NE(white, nullptr);
  EXPECT_TRUE(glass->desc.transparent);
  EXPECT_TRUE((glass->desc.shader.flags & mbp::kShaderFlagAlphaBlend) != 0);
  EXPECT_FALSE(white->desc.transparent);
  EXPECT_TRUE((white->desc.shader.flags & mbp::kShaderFlagAlphaBlend) == 0);
  EXPECT_NE(glass->desc.shader, white->desc.shader) << "透明与不透明必须是不同的 key";

  // 其余预设全部不透明。
  for (mbp::u32 i = 0; i < mbp::material_preset_count(); ++i) {
    const mbp::MaterialPreset* p = mbp::material_preset_at(i);
    ASSERT_NE(p, nullptr);
    if (p->id == mbp::kMaterialPresetGlass) continue;
    EXPECT_FALSE(p->desc.transparent) << p->name << " 不应是透明";
  }
}

// ---------------------------------------------------------------- 4. Raster

TEST(MaterialPresets, TransparentPresetDoesNotWriteDepth) {
  const mbp::MaterialPreset* glass = mbp::find_material_preset(mbp::kMaterialPresetGlass);
  ASSERT_NE(glass, nullptr);
  EXPECT_TRUE(glass->desc.raster.blend) << "透明必须开混合";
  EXPECT_FALSE(glass->desc.raster.depth_write) << "透明不能写深度（否则挡住后面的东西）";
  EXPECT_TRUE(glass->desc.raster.depth_test) << "透明仍要测深度";
  EXPECT_EQ(glass->desc.raster.cull, mbp::CullMode::None) << "玻璃两面都要看得见";
}

TEST(MaterialPresets, OpaquePresetsWriteDepthAndCullBackFaces) {
  for (mbp::u32 i = 0; i < mbp::material_preset_count(); ++i) {
    const mbp::MaterialPreset* p = mbp::material_preset_at(i);
    ASSERT_NE(p, nullptr);
    if (p->desc.transparent) continue;
    EXPECT_TRUE(p->desc.raster.depth_test) << p->name;
    EXPECT_TRUE(p->desc.raster.depth_write) << p->name;
    EXPECT_EQ(p->desc.raster.cull, mbp::CullMode::Back) << p->name;
    EXPECT_FALSE(p->desc.raster.blend) << p->name;
    EXPECT_EQ(p->desc.raster.primitive, mbp::PrimitiveType::TriangleList) << p->name;
  }
}

// ---------------------------------------------------------------- 5. 校验函数

TEST(MaterialPresets, ValidatorRejectsOutOfRangeParams) {
  mbp::StandardParams p;
  std::string why;
  EXPECT_TRUE(mbp::validate_material_params(p, &why)) << why;

  p.roughness = 1.5f;
  EXPECT_FALSE(mbp::validate_material_params(p, &why));
  EXPECT_NE(why.find("roughness"), std::string::npos) << why;

  p = mbp::StandardParams{};
  p.metallic = -0.1f;
  EXPECT_FALSE(mbp::validate_material_params(p, &why));
  EXPECT_NE(why.find("metallic"), std::string::npos) << why;

  p = mbp::StandardParams{};
  p.base_color[1] = 2.0f;
  EXPECT_FALSE(mbp::validate_material_params(p, &why));
  EXPECT_NE(why.find("base_color"), std::string::npos) << why;

  p = mbp::StandardParams{};
  p.emissive = 3.0f;
  EXPECT_FALSE(mbp::validate_material_params(p, &why));

  p = mbp::StandardParams{};
  p.color_slot = 5;
  EXPECT_FALSE(mbp::validate_material_params(p, &why));
  EXPECT_NE(why.find("color_slot"), std::string::npos) << why;
}

TEST(MaterialPresets, ValidatorRejectsNaN) {
  // NaN 是"看起来能跑但光照完全错"的典型来源 —— 必须在构造期拦掉。
  mbp::StandardParams p;
  p.roughness = std::nanf("");
  std::string why;
  EXPECT_FALSE(mbp::validate_material_params(p, &why));
  EXPECT_NE(why.find("roughness"), std::string::npos) << why;

  p = mbp::StandardParams{};
  p.base_color[2] = std::nanf("");
  EXPECT_FALSE(mbp::validate_material_params(p, &why));
}

TEST(MaterialPresets, ValidatorRejectsTransparentFlagMismatch) {
  // 规则 B 的两个方向都要拦。
  mbp::MaterialDesc d;
  d.shader = mbp::make_shader_key(mbp::shader_names::kStandardPbr, mbp::kShaderFlagVertexNormal);
  d.transparent = true;  // 说自己是透明，但 key 上没有 AlphaBlend
  std::string why;
  EXPECT_FALSE(mbp::validate_material_desc(d, &why));
  EXPECT_NE(why.find("AlphaBlend"), std::string::npos) << why;

  d = mbp::MaterialDesc{};
  d.shader = mbp::make_shader_key(mbp::shader_names::kStandardPbr,
                                  mbp::kShaderFlagVertexNormal | mbp::kShaderFlagAlphaBlend);
  d.transparent = false;  // key 说透明，值说不透明
  EXPECT_FALSE(mbp::validate_material_desc(d, &why));
}

TEST(MaterialPresets, ValidatorRejectsInvalidShaderKey) {
  mbp::MaterialDesc d;  // shader.name_hash == 0
  std::string why;
  EXPECT_FALSE(mbp::validate_material_desc(d, &why));
  EXPECT_NE(why.find("shader"), std::string::npos) << why;
}

TEST(MaterialPresets, MakePresetRejectsBadInput) {
  mbp::MaterialPreset out;
  const mbp::MaterialPreset* wood = mbp::find_material_preset(mbp::kMaterialPresetWood);
  ASSERT_NE(wood, nullptr);

  // 合法输入（新 id 未占用）→ 成功
  EXPECT_TRUE(mbp::make_material_preset(100, "木", "wood2", wood->desc, &out).ok());
  EXPECT_EQ(out.id, 100u);
  EXPECT_EQ(out.name, "木");

  // 空名字
  EXPECT_FALSE(mbp::make_material_preset(101, "", "x", wood->desc, &out).ok());
  EXPECT_FALSE(mbp::make_material_preset(101, "x", "", wood->desc, &out).ok());
  // 名字里有分隔符
  EXPECT_FALSE(mbp::make_material_preset(101, "a|b", "x", wood->desc, &out).ok());
  EXPECT_FALSE(mbp::make_material_preset(101, "x", "a=b", wood->desc, &out).ok());
  // out 为空
  EXPECT_FALSE(mbp::make_material_preset(101, "x", "y", wood->desc, nullptr).ok());
  // 参数越界
  mbp::MaterialDesc bad = wood->desc;
  bad.params.roughness = 2.0f;
  EXPECT_FALSE(mbp::make_material_preset(101, "x", "y", bad, &out).ok());
}

// ---------------------------------------------------------------- 6. 颜色换算

TEST(MaterialPresets, SrgbEndpointsAreExact) {
  std::uint8_t v = 123;
  mbp::linear_to_srgb8_channel(0.0f, &v);
  EXPECT_EQ(v, 0);
  mbp::linear_to_srgb8_channel(1.0f, &v);
  EXPECT_EQ(v, 255);
  // 越界钳制（而不是产生 UB）
  mbp::linear_to_srgb8_channel(-5.0f, &v);
  EXPECT_EQ(v, 0);
  mbp::linear_to_srgb8_channel(9.0f, &v);
  EXPECT_EQ(v, 255);
  // NaN 当 0 处理（不产生未定义值）
  mbp::linear_to_srgb8_channel(std::nanf(""), &v);
  EXPECT_EQ(v, 0);

  EXPECT_FLOAT_EQ(mbp::srgb8_to_linear_channel(0), 0.0f);
  EXPECT_FLOAT_EQ(mbp::srgb8_to_linear_channel(255), 1.0f);
}

TEST(MaterialPresets, SrgbRoundTripIsStableForAllBytes) {
  // 256 个 8bit 值：srgb8 → linear → srgb8 必须回到原值。
  // 这条钉住"线性/编码两套换算没写反"。
  for (int i = 0; i < 256; ++i) {
    const std::uint8_t in = static_cast<std::uint8_t>(i);
    const float lin = mbp::srgb8_to_linear_channel(in);
    std::uint8_t out = 0;
    mbp::linear_to_srgb8_channel(lin, &out);
    EXPECT_EQ(out, in) << "8bit 值 " << i << " round-trip 失败";
  }
}

TEST(MaterialPresets, SrgbIsMonotonic) {
  for (int i = 1; i < 256; ++i) {
    EXPECT_LE(mbp::srgb8_to_linear_channel(static_cast<std::uint8_t>(i - 1)),
              mbp::srgb8_to_linear_channel(static_cast<std::uint8_t>(i)))
        << "8bit 值 " << i << " 处不单调";
  }
  // 中点应当明显偏暗（sRGB 的 0.5 编码 ≈ 0.21 线性）——这是 gamma 有没有生效的判据。
  EXPECT_NEAR(mbp::srgb8_to_linear_channel(128), 0.2158f, 0.01f);
}

TEST(MaterialPresets, ColorHexIsWellFormed) {
  for (mbp::u32 i = 0; i < mbp::material_preset_count(); ++i) {
    const mbp::MaterialPreset* p = mbp::material_preset_at(i);
    ASSERT_NE(p, nullptr);
    const std::string hex = mbp::preset_color_hex(*p);
    ASSERT_EQ(hex.size(), 7u) << p->name << " → " << hex;
    EXPECT_EQ(hex[0], '#');
    for (std::size_t k = 1; k < hex.size(); ++k) {
      EXPECT_TRUE(std::isxdigit(static_cast<unsigned char>(hex[k]))) << hex;
    }
  }
  // 白漆应接近 #FFFFFF（线性 1.0 → 255）
  const mbp::MaterialPreset* white = mbp::find_material_preset(mbp::kMaterialPresetDefault);
  ASSERT_NE(white, nullptr);
  EXPECT_EQ(mbp::preset_color_hex(*white), "#FFFFFF");
}

// ---------------------------------------------------------------- 7. 序列化

TEST(MaterialPresets, SerializationRoundTripsAllBuilitins) {
  for (mbp::u32 i = 0; i < mbp::material_preset_count(); ++i) {
    const mbp::MaterialPreset* p = mbp::material_preset_at(i);
    ASSERT_NE(p, nullptr);
    const std::string line = mbp::material_preset_to_string(*p);
    mbp::MaterialPreset back;
    dev::Status st = mbp::material_preset_from_string(line, &back);
    ASSERT_TRUE(st.ok()) << p->name << " 解析失败：" << st.message << "（原文 " << line << "）";

    // 逐字段精确：id / 名字 / 浮点参数 / transparent
    EXPECT_EQ(back.id, p->id) << line;
    EXPECT_EQ(back.name, p->name) << line;
    EXPECT_EQ(back.name_en, p->name_en) << line;
    EXPECT_FLOAT_EQ(back.desc.params.roughness, p->desc.params.roughness) << line;
    EXPECT_FLOAT_EQ(back.desc.params.metallic, p->desc.params.metallic) << line;
    EXPECT_FLOAT_EQ(back.desc.params.emissive, p->desc.params.emissive) << line;
    EXPECT_EQ(back.desc.transparent, p->desc.transparent) << line;
    // 颜色经 8bit 量化：比的是再写一次的十六进制字符串（见头文件的说明）
    EXPECT_EQ(mbp::preset_color_hex(back), mbp::preset_color_hex(*p)) << line;
    // ShaderKey / raster 由 transparent 派生 → 应与原预设一致
    EXPECT_EQ(back.desc.shader, p->desc.shader) << line;
    EXPECT_EQ(back.desc.raster.blend, p->desc.raster.blend) << line;
    EXPECT_EQ(back.desc.raster.depth_write, p->desc.raster.depth_write) << line;
    // 再写一次，应当逐字符相同（幂等）
    EXPECT_EQ(mbp::material_preset_to_string(back), line);
  }
}

TEST(MaterialPresets, SerializationFormatIsStable) {
  // 格式本身是契约（存档/日志会被外部工具读）。这里钉住一个具体样例。
  const mbp::MaterialPreset* iron = mbp::find_material_preset(mbp::kMaterialPresetIron);
  ASSERT_NE(iron, nullptr);
  const std::string line = mbp::material_preset_to_string(*iron);
  // 只断言结构，不断言颜色（颜色随 sRGB 换算微调，不该被钉死）
  EXPECT_EQ(line.rfind("id=8|", 0), 0u) << line;
  EXPECT_NE(line.find("|name=铁"), std::string::npos) << line;
  EXPECT_NE(line.find("|name_en=iron"), std::string::npos) << line;
  EXPECT_NE(line.find("|rough=0.45"), std::string::npos) << line;
  EXPECT_NE(line.find("|metal=1.00"), std::string::npos) << line;
  EXPECT_NE(line.find("|emis=0.00"), std::string::npos) << line;
  EXPECT_NE(line.find("|color=#"), std::string::npos) << line;
  EXPECT_NE(line.find("|transparent=0"), std::string::npos) << line;
}

TEST(MaterialPresets, WholeTableSerializesToLines) {
  const std::string all = mbp::material_presets_to_string();
  std::size_t lines = 0;
  std::size_t pos = 0;
  while (pos < all.size()) {
    const std::size_t nl = all.find('\n', pos);
    ASSERT_NE(nl, std::string::npos) << "每行都应以换行结束";
    const std::string line = all.substr(pos, nl - pos);
    EXPECT_FALSE(line.empty());
    mbp::MaterialPreset p;
    EXPECT_TRUE(mbp::material_preset_from_string(line, &p).ok()) << line;
    ++lines;
    pos = nl + 1;
  }
  EXPECT_EQ(lines, static_cast<std::size_t>(mbp::kMaterialPresetCount));
}

TEST(MaterialPresets, ParserRejectsMalformedInput) {
  mbp::MaterialPreset out;
  auto bad = [&](const std::string& s) {
    return !mbp::material_preset_from_string(s, &out).ok();
  };
  EXPECT_TRUE(bad(""));                                                   // 空
  EXPECT_TRUE(bad("id=1"));                                               // 缺字段
  EXPECT_TRUE(bad("id=1|name=x|name_en=y|rough=0.5|metal=0|emis=0"));      // 缺 color
  EXPECT_TRUE(bad("id=1|name=x|name_en=y|rough=0.5|metal=0|emis=0|color=#FFF"));  // 颜色短
  EXPECT_TRUE(bad("id=1|name=x|name_en=y|rough=0.5|metal=0|emis=0|color=#GGGGGG"));  // 非十六进制
  EXPECT_TRUE(bad("id=abc|name=x|name_en=y|rough=0.5|metal=0|emis=0|color=#FFFFFF"));  // id 非数字
  EXPECT_TRUE(bad("id=1|name=x|name_en=y|rough=xx|metal=0|emis=0|color=#FFFFFF"));      // 浮点非数字
  EXPECT_TRUE(bad("id=1|name=x|name_en=y|rough=2.0|metal=0|emis=0|color=#FFFFFF"));     // 越界
  EXPECT_TRUE(bad("id=1|name=x|name_en=y|rough=0.5|metal=0|emis=0|color=#FFFFFF|transparent=7"));  // 标志非法
  EXPECT_TRUE(bad("id=1|name=x|name_en=y|rough=0.5|metal=0|emis=0|color=#FFFFFF|"));    // 只有分隔符
  EXPECT_TRUE(!mbp::material_preset_from_string(
                  "id=1|name=x|name_en=y|rough=0.5|metal=0|emis=0|color=#FFFFFF|transparent=0",
                  nullptr)
                   .ok());  // out 为空

  // 恰好合法的（自定义值）：应当接受
  mbp::MaterialPreset ok;
  EXPECT_TRUE(mbp::material_preset_from_string(
                  "id=77|name=自定义|name_en=custom|rough=0.33|metal=0.50|emis=0.25"
                  "|color=#3366CC|transparent=0",
                  &ok)
                  .ok());
  EXPECT_EQ(ok.id, 77u);
  EXPECT_EQ(ok.name, "自定义");
  EXPECT_FLOAT_EQ(ok.desc.params.roughness, 0.33f);
  EXPECT_FLOAT_EQ(ok.desc.params.metallic, 0.50f);
  EXPECT_FLOAT_EQ(ok.desc.params.emissive, 0.25f);
}

TEST(MaterialPresets, ParserAcceptsWithoutHashPrefixAndLowerCase) {
  mbp::MaterialPreset out;
  EXPECT_TRUE(mbp::material_preset_from_string(
                  "id=1|name=x|name_en=y|rough=0.5|metal=0|emis=0|color=ff00aa|transparent=0", &out)
                  .ok());
  EXPECT_EQ(mbp::preset_color_hex(out), "#FF00AA");
}

// ---------------------------------------------------------------- 8. 与材质表联动

TEST(MaterialPresets, PresetsInternIntoMaterialTable) {
  // 面板的用法：拿到预设的 desc → intern() → 得到槽位。
  // 断言：① 每个预设都能 intern；② 多次 intern 同预设只占一个槽位（去重）。
  auto table = mbp::create_material_table();
  ASSERT_NE(table, nullptr);
  const std::size_t before = table->size();

  std::vector<mbp::MaterialSlot> slots;
  for (mbp::u32 i = 0; i < mbp::material_preset_count(); ++i) {
    const mbp::MaterialPreset* p = mbp::material_preset_at(i);
    ASSERT_NE(p, nullptr);
    auto r = table->intern(p->desc);
    ASSERT_TRUE(r.ok()) << p->name << " intern 失败";
    slots.push_back(r.value());
  }
  // 16 个预设互不相同 → 应有 16 个新槽位（0 号是默认材质）。
  EXPECT_EQ(table->size(), before + mbp::kMaterialPresetCount);

  // 再来一遍：全部命中去重，槽位不变、size 不变。
  const std::size_t after_first = table->size();
  const mbp::u64 hits_before = table->dedup_hits();
  for (mbp::u32 i = 0; i < mbp::material_preset_count(); ++i) {
    const mbp::MaterialPreset* p = mbp::material_preset_at(i);
    ASSERT_NE(p, nullptr);
    auto r = table->intern(p->desc);
    ASSERT_TRUE(r.ok());
    EXPECT_EQ(r.value(), slots[i]) << p->name << " 第二次 intern 应返回同一个槽位";
  }
  EXPECT_EQ(table->size(), after_first) << "重复 intern 不得新增槽位";
  EXPECT_EQ(table->dedup_hits() - hits_before, mbp::kMaterialPresetCount);
}

TEST(MaterialPresets, PresetSlotsKeepTheirDesc) {
  auto table = mbp::create_material_table();
  ASSERT_NE(table, nullptr);
  for (mbp::u32 i = 0; i < mbp::material_preset_count(); ++i) {
    const mbp::MaterialPreset* p = mbp::material_preset_at(i);
    ASSERT_NE(p, nullptr);
    auto r = table->intern(p->desc);
    ASSERT_TRUE(r.ok());
    const mbp::MaterialDesc* back = table->desc_of(r.value());
    ASSERT_NE(back, nullptr) << p->name;
    EXPECT_EQ(*back, p->desc) << p->name;
  }
}
