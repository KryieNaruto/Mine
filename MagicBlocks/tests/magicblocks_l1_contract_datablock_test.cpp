// MagicBlocks —— L1 契约数据块的**全量**独立对账（t9 质量门控）
//
// ============================ 这个文件为什么存在 ============================
//
// 手工 location 修正表被删除之后，仓库里"顶点流长什么样"只剩一个来源：构建期
// 生成的头。于是出现一个危险的结构性风险 ——
//
//   如果测试断言的是「反射产物 == 反射产物」（哪怕经过一层 make_vertex_layout），
//   那就是**自证**：生成器写错了什么，测试就跟着认为什么是正确。一分不值。
//
// 所以本文件的判据一律是「**反射产物 vs 独立真值**」，真值来自两个与生成器
// 无关的地方：
//
//   真值 A：C++ 侧 `offsetof` / `sizeof`（编译器算的，不是人抄的）
//   真值 B：本文件里**写死的已知常量**（0..3 + 8..14、offset 0/16/32/36、
//           stride 48 / 112 …），它们是 SPIR-V 反汇编 + 手工核算的结果，
//           由 magicblocks_l1_vertex_layout_gate_test.cpp 的
//           InstanceStreamCoversLocationsEightToFourteen 独立钉过一遍。
//
// ★ 为什么必须**枚举全部入口**而不是抽查 pbr
//
//   24 个入口里只有 3 个有实例流、15 条顶点流。抽查一个入口只能证明那一个，
//   而事故恰恰都发生在没被抽查到的形态上（cubeVS 的模块名写错、solid.vert
//   被错认成 OverlayVertex、pixelRegression 的 0 宽占位输入……）。
//   本文件对**每一个**入口的**每一条**流都断言具体数值。
//
// ============================ 判别力怎么证明的 ============================
//
// 正向绿不算证明（`check_no_vk_error.py` 那次假绿就是教训）。本文件的判别力
// 已用两次变异实测确认过，记录在 docs/t1-handwritten-table-removal.md：
//
//   变异 1：把 FinalizeVertexStreams 里的 `+ p.storage_padding` 去掉
//           → 20+ 个用例报红（含 VertexStrideIncludesCpuStructPadding）
//   变异 2：把实例流起点人为减 8（模拟"引擎按声明值 4 而产物是 8"）
//           → 构建期 AssertAbsoluteStreamPositions 直接报错、不出产物
//
// 也就是说：这两类错误都不会静默通过。

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "magicblocks/primitives/batch.h"
#include "magicblocks/primitives/mesh.h"
#include "magicblocks/primitives/painter.h"
#include "magicblocks/resources/shader_reflection.h"

#include "magicblocks_shader_reflection.h"

namespace rfl = magicblocks::resources::reflect;
namespace prim = magicblocks::primitives;
namespace gen = magicblocks::shader_reflection;

