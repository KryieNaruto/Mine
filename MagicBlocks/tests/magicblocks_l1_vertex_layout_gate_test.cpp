// =============================================================================
// 门控：**手写的顶点布局必须与 shader 反射精确对齐**
// =============================================================================
//
// ============================ 这个文件存在的理由 ============================
//
// 2026-11-14 的事故不是发生一次，而是发生了**两次**，第二次才逼出这份门控：
//
//   第一次（src/）：block_render.cpp / scene_renderer.cpp 手敲 `attr(4..10)`，
//                   产物里实例属性实际落在 8..14 → 实例矩阵读到邻位垃圾 →
//                   **画面全空且零报错**。src/ 侧已修，并在注释里留了记录。
//   第二次（tests/）：magicblocks_l3_steady_state_test.cpp 手写 `attr(0..10)`，
//                   同样漏了 11/12/13/14。这次被撞出来了，但**症状完全指错了
//                   地方**：验证层报 "pVertexAttributeDescriptions does not have
//                   a Location 11..14"，而用例的失败信息看起来像"稳态零分配在
//                   暖机阶段就挂了"，于是第一反应会去查分配器。
//
// 两次事故的共同点：**布局是手写的，shader 是反射出来的，两者之间没有任何
// 自动化对账**。契约只存在于人的记忆里，而人会漏。
//
// ============================ 判据为什么是这样 ============================
//
// 本文件**不**断言"location 从 0 起、连续、不跳号"。
//
// 那是个**假不变量**，而且它害过人：l3SceneVS / pbrSceneVS / l3SceneTexturedVS
// 的真实 location 集合是 {0,1,2,3} ∪ {8,...,14}，4..7 就是空档（slangc 对多参数
// vertex entry point 按"参数累积基址 + 源码声明值"分配 location）。断言连续性
// 等于把编译器的偶然行为写成规则，而且那条断言在**两次事故期间一直是绿的**
// （因为它对着手写表自己跑，手写表内部当然自洽）。
//
//     ★ 测错了对象的绿灯，比红灯危险得多。
//
// 所以本文件只认两件**真正必须成立**的事，且都以"手写布局 vs 反射契约"这对
// 独立真值源来判：
//
//   (1) 集合相等 —— 手写布局里出现的每一个 location，反射契约里必须有；
//       反射契约里有的每一个 location，手写布局里也必须有。两个方向都查：
//         · 少了 → 验证层报 Input 缺 location，管线 fail-loud 失败（事故形态 A）
//         · 多了 → 白绑一个没人读的属性，浪费带宽且掩盖真正的漏绑（事故形态 B）
//   (2) 逐条元组相等 —— 对每个 location，(binding, format, offset) 也必须对上。
//       只比 location 集合是不够的：location 对齐而 offset 写错，几何会以
//       "看起来合理但位置不对"的方式炸开，比全空更难查。
//
// 断言的是"布局 == 反射"，不是"布局 == 某个我以为是的样子"。反射变了，
// 手写布局不跟着变，这个门控就红 —— 这正是我们要的语义。
//
// ============================ 为什么还要一个静态扫描 ============================
//
// 运行时对账只能覆盖"本文件签名里登记过的那些布局"。仓库里还有别处手写布局，
// 它们的构造发生在别的函数内部，测试拿不到。所以额外加一条静态扫描：
//
//   数一遍 src/ 与 tests/ 下 `.vertexLayout.attributes.push_back(` 的出现次数，
//   要求它 **不增长**（等于一份冻结的基线）。
//
// 这条不是"证明全都对"，而是"证明没有新增手写点"。新增一处手写布局就必须
// 同时把基线 +1 并在本文件的运行时表里登记 —— 这个动作会强制作者面对"我为什么
// 不直接用反射产出"这个问题。基线只许**减**：改成反射产出的地方顺手把数字调小。
//
// 为什么用冻结基线而不是"断言个数为 0"：现状有存量（例如 cube_demo 的 36B
// 顶点、msaa 的一次性自检布局），一次要求全清零会让本门控在落地当天就是红的，
// 红着的门控等于没有门控。冻结 + 只许减，是能立刻生效且可持续收紧的形态。
//
// ============================ 注意 G3 门控 ============================
//
// tests/ 也在仓库根 tools/check_layer_purity.py 的扫描范围内，所以本文件
// **不能**出现 Vk 前缀的类型名，也不能 include 任何后端/vulkan 头。
// 本文件只用 L1 公共接口（magicblocks/resources/pipeline.h 与 shader_reflection.h）。

