// L1 shader 反射契约的对账测试。
//
// ============================ 这个用例在钉什么 ============================
//
// 反射表（src/resources/shader_reflection_table.h）是一份"关于 shader 怎么
// 消费顶点"的声明。声明和现实脱节时，Vulkan 不会报错：管线照样创建成功，
// 只是从第二个顶点开始所有字段都读错位，画面变成一堆尖刺或者干脆糊掉。项目
// 里已经因为这个原因返工过 —— 管线按 48 字节跨步，喂进去的是 36 字节顶点。
//
// 所以这里的测试分三层，每一层都对应一类"能编译、能运行、但结果是错的"：
//
//   第一层：表 ↔ CPU 结构体。用 offsetof 逐字段对账，钉死每个属性在结构体里
//           的真实位置。结构体改了却没改表，这里立刻红。
//   第二层：表 ↔ L1 布局。make_vertex_layout 出来的 VertexLayout 必须能被
//           后端直接拿去建管线（location 连续、stride 自洽）。
//   第三层：校验器真的会响。故意造错位的结构体，断言它 fail-loud 且错误
//           信息里带得出字段名和 location —— 校验器静默放行比没有校验器更糟。
//
// 注意 G3 门控：tests/ 也在扫描范围内，所以这里**不能** include vulkan 头、
// 不能写 Vk 前缀的类型名。格式一律用 reflect 里那套纯整数数值。

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>

#include "magicblocks/primitives/batch.h"
#include "magicblocks/primitives/mesh.h"
#include "magicblocks/resources/descriptor.h"
#include "magicblocks/resources/pipeline.h"
#include "magicblocks/resources/shader_reflection.h"
// 构建期生成：内嵌 SPIR-V 的字节数组（namespace magicblocks::shaders）。
// 名字是 <符号> + <符号>Size 成对出现的。
#include "magicblocks_shaders.h"
// 构建期生成：反射数值 + Entry::words 直通的 SPIR-V 指针（真值）。
#include "magicblocks_shader_reflection.h"
// 独立于反射工具的 SPIR-V 读取器。用它取真值，而不是信生成头里的数字。
#include "mb_test_spirv.h"

namespace mbr = magicblocks::resources;
namespace rfl = magicblocks::resources::reflect;
namespace prim = magicblocks::primitives;
namespace gen = magicblocks::shader_reflection;

namespace {

// 把 Status 的 message 取出来，失败信息里直接带出来，省得翻日志。
std::string msg(const magicblocks::device::Status& s) {
  return s.message.empty() ? std::string("<空消息>") : s.message;
}

// 同上，但直接吃 Result —— 大量断言写的是 "ASSERT_TRUE(r.ok()) << msg(r)"，
// 让它接受 Result 可以省掉每个调用点都写 .status()。
template <typename T>
std::string msg(const magicblocks::device::Result<T>& r) {
  return msg(r.status());
}

// 一个"故意错位"的结构体：字段顺序与 shader 不一致（normal 和 color 对调）。
// 用来证明校验器不是摆设。
struct WrongOrderVertex {
  float position[3];
  float _pad0;
  std::uint8_t color[4];  // shader 里这个位置应该是 normal
  float normal[3];        // shader 里这个位置应该是 color
  float uv[2];
  float _pad1;
};

// 一个"宽度不够"的结构体：所有属性都按 4 字节对齐摆，但 stride 报成 32。
struct ShortStrideVertex {
  float position[3];
  float normal[3];
  std::uint8_t color[4];
  float uv[2];
};

// 描述 primitives::Vertex 的字段声明（与 mesh.h 逐字段对照）。
// 这张 decl 是"测试侧对结构体的理解"，校验器拿它和反射表对账，两边都不对
// 才可能同时错 —— 这正是我们想要的双人复核。
const rfl::FieldDecl kMeshVertexDecl[] = {
    {"position", offsetof(prim::Vertex, position), 12, rfl::ScalarKind::Float, 4},
    {"normal", offsetof(prim::Vertex, normal), 12, rfl::ScalarKind::Float, 4},
    {"color", offsetof(prim::Vertex, color), 4, rfl::ScalarKind::Unorm, 0},
    {"uv", offsetof(prim::Vertex, uv), 8, rfl::ScalarKind::Float, 4},
};

const rfl::StructDecl kMeshVertexStruct{"primitives::Vertex", sizeof(prim::Vertex),
                                        kMeshVertexDecl, 4};

const rfl::FieldDecl kInstanceDecl[] = {
    {"model0", offsetof(prim::InstanceAttribs, model) + 0, 16, rfl::ScalarKind::Float, 0},
    {"model1", offsetof(prim::InstanceAttribs, model) + 16, 16, rfl::ScalarKind::Float, 0},
    {"model2", offsetof(prim::InstanceAttribs, model) + 32, 16, rfl::ScalarKind::Float, 0},
    {"model3", offsetof(prim::InstanceAttribs, model) + 48, 16, rfl::ScalarKind::Float, 0},
    {"base_color", offsetof(prim::InstanceAttribs, base_color), 16, rfl::ScalarKind::Float, 0},
    {"material", offsetof(prim::InstanceAttribs, emissive), 16, rfl::ScalarKind::Float, 0},
    {"material2", offsetof(prim::InstanceAttribs, metallic), 16, rfl::ScalarKind::Float, 0},
};

const rfl::StructDecl kInstanceStruct{"primitives::InstanceAttribs",
                                      sizeof(prim::InstanceAttribs), kInstanceDecl, 7};

// 6 模块口径：一个 .slang = 一条渲染风格管线，一个文件里 VS/FS 各有具名入口。
// 三元组因此变成 (模块名, 入口名, stage)，入口名带模块前缀（pbrSceneVS / skyFS …）。
//
// 为什么测试里要造这么个 helper，而不是让每个用例手写 EntryKey{...}：
// ① 24 个入口 × 10 个用例，手写三元组会出现"某个用例把 stage 写错"这种
//    纯手误，而错误的 stage 恰好能查到另一个合法入口（同名 .vert/.frag），
//    断言不会红，只会静静测错对象 —— 正是这一层要消灭的错误类型。
// ② 6 模块落地时 module/entry 的取值整体变了 —— 集中在这一个函数里改，
//    24 个用例不用逐个搜（这次迁移正是这么做的）。
// ③ 名字 -> 三元组本身有一条规则（源文件决定模块，后缀决定 stage，入口名由
//    迁移对照表给定），把规则写进代码，测试就变成对规则的复核，而不是对
//    某个字面量的复核。
//
// 参数仍用迁移前的源文件名（如 "pbr_scene.vert"）：24 个用例的可读性靠它，
// 而且它让"老名字 → 新三元组"的对照关系在测试里有一份可执行副本 ——
// 对照表写错（比如把 l3SceneTexturedVS 挂到 sky 模块下）这里就会立刻查不到。
rfl::EntryKey key_of(const char* source_name) {
  struct Row {
    const char* source;   // 迁移前的 GLSL 源文件名
    const char* module;   // 6 模块之一
    const char* entry;    // .slang 里的具名入口
  };
  static const Row kRows[] = {
      {"l3_scene.vert", "scene", "l3SceneVS"},
      {"l3_scene.frag", "scene", "l3SceneFS"},
      {"l3_scene_textured.vert", "scene", "l3SceneTexturedVS"},
      {"l3_scene_textured.frag", "scene", "l3SceneTexturedFS"},
      {"pbr_scene.vert", "pbr", "pbrSceneVS"},
      {"pbr_scene.frag", "pbr", "pbrSceneFS"},
      {"sky.vert", "sky", "skyVS"},
      {"sky.frag", "sky", "skyFS"},
      {"ui_overlay.vert", "overlay", "uiOverlayVS"},
      {"ui_overlay.frag", "overlay", "uiOverlayFS"},
      {"overlay2d.vert", "overlay", "overlay2dVS"},
      {"overlay2d.frag", "overlay", "overlay2dFS"},
      {"stroke_ribbon.vert", "overlay", "strokeRibbonVS"},
      {"stroke_ribbon.frag", "overlay", "strokeRibbonFS"},
      {"fullscreen.vert", "screen", "fullscreenVS"},
      {"fullscreen.frag", "screen", "fullscreenFS"},
      {"l2_scene.vert", "screen", "l2SceneVS"},
      {"l2_scene.frag", "screen", "l2SceneFS"},
      {"cube.vert", "debug", "cubeVS"},
      {"cube.frag", "debug", "cubeFS"},
      {"pixel_regression.vert", "debug", "pixelRegressionVS"},
      {"pixel_regression.frag", "debug", "pixelRegressionFS"},
      {"solid.vert", "debug", "solidVS"},
      {"solid.frag", "debug", "solidFS"},
  };
  const std::string n(source_name);
  for (const Row& r : kRows) {
    if (n == r.source) {
      // stage 由入口名的后缀派生，保证与 entry 名不会互相矛盾。
      const std::string e(r.entry);
      const bool is_vs = e.size() >= 2 && e.compare(e.size() - 2, 2, "VS") == 0;
      return rfl::EntryKey{r.module, r.entry, is_vs ? "vertex" : "fragment"};
    }
  }
  // fail-loud：拿不准就别返回一个"最像的"三元组 —— 那会把别处的契约静默
  // 挂到这个用例名下，测试绿了但测的是错的东西。
  std::fprintf(stderr, "key_of: 未知源文件名 '%s'（迁移对照表里没有它）\n", source_name);
  std::abort();
}

// 查不到就 abort：这些用例的前置条件是"表里有这条"，没有就无从谈起。
// 用 ASSERT 宏不方便在 helper 里用，所以返回 Result 让调用点断言。
template <typename T>
T must(const magicblocks::device::Result<T>& r) {
  return r.value();
}

// 描述符/常量的**声明名**在模块模式下带入口前缀（`pbrSceneFSuIrradiance`）。
//
// 为什么要带前缀：一个 .slang = 一条渲染风格管线，模块里可能有多个入口共享同名
// 全局量（例如 `l3Scene.frag` 与 `l3Scene_textured.frag` 各有一个 `kLightDir`），
// 不加前缀会撞名。生成头加前缀是**刻意的**，不是缺陷。
//
// 但 shader 作者眼里的名字是裸的 `uIrradiance`。断言要表达的是"这一条对应源里的
// 哪个声明"，所以比较时剥掉前缀再比 —— 既守住语义，又不把前缀这个实现细节写死
// 到期望值里（写死 `pbrSceneFSuIrradiance` 会让任何入口改名都误报）。
//
// 剥离规则：入口名前缀（`[a-zA-Z0-9_]+`）后紧跟的那个裸名就是字段名。由于前缀
// 恰好以入口名结尾而字段名以 `u`/`k` 开头，用"最后一个大写字母边界"更稳：
// 这里直接用已知字段名做**后缀匹配**，避免写死前缀长度。
bool name_ends_with(const char* actual, const char* bare_name) {
  if (actual == nullptr || bare_name == nullptr) return false;
  const std::string a(actual);
  const std::string b(bare_name);
  return a.size() >= b.size() && a.compare(a.size() - b.size(), b.size(), b) == 0;
}

// 期望"声明名 == bare_name（可带入口前缀）"。
#define EXPECT_NAME_EQ(actual, bare)                                            \
  EXPECT_TRUE(name_ends_with((actual), (bare)))                                 \
      << "声明名 '" << ((actual) == nullptr ? "(null)" : (actual)) << "' 不是以 '" \
      << (bare) << "' 结尾 —— 反射没有如实报告源里的声明"

}  // namespace