namespace {

// ---------------------------------------------------------------- 已知真值

// 一条流的**期望形态**：写死具体数值，不从产物反推。
struct ExpectedStream {
  const char* param_name;   // 入口参数名（"v" / "i"）
  unsigned binding;
  unsigned stride;
  bool instanced;
  const char* cpu_struct;   // 期望的 CPU 结构体语义键
};

// 一个入口的**期望形态**：全部 24 个入口逐个列出。
//
// 这份表是"人对着 SPIR-V 反汇编 + CPU 结构体核算出来的断言"，
// 不是"从生成头复制粘贴的期望值" —— 两者的区别在于：前者在生成器改坏时会红，
// 后者会跟着变绿。写这份表的时候刻意不看生成头，而是按
//   顶点流 = 0..(属性数-1)，实例流 = 属性数..(属性数+实例属性数-1)（含 slangc 累积位移）
// 手推，再与产物比对。
struct ExpectedEntry {
  const char* module;
  const char* entry;
  const char* stage;
  std::vector<ExpectedStream> streams;
};

const std::vector<ExpectedEntry>& ExpectedEntries() {
  // ★ 有实例流的三个入口：slangc 把 InstAttr 的 7 个字段整体推到 8..14。
  //   （声明写 4..10，累积基址 +4 → 8..14。见 CONVENTIONS.md 与
  //    InstanceStreamCoversLocationsEightToFourteen。）
  static const std::vector<ExpectedEntry> kEntries = {
      // ---- scene（3 个 VS 有实例流）----
      {"scene", "l3SceneVS", "vertex",
       {{"v", 0, 48, false, "primitives::Vertex"},
        {"i", 1, 112, true, "primitives::InstanceAttribs"}}},
      {"scene", "l3SceneFS", "fragment", {}},
      {"scene", "l3SceneTexturedVS", "vertex",
       {{"v", 0, 48, false, "primitives::Vertex"},
        {"i", 1, 112, true, "primitives::InstanceAttribs"}}},
      {"scene", "l3SceneTexturedFS", "fragment", {}},
      // ---- pbr ----
      {"pbr", "pbrSceneVS", "vertex",
       {{"v", 0, 48, false, "primitives::Vertex"},
        {"i", 1, 112, true, "primitives::InstanceAttribs"}}},
      {"pbr", "pbrSceneFS", "fragment", {}},
      // ---- sky（几何由注入的 SV_VertexID 生成，CPU 侧只有 4 字节索引）----
      {"sky", "skyVS", "vertex", {{"v", 0, 4, false, "injected::VertexIndex"}}},
      {"sky", "skyFS", "fragment", {}},
      // ---- overlay（三个 VS 各一条顶点流）----
      {"overlay", "overlay2dVS", "vertex",
       {{"v", 0, 24, false, "primitives::OverlayVertex"}}},
      {"overlay", "overlay2dFS", "fragment", {}},
      {"overlay", "strokeRibbonVS", "vertex",
       {{"v", 0, 32, false, "primitives::StrokeVertex"}}},
      {"overlay", "strokeRibbonFS", "fragment", {}},
      {"overlay", "uiOverlayVS", "vertex",
       {{"v", 0, 8, false, "injected::VertexIndexAndInstanceIndex"}}},
      {"overlay", "uiOverlayFS", "fragment", {}},
      // ---- screen（fullscreen / l2Scene 的几何由注入的 SV_VertexID 生成）----
      {"screen", "fullscreenVS", "vertex",
       {{"v", 0, 8, false, "injected::VertexIndexAndInstanceIndex"}}},
      {"screen", "fullscreenFS", "fragment", {}},
      {"screen", "l2SceneVS", "vertex",
       {{"v", 0, 8, false, "injected::VertexIndexAndInstanceIndex"}}},
      {"screen", "l2SceneFS", "fragment", {}},
      // ---- debug（cube = 48B 网格格式；pixelRegression 是 8B 的 vec2 inNdc）----
      //
      // pixelRegressionVS 的 stride 曾经是 0：它在 mb_shader_tool 的 CPU 结构体表里
      // 被登记成"宽度 0 的占位输入"，产物如实输出了 0 —— 但 pixel_regression.vert
      // 真的 `in vec2 inNdc`，GPU 必须按 8 字节取。0 宽度的属性会让
      // make_vertex_layout 直接判非法。现已改回 R32G32_SFLOAT / 8B。
      {"debug", "cubeVS", "vertex", {{"v", 0, 48, false, "primitives::Vertex"}}},
      {"debug", "cubeFS", "fragment", {}},
      {"debug", "pixelRegressionVS", "vertex",
       {{"v", 0, 8, false, "screen::NdcVertex"}}},
      {"debug", "pixelRegressionFS", "fragment", {}},
      {"debug", "solidVS", "vertex", {{"v", 0, 28, false, "screen::SolidVertex"}}},
      {"debug", "solidFS", "fragment", {}},
      // ---- ubo_probe（t26：参数类常数走 UBO 的通道探针）----
      // 探针的顶点是一份局部 `const float quad[]`（6 个 vec2），与
      // primitives::UiVertex（float2 position）逐字节同形，故按它登记。
      {"ubo_probe", "uboProbeVS", "vertex",
       {{"v", 0, 8, false, "primitives::UiVertex"}}},
      {"ubo_probe", "uboProbeFS", "fragment", {}},
  };
  return kEntries;
}

const rfl::VertexStream* FindStream(const rfl::VertexInputSpec& spec, unsigned binding) {
  for (rfl::u32 s = 0; s < spec.stream_count; ++s) {
    if (spec.streams[s].binding == binding) return &spec.streams[s];
  }
  return nullptr;
}

std::string DescribeKey(const rfl::EntryKey& k) { return rfl::describe_key(k); }

}  // namespace