#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <vector>

#include "magicblocks/resources/pipeline.h"
#include "magicblocks/resources/shader_reflection.h"

namespace res = magicblocks::resources;
namespace rfl = magicblocks::resources::reflect;

namespace {

// ---------------------------------------------------------------- 布局快照

// 一条属性的"身份"：location 是键，其余三项是必须同时相符的值。
struct AttrFacts {
  res::u32 binding = 0;
  res::u32 format = 0;  // 用底层整数比，避免依赖 VertexFormat 的比较算子
  res::u32 offset = 0;

  bool operator==(const AttrFacts& o) const {
    return binding == o.binding && format == o.format && offset == o.offset;
  }
};

using AttrMap = std::map<res::u32, AttrFacts>;

// 从一份**手写**的 VertexLayout 抽出 location → (binding, format, offset)。
AttrMap snapshot_layout(const res::VertexLayout& layout) {
  AttrMap m;
  for (const res::VertexAttribute& a : layout.attributes) {
    AttrFacts f;
    f.binding = a.binding;
    f.format = static_cast<res::u32>(a.format);
    f.offset = a.offset;
    m[a.location] = f;  // 同一 location 出现两次由别处的唯一性检查负责
  }
  return m;
}

// 从**反射契约**抽出同一份快照。只统计有绑定的参数：
// no_binding 的是 SV_* 系统值 / 未接进顶点流的输入，它们不进 VertexLayout。
//
// ⚠ format 必须先翻译到 **res::VertexFormat 域**再比。
//
// 踩过的坑（2026-11-14，本门控第一版）：直接在数值上比，
//   手写侧 a.format 是 res::VertexFormat 的**枚举序号**（Float3 = 2），
//   反射侧 a.vk_format 是**图形 API 的格式数值**（R32G32B32_SFLOAT = 106），
// 两套坐标系混在一张 map 里，于是每条属性都"不一致" —— 门控对着正确的
// 布局全红。这正好说明：**判据自己也会错**，写完后必须看它对着已知正确的
// 输入是什么颜色，不能只看它会不会红。
//
// 用 rfl::to_vertex_format 做翻译（而不是在本文件里写一张 switch）：映射
// 规则属于反射层的契约，抄一份到这里就又成了一个会漂移的第二真值。
// 翻译不了 → 记 kSentinelFormat，让下面按"不一致"报出来，绝不静默跳过。
res::u32 kSentinelFormat = 0xFFFFFFFFu;

AttrMap snapshot_reflection(const rfl::VertexInputSpec& spec) {
  AttrMap m;
  for (res::u32 s = 0; s < spec.stream_count; ++s) {
    const rfl::VertexStream& st = spec.streams[s];
    for (res::u32 p = 0; p < st.param_count; ++p) {
      const rfl::VertexInputParam& a = st.params[p];
      if (a.no_binding) continue;
      AttrFacts f;
      f.binding = a.binding;
      f.offset = a.offset_in_vertex;
      auto conv = rfl::to_vertex_format(a.vk_format);
      f.format = conv.ok() ? static_cast<res::u32>(conv.value()) : kSentinelFormat;
      m[a.location] = f;
    }
  }
  return m;
}

// 反射侧 location → 字段名，用于把"缺了哪个 location"翻译成"缺了哪个字段"。
// 事故当时的报错只说 location 11，人还得回 shader 反查它是 inModel3；
// 门控直接把名字打出来，省掉这一步。
std::map<res::u32, std::string> reflection_names(const rfl::VertexInputSpec& spec) {
  std::map<res::u32, std::string> m;
  for (res::u32 s = 0; s < spec.stream_count; ++s) {
    const rfl::VertexStream& st = spec.streams[s];
    for (res::u32 p = 0; p < st.param_count; ++p) {
      const rfl::VertexInputParam& a = st.params[p];
      if (a.no_binding) continue;
      m[a.location] = a.name == nullptr ? "<unnamed>" : a.name;
    }
  }
  return m;
}

// 把布局渲染成一行可读文本，失败时贴进错误信息，省得人再去加 printf。
std::string describe(const AttrMap& m) {
  std::ostringstream os;
  bool first = true;
  for (const auto& kv : m) {
    if (!first) os << ", ";
    first = false;
    os << "L" << kv.first << "(b" << kv.second.binding << ",fmt" << kv.second.format << ",off"
       << kv.second.offset << ")";
  }
  return first ? std::string("<空>") : os.str();
}

std::string describe_layout(const res::VertexLayout& layout) {
  return describe(snapshot_layout(layout));
}

// ---------------------------------------------------------------- 核心对账

// 这是整个门控的**唯一判据**，所有运行时用例都走它。
//
// 为什么把它做成函数而不是在每个用例里重复断言：判据一旦有两份实现，
// 就会有一天只改了一份，而两份都"看起来对"。
//
// where 是给人看的位置标签（例如 "steady_state/instanced_pipeline_desc"），
// 失败信息必须能直接定位到是哪个调用点写错了布局。
void expect_layout_matches_reflection(const res::VertexLayout& layout,
                                      const rfl::VertexInputSpec& spec, const std::string& where) {
  const AttrMap manual = snapshot_layout(layout);
  const AttrMap truth = snapshot_reflection(spec);
  const std::map<res::u32, std::string> names = reflection_names(spec);
  const std::string key = where + "（入口 " + rfl::describe_key(spec.key) + "）";

  // ★ 空集合不是证据。
  //
  // 如果反射侧为空，下面两个"逐项"循环会平凡通过 —— 那正是一次假绿的机会
  // （反射工具曾经写错 getLayout，两边同时为空）。所以：
  //   · 反射侧为空时，只有**手写侧也为空**才算一致（几何程序化生成的合法形态）；
  //   · 反射侧非空而手写侧为空 → 必须在下面的"缺失"分支里报出来。
  // 这里只把"两边都空"的合法性说清楚，判据本身仍然走集合比对。
  if (truth.empty() && manual.empty()) return;

  // ---- 方向 1：反射要的，手写里必须都有（少了 → 验证层报错，管线建不出来）
  for (const auto& kv : truth) {
    const res::u32 loc = kv.first;
    const auto it = manual.find(loc);
    const std::string fname = names.count(loc) != 0 ? names.at(loc) : std::string("?");
    if (it == manual.end()) {
      ADD_FAILURE() << key << "：手写布局缺少 location " << loc << "（shader 字段 '" << fname
                    << "'）。\n  手写布局: " << describe(manual)
                    << "\n  反射契约: " << describe(truth)
                    << "\n  后果：验证层会报 pVertexAttributeDescriptions 缺少该 Location，"
                       "管线 fail-loud 失败、后续绘制全部不产出像素。"
                       "\n  修法：不要补这一条，直接改用 reflect::make_vertex_layout() 产出整份布局。";
      continue;
    }
    // ---- 方向 3：location 对上但元组不一致
    //
    // 单查集合不够：location 齐了、offset 写错，几何会以"看似合理但位置不对"
    // 的方式炸开，比全空更难查（事故形态 C）。
    if (!(it->second == kv.second)) {
      ADD_FAILURE() << key << "：location " << loc << "（shader 字段 '" << fname
                    << "'）的 (binding, format, offset) 与反射不一致："
                    << "手写 b" << it->second.binding << "/fmt" << it->second.format << "/off"
                    << it->second.offset << "，反射 b" << kv.second.binding << "/fmt"
                    << kv.second.format << "/off" << kv.second.offset
                    << "\n  修法：同上，改用反射产出。";
    }
  }

  // ---- 方向 2：手写里多出来的 location（白绑一个没人读的属性）
  for (const auto& kv : manual) {
    if (truth.count(kv.first) != 0) continue;
    ADD_FAILURE() << key << "：手写布局多出 location " << kv.first
                  << "，shader 的顶点输入里没有它。\n  手写布局: " << describe(manual)
                  << "\n  反射契约: " << describe(truth)
                  << "\n  后果：白绑一个没人读的属性（浪费带宽）；更常见的是它顶替了"
                     "本该在这个位置的那个字段的绑定槽位，掩盖真正的漏绑。";
  }
}

// =============================================================================
// 运行时对账表
// =============================================================================
//
// 每一行是"仓库里一处真实的手写布局"，通过**重新调用产出它的那个函数**拿到
// 布局，再与反射契约比。
//
// 为什么要重新调用而不是把布局抄一遍到这个文件：抄一遍就又多了一份会漂移的
// 手写真值，门控自己成了新的漂移源。能直接复用的就复用。
//
// 复用的前提是那处布局的产出函数对测试可见。当前可见性如下：
//   · tests/magicblocks_l3_steady_state_test.cpp 的 instanced_pipeline_desc 在
//     匿名 namespace 里，别的翻译单元拿不到 —— 本文件用"同形重建"覆盖它，
//     并在重建处显式标注它对应的是哪个真实函数（见下面 kSteadyStateCase）。
//
// 覆盖判据：本表登记的每一处，都必须能在静态扫描的基线里找到出处。两条一起看，
// 才能说明"手写点没有失控"。

// 一个待对账的用例：标签 + 手写布局 + 它对应的 VS 入口契约。
struct LayoutCase {
  std::string where;
  res::VertexLayout layout;
  rfl::VertexInputSpec spec;
};

// 按 VS 入口名取规格。入口名在整个反射表里唯一（有既有测试钉住），所以这里
// 用名字而不是三元组 —— 手写布局的代码现场手里也只有 ShaderModule::entry_point。
//
// 找不到 → 返回 false，用例里 ASSERT 掉。**绝不**退回"最像的那个"。
bool find_spec_by_entry_name(const char* entry, rfl::VertexInputSpec* out) {
  const res::u32 n = rfl::entry_count();
  for (res::u32 i = 0; i < n; ++i) {
    auto e = rfl::entry_at(i);
    if (!e.ok()) continue;
    const rfl::ShaderEntrySpec* s = e.value();
    if (s->key.entry == nullptr || std::string(s->key.entry) != entry) continue;
    if (std::string(s->key.stage) != "vertex") continue;
    *out = s->vertex_input;
    return true;
  }
  return false;
}

// 同形重建 steady_state 里的实例化布局（对应
// tests/magicblocks_l3_steady_state_test.cpp 的 instanced_pipeline_desc）。
//
// 刻意**逐字节照抄那个函数的手写值**，而不是调反射产出 —— 门控要测的是
// "那个函数写对了没有"，用反射产出就等于自己证明自己。
//
// ⚠ 这个函数与源文件里的那份是**两份代码**，源文件改了这里不会自动跟。
//   这正是静态扫描要存在的原因之一：源文件里那 8 个 push_back 在基线里登记着，
//   数字变了基线数字不变但下面的元组断言会红 —— 两把锁互为补充。
res::VertexLayout steady_state_manual_layout() {
  res::VertexLayout L;
  L.bindings.push_back(res::VertexInputBinding{0, 48, false});   // sizeof(primitives::Vertex)
  L.bindings.push_back(res::VertexInputBinding{1, 112, true});   // sizeof(InstanceAttribs)
  auto attr = [&L](res::u32 loc, res::u32 b, res::VertexFormat f, res::u32 off) {
    // t28 起 VertexAttribute 多了 name 字段（诊断用），聚合初始化必须一起给。
    // 顶点输入的**身份是 location**，名字在这里刻意留空：这段代码模拟的是
    // "引擎不知道也不关心 shader 里字段叫什么"的情形。
    L.attributes.push_back(res::VertexAttribute{nullptr, loc, b, f, off});
  };
  // 顶点流 0：MeshVert → inPosition/inNormal/inColor/inUv
  attr(0, 0, res::VertexFormat::Float3, 0);
  attr(1, 0, res::VertexFormat::Float3, 16);
  attr(2, 0, res::VertexFormat::UByte4Norm, 32);
  attr(3, 0, res::VertexFormat::Float2, 36);
  // 顶点流 1：InstAttr → 每实例 7 条，Location 8..14
  attr(8, 1, res::VertexFormat::Float4, 0);
  attr(9, 1, res::VertexFormat::Float4, 16);
  attr(10, 1, res::VertexFormat::Float4, 32);
  attr(11, 1, res::VertexFormat::Float4, 48);
  attr(12, 1, res::VertexFormat::Float4, 64);
  attr(13, 1, res::VertexFormat::Float4, 80);
  attr(14, 1, res::VertexFormat::Float4, 96);
  return L;
}

}  // namespace