// ============================ 第一层：表 ↔ CPU 结构体 ============================

TEST(ShaderReflection, EntryCountMatchesShaderSourceCount) {
  // 26 条 = 13 对 VS/FS。这个数字变了说明加了或漏了 shader，必须是有意的。
  // t26 加了 ubo_probe（一支只用于证明 UBO 通道的探针 shader），故 24 → 26。
  EXPECT_EQ(rfl::entry_count(), 26u);
}

TEST(ShaderReflection, EveryEntryIsFindableByName) {
  for (std::uint32_t i = 0; i < rfl::entry_count(); ++i) {
    const auto& e = (*rfl::entry_at(i).value());
    // 三元组自查找：拿表里那条自己的 key 再查一遍，必须命中自己。
    auto got = rfl::find_entry(e.key);
    ASSERT_TRUE(got.ok()) << "找不到入口 " << rfl::describe_key(e.key) << ": " << msg(got);
    EXPECT_EQ(got.value(), &e)
        << "入口 " << rfl::describe_key(e.key) << " 查出来的地址不是表里那一条";
    // symbol 必须非空：它是内嵌 SPIR-V 的数组名，空名字会链接失败。
    EXPECT_STRNE(e.symbol, "") << "入口 " << rfl::describe_key(e.key) << " 缺 SPIR-V 符号名";
    // 三元组的三个字段都不能是空串，否则回退成"只按名字查"的老语义。
    EXPECT_STRNE(e.key.module, "") << "入口 module 为空";
    EXPECT_STRNE(e.key.entry, "") << "入口 entry 为空";
    EXPECT_STRNE(e.key.stage, "") << "入口 stage 为空";
  }
}

TEST(ShaderReflection, UnknownEntryFailsLoud) {
  // 三个字段都合法但查不到 → 报错，并且把三元组带出来。
  // 注意这里**不能**用 key_of：它对未知名字是 fail-loud 的（abort）。这条用例
  // 要的恰恰是"查表查不到"这个路径，所以手写一个语法合法但表里没有的三元组。
  auto r = rfl::find_entry(rfl::EntryKey{"no_such_module", "noSuchEntry", "vertex"});
  ASSERT_FALSE(r.ok());
  EXPECT_NE(msg(r).find("no_such_module"), std::string::npos)
      << "错误信息应当把查询的名字带出来，实际: " << msg(r);

  // ★ 三元组化的核心收益：module 对、stage 写错，必须查不到。
  // 老接口（只按一个字符串查）无论如何都表达不出"同名 .vert/.frag"的区别。
  auto wrong_stage = rfl::find_entry(rfl::EntryKey{"debug", "cubeVS", "fragment"});
  EXPECT_FALSE(wrong_stage.ok())
      << "debug/cubeVS 配 fragment 阶段必须查不到 —— 否则三元组等于没生效";

  // 任一分量为空都必须直接拒绝，不许"空字段当通配符"。
  auto empty_all = rfl::find_entry(rfl::EntryKey{});
  EXPECT_FALSE(empty_all.ok()) << "空三元组应当直接拒绝，而不是返回某个默认条目";
  EXPECT_FALSE(rfl::find_entry(rfl::EntryKey{"debug", "cubeVS", ""}).ok())
      << "stage 为空必须拒绝，不许当通配符";
  EXPECT_FALSE(rfl::find_entry(rfl::EntryKey{"debug", "", "vertex"}).ok())
      << "entry 为空必须拒绝，不许当通配符";
  EXPECT_FALSE(rfl::find_entry(rfl::EntryKey{"", "cubeVS", "vertex"}).ok())
      << "module 为空必须拒绝，不许当通配符";
}

TEST(ShaderReflection, MeshVertexOffsetsMatchCpuStruct) {
  // 这是整个文件最重要的一条：48 字节顶点的四个属性偏移必须与 mesh.h 一致。
  // 历史事故就发生在这一层 —— 结构体 36 字节，管线按 48 跨步。
  EXPECT_EQ(sizeof(prim::Vertex), 48u);
  EXPECT_EQ(offsetof(prim::Vertex, position), 0u);
  EXPECT_EQ(offsetof(prim::Vertex, normal), 16u);
  EXPECT_EQ(offsetof(prim::Vertex, color), 32u);
  EXPECT_EQ(offsetof(prim::Vertex, uv), 36u);

  auto spec = rfl::find_vertex_input(key_of("pbr_scene.vert"));
  ASSERT_TRUE(spec.ok()) << msg(spec);
  const auto* s = spec.value();
  ASSERT_EQ(s->stream_count, 2u) << "PBR 应当是 顶点流 0 + 实例流 1";

  const auto& vs = s->streams[0];
  EXPECT_EQ(vs.binding, 0u);
  EXPECT_EQ(vs.instanced, false);
  EXPECT_EQ(vs.stride, sizeof(prim::Vertex)) << "绑定的 stride 必须等于顶点结构体大小";
  ASSERT_EQ(vs.param_count, 4u);

  // 逐字段对账：location i ↔ 第 i 个字段，偏移与结构体一致。
  EXPECT_EQ(vs.params[0].offset_in_vertex, offsetof(prim::Vertex, position));
  EXPECT_EQ(vs.params[1].offset_in_vertex, offsetof(prim::Vertex, normal));
  EXPECT_EQ(vs.params[2].offset_in_vertex, offsetof(prim::Vertex, color));
  EXPECT_EQ(vs.params[3].offset_in_vertex, offsetof(prim::Vertex, uv));

  // 顶点色是 ubyte4 归一化，宽度 4；不是 float3 / float4。
  EXPECT_EQ(vs.params[2].vk_format, rfl::kFormatR8G8B8A8_UNORM);
  EXPECT_EQ(vs.params[2].size_bytes, 4u);
}

TEST(ShaderReflection, InstanceAttribsStreamMatchesCpuStruct) {
  EXPECT_EQ(sizeof(prim::InstanceAttribs), 112u);

  auto spec = rfl::find_vertex_input(key_of("pbr_scene.vert"));
  ASSERT_TRUE(spec.ok()) << msg(spec);
  const auto& inst = spec.value()->streams[1];

  EXPECT_EQ(inst.binding, 1u);
  EXPECT_EQ(inst.instanced, true) << "流 1 必须是逐实例的（step rate = instance）";
  EXPECT_EQ(inst.stride, sizeof(prim::InstanceAttribs));
  ASSERT_EQ(inst.param_count, 7u);

  // mat4 的 4 个列各自占一个 location；材质三件套紧跟在后面。
  //
  // ★ 这里**不写死 8**。8 是 2026-11-14 那一版 slangc 的累积结果，不是语言规范
  //   保证的值（规则是"参数累积基址 + 源码声明值"，换参数顺序或加字段都会变）。
  //   所以从产物 SPIR-V 取真值来比 —— 写死一个数字只会再造一个会漂移的第二真值，
  //   而那正是这次事故的成因（手写表写死 4..10）。
  const gen::Entry* g = nullptr;
  for (std::size_t i = 0; i < gen::kEntryCount; ++i) {
    const gen::Entry* cand = gen::kEntries[i];
    if (cand != nullptr && std::strcmp(cand->entry, "pbrSceneVS") == 0) {
      g = cand;
      break;
    }
  }
  ASSERT_NE(g, nullptr);
  ASSERT_NE(g->words, nullptr);
  const auto spirv = mb_test_spirv::Parse(g->words, g->word_count);
  ASSERT_TRUE(spirv.ok) << spirv.error;

  std::map<std::string, std::uint32_t> truth;
  for (const auto& a : mb_test_spirv::InputAttributes(spirv)) truth[a.field] = a.location;

  // 实例流里的 7 个属性，逐个与产物对账。
  const char* const inst_fields[] = {"inModel0", "inModel1",     "inModel2", "inModel3",
                                     "inBaseColor", "inMaterial", "inMaterial2"};
  ASSERT_EQ(inst.param_count, 7u);
  for (std::uint32_t p = 0; p < inst.param_count; ++p) {
    const std::string name = inst.params[p].name;
    ASSERT_EQ(name, inst_fields[p]) << "实例流第 " << p << " 个属性名不符";
    const auto it = truth.find(name);
    ASSERT_NE(it, truth.end()) << "产物里没有实例属性 '" << name << "'";
    EXPECT_EQ(inst.params[p].location, it->second)
        << "实例属性 '" << name << "' 的 location：反射给 " << inst.params[p].location
        << "，产物是 " << it->second;
  }
  // 首个实例属性的 location 是 8 还是 4 由产物决定；这里只钉住"它与产物一致"，
  // 并额外断言它**不与顶点流重叠**（顶点流占 0..3，实例流必须从 4 之后开始）。
  EXPECT_GE(inst.params[0].location, 4u)
      << "实例流起点不能落在顶点流 0..3 里，否则会互相覆盖";
  EXPECT_EQ(inst.params[0].offset_in_vertex, offsetof(prim::InstanceAttribs, model) + 0);
  EXPECT_EQ(inst.params[3].offset_in_vertex, offsetof(prim::InstanceAttribs, model) + 48);
  EXPECT_EQ(inst.params[4].offset_in_vertex, offsetof(prim::InstanceAttribs, base_color));
  EXPECT_EQ(inst.params[5].offset_in_vertex, offsetof(prim::InstanceAttribs, emissive));
  EXPECT_EQ(inst.params[6].offset_in_vertex, offsetof(prim::InstanceAttribs, metallic));
}