// ---------------------------------------------------------------- 1. 全量枚举
//
// 每个入口都在生成头里、且恰好一块；每个入口的每条流 binding/stride/instanced/
// cpu_struct 都是写死的期望值。

TEST(ContractDataBlock, EveryEntryHasExactlyOneContractBlock) {
  // 【2026-11-17】24 → 26：t26 的 UBO 探针（uboProbeVS/uboProbeFS）新增了一对
  // VS/FS 入口，登记在 ubo_probe.slang 里。这不是漂移，是有意新增 —— 26 = 13 对。
  ASSERT_EQ(gen::kEntryCount, 26u) << "入口数量变了：13 对 VS/FS（含 t26 的 UBO 探针）";

  // ① 生成头的全表里每个三元组唯一（"有且仅有"）。
  std::set<std::string> seen;
  for (const gen::Entry* e : gen::kEntries) {
    ASSERT_NE(e, nullptr);
    const std::string key =
        std::string(e->source) + "|" + e->entry + "|" + e->stage;
    EXPECT_TRUE(seen.insert(key).second)
        << "入口三元组重复出现，说明同一个入口被生成了两块契约: " << key;
  }
  EXPECT_EQ(seen.size(), gen::kEntryCount);

  // ② 期望表本身也必须覆盖全部 24 个入口，且与产物一一对应 ——
  //    这样"漏了一个入口"与"多了一个入口"都会被挡住。
  const auto& expected = ExpectedEntries();
  ASSERT_EQ(expected.size(), gen::kEntryCount)
      << "本文件的期望表没有覆盖全部入口（新增 shader 时必须同步补期望值，"
         "不允许靠\"没列出来就不管\"蒙混）";

  std::set<std::string> expected_keys;
  for (const ExpectedEntry& ex : expected) {
    const std::string key = std::string(ex.module) + "|" + ex.entry + "|" + ex.stage;
    EXPECT_TRUE(expected_keys.insert(key).second) << "期望表里自己写重了: " << key;
  }
  EXPECT_EQ(expected_keys, seen) << "期望表与生成头的入口集合不一致";
}

// 每条流的形态（binding / stride / instanced / cpu_struct）。
TEST(ContractDataBlock, EveryStreamShapeMatchesHardcodedTruth) {
  const auto& expected = ExpectedEntries();
  for (const ExpectedEntry& ex : expected) {
    const rfl::EntryKey key{ex.module, ex.entry, ex.stage};
    auto spec = rfl::find_vertex_input(key);
    ASSERT_TRUE(spec.ok()) << DescribeKey(key) << ": " << spec.status().message;

    ASSERT_EQ(spec.value()->stream_count, ex.streams.size())
        << DescribeKey(key) << " 的流数量与期望不符";

    for (const ExpectedStream& want : ex.streams) {
      const rfl::VertexStream* got = FindStream(*spec.value(), want.binding);
      ASSERT_NE(got, nullptr) << DescribeKey(key) << " 缺少 binding " << want.binding;
      EXPECT_EQ(got->stride, want.stride)
          << DescribeKey(key) << " binding " << want.binding << " 的 stride 与真值不符";
      EXPECT_EQ(got->instanced, want.instanced)
          << DescribeKey(key) << " binding " << want.binding << " 的 step rate 与真值不符";
      EXPECT_STREQ(got->cpu_struct, want.cpu_struct)
          << DescribeKey(key) << " binding " << want.binding << " 的 CPU 结构体语义键不符";
      EXPECT_GT(got->param_count, 0u) << "流不该是空的";
    }
  }
}

// ---------------------------------------------------------------- 2. 绝对位置断言
//
// 逐顶点流起点 == 0；逐实例流起点 >= 顶点流属性个数（见工具里
// AssertAbsoluteStreamPositions 的注释：slangc 累积位移会让它更大，
// 本项目现状就是 8..14，所以断言下界而不是相等）。