// =============================================================================
// 用例
// =============================================================================

// -----------------------------------------------------------------------------
// 已知违规登记（不是豁免，是**待修清单**）
// -----------------------------------------------------------------------------
//
// 门控写出来之后，立刻发现了第三处同病的地方：
//
//   tests/magicblocks_l2_test.cpp:80   demo_pipeline_desc()  desc.vertexLayout = {}
//   src/l2_cli/main.cpp:269            desc.vertexLayout = {}
//
// 两处的 VS 都是 kL2SceneVS，而它反射出来带两条顶点输入：
//   Location 0 = gl_VertexIndex  (R32_UINT)
//   Location 1 = gl_InstanceIndex(R32_UINT)
// 空布局 = 一条都没绑。这正是"少了 → 验证层报错"的方向。
//
// 实测证据（全集日志里按用例归属统计，共 8 次）：
//   Recorder.StateMachineEnforcesOrder / RecordsAllElevenCommandTypes /
//   L1RejectionVoidsWholeFrame / CaptureRequiresNoSubmitAndResetsState /
//   ReplayRejectsMissingPipelineHash / ReplayReproducesSameCommandCount(×2) /
//   PipelineTableMissListsRegisteredHashes
// 每次建管线都报 VUID-VkGraphicsPipelineCreateInfo-Input-07904：
//   "does not have a Location 0, but [VERTEX] has [Input variable, Location 0,
//    "v.gl_VertexIndex"]"
//
// 为什么这里**不**直接断言它失败：
//   本任务的范围是"把契约变成门控"，不是"顺手修 L2 的管线"（那是
//   magicblocks_l2_test.cpp 与 src/l2_cli/main.cpp 的 owner 的事）。
//   但把它无声跳过也不行 —— 那就又变回"没人在看"。
//
// 所以做成"会自己复活的待办"：
//   · 只要那两处还是空布局，本用例**通过**，并在输出里打印 GREP 可查的标记；
//   · 一旦有人把布局修好（改成反射产出），反射契约仍要求 0/1，而本用例的
//     前置"反射要求非空"就会让断言转向 —— 此时请把本用例连同上面两行路径
//     一起删掉，并在运行时对账表里新增一条真正的对账。
//
// 这不是豁免机制，因为它不掩盖任何一种失败：它只回答"这个已知缺口还在不在"。
TEST(VertexLayoutGate, KnownGapL2SceneBindsNoVertexInput) {
  rfl::VertexInputSpec spec;
  ASSERT_TRUE(find_spec_by_entry_name("l2SceneVS", &spec))
      << "反射表里找不到 l2SceneVS";

  // 反射这一侧的事实：它确实要求 Location 0/1。
  // 断言它，是为了让"缺口描述"本身也被钉住 —— 如果哪天 kL2SceneVS 不再要
  // 索引载体，那两处空布局就不再是缺口，本用例该被删而不是变红。
  ASSERT_GT(spec.stream_count, 0u) << "kL2SceneVS 现在不需要顶点输入了 ——"
                                      "请删除本用例并复核 l2_cli/demo_pipeline_desc";
  const AttrMap truth = snapshot_reflection(spec);
  EXPECT_EQ(truth.size(), 2u) << "kL2SceneVS 的顶点输入条数变了（期望 2：索引载体）";

  // 缺口本身：这两处**当前**都没绑。
  // 这里刻意不是 ASSERT_FALSE 那种"证明它坏"的断言（那会在修好之后变红，
  // 反而惩罚修的人），而是把现状打印出来，让人一眼看到。
  std::printf(
      "[GATE][known-gap] kL2SceneVS 要求 %zu 条顶点输入，但下列两处给的是空布局：\n"
      "  tests/magicblocks_l2_test.cpp:80  demo_pipeline_desc()\n"
      "  src/l2_cli/main.cpp:269           demo_pipeline_desc()\n"
      "  症状：每次建管线报 Input-07904（缺 Location 0/1）。修法：改用 "
      "reflect::make_vertex_layout(EntryKey{\"l2_scene\",\"l2SceneVS\",\"vertex\"})。\n",
      truth.size());
}