// 反向用例：实例流的 offsetof 对账必须**真的会拒**。
//
// 为什么需要这条：正例只证明"当前声明能通过"，证明不了校验器有牙齿 ——
// 一个恒返回 Ok 的校验器也能让所有正例全绿。而实例流错位的真实症状是
// "模型矩阵四列全是垃圾、所有顶点被投影到屏幕外、画面全空且零报错"，
// 恰恰是最不能靠眼睛发现的那类故障。
//
// 这里把 material2 的起点故意写成 emissive（80B）而不是 metallic（96B）——
// 正是当初那版手写表会犯的错（把材质三件套当成连续的 3 个 vec4）。校验器
// 必须报出 location 14 与期望偏移不一致，并且错误信息里带字段名。
TEST(ShaderReflection, InstanceStreamValidatorRejectsWrongOffsets) {
  ASSERT_EQ(offsetof(prim::InstanceAttribs, emissive), 80u);
  ASSERT_EQ(offsetof(prim::InstanceAttribs, metallic), 96u);

  const rfl::FieldDecl bad[] = {
      {"model0", static_cast<std::uint32_t>(offsetof(prim::InstanceAttribs, model) + 0), 16,
       rfl::ScalarKind::Float, 0},
      {"model1", static_cast<std::uint32_t>(offsetof(prim::InstanceAttribs, model) + 16), 16,
       rfl::ScalarKind::Float, 0},
      {"model2", static_cast<std::uint32_t>(offsetof(prim::InstanceAttribs, model) + 32), 16,
       rfl::ScalarKind::Float, 0},
      {"model3", static_cast<std::uint32_t>(offsetof(prim::InstanceAttribs, model) + 48), 16,
       rfl::ScalarKind::Float, 0},
      {"base_color", static_cast<std::uint32_t>(offsetof(prim::InstanceAttribs, base_color)), 16,
       rfl::ScalarKind::Float, 0},
      {"material", static_cast<std::uint32_t>(offsetof(prim::InstanceAttribs, emissive)), 16,
       rfl::ScalarKind::Float, 0},
      // ★ 故意错：material2 应当从 metallic(96) 起，这里写成 emissive(80)。
      {"material2", static_cast<std::uint32_t>(offsetof(prim::InstanceAttribs, emissive)), 16,
       rfl::ScalarKind::Float, 0},
  };
  const rfl::StructDecl bad_decl{
      "primitives::InstanceAttribs", static_cast<std::uint32_t>(sizeof(prim::InstanceAttribs)), bad,
      7};

  const auto st = rfl::validate_vertex_layout(key_of("pbr_scene.vert"), 1, bad_decl);
  EXPECT_FALSE(st.ok()) << "实例流偏移错了却通过了校验 —— 这正是'画面全空且零报错'的成因";
  EXPECT_NE(st.message.find("material2"), std::string::npos)
      << "错误信息必须点名字段，实际是: " << st.message;

  // 同一份错声明在顶点流位置上也必须被拒（binding 0 没有 7 个属性）。
  const auto st0 = rfl::validate_vertex_layout(key_of("pbr_scene.vert"), 0, bad_decl);
  EXPECT_FALSE(st0.ok());
}

TEST(ShaderReflection, CubeVertexLayoutIsDifferentFromMeshVertex) {
  // ★ 历史（这条用例被反转了，理由必须留在这里）：
  //
  //   旧断言：cube 是 36 字节、color 为 float3，与 48 字节的网格顶点**必须不同**。
  //   那条断言描述的是"两种顶点格式并存"的事实，并把它当成了不变量。而并存本身
  //   就是当初"几何炸成尖刺"的根因 —— 两条流谁绑到谁上面没人拦得住，错位后
  //   Vulkan 一句话都不报。
  //
  //   现在 cubeVS 的顶点输入就是同一个 CPU 结构体 primitives::Vertex（shaders/
  //   cube.vert 已改成 4 个输入：position/normal/color(RGBA8)/uv），所以这里应当
  //   **完全一致**。这条用例改成断言"一致"，并用 offsetof/sizeof 当真值 ——
  //   手抄 48/16/32/36 就是第二份真值，会随结构体一起漂。
  auto cube = rfl::find_vertex_input(key_of("cube.vert"));
  ASSERT_TRUE(cube.ok()) << msg(cube);
  const auto& cs = cube.value()->streams[0];
  EXPECT_EQ(cs.stride, sizeof(prim::Vertex))
      << "cubeVS 的顶点流必须与 primitives::Vertex 同一步长（只有一种顶点格式）";

  ASSERT_EQ(cs.param_count, 4u);
  EXPECT_EQ(cs.params[0].vk_format, rfl::kFormatR32G32B32_SFLOAT);
  EXPECT_EQ(cs.params[1].vk_format, rfl::kFormatR32G32B32_SFLOAT);
  EXPECT_EQ(cs.params[2].vk_format, rfl::kFormatR8G8B8A8_UNORM)
      << "立方体的 color 是归一化 RGBA8（ubyte4norm），与网格顶点同口径";
  EXPECT_EQ(cs.params[2].size_bytes, 4u);
  EXPECT_EQ(cs.params[3].vk_format, rfl::kFormatR32G32_SFLOAT);
  EXPECT_EQ(cs.params[3].size_bytes, 8u);
}

TEST(ShaderReflection, VertexStrideIncludesCpuStructPadding) {
  // ★ 回归守卫：stride 必须含**填充**，不能是"各属性存储宽度之和"。
  //
  //   真实事故路径：primitives::Vertex 的 sizeof 是 48（三段 16B 对齐块，每段
  //   带 4 字节洞），而 12+12+4+8 = 36。如果工具只累加宽度，生成的 stride 就是
  //   36；GPU 按 36 跨顶点跳，从第二个顶点起每个字段都读在错位的字节上，而
  //   Vulkan 只按 stride 算偏移、不校验语义 —— 一条消息都没有，画面却全错。
  //
  //   断言方式刻意选"和 offsetof 比"，不写 48/16/32/36 字面量：字面量是第二份
  //   真值，结构体一改它不会跟着改，于是校验照样通过而画面开始炸。
  auto cube = rfl::find_vertex_input(key_of("cube.vert"));
  ASSERT_TRUE(cube.ok()) << msg(cube);
  const auto& cs = cube.value()->streams[0];
  EXPECT_EQ(cs.stride, sizeof(prim::Vertex));
  EXPECT_EQ(cs.params[0].offset_in_vertex,
            static_cast<rfl::u32>(offsetof(prim::Vertex, position)));
  EXPECT_EQ(cs.params[1].offset_in_vertex, static_cast<rfl::u32>(offsetof(prim::Vertex, normal)));
  EXPECT_EQ(cs.params[2].offset_in_vertex, static_cast<rfl::u32>(offsetof(prim::Vertex, color)));
  EXPECT_EQ(cs.params[3].offset_in_vertex, static_cast<rfl::u32>(offsetof(prim::Vertex, uv)));
  EXPECT_GT(cs.stride, 36u) << "36 就是'漏掉填充'的那个错误值";
}

TEST(ShaderReflection, VertexLocationsAreUniqueAcrossStreams) {
  // ★ 这条用例的历史，是为了防止下一个人再把"连续性"当成不变量加回来：
  //
  //   v0  VertexLocationsAreContiguousFromZero            断言 location 从 0 起连成 0..N-1
  //   v1  VertexLocationsAreContiguousWithinEachStream    断言每条流内部连续
  //   v2  （本用例）只断言"同一 location 不被两个属性占用"
  //
  // v0 和 v1 **都错了**，而且错法一样：把编译器的偶然行为写成规则。
  // 真实 SPIR-V（spirv-dis 直接从内嵌字节反汇编，不经过反射表）给出的
  // 24 个入口的 location 集合里，l3SceneVS / pbrSceneVS / l3SceneTexturedVS
  // 都是 {0,1,2,3} ∪ {8,...,14} —— 4..7 是空档。v0 会判它缺 location=4，
  // v1 在实例流内部不连续时会误报。
  //
  // 事故链（存档，别让下一个人重新做一遍实验）：
  //
  //   pbr.slang 的 pbrSceneVS 有两个参数：
  //       pbrSceneVS(MeshVert v /*占 location 0..3*/, InstAttr i /*源码声明 4..10*/)
  //
  //   slangc 对**多参数** vertex entry point 的 location 分配规则是
  //   「参数累积基址 + 源码声明值」，不是「前面字段总数 + 本参数内序号」：
  //       v 是第一个参数，基址 0  → inPosition/inNormal/inColor/inUv = 0/1/2/3（保真）
  //       i 是第二个参数，前面 v 已累计 4 个 field，基址 = 4
  //            → inModel0 = 4 + 4 = 8 … inMaterial2 = 4 + 10 = 14
  //
  //   而且空档大小会随"源码声明值"变化：实测 vsDouble(…, InstAttr i /*声明 4*/)
  //   → i 落在 6；vsDoubleHigh(…, InstAttr5 i /*声明 9*/) → i 落在 11。
  //   漂移量不是固定 delta，**不能用固定补偿去修，只能以产物为准**。
  //
  // 当时手写表照抄了源码值 4..10，v0 对着手写表跑，一直绿。所以它绿不是因为
  // 它对，恰恰因为它测的是手写表内部自洽。
  //
  //     ★ 一个错误的测试比没有测试更危险：它签发了一张通行证。
  //
  // 现在唯一被断言的不变量就是船长裁定的第 (1) 条：同一个 location 不能被
  // 两个属性占用。流内重复与跨流重复都违反它，所以两处都查。
  // 第 (2) 条"offset + 宽度 <= stride"由 ReflectionReconcile.VertexStreamStridesCoverTheirAttributes
  // 负责，它是纯算术的，不涉及 location 排布。
  //
  // ==========================================================================
  // ★ 已知的未来冲突点（2026-11-14 用户裁决规则 I 之后新增，撞了先看这里）
  // ==========================================================================
  //
  // 规则 I 的新载体把**索引**也做成了顶点属性，并且占用了**低位 location**：
  //
  //     [[vk::location(0)]] uint gl_VertexIndex      R32_UINT，stride 4
  //     [[vk::location(1)]] uint gl_InstanceIndex    R32_UINT
  //
  // 而网格流的顶点属性**同样从 location 0 开始**：
  //
  //     MeshVert v  → inPosition=0, inNormal=1, inColor=2, inUv=3
  //
  // 【当前为什么不冲突】—— 两批入口是**互斥**的，没有任何一个入口同时具备两边：
  //   纯索引流（无网格流，几何程序化生成）：
  //       skyVS           L0                 （只有 vertexIndex，1 条）
  //       fullscreenVS    L0,L1
  //       l2SceneVS       L0,L1
  //       uiOverlayVS     L0,L1
  //   有网格流的入口（**没有**索引流，所以不占 L0/L1 的索引含义）：
  //       l3SceneVS / l3SceneTexturedVS / pbrSceneVS  → 0..3 + 8..14
  //       cubeVS / solidVS / overlay2dVS / strokeRibbonVS / pixelRegressionVS
  //   也就是说：索引流只在"整条管线都没有顶点缓冲"时才存在，此时 L0 没人跟它抢。
  //
  // 【将来什么情况下会撞】—— 只要出现**一个入口同时**满足下面两条，本用例立刻红：
  //   (a) 它有一个网格/顶点结构体参数（比如 MeshVert v），字段落在 L0；
  //   (b) 它又用到 gl_VertexIndex / gl_InstanceIndex，被注入成 L0/L1。
  //   典型触发场景：
  //     · 给 sky/fullscreen 加一个"自定义全屏四边形顶点缓冲"（那就该改用索引流，
  //       而不是两边都要）；
  //     · 给某个网格 shader 同时要"程序化顶点序号"和"真实顶点属性"
  //       （比如 instanced billboard 既要 per-vertex 又要 vertex id）。
  //   真撞了的正确修法（按优先级）：
  //     1. 让索引流改占**高**位 location（例如 vk::location(15,16)），网格保持从 0 起；
  //        注意这要同步改注入侧的约定和调用方绑定的 stride/offset。
  //     2. 或者该入口根本不该两者兼有，拆成两个 entry point。
  //   **不要**在这里放宽断言（例如"允许重复但警告"）—— 两个属性抢同一个 location
  //   时后写的会静默覆盖前一个，Vulkan 一句话都不报，症状是顶点位置整体错位。
  for (std::uint32_t i = 0; i < rfl::entry_count(); ++i) {
    const auto& e = (*rfl::entry_at(i).value());
    const std::string where = rfl::describe_key(e.key);

    std::set<std::uint32_t> claimed;  // 全局：跨流也不能抢同一个 location
    for (std::uint32_t s = 0; s < e.vertex_input.stream_count; ++s) {
      const auto& st = e.vertex_input.streams[s];
      if (st.param_count == 0) continue;

      for (std::uint32_t p = 0; p < st.param_count; ++p) {
        EXPECT_TRUE(claimed.insert(st.params[p].location).second)
            << where << " 的 location " << st.params[p].location << "（参数 "
            << st.params[p].name << "，流[" << s << "]）被重复占用 ——"
            << " 后写入的属性会静默覆盖前一个，而 Vulkan 不报错";
      }
    }
  }
}