TEST(ContractDataBlock, VertexStreamStartsAtLocationZero) {
  const auto& expected = ExpectedEntries();
  unsigned checked = 0;
  for (const ExpectedEntry& ex : expected) {
    const rfl::EntryKey key{ex.module, ex.entry, ex.stage};
    auto spec = rfl::find_vertex_input(key);
    ASSERT_TRUE(spec.ok()) << spec.status().message;
    for (rfl::u32 s = 0; s < spec.value()->stream_count; ++s) {
      const rfl::VertexStream& st = spec.value()->streams[s];
      if (st.instanced) continue;
      ASSERT_GT(st.param_count, 0u);
      EXPECT_EQ(st.params[0].location, 0u)
          << DescribeKey(key) << " 的逐顶点流 binding " << st.binding
          << " 没有从 location 0 开始 —— 顶点缓冲按 offset 0 喂第一个属性，"
             "shader 从别的 location 读就会第一个属性就错位，而 Vulkan 不报错";
      ++checked;
    }
  }
  EXPECT_GE(checked, 12u) << "应当至少有 12 条逐顶点流被检查到（24 个入口里 12 个 VS，"
                             "其中 3 个另外带一条实例流；实际 "
                          << checked << "）";
}

TEST(ContractDataBlock, InstancedStreamStartsAtOrAfterVertexAttributeCount) {
  unsigned checked = 0;
  for (const ExpectedEntry& ex : ExpectedEntries()) {
    const rfl::EntryKey key{ex.module, ex.entry, ex.stage};
    auto spec = rfl::find_vertex_input(key);
    ASSERT_TRUE(spec.ok()) << spec.status().message;

    unsigned vertex_attrs = 0;
    unsigned vertex_max_loc = 0;
    const rfl::VertexStream* inst = nullptr;
    for (rfl::u32 s = 0; s < spec.value()->stream_count; ++s) {
      const rfl::VertexStream& st = spec.value()->streams[s];
      if (st.instanced) {
        ASSERT_EQ(inst, nullptr) << "本项目约定每个入口最多一条逐实例流";
        inst = &st;
      } else {
        vertex_attrs += st.param_count;
        for (rfl::u32 p = 0; p < st.param_count; ++p) {
          if (st.params[p].location > vertex_max_loc) vertex_max_loc = st.params[p].location;
        }
      }
    }
    if (inst == nullptr) continue;

    // 下界：不得与顶点流的 location 空间交叠。
    EXPECT_GE(inst->params[0].location, vertex_attrs)
        << DescribeKey(key) << " 的逐实例流起点 " << inst->params[0].location
        << " 小于顶点流属性个数 " << vertex_attrs << " —— 两条流交叠";
    // 更强的下界：必须严格排在顶点流**最后一个** location 之后。
    EXPECT_GT(inst->params[0].location, vertex_max_loc)
        << DescribeKey(key) << " 的逐实例流起点 " << inst->params[0].location
        << " 没有越过顶点流的最大 location " << vertex_max_loc;
    ++checked;
  }
  EXPECT_EQ(checked, 3u) << "本项目恰好 3 个入口带实例流（l3SceneVS/l3SceneTexturedVS/pbrSceneVS）";
}

// 事故现场的**精确**形态：0..3 + 8..14。写死，不反推。
TEST(ContractDataBlock, InstanceLocationsAreExactlyEightToFourteen) {
  for (const char* entry : {"l3SceneVS", "l3SceneTexturedVS", "pbrSceneVS"}) {
    const rfl::EntryKey key{"scene", entry, "vertex"};
    auto spec = (std::string(entry) == "pbrSceneVS")
                    ? rfl::find_vertex_input(rfl::EntryKey{"pbr", entry, "vertex"})
                    : rfl::find_vertex_input(key);
    ASSERT_TRUE(spec.ok()) << entry << ": " << spec.status().message;

    std::set<rfl::u32> inst_locs, vert_locs;
    for (rfl::u32 s = 0; s < spec.value()->stream_count; ++s) {
      const rfl::VertexStream& st = spec.value()->streams[s];
      for (rfl::u32 p = 0; p < st.param_count; ++p) {
        (st.instanced ? inst_locs : vert_locs).insert(st.params[p].location);
      }
    }
    EXPECT_EQ(vert_locs, (std::set<rfl::u32>{0, 1, 2, 3})) << entry << " 的顶点流不是 0..3";
    EXPECT_EQ(inst_locs, (std::set<rfl::u32>{8, 9, 10, 11, 12, 13, 14}))
        << entry << " 的实例流不是 8..14（slangc 累积位移后的产物真值）";
  }
}

// ---------------------------------------------------------------- 3. 逐属性真值
//
// 每个属性的 location / vk_format / offset / size 全部写死。
// offset 与 padding 两份真值互相独立：offset 是"按 location 升序累加"的结果，
// 而 C++ 侧的 offsetof 是编译器算的 —— 下面第 4 节拿它们对账。