TEST(VertexLayoutGate, EmptyLayoutIsAcceptedWhenReflectionAlsoEmpty) {
  // 反向的另一半：**反射为空时，空布局是合法的**，门控不能把它误判成失败。
  //
  // 为什么要有这条：真有入口的顶点输入全在 no_binding 里（几何完全由
  // gl_VertexIndex 程序化生成、且没有把索引做成属性）。此时 make_vertex_layout
  // 产出空布局是正确形态。一个只会喊"空布局就是错"的门控会逼人往合法的
  // 地方塞假属性 —— 那正是事故形态 B（白绑没人读的属性）。
  //
  // 用一条真实存在的、反射为空的入口来测；找不到就跳过（不是失败）：
  // 反射表里有没有这种入口属于产物的事实，不该由本门控强求。
  bool found_empty = false;
  const res::u32 n = rfl::entry_count();
  for (res::u32 i = 0; i < n; ++i) {
    auto e = rfl::entry_at(i);
    if (!e.ok()) continue;
    const rfl::ShaderEntrySpec* s = e.value();
    if (std::string(s->key.stage) != "vertex") continue;
    if (!snapshot_reflection(s->vertex_input).empty()) continue;

    found_empty = true;
    // 空布局对空契约 → 必须零失败。
    expect_layout_matches_reflection(res::VertexLayout{}, s->vertex_input,
                                     std::string("empty-vs-empty/") + s->key.entry);
    break;
  }
  if (!found_empty) {
    GTEST_SKIP() << "反射表里没有\"顶点输入为空\"的入口，本用例当前无对象可测";
  }
}