// ============================ 第二层：表 ↔ L1 布局 ============================

TEST(ShaderReflection, MakeVertexLayoutProducesUsablePipelineLayout) {
  auto layout = rfl::make_vertex_layout(key_of("pbr_scene.vert"));
  ASSERT_TRUE(layout.ok()) << msg(layout);
  const auto& v = layout.value();

  ASSERT_EQ(v.bindings.size(), 2u);
  EXPECT_EQ(v.bindings[0].binding, 0u);
  EXPECT_EQ(v.bindings[0].stride, 48u);
  EXPECT_EQ(v.bindings[0].instanced, false);
  EXPECT_EQ(v.bindings[1].binding, 1u);
  EXPECT_EQ(v.bindings[1].stride, 112u);
  EXPECT_EQ(v.bindings[1].instanced, true);

  // 4 个顶点属性 + 7 个实例属性 = 11 个属性。
  ASSERT_EQ(v.attributes.size(), 11u);

  // ★ 原写法是 `EXPECT_EQ(v.attributes[i].location, i)`，即 0..10 逐个对应。
  //   那是**照抄手写表**的期望值：手写表写 4..10，测试就断言 4..10。
  //   产物实际是 0..3 + 8..14（slangc 多参数累积规则，见
  //   VertexLocationsAreUniqueAcrossStreams 里存档的完整事故链）。
  //
  //   现在改成与**产物本身**对账：从生成头 Entry::words 解析内嵌 SPIR-V，
  //   拿它给出的 (字段名 → location) 当唯一真值。这样将来 slangc 再改规则，
  //   这条测试自动跟着走，不需要人来改一个数字。
  const gen::Entry* g = nullptr;
  for (std::size_t i = 0; i < gen::kEntryCount; ++i) {
    const gen::Entry* cand = gen::kEntries[i];
    if (cand != nullptr && std::strcmp(cand->entry, "pbrSceneVS") == 0) {
      g = cand;
      break;
    }
  }
  ASSERT_NE(g, nullptr) << "生成头里没有 pbrSceneVS 入口";
  ASSERT_NE(g->words, nullptr) << "生成头没给 SPIR-V 字节指针";
  const auto spirv = mb_test_spirv::Parse(g->words, g->word_count);
  ASSERT_TRUE(spirv.ok) << "SPIR-V 解析失败: " << spirv.error;

  std::map<std::string, std::uint32_t> truth;  // 字段名 → location
  for (const auto& a : mb_test_spirv::InputAttributes(spirv)) truth[a.field] = a.location;
  ASSERT_FALSE(truth.empty()) << "SPIR-V 里没有顶点输入 —— 过滤条件写错了？";

  // 布局里每个属性的 location 必须等于产物里同名字段的 location。
  //
  // ★ L1 的 VertexAttribute 只有 location/binding/format/offset，**没有名字**，
  //   所以名字从反射参数取，靠 (binding, offset) 把两边对上 —— 这两个是
  //   布局与反射共有的、且不含 location 的身份（用 location 去对就是循环论证）。
  auto spec = rfl::find_vertex_input(key_of("pbr_scene.vert"));
  ASSERT_TRUE(spec.ok()) << msg(spec);
  std::map<std::pair<std::uint32_t, std::uint32_t>, std::string> name_by_place;
  for (std::uint32_t s = 0; s < spec.value()->stream_count; ++s) {
    const auto& st = spec.value()->streams[s];
    for (std::uint32_t p = 0; p < st.param_count; ++p) {
      name_by_place[{st.binding, st.params[p].offset_in_vertex}] = st.params[p].name;
    }
  }

  std::size_t matched = 0;
  for (const auto& attr : v.attributes) {
    const auto key = std::make_pair(attr.binding, attr.offset);
    const auto nm = name_by_place.find(key);
    ASSERT_NE(nm, name_by_place.end())
        << "布局里的属性 (binding=" << attr.binding << ", offset=" << attr.offset
        << ") 在反射契约里找不到对应参数";
    const std::string& name = nm->second;
    const auto it = truth.find(name);
    ASSERT_NE(it, truth.end()) << "产物里没有属性 '" << name << "'";
    EXPECT_EQ(attr.location, it->second)
        << "属性 '" << name << "' 的 location：布局给 " << attr.location << "，产物是 "
        << it->second << " —— 引擎会按错的 location 建管线";
    ++matched;
  }
  EXPECT_EQ(matched, v.attributes.size());

  // 顶点色的格式必须是 L1 认识的 UByte4Norm（4 字节）。
  EXPECT_EQ(v.attributes[2].format, mbr::VertexFormat::UByte4Norm);
  EXPECT_EQ(mbr::vertex_format_size(v.attributes[2].format), 4u);

  // 布局本身要能过后端的形状检查。
  //
  // ★ 注意这条检查**不能**要求"location 全局从 0 连续"，也**不能**要求"每条流内部
  //   连续" —— validate_vertex_layout_shape 历史上两版都那么干过，都与产物
  //   0..3 + 8..14 直接冲突。形状检查的正确口径只有两条：location 不重复、
  //   offset + 宽度不越 stride。见 VertexLocationsAreUniqueAcrossStreams。
  auto shape = rfl::validate_vertex_layout_shape(v, "pbr_scene.vert");
  EXPECT_TRUE(shape.ok()) << msg(shape);
}

TEST(ShaderReflection, IndexStreamsReplaceEmptyLayout) {
  // 几何靠 gl_VertexIndex 自生成的 shader（天空盒 / 全屏三角形 / UI overlay / L2）
  // 过去是**零流**（不消费任何顶点缓冲）。规则 I 之后它们各有一条**索引流**：
  // 索引不能走 push constant（逐 draw 容器装不下逐顶点数据），只能由顶点缓冲喂。
  //
  // 这条测试的作用是钉死"零流 → 索引流"这次契约变更：
  //   · 流数从 0 变成 1；
  //   · 属性名是注入的 gl_VertexIndex / gl_InstanceIndex；
  //   · 格式 R32_UINT、步长每属性 4 字节；
  //   · layout 不再是空，但仍然要通过后端的形状检查。
  struct Row {
    const char* src;
    std::uint32_t attr_count;  // 1 = 只有 vertexIndex，2 = 再加 instanceIndex
  };
  const Row rows[] = {
      {"sky.vert", 1},
      {"fullscreen.vert", 2},
      {"ui_overlay.vert", 2},
      {"l2_scene.vert", 2},
  };
  for (const Row& r : rows) {
    auto spec = rfl::find_vertex_input(key_of(r.src));
    ASSERT_TRUE(spec.ok()) << r.src << ": " << msg(spec);
    ASSERT_EQ(spec.value()->stream_count, 1u) << r.src << " 应当正好有 1 条索引流";

    const rfl::VertexStream& s = spec.value()->streams[0];
    EXPECT_EQ(s.binding, 0u) << r.src;
    EXPECT_EQ(s.instanced, false) << r.src << " 索引流是逐顶点的";
    EXPECT_EQ(s.stride, r.attr_count * 4u) << r.src << " 每个 uint 索引占 4 字节";
    ASSERT_EQ(s.param_count, r.attr_count) << r.src;

    // location 从 0 起连续，偏移每 4 字节递增，格式必须是 R32_UINT。
    for (std::uint32_t i = 0; i < s.param_count; ++i) {
      EXPECT_EQ(s.params[i].location, i) << r.src;
      EXPECT_EQ(s.params[i].offset_in_vertex, i * 4u) << r.src;
      EXPECT_EQ(s.params[i].size_bytes, 4u) << r.src;
      EXPECT_EQ(s.params[i].vk_format, rfl::kFormatR32_UINT) << r.src;
    }

    auto layout = rfl::make_vertex_layout(key_of(r.src));
    ASSERT_TRUE(layout.ok()) << r.src << ": " << msg(layout);
    EXPECT_FALSE(layout.value().empty()) << r.src << " 索引流不是空布局";

    auto shape = rfl::validate_vertex_layout_shape(layout.value(), r.src);
    EXPECT_TRUE(shape.ok()) << r.src << ": " << msg(shape);
  }
}