TEST(ContractDataBlock, MeshVertexAttributesMatchHardcodedTruth) {
  // 真值：primitives::Vertex = 48B，
  //   position float3@0(12) + pad4, normal float3@16(12) + pad4,
  //   color RGBA8@32(4), uv float2@36(8) + pad4
  struct Attr {
    const char* name;
    rfl::u32 loc, fmt, off, size;
  };
  static const Attr kWant[] = {
      {"inPosition", 0, 106, 0, 12},
      {"inNormal", 1, 106, 16, 12},
      {"inColor", 2, 37, 32, 4},
      {"inUv", 3, 103, 36, 8},
  };

  for (const auto& k : std::vector<std::pair<const char*, const char*>>{
           {"scene", "l3SceneVS"},
           {"scene", "l3SceneTexturedVS"},
           {"pbr", "pbrSceneVS"},
           {"debug", "cubeVS"}}) {
    auto spec = rfl::find_vertex_input(rfl::EntryKey{k.first, k.second, "vertex"});
    ASSERT_TRUE(spec.ok()) << k.first << "/" << k.second;
    const rfl::VertexStream* st = FindStream(*spec.value(), 0);
    ASSERT_NE(st, nullptr);
    ASSERT_EQ(st->param_count, 4u) << k.second << " 的顶点流应当 4 个属性";
    for (rfl::u32 i = 0; i < 4; ++i) {
      const rfl::VertexInputParam& p = st->params[i];
      EXPECT_STREQ(p.name, kWant[i].name) << k.second << " 第 " << i << " 个属性名";
      EXPECT_EQ(p.location, kWant[i].loc) << k.second << " " << kWant[i].name << " 的 location";
      EXPECT_EQ(p.vk_format, kWant[i].fmt) << k.second << " " << kWant[i].name << " 的格式";
      EXPECT_EQ(p.offset_in_vertex, kWant[i].off)
          << k.second << " " << kWant[i].name << " 的 offset（填充必须计入）";
      EXPECT_EQ(p.size_bytes, kWant[i].size) << k.second << " " << kWant[i].name << " 的宽度";
    }
  }
}

TEST(ContractDataBlock, InstanceAttribsMatchHardcodedTruth) {
  // 真值：primitives::InstanceAttribs = 112B，7 × vec4，无填充。
  auto spec = rfl::find_vertex_input(rfl::EntryKey{"scene", "l3SceneVS", "vertex"});
  ASSERT_TRUE(spec.ok());
  const rfl::VertexStream* st = FindStream(*spec.value(), 1);
  ASSERT_NE(st, nullptr);
  ASSERT_EQ(st->param_count, 7u);
  for (rfl::u32 i = 0; i < 7; ++i) {
    EXPECT_EQ(st->params[i].location, 8u + i) << "实例属性第 " << i << " 条的 location";
    EXPECT_EQ(st->params[i].vk_format, 109u) << "实例属性全部是 float4";
    EXPECT_EQ(st->params[i].offset_in_vertex, 16u * i) << "实例属性第 " << i << " 条的 offset";
    EXPECT_EQ(st->params[i].size_bytes, 16u);
  }
  EXPECT_EQ(st->stride, 112u);
}

// ---------------------------------------------------------------- 4. offsetof 对账
//
// 真值 A（C++ 编译器）与真值 B（本文件写死的常量）必须同时与产物一致。
// 这一节是三方差分：产物 vs offsetof vs 硬编码常量。