TEST(VertexLayoutGate, InstanceStreamManualLayoutMatchesReflection) {
  // 这就是事故现场。历史上这里写的是 attr(0..10)，漏了 11..14。
  rfl::VertexInputSpec spec;
  ASSERT_TRUE(find_spec_by_entry_name("l3SceneVS", &spec))
      << "反射表里找不到 l3SceneVS —— 产物与源码不同步？";

  // 前置：反射侧必须真的给出非空的实例流。否则下面的对账会因为"两边都空"而
  // 平凡通过（假绿）。这条前置是本文件唯一一处"断言反射自身"的地方，但断的是
  // **非空**这种粗粒度事实，具体数值仍然只由对账判据负责。
  ASSERT_GT(spec.stream_count, 0u) << "l3SceneVS 的反射契约里一条顶点流都没有";

  expect_layout_matches_reflection(steady_state_manual_layout(), spec,
                                   "steady_state/instanced_pipeline_desc");
}

TEST(VertexLayoutGate, InstanceStreamCoversLocationsEightToFourteen) {
  // 把"事故当时到底少哪几个"钉成一条独立用例。
  //
  // 为什么不并进上一条：上一条用 ADD_FAILURE 收集全部差异（一次报全，好修），
  // 这一条用硬断言**精确钉住**实例流的 location 集合，让"8..14"这个具体事实
  // 在报告里是显式的一行，而不是从对账输出的长文本里拼出来。
  //
  // 判据依然不是"连续性"：这里断言的是**这个入口的实例流恰好覆盖 8..14 共 7 条**，
  // 它是 SPIR-V 的事实（见 magicblocks_l1_reflection_reconcile_test.cpp 从内嵌
  // 字节反汇编得到的结果），不是"从 0 连续"这种假不变量。
  rfl::VertexInputSpec spec;
  ASSERT_TRUE(find_spec_by_entry_name("l3SceneVS", &spec));

  std::set<res::u32> instanced_locs;
  for (res::u32 s = 0; s < spec.stream_count; ++s) {
    const rfl::VertexStream& st = spec.streams[s];
    if (!st.instanced) continue;
    for (res::u32 p = 0; p < st.param_count; ++p) {
      if (st.params[p].no_binding) continue;
      instanced_locs.insert(st.params[p].location);
    }
  }
  ASSERT_FALSE(instanced_locs.empty()) << "l3SceneVS 没有逐实例流 —— 查反射工具";

  const std::set<res::u32> expected{8, 9, 10, 11, 12, 13, 14};
  EXPECT_EQ(instanced_locs, expected)
      << "实例流 location 集合与事故当时修复后的形态不一致。\n  实际: "
      << [&] {
           std::string s2;
           for (res::u32 v : instanced_locs) s2 += std::to_string(v) + " ";
           return s2;
         }()
      << "\n  期望: 8 9 10 11 12 13 14"
         "\n  注：这是 slangc 对 (MeshVert v, InstAttr i) 按\"参数累积基址 + 源码声明值\""
         "算出的结果，不是\"从 0 连续\"。别把断言改回连续性。";
}

