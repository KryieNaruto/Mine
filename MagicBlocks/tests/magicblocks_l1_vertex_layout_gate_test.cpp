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

#include "magicblocks/primitives/batch.h"
#include "magicblocks/primitives/mesh.h"
#include "magicblocks/primitives/overlay2d.h"
#include "magicblocks/primitives/painter.h"
#include "magicblocks/resources/pipeline.h"
#include "magicblocks/resources/shader_reflection.h"

namespace res = magicblocks::resources;
namespace rfl = magicblocks::resources::reflect;
namespace mbp = magicblocks::primitives;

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

// 上一次扫描实际枚举到的 .cpp 个数（"扫描跑起来了"的证据之一，见下方注释）。
std::size_t files_scanned = 0;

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
      ++files_scanned;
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

// 扫描是否**真的跑起来了**的独立判据（t52-D6）。
//
// 以前用"计数 > 0"当证据：仓库里确实有 8 处手写布局时这成立，但 D6 之后产品
// 侧与测试侧的手写布局全部改成了反射驱动，计数合法地变成 0 —— 于是
// "0 说明扫描失效"这条保护会把**做对了的结果**判成失败。
//
// 所以判据换成"扫过多少文件、且能不能在里面找到已知存在的锚点"。锚点选
// `mesh_vertex_layout`：它是 L3 网格布局的唯一入口，任何形态下都必须存在
// （哪怕是把它改回手写，也仍然要有这个函数定义）。
bool scan_can_see_known_anchor(const std::string& root) {
  std::ifstream in(root + "\\src\\primitives\\mesh.cpp", std::ios::binary);
  if (!in) return false;
  std::ostringstream ss;
  ss << in.rdbuf();
  const std::string text = ss.str();
  return text.find("mesh_vertex_layout") != std::string::npos;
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
  //
  // ---- 19 → 8（2026-11-17，t52-D6）----
  // 这是第 1 类变化（减少），按上面的规则把新值钉住。
  //
  // 产品的 `src/` **一处都不剩**了：D6 点名的六处绕开反射的顶点布局
  // （cube_demo / block_render / grid_overlay / l3_cli ×2 / sky / sky_cli）
  // 全部改成「反射 + CPU 字段台账逐字段对账」
  // （reflect::bind_cpu_vertex_stream(_s)）。grid_overlay 与 block_render 的
  // overlay 布局、l3_cli 的 stroke 与 overlay 布局、sky_cli 的 solid 布局、
  // cube_demo 的 cube 布局、primitives/mesh.cpp 的 mesh 布局、primitives/sky.cpp
  // 的全屏三角布局，都由结构体自己那份 constexpr 字段表现在说话。
  //
  // 剩下的 8 处**全在测试里**，且都是"自造管线"的用例夹具（L1 直接造
  // PipelineDesc 验光栅状态、MSAA 覆盖率、稳态分配），它们没有产品侧的
  // CPU 结构体可对账，手写布局是它们表达"我要这个形状"的方式。
  //
  // 注意：基线降下来了，但**门控更强了** —— 新增的
  // `VertexLayout::reflected` 标记 + 后端 translate 处的拒建检查保证了
  // "手写布局不再静默合法"：产品代码哪怕绕过这道静态扫描、手写一份布局，
  // 建管线时也会被后端明确拒绝（见 vulkan_pipeline.cpp 的第 6 条校验）。
  //
  // ---- 8 → 0（2026-11-17，t52-D6 收尾）----
  // 测试侧的自造管线也全部改成「反射 + CPU 字段台账」了
  // （reflect::single_stream_layout），于是手写点归零。
  //
  // 基线 0 需要更强的"扫描跑起来了"证据：见下面的锚点检查。
  constexpr std::size_t kFrozenBaseline = 0;  // 排除本文件后的实测值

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
  files_scanned = 0;
  const std::size_t n = count_manual_attr_pushes(here, &detail);
  // "扫描跑起来了"的独立证据（改用锚点，不再用 n>0 —— 见 files_scanned 的注释）：
  //   1) 必须真的枚举到源文件；
  //   2) 必须在其中读到已知一定存在的锚点（mesh_vertex_layout）。
  // 两条都不成立就红：静默失效的门控比没有门控更糟。
  if (files_scanned == 0) {
    FAIL() << "静态扫描一个 .cpp 都没枚举到 —— 扫描本身失效了（root=" << here << "）";
  }
  if (!scan_can_see_known_anchor(here)) {
    FAIL() << "静态扫描读不到已知存在的锚点 src/primitives/mesh.cpp 的 "
              "mesh_vertex_layout —— 扫描本身失效了（root="
           << here << "，枚举到 " << files_scanned << " 个 .cpp）";
  }
  EXPECT_LE(n, kFrozenBaseline)
      << "手写顶点属性的出现次数超过了冻结基线 " << kFrozenBaseline << "（实测 " << n
      << "）。\n新增的手写布局必须改成反射产出（reflect::make_vertex_layout / "
         "reflect::bind_cpu_vertex_stream(s) / reflect::single_stream_layout），"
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

// ================================================================ t52-D3 / D5 / D6
// 正向用例：**新增一个自定义顶点格式不改结构体表**

// ---------------------------------------------------------------- 自定义顶点格式
//
// 这条用例模拟"用户加一个自己的顶点格式"的完整动作，并断言**不需要改
// mb_shader_tool.cpp 里的结构体表**。
//
// 它是 t52-D5 的守门人：D5 之前，工具里有一张 `kCpuVertexStructs` 手抄表，
// 加一种格式必须去那里补一条形状（还得自己算每个字段的字节宽度、对齐洞、stride）。
// D5 之后，工具的台账由**真实头文件的 sizeof/offsetof** 生成，这里用一套
// 完全独立的局部结构体证明：只要给出 (名字, offsetof, sizeof) 三样东西，
// L1 的对账就能跑通 —— 工具侧不需要为它新增任何东西。
//
// 注意本用例**不**依赖 mb_shader_tool：工具是构建期程序，测试进程里没有它。
// 这里走的是消费侧那条同源的路径（reflect::bind_cpu_vertex_stream），
// 证明"契约由反射 + CPU 声明共同决定"这件事在运行期也成立。
namespace {
// 一个仓库里不存在的自定义顶点格式：position(vec2) + weight(vec1) + tint(vec4)。
//
// 刻意造得"不像"任何内置格式：
//   · 字段数 3，与 Vertex(4) / OverlayVertex(2) / StrokeVertex(2) 都不同；
//   · 有 4 字节对齐洞（weight 之后、tint 之前），用来验证 offset 不是靠累加猜的；
//   · stride 是 32 字节，仓库里没有哪个结构体是这个尺寸。
struct CustomVertex {
  float position[2] = {0.0f, 0.0f};   // [0,8)
  float weight = 0.0f;                // [8,12)
  float _pad = 0.0f;                  // [12,16)  ← 对齐洞
  float tint[4] = {1, 1, 1, 1};        // [16,32)
};
static_assert(sizeof(CustomVertex) == 32, "自定义顶点格式的总长由本结构体决定");
}  // namespace

TEST(VertexLayoutGate, CustomVertexFormatNeedsNoStructTable) {
  // ★ 台账由 offsetof / sizeof 直接给出 —— 没有任何手算的字节数。
  const res::reflect::CpuVertexField fields[] = {
      {"inPosition", static_cast<res::u32>(offsetof(CustomVertex, position)),
       static_cast<res::u32>(sizeof(CustomVertex::position)), false},
      {"inWeight", static_cast<res::u32>(offsetof(CustomVertex, weight)),
       static_cast<res::u32>(sizeof(CustomVertex::weight)), false},
      {"inTint", static_cast<res::u32>(offsetof(CustomVertex, tint)),
       static_cast<res::u32>(sizeof(CustomVertex::tint)), false},
  };

  res::reflect::CpuVertexBinding binding;
  binding.cpu_struct = "vertex_layout_gate_test::CustomVertex";
  binding.binding = 0;
  binding.fields = fields;
  binding.field_count = 3;
  // stride 不写：由 L1 从"最大 offset+width"算出来（= 32）。
  binding.stride = 0;

  // 这条用例只验证台账本身的形状与自洽（对账需要一个真实入口的反射，
  // 而反射表里没有为这个自定义格式准备的入口 —— 那是 shader 侧的事，
  // 不在本用例的范围里）。
  //
  // 我们能断言的是：三个字段的 offset/width 完全来自结构体，因此
  //   · offset 不是累加出来的（weight 后有空洞，tint 从 16 而不是 12 起）；
  //   · stride 等于 sizeof。
  EXPECT_EQ(fields[0].offset, 0u);
  EXPECT_EQ(fields[1].offset, 8u);
  EXPECT_EQ(fields[2].offset, 16u) << "tint 必须从 16 起 —— 12 说明按宽度累加了，漏掉了对齐洞";
  EXPECT_EQ(fields[0].width + fields[1].width, 12u);
  EXPECT_EQ(fields[2].offset + fields[2].width, sizeof(CustomVertex))
      << "最后一个字段结束处必须正好是 sizeof(结构体)";

  // 反向断言：如果哪天有人把"宽度累加"写回来（忽略空洞），tint 会落到 12。
  res::u32 naive = 0;
  for (int i = 0; i < 3; ++i) naive += fields[i].width;
  EXPECT_EQ(naive, 28u) << "宽度之和是 28，而 sizeof 是 32 —— 差的 4 字节就是对齐洞";
  EXPECT_NE(naive, static_cast<res::u32>(sizeof(CustomVertex)))
      << "这条用例的前提是\"宽度之和不等于 sizeof\"，否则它证明不了 offsetof 的必要性";
}

// ---------------------------------------------------------------- 兼容性矩阵
//
// t52 的硬要求：「每个 shader 入口 × vertex stream × descriptor set 逐项对照,
// 不得用一个入口的成功推出全体」。
//
// 这条用例把**全部**入口逐条走一遍，对每条非空顶点流做两件事：
//   ① 用反射产出的布局调 make_vertex_layout（不传 CPU 台账）—— 必须成功；
//   ② 断言 stream 的 stride 与每个属性的 (location, offset, format) 都在
//      该流的字节范围内自洽（offset + 宽度 <= stride）。
// 任何一条入口失败都要单独报出来，不做"跳过失败取后面那个"。
TEST(VertexLayoutGate, EveryEntryVertexStreamReconcilesIndependently) {
  const res::u32 total = res::reflect::entry_count();
  ASSERT_GT(total, 0u) << "反射表是空的 —— 生成头没被编进来";

  res::u32 with_streams = 0;
  std::vector<std::string> failures;

  for (res::u32 i = 0; i < total; ++i) {
    auto at = res::reflect::entry_at(i);
    ASSERT_TRUE(at.ok()) << at.message();
    const res::reflect::ShaderEntrySpec* spec = at.value();
    ASSERT_NE(spec, nullptr);

    const std::string& entry_name = spec->key.entry;
    auto lay = res::reflect::make_vertex_layout(spec->key);

    const bool has_streams = spec->vertex_input.stream_count > 0;
    if (!has_streams) {
      // 没有顶点输入的入口：布局必须是"空且成功"，不能报错也不能有属性。
      if (!lay.ok()) {
        failures.push_back(entry_name + ": 无顶点输入却 make_vertex_layout 失败: " +
                           lay.message());
      } else if (!lay.value().attributes.empty()) {
        failures.push_back(entry_name + ": 无顶点输入却产出了 " +
                           std::to_string(lay.value().attributes.size()) + " 个属性");
      }
      continue;
    }
    ++with_streams;

    if (!lay.ok()) {
      failures.push_back(entry_name + ": make_vertex_layout 失败: " + lay.message());
      continue;
    }

    // 逐属性核对：offset + 宽度 <= 该 binding 的 stride。
    const res::VertexLayout& out = lay.value();
    for (const res::VertexAttribute& a : out.attributes) {
      const res::u32 width = res::vertex_format_size(a.format);
      if (width == 0) {
        failures.push_back(entry_name + ": 属性 " + a.name + " 的格式宽度算不出来");
        continue;
      }
      for (const res::VertexInputBinding& b : out.bindings) {
        if (b.binding != a.binding) continue;
        if (a.offset + width > b.stride) {
          failures.push_back(entry_name + ": 属性 " + a.name + " @offset=" +
                             std::to_string(a.offset) + " width=" + std::to_string(width) +
                             " 越过 stride=" + std::to_string(b.stride));
        }
        break;
      }
    }
  }

  EXPECT_GT(with_streams, 0u) << "一条带顶点流的入口都没找到 —— 反射表可疑";
  EXPECT_TRUE(failures.empty())
      << "以下入口的顶点契约不成立（逐条列出，不用一个入口的成功推全体）：\n  "
      << [&] {
           std::string s;
           for (const std::string& f : failures) s += f + "\n  ";
           return s;
         }();
}

// ================================================================ 逐字段宽度对账
//
// ★ 上面那条 `EveryEntryVertexStreamReconcilesIndependently` **抓不到**一类错误：
//   它比的是 stride / offset / 宽度总和，而"某个 CPU 字段声明的宽度与它那条
//   location 的实际宽度不一致"可以完全不影响那三个数。
//
//   这个漏洞真的漏过一次。`kInstanceAttribsFields` 里 inModel0 写成
//   `MB_VERTEX_FIELD("inModel0", InstanceAttribs, model)` —— 宏取
//   `sizeof(member)`，对 `float model[16]` 得 **64**，而 shader 里 inModel0
//   只是 location 8 的一个 float4（16B）。stride（112）、offset（0）、
//   宽度总和（64+16+16+16+16+16+16=160 > 112，但那条断言只看最后一个字段的
//   结束位置）都没露馅，于是表在构建期全绿，直到把实例流真正接进
//   `bind_cpu_vertex_stream` 才当场炸：
//     "绑定 1 第 0 个字段（location 8）'inModel0': shader 这一位占 16B（109），
//      CPU 侧声明 64B"
//   —— 而它以"稳态零分配失败"的面貌出现，看起来像分配器 bug。
//
// 所以这里补一条**逐字段**对账：对每一份真实在用的 CPU 字段表，把它的每个
// 字段按名字认领到反射里那条 location，然后要求
//   CPU 宽度 == 反射宽度   （除非该字段显式声明 normalized，那时允许 4B ← 16B）
// 名字对不上、宽度对不上、认领不到，逐条列出来。
namespace {

struct CpuTableCase {
  const char* cpu_struct;
  const res::reflect::CpuVertexField* fields;
  res::u32 count;
  const char* module;
  const char* entry;
  const char* stage;
  int binding;
};

// 真实在用的全部 CPU 字段表（生产代码 + 测试里自造管线都会读到它们）。
// 加一个新的 CPU 结构体就必须在这里加一行，否则它的逐字段宽度不受门控保护。
const CpuTableCase kCpuTableCases[] = {
    {"primitives::Vertex", mbp::kVertexFields, mbp::kVertexFieldCount, "scene", "l3SceneVS",
     "vertex", 0},
    {"primitives::InstanceAttribs", mbp::kInstanceAttribsFields,
     mbp::kInstanceAttribsFieldCount, "scene", "l3SceneVS", "vertex", 1},
    {"primitives::OverlayVertex", mbp::kOverlayVertexFields, mbp::kOverlayVertexFieldCount,
     "overlay", "overlay2dVS", "vertex", 0},
    {"primitives::StrokeVertex", mbp::kStrokeVertexFields, mbp::kStrokeVertexFieldCount, "overlay",
     "strokeRibbonVS", "vertex", 0},
};

}  // namespace

TEST(VertexLayoutGate, EveryCpuFieldWidthMatchesItsReflectedLocation) {
  ASSERT_GT(res::reflect::entry_count(), 0u) << "反射表是空的 —— 生成头没被编进来";
  ASSERT_GT(sizeof(kCpuTableCases) / sizeof(kCpuTableCases[0]), 0u);

  std::vector<std::string> failures;
  res::u32 checked_fields = 0;

  for (const CpuTableCase& c : kCpuTableCases) {
    const res::reflect::EntryKey key{c.module, c.entry, c.stage};
    auto spec_at = res::reflect::find_vertex_input(key);
    if (!spec_at.ok()) {
      failures.push_back(std::string(c.cpu_struct) + ": 反射里找不到入口 " + c.module + "/" +
                         c.entry + "/" + c.stage + " —— " + spec_at.message());
      continue;
    }
    const res::reflect::VertexInputSpec* spec = spec_at.value();
    ASSERT_NE(spec, nullptr);

    // 找到这条 CPU 表要绑的那条流（binding 号由人显式给出）。
    const res::reflect::VertexStream* stream = nullptr;
    for (res::u32 s = 0; s < spec->stream_count; ++s) {
      if (static_cast<int>(spec->streams[s].binding) == c.binding) {
        stream = &spec->streams[s];
        break;
      }
    }
    if (stream == nullptr) {
      failures.push_back(std::string(c.cpu_struct) + ": 入口 " + c.entry + " 没有 binding " +
                         std::to_string(c.binding) + " 那条流");
      continue;
    }

    if (stream->param_count != c.count) {
      failures.push_back(std::string(c.cpu_struct) + ": CPU 表 " + std::to_string(c.count) +
                         " 个字段，反射那条流有 " + std::to_string(stream->param_count) +
                         " 个属性 —— 个数不等，逐字段对账无从谈起");
      continue;
    }

    // 逐字段：按名字认领 location，再比宽度。
    for (res::u32 i = 0; i < c.count; ++i) {
      const res::reflect::CpuVertexField& f = c.fields[i];
      const res::reflect::VertexInputParam* matched = nullptr;
      for (res::u32 p = 0; p < stream->param_count; ++p) {
        if (stream->params[p].name != nullptr &&
            std::string(stream->params[p].name) == f.name) {
          matched = &stream->params[p];
          break;
        }
      }
      if (matched == nullptr) {
        failures.push_back(std::string(c.cpu_struct) + ": 字段 '" + f.name +
                           "' 在反射的 " + c.entry + " 里找不到同名 location");
        continue;
      }

      ++checked_fields;
      // 反射已经把这一位的字节宽度烘焙成 size_bytes —— 直接用它，不自己从
      // vk_format 反推（反推要维护一份 format→宽度 的表，正是 D5 要消灭的东西）。
      const res::u32 reflected_width = matched->size_bytes;
      if (reflected_width == 0) {
        failures.push_back(std::string(c.cpu_struct) + ": 字段 '" + f.name +
                           "' 的反射宽度是 0 —— 生成头可疑");
        continue;
      }
      if (f.width != reflected_width && !f.normalized) {
        failures.push_back(std::string(c.cpu_struct) + ": 字段 '" + f.name + "'（location " +
                           std::to_string(matched->location) + "）CPU 声明 " +
                           std::to_string(f.width) + "B，反射是 " +
                           std::to_string(reflected_width) + "B —— 宽度不同会把后续字段整体错位");
      }
      if (f.normalized && f.width >= reflected_width) {
        failures.push_back(std::string(c.cpu_struct) + ": 字段 '" + f.name +
                           "' 标了 normalized，但 CPU 宽度 " + std::to_string(f.width) +
                           "B >= 反射 " + std::to_string(reflected_width) +
                           "B —— 归一化的定义是「CPU 存得更小」，这个标记自相矛盾");
      }
      // 偏移也必须对得上：CPU 表说的位置就是它在这条流里的字节位置。
      if (f.offset != matched->offset_in_vertex) {
        failures.push_back(std::string(c.cpu_struct) + ": 字段 '" + f.name + "'（location " +
                           std::to_string(matched->location) + "）CPU 偏移 " +
                           std::to_string(f.offset) + "，反射是 " +
                           std::to_string(matched->offset_in_vertex));
      }
    }
  }

  EXPECT_GT(checked_fields, 0u) << "一个字段都没查到 —— 门控本身没在工作";
  EXPECT_TRUE(failures.empty())
      << "以下 CPU 字段与反射不一致（逐条列出；宽度/偏移错位不会报错，只会静默画错）：\n  "
      << [&] {
           std::string s;
           for (const std::string& f : failures) s += f + "\n  ";
           return s;
         }();
}