TEST(ShaderReflection, DescriptorTableMirrorsShaderDeclarations) {
  // 反射表必须**如实反映 shader 源**，不能为了迁就 L1 的槽位表而改写数据。
  //
  // 这条是踩过的：第一版表为了让 make_descriptor_slots 的 "count==1" 约束
  // 通过，把 `uPrefiltered[5]` 展开成 binding 1..5 写进了表里。结果是表和
  // 源对不上 —— 用实现倒推事实。现在表按源写（单 binding + count=5），
  // 消费侧的 DescriptorSlot 也用 count 承载数组长度，**两侧都不展开**。
  //
  // 【t34 B】pbrSceneFSpc 从 push constant 迁到 binding 7 的 UBO 之后本入口是 5 条。
  // 表里的条目顺序**不是契约**（实测是 [0] 常量块(7) / [1] 辐照度(0) /
  // [2] 预滤波数组(1) / [3] 高光预滤波(2) / [4] BRDF LUT(6)），
  // 所以按 binding 号取，不按序号猜 —— 前几轮就是按序号猜错的。
  auto spec = rfl::find_descriptors(key_of("pbr_scene.frag"));
  ASSERT_TRUE(spec.ok()) << msg(spec);
  const auto& d = *spec.value();
  ASSERT_EQ(d.binding_count, 4u)
      << "源里是 辐照度 + 预滤波数组 + 高光预滤波 + BRDF LUT 四个采样声明"
         "（常量块 pbrSceneFSpc 的 binding 7 用 find_uniform_block 单独验证）";

  auto by_binding = [&d](mbr::u32 b) -> const rfl::DescriptorBinding* {
    for (mbr::u32 i = 0; i < d.binding_count; ++i) {
      if (d.bindings[i].binding == b) return &d.bindings[i];
    }
    return nullptr;
  };

  const rfl::DescriptorBinding* irr = by_binding(0);
  ASSERT_NE(irr, nullptr) << "辐照度应当在 binding 0";
  EXPECT_NAME_EQ(irr->name, "uIrradiance");
  EXPECT_EQ(irr->count, 1u);
  EXPECT_TRUE(irr->is_cube);

  // 关键：单 binding + count=5，不是五个 binding。
  const rfl::DescriptorBinding* pre = by_binding(1);
  ASSERT_NE(pre, nullptr) << "预滤波数组应当在 binding 1";
  EXPECT_NAME_EQ(pre->name, "uPrefiltered");
  EXPECT_EQ(pre->count, 5u) << "uPrefiltered[5] 必须原样记成 count=5";
  EXPECT_TRUE(pre->is_cube);

  const rfl::DescriptorBinding* lut = by_binding(6);
  ASSERT_NE(lut, nullptr) << "BRDF LUT 应当在 binding 6";
  EXPECT_NAME_EQ(lut->name, "uBrdfLut");
  EXPECT_EQ(lut->count, 1u);
  EXPECT_FALSE(lut->is_cube) << "BRDF LUT 是 2D 纹理";

  // t34 B 迁过来的常量块：binding 7，UNIFORM_BUFFER，std140 下 112 字节。
  // 7 不是随手挑的 —— 0..6 已被上面四组表占满，而 descriptor set layout 是
  // 管线级的（VS 的 pbrSceneVSpc 还占 binding 0），两块必须错开。
  const rfl::DescriptorBinding* fs_pc = by_binding(7);
  ASSERT_NE(fs_pc, nullptr) << "pbrSceneFSpc 应当在 binding 7";
  EXPECT_NAME_EQ(fs_pc->name, "pbrSceneFSpc");
  EXPECT_EQ(fs_pc->descriptor_type, rfl::kUniformBuffer)
      << "push constant 迁过来的是 UNIFORM_BUFFER(6)";
  EXPECT_EQ(fs_pc->block_bytes, 112u) << "std140 下 PbrPushConstants 仍是 112 字节";

  auto ubo = rfl::find_uniform_block(key_of("pbr_scene.frag"), 0, 7);
  ASSERT_TRUE(ubo.ok()) << msg(ubo);
  EXPECT_EQ(ubo.value()->block_bytes, 112u);
}

// ============================================================================
// ★ 本条用例曾名 DescriptorSlotsExpandArraysForL1，断言"数组展开成 5 个独立槽位"。
//   那个断言**本身是错的**，这里把错在哪写清楚，不要当成"为了配合新实现改了断言"。
//
//   它守的是一个错误的近似，不是契约：
//     * shader 里 `uPrefiltered[5]` 是**一个** binding 上的 **5 元素数组**；
//     * 展开成 binding 1..5 等于说"这个管线有 5 个不相干的 binding"——
//       那是**改写 shader 的事实**，不是对它的表达；
//     * 更要命的是展开之后每条 descriptorCount 仍然是 1，
//         VUID-VkGraphicsPipelineCreateInfo-layout-07991
//         "binding 1 ... has an array size of 5 in the SPIR-V but
//          VkDescriptorSetLayoutBinding::descriptorCount of 1"
//       照样报 —— 只是把错误从"没表达数组"搬到了"表达成了别的东西"。
//
//   现在 DescriptorSlot 用 count 承载数组长度：一条槽位对应一条声明，count 就是
//   shader 里 [N] 的 N。本用例据此重写，并把 count 写进断言 ——
//   只比 set/binding/kind 的话，"数组长度被写成 1"这个 07991 的成因根本查不出来。
// ============================================================================
TEST(ShaderReflection, DescriptorSlotsKeepArrayLengthAsCount) {
  auto slots = rfl::make_descriptor_slots(key_of("pbr_scene.frag"));
  ASSERT_TRUE(slots.ok()) << msg(slots);
  const auto& s = slots.value();
  // 四条声明 → 四个槽位。数字 4 来自 .frag 源里的四行 layout 声明，
  // 不是"渲染器要绑几次"（那是 1 + 5 + 1 + 1 = 8 次，属于执行细节）。
  ASSERT_EQ(s.size(), 4u)
      << "辐照度(0) + 预滤波数组(1,count=5) + BRDF LUT(6) + 常量块(7) = 4 条槽位";

  auto irr = mbr::find_descriptor_slot_in_set(s, 0, 0);
  ASSERT_NE(irr, nullptr);
  EXPECT_EQ(irr->kind, mbr::DescriptorKind::Cube);
  EXPECT_EQ(irr->count, 1u) << "标量声明必须是 count=1";

  // 预滤波：**一条**槽位，binding=1，count=5。
  auto pre = mbr::find_descriptor_slot_in_set(s, 0, 1);
  ASSERT_NE(pre, nullptr) << "预滤波数组应当在 binding 1";
  EXPECT_EQ(pre->kind, mbr::DescriptorKind::Cube);
  EXPECT_EQ(pre->count, 5u)
      << "uPrefiltered[5] 的数组长度必须原样记进 count；写成 1 就是 07991 的成因";

  // 反过来钉住"不再展开"：binding 2..5 **不能**各自出现一条槽位。
  // 这一条是本用例改名后新增的核心断言 —— 它把旧行为明确钉成错误。
  for (mbr::u32 b = 2; b <= 5; ++b) {
    EXPECT_EQ(mbr::find_descriptor_slot_in_set(s, 0, b), nullptr)
        << "binding " << b << " 属于预滤波数组覆盖的区间，不应再单独成槽位（数组不再展开）";
  }

  auto lut = mbr::find_descriptor_slot_in_set(s, 0, 6);
  ASSERT_NE(lut, nullptr) << "BRDF LUT 应当在 binding 6";
  EXPECT_EQ(lut->kind, mbr::DescriptorKind::Texture2D);
  EXPECT_EQ(lut->count, 1u);

  // t34 B：常量块也占一条槽位，kind 必须是 UniformBuffer、块大小必须带过来。
  // uniform_block_bytes 填 0 不会报错，但后端 write_uniform_buffer 的 range
  // 下限校验会整段跳过 —— 防线还在、永远不生效。
  auto ubo = mbr::find_descriptor_slot_in_set(s, 0, 7);
  ASSERT_NE(ubo, nullptr) << "pbrSceneFSpc 应当在 binding 7";
  EXPECT_EQ(ubo->kind, mbr::DescriptorKind::UniformBuffer);
  EXPECT_EQ(ubo->count, 1u);
  EXPECT_EQ(ubo->uniform_block_bytes, 112u);

  std::string why;
  EXPECT_TRUE(mbr::validate_descriptor_slots(s, &why)) << "槽位表不合法: " << why;
}

TEST(ShaderReflection, VertexStageTextureBindingIsNotMissed) {
  // l3_scene_textured.vert 在**顶点阶段**采样印章纹理。采样默认都被认为在
  // 片段阶段，所以这条最容易被漏掉 —— 第一版表就把它当成了零描述符。
  auto spec = rfl::find_descriptors(key_of("l3_scene_textured.vert"));
  ASSERT_TRUE(spec.ok()) << msg(spec);
  const auto& d = *spec.value();
  // 【t34 B 之后是 2 条】`l3SceneTexturedVSpc` 从 push constant 迁到了 binding 1。
  ASSERT_EQ(d.binding_count, 2u) << "顶点阶段也有 uStampTex，不能是零描述符";
  // ★ 顺序以实测为准：本入口是 [0]=l3SceneTexturedVSpc(binding 1) /
  //   [1]=uStampTex(binding 0)。表里条目的先后是生成器内部次序，不是契约，
  //   所以按 binding 号取，不按序号取。
  auto slots = rfl::make_descriptor_slots(key_of("l3_scene_textured.vert"));
  ASSERT_TRUE(slots.ok()) << msg(slots);
  const mbr::DescriptorSlot* stamp = mbr::find_descriptor_slot_in_set(slots.value(), 0, 0);
  ASSERT_NE(stamp, nullptr) << "uStampTex 在 binding 0";
  EXPECT_EQ(stamp->kind, mbr::DescriptorKind::Texture2D);
  const mbr::DescriptorSlot* pcs = mbr::find_descriptor_slot_in_set(slots.value(), 0, 1);
  ASSERT_NE(pcs, nullptr) << "l3SceneTexturedVSpc 在 binding 1（与 uStampTex 错开）";
  EXPECT_EQ(pcs->kind, mbr::DescriptorKind::UniformBuffer);
  auto ubo = rfl::find_uniform_block(key_of("l3_scene_textured.vert"), 0, 1);
  ASSERT_TRUE(ubo.ok()) << msg(ubo);
  EXPECT_EQ(ubo.value()->block_bytes, 128u)
      << "std140 下 view_proj + normal_matrix 仍是 128 字节";

  // stage_flags 断言（原样保留）：顶点阶段确实有采样这件事由 binding 0 的槽位守住。
  const rfl::DescriptorBinding* stamp_b = nullptr;
  for (mbr::u32 i = 0; i < d.binding_count; ++i) {
    if (d.bindings[i].binding == 0u) stamp_b = &d.bindings[i];
  }
  ASSERT_NE(stamp_b, nullptr) << "binding 0 上必须有 uStampTex";
  EXPECT_NAME_EQ(stamp_b->name, "uStampTex");
  EXPECT_EQ(stamp_b->stage_flags, 0x11u);
  // 0x11 = 顶点(0x01) + 片段(0x10)。
  //
  // 【t26 修正】原断言写的是 == 0x01，注释说"写成 0x10(片段) 就错了"。
  // 那个判据只对了前半句：binding 0 在**两个阶段**里都声明了
  // （l3_scene_textured.vert:46 与 l3_scene_textured.frag:26 都是
  //   layout(set=0,binding=0) uniform sampler2D uStampTex），
  // 所以 stageFlags 必须是 0x11。旧值 0x01 是错的 —— 它之所以能绿，
  // 是因为生成器当时**按单条目**写 stageFlags，从不跨阶段合并；
  // 而 Vulkan 要求 stageFlags 覆盖所有会读这个描述符的阶段，
  // 少写就是 VUID-VkGraphicsPipelineCreateInfo-layout-07988（校验层报，
  // vkCreateGraphicsPipelines 却照样返回成功）—— t26 加 UBO 时正是被这条撞上。
  // （stage_flags 断言已上移到按 binding 取槽位的位置。）
  // "uStampTex 在 .vert 和 .frag 里都声明了，stage 必须是顶点+片段(0x11)；
  //  只写 0x01 会漏掉片段阶段，触发 07988"
}