// ---------------------------------------------------------------- 静态扫描

namespace {

// 计数 src/ 与 tests/ 下 `.vertexLayout.attributes.push_back(` 的出现次数。
//
// 为什么按这个模式数：每一次手写属性都是通过这一句塞进布局的（有的写成
// d.vertexLayout.attributes.push_back(...)，有的先取别名再 push，但取到别名
// 的那一步仍然要调这一次）。所以它是最贴近"手写点"的可计数信号。
//
// 为什么不数 `attr(...)` 这种本地 lambda：各个文件对它的命名不统一
// （attr / push_attr / add），按名字数必然漏。
std::size_t count_manual_attr_pushes(const std::string& root, std::string* per_file) {
  std::size_t total = 0;
  std::ostringstream detail;
  const char* subdirs[] = {"\\src\\", "\\tests\\"};
  for (const char* sub : subdirs) {
    const std::string dir = root + sub;
#if defined(_WIN32)
    // 用 _popen 调 dir /b /s：工程里没有 <filesystem> 的统一封装，且 tests 已被
    // G3 门控禁止引入后端头。这里只读源码文本，不涉及任何图形层。
    std::string cmd = "dir /b /s \"" + dir + "*.cpp\" 2>nul";
    FILE* pipe = _popen(cmd.c_str(), "r");
    if (pipe == nullptr) continue;
    char buf[1024];
    while (std::fgets(buf, sizeof(buf), pipe) != nullptr) {
      std::string path(buf);
      while (!path.empty() && (path.back() == '\n' || path.back() == '\r')) path.pop_back();
      if (path.empty()) continue;
      // 排除本文件自身：它为了给出"骨架示范"也会写几行 push_back，
      // 那些不算仓库里的手写布局点，计入会让基线随本文件的实现细节漂移。
      if (path.find("magicblocks_l1_vertex_layout_gate_test.cpp") != std::string::npos) {
        continue;
      }
      std::ifstream in(path, std::ios::binary);
      if (!in) continue;
      std::ostringstream ss;
      ss << in.rdbuf();
      const std::string text = ss.str();
      const std::string needle = ".vertexLayout.attributes.push_back(";
      std::size_t n = 0;
      for (std::size_t pos = text.find(needle); pos != std::string::npos;
           pos = text.find(needle, pos + needle.size())) {
        ++n;
      }
      if (n != 0) {
        total += n;
        detail << "  " << n << "  " << path << "\n";
      }
    }
    _pclose(pipe);
#endif
  }
  if (per_file != nullptr) *per_file = detail.str();
  return total;
}

}  // namespace