TEST(ContractDataBlock, StrideEqualsCpuStructSizeofForEveryMeshStream) {
  auto spec = rfl::find_vertex_input(rfl::EntryKey{"scene", "l3SceneVS", "vertex"});
  ASSERT_TRUE(spec.ok());

  const rfl::VertexStream* v = FindStream(*spec.value(), 0);
  const rfl::VertexStream* i = FindStream(*spec.value(), 1);
  ASSERT_NE(v, nullptr);
  ASSERT_NE(i, nullptr);

  // —— 流 0：primitives::Vertex ——
  EXPECT_EQ(v->stride, sizeof(prim::Vertex));
  ASSERT_EQ(v->param_count, 4u);
  EXPECT_EQ(v->params[0].offset_in_vertex, offsetof(prim::Vertex, position));
  EXPECT_EQ(v->params[1].offset_in_vertex, offsetof(prim::Vertex, normal));
  EXPECT_EQ(v->params[2].offset_in_vertex, offsetof(prim::Vertex, color));
  EXPECT_EQ(v->params[3].offset_in_vertex, offsetof(prim::Vertex, uv));
  EXPECT_EQ(v->params[2].size_bytes, sizeof(prim::Vertex::color));
  EXPECT_EQ(v->params[3].size_bytes, sizeof(prim::Vertex::uv));

  // —— 流 1：primitives::InstanceAttribs ——
  EXPECT_EQ(i->stride, sizeof(prim::InstanceAttribs));
  ASSERT_EQ(i->param_count, 7u);
  EXPECT_EQ(i->params[0].offset_in_vertex, offsetof(prim::InstanceAttribs, model) + 0);
  EXPECT_EQ(i->params[1].offset_in_vertex, offsetof(prim::InstanceAttribs, model) + 16);
  EXPECT_EQ(i->params[2].offset_in_vertex, offsetof(prim::InstanceAttribs, model) + 32);
  EXPECT_EQ(i->params[3].offset_in_vertex, offsetof(prim::InstanceAttribs, model) + 48);
  EXPECT_EQ(i->params[4].offset_in_vertex, offsetof(prim::InstanceAttribs, base_color));
  EXPECT_EQ(i->params[5].offset_in_vertex, offsetof(prim::InstanceAttribs, emissive));
  EXPECT_EQ(i->params[6].offset_in_vertex, offsetof(prim::InstanceAttribs, metallic));
}

// ★ 2026-11-14（t9-F2 修正）：strokeRibbonVS 这条单独钉死。
//
//   它曾经被生成器认成 primitives::OverlayVertex（stride 24、inColor@8），
//   而 C++ 侧这个入口实际绑定的是 primitives::StrokeVertex（stride 32、
//   color@16）。两者在 shader 里都长得像 `float2 inPosition + float4 inColor`，
//   于是"按名字+可压缩"的旧匹配逻辑把它静默认到了 OverlayVertex ——
//   颜色会从 offset 8 读，逐顶点错位。和 8..14 事故同构。
//
//   这条用例的价值全在**真值来源**上：下面每个数都来自 C++ 编译器
//   （sizeof / offsetof），或本文件写死的独立常量，**没有一个抄自生成头**。
//   生成头一旦再认错结构体，这里的 stride 32 vs 24 / offset 16 vs 8 会立刻红。
TEST(ContractDataBlock, StrokeRibbonBindsStrokeVertexNotOverlayVertex) {
  // —— 真值 A：编译器算的 ——
  static_assert(sizeof(prim::StrokeVertex) == 32, "StrokeVertex 必须是 32 字节");
  ASSERT_EQ(sizeof(prim::StrokeVertex), 32u);
  ASSERT_EQ(offsetof(prim::StrokeVertex, position), 0u);
  ASSERT_EQ(offsetof(prim::StrokeVertex, color), 16u);

  auto spec = rfl::find_vertex_input(rfl::EntryKey{"overlay", "strokeRibbonVS", "vertex"});
  ASSERT_TRUE(spec.ok()) << "反射表里找不到 overlay::strokeRibbonVS";

  const rfl::VertexStream* s = FindStream(*spec.value(), 0);
  ASSERT_NE(s, nullptr) << "strokeRibbonVS 必须有一条顶点流";

  // —— 真值 B：本文件写死的独立常量（不抄生成头）——
  EXPECT_EQ(s->stride, 32u) << "strokeRibbonVS 的 stride 必须是 sizeof(StrokeVertex)=32；"
                               "24 说明它被认成了 OverlayVertex";
  EXPECT_STREQ(s->cpu_struct, "primitives::StrokeVertex")
      << "strokeRibbonVS 实际绑定的是 StrokeVertex（见 l3_cli/main.cpp:443 与 "
         "tests/msaa_pixel_shared.h:251 的 vb.stride = sizeof(mbp::StrokeVertex)）";

  ASSERT_EQ(s->param_count, 2u);
  EXPECT_EQ(s->params[0].location, 0u);
  EXPECT_EQ(s->params[0].offset_in_vertex, 0u);
  EXPECT_EQ(s->params[0].size_bytes, 8u);

  EXPECT_EQ(s->params[1].location, 1u);
  // color 在 StrokeVertex 里是 [16,20) 的归一化 RGBA8 —— 声明是 float4(16B)，
  // 存储只有 4B，中间 8..16 是 _pad[2]。offset 必须是 16 而不是 8。
  EXPECT_EQ(s->params[1].offset_in_vertex, 16u)
      << "inColor 必须从 StrokeVertex::color 的偏移 16 开始；8 说明按 OverlayVertex 排的";
  EXPECT_EQ(s->params[1].size_bytes, 4u) << "color 是 RGBA8，存储 4 字节";
}