TEST(ShaderReflection, UiOverlayHasStorageBufferBinding) {
  // ui_overlay.vert 仍然不消费任何**真实几何**顶点缓冲，但规则 I 之后它多了一条
  // 索引流：gl_VertexIndex / gl_InstanceIndex 在 Slang 里是 Location 0/1 的
  // `uint` 顶点属性（SV_VertexID 会逼出 OpCapability DrawParameters，SwiftShader
  // 直接 Unsupported capability 4427 崩掉），所以顶点流是 1 条、stride 8。
  auto vi = rfl::find_vertex_input(key_of("ui_overlay.vert"));
  ASSERT_TRUE(vi.ok()) << msg(vi);
  EXPECT_EQ(vi.value()->stream_count, 1u)
      << "规则 I：gl_VertexIndex/gl_InstanceIndex 是 Location 0/1 的 uint 属性，必须有一条索引流";
  ASSERT_GE(vi.value()->stream_count, 1u);
  EXPECT_EQ(vi.value()->streams[0].stride, 8u) << "两个 uint32：vertexIndex@0 + instanceIndex@4";
  EXPECT_EQ(vi.value()->streams[0].param_count, 2u);

  auto spec = rfl::find_descriptors(key_of("ui_overlay.vert"));
  ASSERT_TRUE(spec.ok()) << msg(spec);
  const auto& d = *spec.value();
  // 【t34 B 之后是 2 条】旧版 uiOverlayVSpc 是 8 字节 push constant（float2 viewport），
  // 现在是 binding 1 上的 UNIFORM_BUFFER。注意 std430 push 是 8 字节、std140 的块
  // 要按 16 对齐 —— **16 字节**，block_bytes 报的就是这个 16。
  ASSERT_EQ(d.binding_count, 2u) << "UI 实例数据走 SSBO + 常量块走 UBO，不能是零描述符";

  // ★ 顺序以**实测**为准，不要按 binding 升序去猜：本入口的反射表是
  //   [0]=uiOverlayVSpc(binding 1) / [1]=kInstances(binding 0)。
  //   表里条目的先后是生成器的内部次序，**不是契约**；契约是 set/binding/kind/count。
  //   所以下面按 binding 号用 find_descriptor_slot_in_set 取，不按序号取。
  auto slots = rfl::make_descriptor_slots(key_of("ui_overlay.vert"));
  ASSERT_TRUE(slots.ok()) << msg(slots);
  const auto& s = slots.value();
  ASSERT_EQ(s.size(), 2u);

  const mbr::DescriptorSlot* inst = mbr::find_descriptor_slot_in_set(s, 0, 0);
  ASSERT_NE(inst, nullptr) << "UI 实例数据在 binding 0";
  EXPECT_EQ(inst->kind, mbr::DescriptorKind::StorageBuffer);
  EXPECT_EQ(inst->count, 1u);
  EXPECT_EQ(inst->stage_mask, 0x01u);

  const mbr::DescriptorSlot* pc = mbr::find_descriptor_slot_in_set(s, 0, 1);
  ASSERT_NE(pc, nullptr) << "uiOverlayVSpc 在 binding 1";
  EXPECT_EQ(pc->kind, mbr::DescriptorKind::UniformBuffer);
  EXPECT_EQ(pc->count, 1u);
  auto ubo = rfl::find_uniform_block(key_of("ui_overlay.vert"), 0, 1);
  ASSERT_TRUE(ubo.ok()) << msg(ubo);
  EXPECT_EQ(ubo.value()->block_bytes, 16u)
      << "vec2 在 std140 下按 16 对齐：push 时代是 8 字节，迁 UBO 之后必须是 16";
}

// ============================================================================
// ★★ t34 B：这 10 个块**不再是 push constant**。
//
// 用户裁定「全量修改，不留例外」：参数类常量禁止放 push constant，一律改成
// `[[vk::binding(N,0)]] ConstantBuffer<T>`。所以下面这两条用例守的契约变了：
//
//   旧契约：入口的 push 块大小 / stage_flags（== 128 / 0x01 ...）
//   新契约：① 该入口 push 块为 0（= 不再声明 push）；
//           ② 同一份数据落在 **指定 binding** 上的 UNIFORM_BUFFER 块，
//              块大小是该 binding 的 **std140** 大小。
//
// 只断言 ① 是不够的 —— 块**被删掉**同样满足"push 为 0"。必须成对断言 ②，
// 而且 ② 里的 binding 号写死：binding 是布局的一部分，串号就是 07988。
// ============================================================================

TEST(ShaderReflection, PushConstantsAreReflected) {
  // 本用例原名如此（守的是"push 尺寸别被漏填成 0"）。t34 B 之后它守的是
  // **迁移的完整性**：10 个块，每一个都必须"push 归零 + UBO 在位 + 大小正确"。
  //
  // 关于 10 与 12：`.slang` 里曾经有 12 个 `[[vk::push_constant]]`，但其中
  // `l3SceneFS` 等 2 个是**空块**（0 字节，只为了占位）。12 与 10 的差额就是
  // 它们，空的 push 块迁不迁都没有载体，所以实际迁移的是 10 块。
  struct Case {
    const char* entry;
    std::uint32_t ubo_binding;  // 迁移后落在 binding 几（set 恒为 0）
    std::uint32_t ubo_bytes;    // std140 下的块大小
  };
  const Case cases[] = {
      {"l3_scene.vert", 0, 128},           // view_proj + normal_matrix
      {"l3_scene_textured.vert", 1, 128},  // 与 uStampTex(binding 0) 错开
      {"pbr_scene.vert", 0, 112},          // view_proj + viewport + misc + lighting
      {"pbr_scene.frag", 7, 112},          // 0..6 已被 IBL 占满，必须错开
      {"cube.vert", 0, 128},               // view_proj + world
      {"sky.frag", 1, 64},                 // inv_proj_rot；binding 0 是 sky cube
      {"solid.vert", 0, 64},               // view_proj
      // 下面三块的块大小**大于**老 push 尺寸：vec2 在 std430 里是 8 字节，
      // 在 std140 下必须按 16 对齐，所以 8 → 16。
      // 这条差异是"迁移不只是换个载体"的直接证据，写进断言以免被当成笔误改回去。
      {"overlay2d.vert", 0, 16},           // viewport_size（push 时代 8）
      {"ui_overlay.vert", 1, 16},          // viewport（push 时代 8）
      {"stroke_ribbon.vert", 0, 16},       // viewport_size + pad（push 时代也是 16）
  };
  std::uint32_t checked = 0;
  for (const auto& c : cases) {
    const auto key = key_of(c.entry);
    // ① push 必须归零。
    auto pc = rfl::find_push_constants(key);
    ASSERT_TRUE(pc.ok()) << c.entry << ": " << msg(pc);
    EXPECT_EQ(pc.value()->size_bytes, 0u)
        << c.entry << " 的 push 块必须为 0 —— 该块已经迁成 UBO，还留 push 就是"
                       "两份数据、两份真相";

    // ② 同一份数据必须落在指定的 binding 上，且大小是 std140 大小。
    auto ubo = rfl::find_uniform_block(key, 0, c.ubo_binding);
    ASSERT_TRUE(ubo.ok()) << c.entry << ": " << msg(ubo);
    EXPECT_EQ(ubo.value()->block_bytes, c.ubo_bytes)
        << c.entry << " 在 binding " << c.ubo_binding << " 上的块大小不对";
    ++checked;
  }
  EXPECT_EQ(checked, 10u) << "push constant 全量迁移一共 10 块，少一块就是漏改";

  // 从未有过 push 块、也不该凭空长出一个的入口：这里只守 push 仍为 0。
  // （几何由顶点序号程序化生成，序号走注入的顶点属性而不是推送常量。）
  for (const char* e : {"sky.vert", "fullscreen.vert", "l2_scene.vert"}) {
    auto pc = rfl::find_push_constants(key_of(e));
    ASSERT_TRUE(pc.ok()) << e << ": " << msg(pc);
    EXPECT_EQ(pc.value()->size_bytes, 0u) << e << " 不该有 push 块";
  }
}

TEST(ShaderReflection, PbrPushConstantSizeMatchesPipelineContract) {
  // 112 字节这个数与 scene_renderer.h 里的 static_assert(PbrPushConstants == 112)
  // 是同一个契约的两个表述，必须一致。
  //
  // 2026-11-14 从 96 涨到 112：新增 `lighting`（x = 环境光强度，y = 方向光强度，
  // zw 预留），用来把 set_env_intensity() 这个此前没有消费者的"假 API"接通。
  // misc 的四个分量已经占满（xyz 相机位置 + w 曝光），塞不下。
  //
  // t34 B：这个块从 push constant 迁到了 binding 7 的 UBO。112 这个数**没变**，
  // 但不能再拿 push 尺寸来断言了 —— 现在真值在 UBO 的 std140 block_bytes 上。
  // （std430 的 push 与 std140 的块在这里恰好同为 112：最后一个成员是 vec4，
  //  96+16=112 本身就 16 对齐。别的块没这么巧，见 PushConstantsAreReflected。）
  auto ubo = rfl::find_uniform_block(key_of("pbr_scene.frag"), 0, 7);
  ASSERT_TRUE(ubo.ok()) << msg(ubo);
  EXPECT_EQ(ubo.value()->block_bytes, 112u);

  // VS 侧同尺寸、不同 binding（0）。两块是**两个不同结构体**却必须逐字段同构，
  // descriptor set layout 是管线级的，所以它们不能共用 binding。
  auto ubo_vs = rfl::find_uniform_block(key_of("pbr_scene.vert"), 0, 0);
  ASSERT_TRUE(ubo_vs.ok()) << msg(ubo_vs);
  EXPECT_EQ(ubo_vs.value()->block_bytes, 112u);

  // push 侧必须已经归零 —— 否则就是"另起一份数据"，两边迟早漂移。
  auto pc = rfl::find_push_constants(key_of("pbr_scene.frag"));
  ASSERT_TRUE(pc.ok()) << msg(pc);
  EXPECT_EQ(pc.value()->size_bytes, 0u);

  // 旧契约（check_push_constants 对一个不存在的 push 块核对大小）现在必须
  // 以失败告终：拿"已经迁走的块"的尺寸去对账是错的口径。
  auto bad = rfl::check_push_constants(key_of("pbr_scene.frag"), 96);
  EXPECT_FALSE(bad.ok()) << "push 块已经是 0 字节，任何非零期望都必须 fail-loud";
}