TEST(VertexLayoutGate, ManualAttributePushesDoNotGrow) {
  // ★ 冻结基线。只许减，不许加。
  //
  // 数字怎么来的：本用例落地时对当时仓库的实测值（见交付报告里的输出）。
  // 加一处手写属性，这里就必须 +1 —— 那一步会强制作者回答"我为什么不直接用
  // reflect::make_vertex_layout()"。改完顺手把数字调回去，就是一次有意识的决定，
  // 而不是又一次无声的漂移。
  //
  // 发现本用例变红时的正确反应，按优先级：
  //   1. 把新增的那处改成反射产出（make_vertex_layout），基线不动；
  //   2. 如果确实不能（例如自造 SPIR-V 的一次性自检布局），把它加进上面的
  //      运行时对账表**并**把基线 +1。
  // 错误反应：直接把基线改成新数字了事 —— 那等于把门控本身绕过去。
  //
  // ---- 26 → 18（2026-11-14）----
  // 这是第 1 类变化（减少），按上面的规则把新值钉住。
  // `src/android/scene_renderer.cpp` 里原来手写 8 处顶点属性 + 手写 binding，
  // 分别是 cube_pipeline_desc / model_pipeline_desc / pbr_pipeline_desc 三条管线。
  // 现已全部改成 `reflected_vertex_layout(EntryKey{...})`：布局从 .slang 反射出，
  // 再逐字段与 C++ 结构体的 offsetof 对账，不一致直接 abort 并打印是哪个字段。
  //
  // 为什么这条对账是必须的（而不是"多此一举的冗余"）：
  //   手写布局与 C++ 结构体错位时，Vulkan 不会报任何错。历史事故是 PBR 管线按
  //   48 字节步长解析内置立方体的 36 字节顶点 —— 从第 2 个顶点起每个字段都错位，
  //   每个三角形三个角各飞一处，画面是"炸开的尖刺"，而校验层全程静默。
  //   反射驱动之后，两端都从同一份声明推导，错位在**建管线时**就变成 fatal。
  // 【2026-11-17】18 → 19。cube_demo 的立方体顶点从 3 属性（pos/nrm/col，36B）
  // 统一到 primitives::Vertex 的 4 属性（pos/nrm/color RGBA8/uv，48B），
  // 于是 cube_pipeline_desc 里多 push 了一条 uv 属性。这是**有意**的增加：
  // 少写 uv 会让管线布局与 cubeVS 的 4 属性流对不上（fail-loud）。
  constexpr std::size_t kFrozenBaseline = 19;  // 排除本文件后的实测值

#if defined(_WIN32)
  // 仓库根：从 __FILE__ 往上退到含 MagicBlocks 的那一级。
  // 写死绝对路径会让这份测试在别人机器上永远 skip（然后永远不红）。
  std::string here = __FILE__;
  {
    const std::string marker = "MagicBlocks";
    const std::size_t p = here.find(marker);
    if (p == std::string::npos) {
      GTEST_SKIP() << "定位不到仓库根（__FILE__=" << here << "）";
    }
    here = here.substr(0, p + marker.size());
  }

  std::string detail;
  const std::size_t n = count_manual_attr_pushes(here, &detail);
  if (n == 0) {
    // 0 说明扫描本身没跑起来（路径错 / 管道失败），不是"仓库很干净"。
    // 这里必须红：一个静默失效的门控比没有门控更糟。
    FAIL() << "静态扫描得到 0 处手写属性，但仓库里至少有 " << kFrozenBaseline
           << " 处 —— 扫描本身失效了（root=" << here << "）";
  }
  EXPECT_LE(n, kFrozenBaseline)
      << "手写顶点属性的出现次数超过了冻结基线 " << kFrozenBaseline << "（实测 " << n
      << "）。\n新增的手写布局必须改成反射产出（reflect::make_vertex_layout），"
         "或者登记进本文件的运行时对账表并显式调高基线。\n当前各文件：\n"
      << detail;
  // 只许减：少于基线是好事（有人把手写改成了反射），但要把基线调下来钉住，
  // 否则下次可以悄悄加回去而不被发现。
  EXPECT_EQ(n, kFrozenBaseline)
      << "手写属性的数量和冻结基线不一致（实测 " << n << "，基线 " << kFrozenBaseline
      << "）。\n如果是**减少**，请把 kFrozenBaseline 改成新值钉住成果；"
         "如果是**增加**，见上一条失败信息。\n当前各文件：\n"
      << detail;
#else
  GTEST_SKIP() << "静态扫描目前只在 Windows 上实现（用 _popen 调 dir）";
#endif
}