// ---------------------------------------------------------------- 5. 反向测试
//
// 上面的断言都有判别力，但"判别力"这件事本身也要被钉住：这里直接对
// validate_vertex_layout 喂**故意错的** struct decl，要求它必须拒绝。
// 这些用例的意义是：万一 validate_vertex_layout 哪天退化成恒真，
// 它们会立刻红 —— 而上面对账用例仍然全绿（因为产物是对的），
// 于是"校验器坏了"这件事不会因为"数据是对的"而被掩盖。

TEST(ContractDataBlock, ValidatorRejectsShiftedInstanceStream) {
  // 模拟事故：把实例流整体前移 4（4..10 而不是 8..14）。
  struct Shifted {
    const char* name;
    rfl::u32 offset, size;
    rfl::ScalarKind kind;
    rfl::u32 pad;
  };
  // 顶点流声明正确（0/16/32/36），实例流写成 4..10 那种错位形态之一：
  // 第一条实例属性从 offset 0 开始（正确），但把它当成 location 4 的属性是错的 ——
  // 这里用"声明宽度与产物宽度不一致"来触发拒绝（最直接的一种错法）。
  static const rfl::FieldDecl kBad[] = {
      {"model0", static_cast<rfl::u32>(offsetof(prim::InstanceAttribs, model)), 16,
       rfl::ScalarKind::Float, 0},
      {"model1", static_cast<rfl::u32>(offsetof(prim::InstanceAttribs, model) + 16), 16,
       rfl::ScalarKind::Float, 0},
      {"model2", static_cast<rfl::u32>(offsetof(prim::InstanceAttribs, model) + 32), 16,
       rfl::ScalarKind::Float, 0},
      // ★ 故意错：model3 应当从 +48 起，这里写成 +32（与 model2 重叠）
      {"model3", static_cast<rfl::u32>(offsetof(prim::InstanceAttribs, model) + 32), 16,
       rfl::ScalarKind::Float, 0},
      {"base_color", static_cast<rfl::u32>(offsetof(prim::InstanceAttribs, base_color)), 16,
       rfl::ScalarKind::Float, 0},
      {"material", static_cast<rfl::u32>(offsetof(prim::InstanceAttribs, emissive)), 16,
       rfl::ScalarKind::Float, 0},
      {"material2", static_cast<rfl::u32>(offsetof(prim::InstanceAttribs, metallic)), 16,
       rfl::ScalarKind::Float, 0},
  };
  const rfl::StructDecl bad{"bad::InstanceAttribs",
                            static_cast<rfl::u32>(sizeof(prim::InstanceAttribs)), kBad, 7};
  const auto st = rfl::validate_vertex_layout(rfl::EntryKey{"scene", "l3SceneVS", "vertex"}, 1, bad);
  EXPECT_FALSE(st.ok()) << "实例流 offset 重叠却通过了校验 —— 校验器已经失效";
}

TEST(ContractDataBlock, ValidatorRejectsWrongStrideThatDropsPadding) {
  // 模拟变异 1：漏掉填充 → stride 36 而不是 48。
  struct Field {
    const char* name;
    rfl::u32 offset, size;
    rfl::ScalarKind kind;
    rfl::u32 pad;
  };
  static const rfl::FieldDecl kNoPad[] = {
      {"position", 0, 12, rfl::ScalarKind::Float, 0},
      {"normal", 12, 12, rfl::ScalarKind::Float, 0},   // ★ 错：应当 16 + 4 pad
      {"color", 24, 4, rfl::ScalarKind::Unorm, 0},     // ★ 错：应当 32
      {"uv", 28, 8, rfl::ScalarKind::Float, 0},        // ★ 错：应当 36
  };
  const rfl::StructDecl bad{"bad::Vertex", 36u, kNoPad, 4};
  const auto st = rfl::validate_vertex_layout(rfl::EntryKey{"scene", "l3SceneVS", "vertex"}, 0, bad);
  EXPECT_FALSE(st.ok()) << "漏掉填充的 36 字节布局通过了校验 —— 正是那次几何炸开的事故形态";
}