TEST(ShaderReflection, ZeroDescriptorShadersProduceEmptySlots) {
  auto slots = rfl::make_descriptor_slots(key_of("cube.frag"));
  ASSERT_TRUE(slots.ok()) << msg(slots);
  EXPECT_TRUE(slots.value().empty());
}

// ============================ 第三层：校验器必须真的会响 ============================

TEST(ShaderReflection, ValidatorAcceptsCorrectStruct) {
  auto st = rfl::validate_vertex_layout(key_of("pbr_scene.vert"), 0, kMeshVertexStruct);
  EXPECT_TRUE(st.ok()) << "正确的结构体不该被拒: " << msg(st);

  auto st2 = rfl::validate_vertex_layout(key_of("pbr_scene.vert"), 1, kInstanceStruct);
  EXPECT_TRUE(st2.ok()) << "正确的实例结构体不该被拒: " << msg(st2);
}

TEST(ShaderReflection, ValidatorRejectsStrideMismatch) {
  // 36 字节的结构体 × 48 字节的契约 —— 就是当初那个事故。
  // 校验器必须当场拒绝，并且错误里要能定位到具体字段/期望值。
  //
  // 说明：校验器会先命中"偏移不同"（location 1 期望 16、实际 12），这比笼统地报
  // "stride 不对"更精确，也更接近根因，所以这里不去规定它报哪一条，只要求
  // "必须拒 + 信息可指导修复"。
  rfl::FieldDecl decl[] = {
      {"position", 0, 12, rfl::ScalarKind::Float, 0},
      {"normal", 12, 12, rfl::ScalarKind::Float, 0},
      {"color", 24, 4, rfl::ScalarKind::Unorm, 0},
      {"uv", 28, 8, rfl::ScalarKind::Float, 0},
  };
  rfl::StructDecl wrong{"WrongStrideVertex", 36, decl, 4};

  auto st = rfl::validate_vertex_layout(key_of("pbr_scene.vert"), 0, wrong);
  ASSERT_FALSE(st.ok()) << "36 字节结构体对 48 字节契约，必须被拒绝";
  const std::string m = msg(st);
  // 错误信息要能指导修复：带上结构体名、出错字段名、以及 location。
  EXPECT_NE(m.find("WrongStrideVertex"), std::string::npos) << "错误里应当有结构体名: " << m;
  EXPECT_NE(m.find("normal"), std::string::npos) << "错误里应当点出出问题的字段: " << m;
  EXPECT_NE(m.find("16"), std::string::npos) << "错误里应当有期望的偏移: " << m;
}

TEST(ShaderReflection, ValidatorRejectsPureStrideMismatch) {
  // 上面那条先命中了偏移错误。这里构造一个"字段偏移全对、只有 sizeof 多了 8 字节"
  // 的结构体，专门把 stride 这一条校验单独打出来 —— 否则 stride 分支永远不会被覆盖。
  rfl::FieldDecl decl[] = {
      {"position", offsetof(prim::Vertex, position), 12, rfl::ScalarKind::Float, 4},
      {"normal", offsetof(prim::Vertex, normal), 12, rfl::ScalarKind::Float, 4},
      {"color", offsetof(prim::Vertex, color), 4, rfl::ScalarKind::Unorm, 0},
      {"uv", offsetof(prim::Vertex, uv), 8, rfl::ScalarKind::Float, 4},
  };
  // sizeof 报成 56：字段偏移全对，但 stride 与契约的 48 不符。
  rfl::StructDecl wrong{"OverlongVertex", 56, decl, 4};

  auto st = rfl::validate_vertex_layout(key_of("pbr_scene.vert"), 0, wrong);
  ASSERT_FALSE(st.ok()) << "stride 56 vs 契约 48，必须被拒绝";
  const std::string m = msg(st);
  EXPECT_NE(m.find("56"), std::string::npos) << "错误里应当有实际的 sizeof: " << m;
  EXPECT_NE(m.find("48"), std::string::npos) << "错误里应当有期望的 stride: " << m;
}

TEST(ShaderReflection, ValidatorRejectsWrongFieldOrder) {
  // 字段对调：字节数一样，语义全错。这种错误在 GPU 上完全不可见。
  rfl::FieldDecl decl[] = {
      {"position", offsetof(WrongOrderVertex, position), 12, rfl::ScalarKind::Float, 4},
      {"color", offsetof(WrongOrderVertex, color), 4, rfl::ScalarKind::Unorm, 0},
      {"normal", offsetof(WrongOrderVertex, normal), 12, rfl::ScalarKind::Float, 0},
      {"uv", offsetof(WrongOrderVertex, uv), 8, rfl::ScalarKind::Float, 4},
  };
  rfl::StructDecl wrong{"WrongOrderVertex", sizeof(WrongOrderVertex), decl, 4};

  auto st = rfl::validate_vertex_layout(key_of("pbr_scene.vert"), 0, wrong);
  ASSERT_FALSE(st.ok()) << "字段错位必须被拒绝（GPU 侧对这种错误完全沉默）";
  const std::string m = msg(st);
  EXPECT_NE(m.find("location"), std::string::npos)
      << "错误里应当指出是哪个 location 出的问题: " << m;
}

TEST(ShaderReflection, ValidatorErrorNamesTheOffendingField) {
  // 只错一个字段：color 声明成 Float（12 字节）而不是 Unorm（4 字节）。
  rfl::FieldDecl decl[] = {
      {"position", offsetof(prim::Vertex, position), 12, rfl::ScalarKind::Float, 4},
      {"normal", offsetof(prim::Vertex, normal), 12, rfl::ScalarKind::Float, 4},
      {"color_typo", offsetof(prim::Vertex, color), 4, rfl::ScalarKind::Float, 0},
      {"uv", offsetof(prim::Vertex, uv), 8, rfl::ScalarKind::Float, 4},
  };
  rfl::StructDecl wrong{"ColorTypeMismatchVertex", sizeof(prim::Vertex), decl, 4};

  auto st = rfl::validate_vertex_layout(key_of("pbr_scene.vert"), 0, wrong);
  ASSERT_FALSE(st.ok());
  const std::string m = msg(st);
  EXPECT_NE(m.find("color"), std::string::npos)
      << "错误里应当点出出问题的字段名(color): " << m;
}

TEST(ShaderReflection, ValidatorRejectsErrorForUnknownEntry) {
  // 这里**不能**用 key_of("does_not_exist.vert")：key_of 对未知名字是 fail-loud
  // 的（abort），而这条用例要验证的恰恰是"查表查不到时校验器报错"这个路径。
  // 手写一个语法合法、但表里不存在的三元组，直接走到 validate_vertex_layout。
  const rfl::EntryKey unknown{"no_such_module", "noSuchEntry", "vertex"};
  auto st = rfl::validate_vertex_layout(unknown, 0, kMeshVertexStruct);
  EXPECT_FALSE(st.ok()) << "未知入口必须报错，不能默认当成 OK";
}

// ============================ 格式映射 ============================

TEST(ShaderReflection, FormatMappingCoversUsedFormats) {
  // 本项目顶点输入真正用到的格式，必须都能映射到 L1 的 VertexFormat。
  struct Case {
    std::uint32_t f;
    mbr::VertexFormat want;
    std::uint32_t width;
  };
  const Case cases[] = {
      {rfl::kFormatR32_SFLOAT, mbr::VertexFormat::Float, 4},
      {rfl::kFormatR32G32_SFLOAT, mbr::VertexFormat::Float2, 8},
      {rfl::kFormatR32G32B32_SFLOAT, mbr::VertexFormat::Float3, 12},
      {rfl::kFormatR32G32B32A32_SFLOAT, mbr::VertexFormat::Float4, 16},
      {rfl::kFormatR8G8B8A8_UNORM, mbr::VertexFormat::UByte4Norm, 4},
  };
  for (const auto& c : cases) {
    auto got = rfl::to_vertex_format(c.f);
    ASSERT_TRUE(got.ok()) << "格式 " << c.f << ": " << msg(got);
    EXPECT_EQ(got.value(), c.want) << "格式 " << c.f << " 映射错了";
    EXPECT_EQ(rfl::vk_format_byte_width(c.f), c.width) << "格式 " << c.f << " 字节宽度错了";
    EXPECT_EQ(mbr::vertex_format_size(c.want), c.width)
        << "L1 的 VertexFormat 尺寸与反射表不一致，说明两处定义漂移了";
  }
}

TEST(ShaderReflection, UnknownFormatFailsLoud) {
  // 映射不到就必须报错。降级成 Float3 之类的"猜"会让错误推迟到 GPU。
  auto got = rfl::to_vertex_format(9999u);
  EXPECT_FALSE(got.ok()) << "未知格式不能猜，必须 Unsupported";
}

// ============================ 自检 ============================

TEST(ShaderReflection, FingerprintIsStableAndNonZero) {
  const auto a = rfl::table_fingerprint();
  const auto b = rfl::table_fingerprint();
  EXPECT_EQ(a, b) << "同一份表两次取指纹必须一致";
  EXPECT_NE(a, 0u) << "指纹不该是 0（0 容易被当成未初始化）";
}

TEST(ShaderReflection, EveryEmbeddedShaderSymbolIsActuallyEmbedded) {
  // 表里登记了 symbol 字符串，而真正的 SPIR-V 数组在内嵌头里。两边名字一旦
  // 漂移，运行期才炸。这里把字符串 → 数组地址显式对上，漏一个就是编译错误。
  struct Embedded {
    const char* symbol;
    const void* data;
    std::size_t bytes;
  };
  const Embedded embedded[] = {
      {"kCubeFS", magicblocks::shaders::kCubeFS, sizeof(magicblocks::shaders::kCubeFS)},
      {"kCubeVS", magicblocks::shaders::kCubeVS, sizeof(magicblocks::shaders::kCubeVS)},
      {"kFullscreenFS", magicblocks::shaders::kFullscreenFS,
       sizeof(magicblocks::shaders::kFullscreenFS)},
      {"kFullscreenVS", magicblocks::shaders::kFullscreenVS,
       sizeof(magicblocks::shaders::kFullscreenVS)},
      {"kL2SceneFS", magicblocks::shaders::kL2SceneFS,
       sizeof(magicblocks::shaders::kL2SceneFS)},
      {"kL2SceneVS", magicblocks::shaders::kL2SceneVS,
       sizeof(magicblocks::shaders::kL2SceneVS)},
      {"kL3SceneFS", magicblocks::shaders::kL3SceneFS,
       sizeof(magicblocks::shaders::kL3SceneFS)},
      {"kL3SceneVS", magicblocks::shaders::kL3SceneVS,
       sizeof(magicblocks::shaders::kL3SceneVS)},
      {"kL3SceneTexturedFS", magicblocks::shaders::kL3SceneTexturedFS,
       sizeof(magicblocks::shaders::kL3SceneTexturedFS)},
      {"kL3SceneTexturedVS", magicblocks::shaders::kL3SceneTexturedVS,
       sizeof(magicblocks::shaders::kL3SceneTexturedVS)},
      {"kOverlay2dFS", magicblocks::shaders::kOverlay2dFS,
       sizeof(magicblocks::shaders::kOverlay2dFS)},
      {"kOverlay2dVS", magicblocks::shaders::kOverlay2dVS,
       sizeof(magicblocks::shaders::kOverlay2dVS)},
      {"kPbrSceneFS", magicblocks::shaders::kPbrSceneFS,
       sizeof(magicblocks::shaders::kPbrSceneFS)},
      {"kPbrSceneVS", magicblocks::shaders::kPbrSceneVS,
       sizeof(magicblocks::shaders::kPbrSceneVS)},
      {"kPixelRegressionFS", magicblocks::shaders::kPixelRegressionFS,
       sizeof(magicblocks::shaders::kPixelRegressionFS)},
      {"kPixelRegressionVS", magicblocks::shaders::kPixelRegressionVS,
       sizeof(magicblocks::shaders::kPixelRegressionVS)},
      {"kSkyFS", magicblocks::shaders::kSkyFS, sizeof(magicblocks::shaders::kSkyFS)},
      {"kSkyVS", magicblocks::shaders::kSkyVS, sizeof(magicblocks::shaders::kSkyVS)},
      {"kSolidFS", magicblocks::shaders::kSolidFS, sizeof(magicblocks::shaders::kSolidFS)},
      {"kSolidVS", magicblocks::shaders::kSolidVS, sizeof(magicblocks::shaders::kSolidVS)},
      {"kStrokeRibbonFS", magicblocks::shaders::kStrokeRibbonFS,
       sizeof(magicblocks::shaders::kStrokeRibbonFS)},
      {"kStrokeRibbonVS", magicblocks::shaders::kStrokeRibbonVS,
       sizeof(magicblocks::shaders::kStrokeRibbonVS)},
      {"kUiOverlayFS", magicblocks::shaders::kUiOverlayFS,
       sizeof(magicblocks::shaders::kUiOverlayFS)},
      {"kUiOverlayVS", magicblocks::shaders::kUiOverlayVS,
       sizeof(magicblocks::shaders::kUiOverlayVS)},
      // t26:UBO 通道的探针 shader（ubo_probe.vert / .frag）。
      {"kUboProbeFS", magicblocks::shaders::kUboProbeFS,
       sizeof(magicblocks::shaders::kUboProbeFS)},
      {"kUboProbeVS", magicblocks::shaders::kUboProbeVS,
       sizeof(magicblocks::shaders::kUboProbeVS)},
  };
  ASSERT_EQ(sizeof(embedded) / sizeof(embedded[0]), 26u) << "内嵌 shader 应当是 26 个";

  // 表里每条 entry 的 symbol 都必须在这张内嵌表里找得到 —— 找不到就是漂移。
  for (std::uint32_t i = 0; i < rfl::entry_count(); ++i) {
    const auto& e = (*rfl::entry_at(i).value());
    bool found = false;
    for (const auto& em : embedded) {
      if (std::string(e.symbol) == em.symbol) {
        found = true;
        EXPECT_GT(em.bytes, 0u) << e.symbol << " 的长度是 0，说明没真的编进去";
        break;
      }
    }
    EXPECT_TRUE(found) << "反射表里的 symbol '" << e.symbol << "'（入口 " << rfl::describe_key(e.key)
                       << "）在内嵌 SPIR-V 里不存在 —— 两边名字漂移了";
  }
}

TEST(ShaderReflection, EmbeddedSpirvHasValidMagic) {
  // SPIR-V 的魔数是 0x07230203。字节序读反或者文件截断，这里立刻就能看出来。
  constexpr std::uint32_t kMagic = 0x07230203u;
  EXPECT_EQ(magicblocks::shaders::kPbrSceneVS[0], kMagic | 0u) << "PBR 顶点 shader 魔数不对";
  EXPECT_EQ(magicblocks::shaders::kSkyVS[0], kMagic | 0u) << "天空盒顶点 shader 魔数不对";
}

// ============================ 矩阵布局守卫 ============================
//
// 这一组守的是 2026-11-14 真实发生过的静默事故：产物里的矩阵被装饰成
// `RowMajor`，而 CPU 侧 `Mat4` 是 `m[col*4+row]`（列主序）—— 方向相反，
// GPU 把每个矩阵读成转置。后果是**整幅图变成纯背景**，而：
//   · slangc 不报错（两种布局都合法）
//   · spirv-val 不报错（字节数与 MatrixStride 完全相同）
//   · vkCreateGraphicsPipelines 不报错（装饰本身合法）
//   · 引擎侧 exit=0、had_draw=true、校验层零输出
// 唯一的症状是"画面空的"。`magicblocks-model-cli` 因此对 5 个模型输出过
// 逐字节相同的纯背景 PNG（691678B，SHA256 前缀 FB8DECAF）。
//
// 这个 bug 逃过两轮排查的根本原因是：**当时没有任何断言检查装饰字面**。
// 有人主张"判据不要用装饰叫 Row 还是 Col，要用出厂产物能否复现" ——
// 但产物复现性只能证明"产物等于上一次的产物"，证明不了"产物与 CPU 数据同向"。
// 复现性把一个错误基线反复确认了 7 个入口。所以这里必须查装饰本身。
//
// ---- 违反后会看到什么 ----
// 这两条用例一旦红，说明 `mb_shader_tool.cpp` 的 `defaultMatrixLayoutMode`
// 又变回了 `SLANG_MATRIX_LAYOUT_COLUMN_MAJOR`（它的名字与装饰字面相反，
// 该枚举产出 `RowMajor`）。改回去立刻能看到：model-cli 全部模型出纯背景图。
TEST(ShaderReflection, MatrixMembersUseColMajorToMatchCpuMat4) {
  // CPU 侧是真值源：Mat4 明确是 m[col*4+row]（见 primitives/types.h 的
  // 「为什么列主」注释）。列主序内存 + ColMajor 装饰 = 同向，这是唯一自洽组合。
  //
  // 只检查"确实含矩阵"的入口。判定方式：有 MatrixStride 装饰的成员就是矩阵成员。
  struct EntryVsData {
    const char* name;
    const std::uint32_t* words;
    std::size_t word_count;
  };
  const EntryVsData entries[] = {
      {"kL3SceneVS", magicblocks::shaders::kL3SceneVS, magicblocks::shaders::kL3SceneVSSize / 4},
      {"kL3SceneTexturedVS", magicblocks::shaders::kL3SceneTexturedVS,
       magicblocks::shaders::kL3SceneTexturedVSSize / 4},
      {"kPbrSceneVS", magicblocks::shaders::kPbrSceneVS,
       magicblocks::shaders::kPbrSceneVSSize / 4},
      {"kPbrSceneFS", magicblocks::shaders::kPbrSceneFS,
       magicblocks::shaders::kPbrSceneFSSize / 4},
      {"kSkyFS", magicblocks::shaders::kSkyFS, magicblocks::shaders::kSkyFSSize / 4},
      {"kCubeVS", magicblocks::shaders::kCubeVS, magicblocks::shaders::kCubeVSSize / 4},
      {"kSolidVS", magicblocks::shaders::kSolidVS, magicblocks::shaders::kSolidVSSize / 4},
  };

  std::uint32_t checked = 0;
  for (const auto& e : entries) {
    const auto mod = mb_test_spirv::Parse(e.words, e.word_count);
    ASSERT_TRUE(mod.ok) << e.name << ": " << mod.error;
    const auto [col, row] = mb_test_spirv::MatrixLayoutCounts(mod);
    const std::size_t matrix_members = mod.member_matrix_stride.empty()
                                           ? 0
                                           : [&mod] {
                                               std::size_t n = 0;
                                               for (const auto& [t, ms] : mod.member_matrix_stride) {
                                                 (void)t;
                                                 n += ms.size();
                                               }
                                               return n;
                                             }();
    if (matrix_members == 0) continue;  // 这个入口里没有矩阵成员，不适用
    ++checked;
    EXPECT_EQ(row, 0u) << e.name
                       << " 的矩阵成员被装饰成 RowMajor。CPU 侧 Mat4 是列主序 "
                          "m[col*4+row]，而 RowMajor 会让 GPU 把同一段内存按行读 —— "
                          "等价于把每个矩阵转置。后果：透视投影把全部顶点推出裁剪体，"
                          "画面变成纯背景，且 slangc / spirv-val / 校验层全程零报错。"
                          "修法：tools/mb_shader_tool.cpp 里 defaultMatrixLayoutMode 必须是 "
                          "SLANG_MATRIX_LAYOUT_ROW_MAJOR（枚举名与装饰字面相反）。";
    EXPECT_GT(col, 0u) << e.name << " 有矩阵成员却没有任何 ColMajor 装饰";
  }
  EXPECT_EQ(checked, 7u) << "应当有 7 个含矩阵的入口被检查到；数量对不上说明"
                            "上面的入口清单漏了新加的矩阵 shader";
}

TEST(ShaderReflection, ModelPipelineShadersAgreeOnMatrixLayout) {
  // 更强的约束：同一条 pbr/model 管线里 VS 与 FS 必须用**同一种**矩阵布局。
  //
  // 为什么单独提出来：混用时不会报错，但 VS 与 FS 对同一个矩阵的解释不同，
  // 表现为"几何位置对、光照/法线错"，比纯空图更难定位。
  const auto vs = mb_test_spirv::Parse(magicblocks::shaders::kPbrSceneVS,
                                       magicblocks::shaders::kPbrSceneVSSize / 4);
  const auto fs = mb_test_spirv::Parse(magicblocks::shaders::kPbrSceneFS,
                                       magicblocks::shaders::kPbrSceneFSSize / 4);
  ASSERT_TRUE(vs.ok) << vs.error;
  ASSERT_TRUE(fs.ok) << fs.error;
  const auto [vs_col, vs_row] = mb_test_spirv::MatrixLayoutCounts(vs);
  const auto [fs_col, fs_row] = mb_test_spirv::MatrixLayoutCounts(fs);
  EXPECT_GT(vs_col + vs_row, 0u) << "pbrSceneVS 里应当有矩阵成员（view_proj 等）";
  EXPECT_GT(fs_col + fs_row, 0u) << "pbrSceneFS 里应当有矩阵成员（IBL 变换）";
  EXPECT_EQ(vs_row, 0u) << "pbrSceneVS 出现 RowMajor";
  EXPECT_EQ(fs_row, 0u) << "pbrSceneFS 出现 RowMajor";
  EXPECT_EQ(vs_col > 0, fs_col > 0) << "VS 与 FS 必须同时是 ColMajor";
}