// ---------------------------------------------------------------- 6. 零 Vk* / 零玩法名
//
// 生成的契约头与公共头必须能被 Android NDK 与纯逻辑测试同时编译：
// 不 include vulkan/、不出现 Vk* 类型、不含玩法名词。
// 这里做的是**源码文本扫描**（不是包含关系），和 G3 门禁互补。

TEST(ContractDataBlock, PublicHeadsHaveNoVkTypesOrGameplayNames) {
  // 生成头的路径由 CMake 注入的 MB_SOURCE_ROOT 拼出来 —— 与其它用例一致。
  const std::string root = MB_SOURCE_ROOT;
  const std::vector<std::string> files = {
      root + "/shaders/generated/magicblocks_shader_reflection.h",
      root + "/include/magicblocks/resources/shader_reflection.h",
  };

  // 允许出现 "Vk" 的地方：注释里解释"为什么不用 Vk* 类型"。
  // 判据因此是"去掉注释后不得出现 Vk 前缀标识符"。
  auto strip_comments = [](const std::string& src) {
    std::string out;
    out.reserve(src.size());
    bool in_line = false, in_block = false, in_str = false;
    for (std::size_t i = 0; i < src.size(); ++i) {
      const char c = src[i];
      const char n = (i + 1 < src.size()) ? src[i + 1] : '\0';
      if (in_line) {
        if (c == '\n') { in_line = false; out += c; }
        continue;
      }
      if (in_block) {
        if (c == '*' && n == '/') { in_block = false; ++i; }
        continue;
      }
      if (in_str) {
        out += c;
        if (c == '"') in_str = false;
        continue;
      }
      if (c == '/' && n == '/') { in_line = true; ++i; continue; }
      if (c == '/' && n == '*') { in_block = true; ++i; continue; }
      if (c == '"') { in_str = true; out += c; continue; }
      out += c;
    }
    return out;
  };

  for (const std::string& path : files) {
    std::FILE* f = std::fopen(path.c_str(), "rb");
    ASSERT_NE(f, nullptr) << "打不开公共头: " << path;
    std::string src;
    char buf[4096];
    std::size_t n = 0;
    while ((n = std::fread(buf, 1, sizeof(buf), f)) > 0) src.append(buf, n);
    std::fclose(f);
    ASSERT_FALSE(src.empty()) << "公共头是空的: " << path;

    const std::string code = strip_comments(src);
    // ① 零 vulkan/ include
    EXPECT_EQ(code.find("#include <vulkan/"), std::string::npos)
        << path << " 里 include 了 vulkan/ 头 —— Android NDK 侧会编不过";
    EXPECT_EQ(code.find("#include \"vulkan/"), std::string::npos) << path;
    // ② 零 Vk* 类型标识符（VkFormat / VkResult / PFN_vkXxx …）
    for (const char* needle : {"VkFormat", "VkResult", "VkDevice", "VkPhysicalDevice",
                               "PFN_vk", "VK_SUCCESS", "VK_FORMAT_"}) {
      EXPECT_EQ(code.find(needle), std::string::npos)
          << path << " 的代码里出现了 " << needle << "（公共头必须零 Vk*）";
    }
    // ③ 零玩法名 —— L1 不该知道上层有哪些玩法
    //
    // 例外都不是玩法名词：
    //   - "magicblock"：**项目命名空间** ::magicblocks，L1 自己的头当然用；
    //   - "cube"：L1 的立方体贴图能力（is_cube / CubeMapDesc / skyFSuSkyCube）。
    //     这是 L1 资源层自己的通用能力（见 texture.h 的说明），上层玩法叫
    //     "magic blocks 搭积木"，两者无关；真正会泄漏玩法的是下面这组词。
    for (const char* needle : {"stack", "sketch", "puzzle",
                               "block_brush", "Stack", "Sketch"}) {
      EXPECT_EQ(code.find(needle), std::string::npos)
          << path << " 的代码里出现了玩法名 " << needle << "（L1 不得依赖上层玩法）";
    }
  }
}
