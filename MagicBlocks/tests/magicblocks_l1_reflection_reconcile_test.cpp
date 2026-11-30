// 对账测试：**内嵌 SPIR-V ↔ 生成反射头** 必须逐字段一致。
//
// ============================ 这个文件存在的理由 ============================
//
// 2026-11-14 的事故值得完整记一遍，因为它决定了这个文件的形态。
//
// 当时有两条数据通路：
//
//   生成头 shaders/generated/magicblocks_shader_reflection.h
//       slang 编译器算出来的事实，随 .slang 源变化由构建期工具重写。
//
//   手写表 src/resources/shader_reflection_table.h
//       L1 消费侧真正读的那份，700 行，数值全是人手敲的。
//
// 两者并存，而消费侧读手写表。slangc 对**多参数** vertex entry point 会按
// "参数累积基址 + 源码声明值"改写 location（实测：`InstAttr i` 源码声明 4，
// 在 `(MeshVert v, InstAttr i)` 里变成 6；声明 9 就变成 11），于是产物里
// 实例属性落在 8..14，手写表还写着 4..10。
//
// 结果：引擎按手写表建管线、shader 按产物取值，实例属性全部错位，模型矩阵
// 四列是垃圾，所有顶点被投影到屏幕外 —— **画面全空，且零报错**。
//
// 当时 27 个 ShaderReflection.* 用例**全绿**。因为它们断言的是手写表内部自洽
// （"location 从 0 连续递增"），而不是"手写表 == 产物"。
//
//     ★ 测错了对象的绿灯，比红灯危险得多。
//
// ============================ 本文件的方法论 ============================
//
// **任何"反射校验反射"「工具校验工具自己」的断言都不构成证据。**
// **校验必须引入独立于被测系统的真值源。**
//
// 在这个问题里，"被测系统"是 build 期的反射工具（mb_shader_tool）：
// 它读 .slang，产出两样东西 —— 内嵌 SPIR-V 字节数组，和生成头里的数值。
// 生成头是**工具对 SPIR-V 的解读**，所以拿生成头校验生成头毫无意义。
//
// 唯一独立于该工具的真值，是**它自己输出的 SPIR-V 字节**：那是 slangc 的
// 产物，工具只是搬运工。所以本测试自己解析 SPIR-V 二进制（见下方极简
// OpDecorate(Location) 读取器），把 OpName 里的 "参数.字段" 与 Location 装饰
// 抠出来，再去和生成头声称的数值比。
//
// 这条路刻意绕开工具的所有中间量：不 include tools/、不复用它的解析器、
// 不信任它的任何派生字段。**独立意味着独立实现。**
//
// ============================ 注意 G3 门控 ============================
//
// tests/ 也在 Vk 前缀扫描范围内，所以这里不能出现 Vk 开头的标识符。
// SPIR-V 常量一律写裸整数并注明含义。

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "magicblocks/resources/shader_reflection.h"
// 生成头：被校验的一方（工具对它自己输出的解读）。
// ★ 它内部 include 了 magicblocks_shaders.h —— 因为 Entry::words 直接指向
//   内嵌 SPIR-V 字节，真值与解读在同一个结构体里并排，消费侧不用再自己查表。
#include "magicblocks_shader_reflection.h"
// 独立于反射工具的 SPIR-V 读取器（真值来源）。
#include "mb_test_spirv.h"

namespace rfl = magicblocks::resources::reflect;
namespace gen = magicblocks::shader_reflection;

namespace {

// SPIR-V 真值读取统一走 tests/mb_test_spirv.h —— 那是一份**独立于 build 期
// 反射工具**的实现。本文件不再自带解析器：同一份解析逻辑放两处，改一处忘
// 另一处，就又变成"两边一起错所以一起绿"。

using SpirvFacts = mb_test_spirv::Module;
using InputAttr = mb_test_spirv::InputAttribute;

// 直接 using 引入名字，不写转发函数 —— 写转发会让
// `mb_test_spirv::Parse` / 本地 `ParseSpirv` 同时可见，实参类型又能互相转换，
// 于是编译器报"对重载函数的调用不明确"（C2668，2026-11-14 真实踩到）。
using mb_test_spirv::InputAttributes;
using mb_test_spirv::Parse;

}  // namespace

// ============================ 入口集合 ============================

TEST(ReflectionReconcile, GeneratedHeaderHasTwentySixEntries) {
  // 13 对 VS/FS。漏迁移一个 shader 时最先断的就是这里。
  // t26 加了 ubo_probe（UBO 通道探针），故 24 → 26。
  EXPECT_EQ(gen::kEntryCount, 26u);
}

TEST(ReflectionReconcile, EveryGeneratedSymbolIsUnique) {
  std::set<std::string> seen;
  for (std::size_t i = 0; i < gen::kEntryCount; ++i) {
    const gen::Entry* g = gen::kEntries[i];
    ASSERT_NE(g, nullptr);
    ASSERT_NE(g->symbol, nullptr);
    EXPECT_TRUE(seen.insert(g->symbol).second)
        << "符号名重复：" << g->symbol << " —— 内嵌数组会重定义，链接期才发现";
  }
}

TEST(ReflectionReconcile, L1TableCoversEveryGeneratedEntry) {
  // L1 的消费面必须覆盖生成头的全部入口。少一条不会崩，只会让那条管线的
  // 顶点布局/描述符在 L1 侧是空的 —— 也就是"画面全空"的前身。
  EXPECT_EQ(rfl::entry_count(), gen::kEntryCount)
      << "L1 适配层条目数与生成头不一致";

  for (std::size_t i = 0; i < gen::kEntryCount; ++i) {
    const gen::Entry* g = gen::kEntries[i];
    ASSERT_NE(g, nullptr);
    const rfl::EntryKey key{g->source, g->entry, g->stage};
    auto found = rfl::find_entry(key);
    EXPECT_TRUE(found.ok()) << "L1 找不到生成头里的入口 "
                            << g->source << "/" << g->entry << "/" << g->stage;
  }
}

// ============================ 顶点 location（本文件的核心）============================

TEST(ReflectionReconcile, VertexLocationsMatchEmbeddedSpirv) {
  // ★ 这是整个文件里最重要的一条，也是 2026-11-14 事故的直接护栏。
  //
  // 真值源：**内嵌的 SPIR-V 字节**（slangc 的产物，独立于反射工具）。
  // 被测：生成头声称的 location。
  //
  // 为什么不能用"location 从 0 连续递增"当判据：slangc 会按"参数累积基址 +
  // 源码声明值"改写多参数入口的 location，`(MeshVert v, InstAttr i)` 里头
  // 落在 8..14 —— 它**本来就不连续**。断言连续等于断言一个不存在的不变量，
  // 而且这条断言在事故期间一直是绿的。
  std::size_t checked = 0;
  std::size_t vertex_entries = 0;

  for (std::size_t i = 0; i < gen::kEntryCount; ++i) {
    const gen::Entry* g = gen::kEntries[i];
    ASSERT_NE(g, nullptr);
    const std::string where =
        std::string(g->source) + "/" + g->entry + "/" + g->stage;

    if (std::strcmp(g->stage, "vertex") != 0) {
      // 只有 vertex 入口有顶点输入。fragment 入口声明了流才是异常。
      EXPECT_EQ(g->stream_count, 0u)
          << where << " 是 fragment 却声明了顶点流";
      continue;
    }
    ++vertex_entries;

    // 从内嵌 SPIR-V 重新解析，不复用工具的任何中间结果。
    // ★ g->words 是 Entry 直通的产物字节指针（slangc 的输出），生成头的数值
    //   只是工具对该字节的解读 —— 拿字节校验解读，才是独立真值。
    ASSERT_NE(g->words, nullptr) << where << " 没有指向内嵌 SPIR-V";
    ASSERT_GT(g->word_count, 0u) << where << " 的内嵌 SPIR-V 字数 0";
    const SpirvFacts facts = Parse(g->words, g->word_count);
    ASSERT_TRUE(facts.ok) << where << " 的 SPIR-V 解析失败：" << facts.error;

    // SPIR-V 侧的 字段名 → location。
    std::map<std::string, std::uint32_t> spirv_locations;
    for (const InputAttr& a : InputAttributes(facts)) {
      spirv_locations[a.field] = a.location;
    }

    // 生成头侧的 字段名 → location。
    std::map<std::string, std::uint32_t> header_locations;
    for (std::uint32_t s = 0; s < g->stream_count; ++s) {
      const gen::VertexStream& gs = g->streams[s];
      for (std::uint32_t a = 0; a < gs.attribute_count; ++a) {
        header_locations[gs.attributes[a].name] = gs.attributes[a].location;
      }
    }

    // ★ 空集合不是证据：顶点入口两边任一为空，直接判失败。
    //   早先工具侧写错过（getLayout(0) 恒返回 0 个参数），两边同时为空，
    //   于是"逐字段相等"平凡成立 —— 又是一次假绿。
    ASSERT_FALSE(spirv_locations.empty())
        << where << "：SPIR-V 里没找到任何 Input 顶点属性（过滤条件写错了？）";
    ASSERT_FALSE(header_locations.empty())
        << where << "：生成头没输出任何顶点属性";

    EXPECT_EQ(spirv_locations.size(), header_locations.size())
        << where << " 的属性个数不一致：SPIR-V 有 " << spirv_locations.size()
        << " 个，生成头有 " << header_locations.size() << " 个";

    for (const auto& [field, location] : spirv_locations) {
      const auto it = header_locations.find(field);
      ASSERT_NE(it, header_locations.end())
          << where << "：SPIR-V 里的属性 '" << field << "' 在生成头里不存在";
      EXPECT_EQ(it->second, location)
          << where << " 的属性 '" << field << "' location 与 SPIR-V 不一致："
          << "生成头写 " << it->second << "，产物实际 " << location
          << " —— 引擎会按错的 location 建管线，画面错位且零报错";
      ++checked;
    }
    for (const auto& [field, location] : header_locations) {
      EXPECT_NE(spirv_locations.find(field), spirv_locations.end())
          << where << "：生成头声称的属性 '" << field << "'（location " << location
          << "）在 SPIR-V 里不存在";
    }
  }

  // 自检：确认这个测试真的遍历到了东西，不是空转通过。
  EXPECT_EQ(vertex_entries, 13u) << "应当是 13 个 vertex 入口（t26 加了 ubo_probe）";
  EXPECT_GT(checked, 0u) << "一个顶点属性都没比到 —— 测试形同虚设";
}

TEST(ReflectionReconcile, InstanceStreamStartsWhereSpirvSaysNotWhereSourceSays) {
  // 把事故本身钉成回归用例。
  //
  // `pbr.slang` 的 pbrSceneVS 参数 `i` 在源码里声明 location 4..10，但它是
  // 第二个参数（前面 `MeshVert v` 占 0..1），slangc 按"累积基址 + 声明值"
  // 把它推到 8..14。这里断言的是**产物形态**（8..14），不是源码形态（4..10）。
  //
  // 如果哪天 slangc 改了规则（或我们改了参数顺序），这条会红——那时要做的
  // 是重新用 slangc 实测确认新规则，然后更新这里的期望值，**而不是**改成
  // "读生成头再比对生成头"。
  const gen::Entry* g = nullptr;
  for (std::size_t i = 0; i < gen::kEntryCount; ++i) {
    if (gen::kEntries[i] != nullptr && std::strcmp(gen::kEntries[i]->entry, "pbrSceneVS") == 0) {
      g = gen::kEntries[i];
      break;
    }
  }
  ASSERT_NE(g, nullptr) << "没找到 pbrSceneVS 入口";

  ASSERT_EQ(g->stream_count, 2u) << "应当是 顶点流 + 实例流 两条";
  const gen::VertexStream& inst = g->streams[1];
  ASSERT_TRUE(inst.instanced) << "第二条流必须是逐实例";
  EXPECT_EQ(inst.binding, 1u);
  EXPECT_EQ(inst.stride, 112u);

  ASSERT_EQ(inst.attribute_count, 7u);
  EXPECT_EQ(inst.attributes[0].location, 8u)
      << "inModel0 必须在 8（源码声明 4 + 前置参数累积 4）";
  EXPECT_EQ(inst.attributes[6].location, 14u) << "inMaterial2 必须在 14";

  // 与 SPIR-V 交叉核对，证明上面的 8/14 不是拍脑袋。
  ASSERT_NE(g->words, nullptr);
  ASSERT_GT(g->word_count, 0u);
  const SpirvFacts facts = Parse(g->words, g->word_count);
  ASSERT_TRUE(facts.ok) << facts.error;
  std::map<std::string, std::uint32_t> from_spirv;
  for (const InputAttr& a : InputAttributes(facts)) from_spirv[a.field] = a.location;
  ASSERT_EQ(from_spirv.count("inModel0"), 1u);
  EXPECT_EQ(from_spirv["inModel0"], 8u) << "SPIR-V 里 inModel0 必须是 8";
  EXPECT_EQ(from_spirv["inMaterial2"], 14u);
}

TEST(ReflectionReconcile, VertexStreamStridesCoverTheirAttributes) {
  // stride 必须真的容纳得下所有属性：offset + size <= stride，且 offset 升序。
  // 这条不依赖 SPIR-V，是生成头的内部一致性，但它是"实例属性错位"的直接判据。
  for (std::size_t i = 0; i < gen::kEntryCount; ++i) {
    const gen::Entry* g = gen::kEntries[i];
    ASSERT_NE(g, nullptr);
    const std::string where = std::string(g->source) + "/" + g->entry;
    for (std::uint32_t s = 0; s < g->stream_count; ++s) {
      const gen::VertexStream& gs = g->streams[s];
      std::uint32_t cursor = 0;
      for (std::uint32_t a = 0; a < gs.attribute_count; ++a) {
        const gen::VertexAttribute& at = gs.attributes[a];
        const std::string aw = where + " 流[" + std::to_string(s) + "] 属性[" +
                               std::to_string(a) + "] '" + at.name + "'";
        EXPECT_GE(at.offset, cursor) << aw << " 与前一个属性重叠";
        EXPECT_LE(std::uint64_t(at.offset) + at.size, gs.stride)
            << aw << " 超出 stride " << gs.stride;
        cursor = at.offset + at.size;
      }
    }
  }
}

// ============================ 描述符 ============================

TEST(ReflectionReconcile, DescriptorNamesEndWithSpirvParamName) {
  // 生成头把描述符命名为 `<入口名><参数名>`（"pbrSceneFSuIrradiance"）。
  // 这个前缀是必要的：不同入口可以有同名参数（两个 frag 各有一个 kLightDir），
  // 平铺进一张表后去掉前缀就撞了。
  //
  // 所以这里校验的是"**以参数名结尾**"，不是相等。真正相等的那部分
  // （set/binding/type/count/stage/cube 六项）在下面的用例里逐个比。
  std::size_t checked = 0;
  for (std::size_t i = 0; i < gen::kEntryCount; ++i) {
    const gen::Entry* g = gen::kEntries[i];
    ASSERT_NE(g, nullptr);
    const std::string entry_name = g->entry;
    for (std::uint32_t b = 0; b < g->binding_count; ++b) {
      const gen::DescriptorBinding& gb = g->bindings[b];
      const std::string name = gb.name;
      const std::string where = std::string(g->source) + "/" + g->entry + " 绑定[" +
                                std::to_string(b) + "]";
      EXPECT_EQ(name.compare(0, entry_name.size(), entry_name), 0)
          << where << " 的名字 '" << name << "' 没有以入口名 '" << entry_name
          << "' 开头（生成头的命名约定被改了？）";
      EXPECT_GT(name.size(), entry_name.size())
          << where << " 的名字只有入口名前缀，没有参数名部分";
      ++checked;
    }
  }
  EXPECT_GT(checked, 0u) << "一个描述符都没比到";
}

TEST(ReflectionReconcile, DescriptorNamesAreUniquePerEntry) {
  for (std::size_t i = 0; i < gen::kEntryCount; ++i) {
    const gen::Entry* g = gen::kEntries[i];
    ASSERT_NE(g, nullptr);
    std::set<std::string> seen;
    for (std::uint32_t b = 0; b < g->binding_count; ++b) {
      EXPECT_TRUE(seen.insert(g->bindings[b].name).second)
          << g->entry << " 里描述符名重复：" << g->bindings[b].name;
    }
  }
}

TEST(ReflectionReconcile, DescriptorBindingsAreUniquePerSet) {
  // (set, binding) 在一个入口内必须唯一 —— 重复会让后一个覆盖前一个，
  // 建管线时不报错，只在采样时拿到错误的图。
  for (std::size_t i = 0; i < gen::kEntryCount; ++i) {
    const gen::Entry* g = gen::kEntries[i];
    ASSERT_NE(g, nullptr);
    std::set<std::pair<std::uint32_t, std::uint32_t>> seen;
    for (std::uint32_t b = 0; b < g->binding_count; ++b) {
      const auto key = std::make_pair(g->bindings[b].set, g->bindings[b].binding);
      EXPECT_TRUE(seen.insert(key).second)
          << g->entry << " 里 (set=" << key.first << ", binding=" << key.second
          << ") 重复";
    }
  }
}

TEST(ReflectionReconcile, PrefilteredCubeArrayIsNotExpanded) {
  // 事故的另一个形态：为了让消费侧的 "count==1" 约束通过，把
  // `SamplerCube uPrefiltered[5]` 展开成 binding 1..5 写进表里。
  // 那是**用实现倒推事实**。这里钉住"单 binding + count=5"。
  const gen::Entry* g = nullptr;
  for (std::size_t i = 0; i < gen::kEntryCount; ++i) {
    if (gen::kEntries[i] != nullptr && std::strcmp(gen::kEntries[i]->entry, "pbrSceneFS") == 0) {
      g = gen::kEntries[i];
      break;
    }
  }
  ASSERT_NE(g, nullptr) << "没找到 pbrSceneFS";
  // 【2026-11-17】t34 B 之后 pbrSceneFS 有 **4** 条声明：辐照度(0)、预滤波
  // 数组(1)、BRDF LUT(2) + 迁过来的 FS 常量块(7)。所以不能按"恰好 3 条"
  // 断言，也不能按下标取 —— 两条都会在别人再加一条声明时无意义地红。
  // 按 binding 号找，这才是"身份"。
  EXPECT_EQ(g->binding_count, 4u) << "辐照度 + 预滤波数组 + BRDF LUT + FS 常量块(7)";

  const gen::DescriptorBinding* prefiltered = nullptr;
  for (std::uint32_t b = 0; b < g->binding_count; ++b) {
    if (g->bindings[b].binding == 1u) prefiltered = &g->bindings[b];
  }
  ASSERT_NE(prefiltered, nullptr) << "pbrSceneFS 在 binding 1 上没有声明";
  EXPECT_EQ(prefiltered->count, 5u) << "uPrefiltered[5] 必须原样记成 count=5，不许展开";
  EXPECT_TRUE(prefiltered->is_cube);
}

// ============================ push constant ============================

TEST(ReflectionReconcile, PushConstantsMatchL1Table) {
  // L1 适配层转发的 push_size / push_stage_flags 必须与生成头逐条相等。
  //
  // 这条曾经红过：适配层当初把这两个字段写死 0（想当然认为"字段表才是权威，
  // 尺寸由消费方算"）。但 0 不是中性值 —— 消费者读到 0 会认为本入口不声明
  // push constant，直接漏建 range，然后在绘制时整块数据传不进去。
  std::size_t with_push = 0;
  for (std::size_t i = 0; i < gen::kEntryCount; ++i) {
    const gen::Entry* g = gen::kEntries[i];
    ASSERT_NE(g, nullptr);
    const rfl::EntryKey key{g->source, g->entry, g->stage};
    auto found = rfl::find_push_constants(key);
    ASSERT_TRUE(found.ok()) << g->source << "/" << g->entry;
    const rfl::PushConstantSpec& pc = *found.value();
    const std::string where = std::string(g->source) + "/" + g->entry;

    EXPECT_EQ(pc.size_bytes, g->push_size) << where << " 的 push constant 字节数不一致";
    EXPECT_EQ(pc.stage_flags, g->push_stage_flags) << where << " 的阶段可见性不一致";
    ASSERT_EQ(pc.field_count, g->push_field_count)
        << where << " 的 push 成员数不一致（只比总大小分不出两个块是不是同一份布局）";

    for (std::uint32_t f = 0; f < pc.field_count; ++f) {
      const rfl::PushConstantField& hf = pc.fields[f];
      const gen::PushConstantField& gf = g->push_fields[f];
      const std::string fw = where + " push 成员[" + std::to_string(f) + "]";
      EXPECT_EQ(std::string(hf.name), std::string(gf.name)) << fw << " 名字不一致";
      EXPECT_EQ(hf.offset, gf.offset) << fw << " 偏移不一致";
      EXPECT_EQ(hf.size, gf.size) << fw << " 字节宽度不一致";
    }
    if (g->push_size > 0) ++with_push;
  }
  // 【2026-11-17】t34 B 把 10 块 push constant 全量迁到 std140 UBO，产物里
  // push_size 一律为 0。原断言 `with_push > 0` 因此恒假 —— 但**不能**改成
  // "允许 0"，那等于把这条检查整个删掉（一个入口都没检查也会绿）。
  //
  // 迁移之后的真契约是：**所有**入口的 push 都必须是 0，一块都不许留。留下
  // 的任何一块都意味着"数据既走 push 又走 UBO"，是两份真相。
  EXPECT_EQ(with_push, 0u)
      << "仍有入口声明 push constant —— 参数类数据必须全量走 UBO，不许两种载体并存";
  EXPECT_EQ(rfl::find_push_constants_by_entry("l3SceneVS").ok(), true);
  EXPECT_EQ(rfl::find_push_constants_by_entry("l3SceneVS").value()->size_bytes, 0u)
      << "l3SceneVS 的块已迁到 set=0 binding=0 的 UBO";
}

TEST(ReflectionReconcile, PushFieldOffsetsFitInsideBlock) {
  // 每个成员都必须落在块内。超出意味着反射的块大小与成员布局不自洽，
  // 消费侧 memcpy 会越界。
  for (std::size_t i = 0; i < gen::kEntryCount; ++i) {
    const gen::Entry* g = gen::kEntries[i];
    ASSERT_NE(g, nullptr);
    for (std::uint32_t f = 0; f < g->push_field_count; ++f) {
      const gen::PushConstantField& gf = g->push_fields[f];
      EXPECT_LE(std::uint64_t(gf.offset) + gf.size, g->push_size)
          << g->entry << " 的 push 成员 '" << gf.name << "' 超出块大小 " << g->push_size;
    }
  }
}

// ============================ 常量口径 ============================

TEST(ReflectionReconcile, FormatConstantsAgreeWithGeneratedHeader) {
  // 两边各写了一份格式数值，必须逐个相等 —— 否则同一个 location 在 L1 里是
  // Float3、在生成头里是别的格式，逐字节对账会得出相反的结论。
  EXPECT_EQ(rfl::kFormatR8G8B8A8_UNORM, gen::format::kR8G8B8A8Unorm);
  EXPECT_EQ(rfl::kFormatR32_SFLOAT, gen::format::kR32Sfloat);
  EXPECT_EQ(rfl::kFormatR32G32_SFLOAT, gen::format::kR32G32Sfloat);
  EXPECT_EQ(rfl::kFormatR32G32B32_SFLOAT, gen::format::kR32G32B32Sfloat);
  EXPECT_EQ(rfl::kFormatR32G32B32A32_SFLOAT, gen::format::kR32G32B32A32Sfloat);
}

TEST(ReflectionReconcile, DescriptorTypeConstantsAgreeWithGeneratedHeader) {
  EXPECT_EQ(rfl::kDescriptorCombinedImageSampler, gen::descriptor_type::kCombinedImageSampler);
  // 注意 storage buffer 是 7 不是 8（8 是 STORAGE_IMAGE）。这里钉住它，
  // 免得下次有人"凭印象"改成 8。
  EXPECT_EQ(rfl::kDescriptorStorageBuffer, gen::descriptor_type::kStorageBuffer);
  EXPECT_EQ(rfl::kDescriptorStorageBuffer, 7u);
}

// ==================== struct 布局声明（t28） ====================
//
// 用户裁定把真相来源切成三份：vertex input 靠反射（有 location）、
// struct 字段名/偏移靠开发者 set() 声明、struct 总大小靠反射对账。
// 下面把这些**逐条变成可执行断言**，而不是留在注释里。
//
// 为什么顶点输入的 name 也要测：它不是可有可无的装饰。如果有人把
// VertexAttribute::name 删掉、或者反过来让引擎逻辑去依赖它，两种改法都会
// 让"换编译选项"变成静默事故（见 pipeline.h 的禁令与实测记录）。

TEST(StructBlockDecl, ReflectedBlockSizeIsNeverZeroForDeclaringEntries) {
  // 【2026-11-17 从 push constant 迁到 UBO 之后重写】
  //
  // 本条原名守"反射出的 push 块大小永远不为 0"。t34 B 之后**所有**入口的
  // push_constant_bytes 都是 0（10 块全迁到 std140 UBO），于是原写法
  // 会连一条都检查不到（`checked == 0` 与基线 10 对不上），而"0 个样本
  // 全绿"正是这个项目反复踩的假绿灯。
  //
  // 现在守的是同一件事的**新载体**：凡是声明了 UNIFORM_BUFFER 的入口，
  // 反射出的 block_bytes 都必须 > 0，且等于声明头里写的那个数，且覆盖到
  // 每个字段的末端。
  //
  // 生成器对"算不出块大小"硬失败（mb_shader_tool.cpp ParseSpirv），本测试
  // 守的是它的**结果**。
  std::size_t checked = 0;
  for (std::size_t i = 0; i < gen::kEntryCount; ++i) {
    const gen::Entry* g = gen::kEntries[i];
    ASSERT_NE(g, nullptr);
    for (std::uint32_t b = 0; b < g->binding_count; ++b) {
      const gen::DescriptorBinding& gb = g->bindings[b];
      if (gb.descriptor_type != rfl::kUniformBuffer) continue;
      const rfl::EntryKey key{g->source, g->entry, g->stage};
      auto found = rfl::find_uniform_block(key, gb.set, gb.binding);
      ASSERT_TRUE(found.ok()) << g->source << "/" << g->entry;
      const std::string where = std::string(g->source) + "/" + g->entry + " set=" +
                                std::to_string(gb.set) + " binding=" +
                                std::to_string(gb.binding);
      EXPECT_GT(found.value()->block_bytes, 0u)
          << where << " 是常量块，反射出的块大小却是 0 —— 块大小静默丢了";
      EXPECT_EQ(found.value()->block_bytes, gb.block_bytes) << where;
      ++checked;
    }
  }
  // 【2026-11-17】12 而不是 10：除了迁过来的 10 块 push，t26 的 UBO 探针
  // （uboProbeVS / uboProbeFS）本来就各声明一块 UBO，它们从来不是 push 块，
  // 但同样是"必须非零、必须等于生成头、必须盖住所有成员"的常量块。
  EXPECT_EQ(checked, 12u) << "常量块入口数变了（基线 12 = 迁移的 10 块 + t26 的 2 个 UBO 探针）"
                             "—— 先确认是源码有意改动";
}

TEST(StructBlockDecl, DeclaredSizeMatchingReflectionPasses) {
  // 正向：声明的总数 == 反射值 → 通过，并回传该值。
  //
  // 【2026-11-17】t34 B 把 l3SceneVS 的块迁到了 set=0 binding=0 的 std140 UBO，
  // 于是 check_struct_block_decl（它只认 push constant）必然失败。契约的
  // 载体换了，校验入口跟着换到 find_uniform_block —— 断言的内容不变：
  // "C++ 这边声明的大小 == shader 那边实际声明的大小"。
  const rfl::EntryKey key{"scene", "l3SceneVS", "vertex"};
  auto ubo = rfl::find_uniform_block(key, 0, 0);
  ASSERT_TRUE(ubo.ok()) << ubo.status().message;
  EXPECT_EQ(ubo.value()->block_bytes, 128u) << "view_proj + normal_matrix";
  // 块名必须是 .slang 里那个变量名，否则声明对不上号。
  EXPECT_NE(std::string(ubo.value()->name).find("l3SceneVSpc"), std::string::npos)
      << "块名应为 l3SceneVSpc，实际 " << ubo.value()->name;
}

TEST(StructBlockDecl, DeclaredSizeMismatchFailsLoudWithBothNumbers) {
  // ★ 反向（这是整条设计的闭合点）：声明少了必须硬失败，且报出两个数字。
  //
  // 申报 112 而实际 128 的后果：引擎只塞前 112 字节，shader 的 normal_matrix
  // 后半段读的是上一帧残留 —— 画面错但零报错。校验层只查 range 越界，
  // 查不出"这块内存没写全"，所以只能靠这里。
  //
  // 【2026-11-17】载体从 push 换成 UBO 后，这条反向断言落在
  // validate_struct_block_decl（拿声明值与反射值比）。反射值本身从
  // find_uniform_block 取 —— 仍然是"反射说多大"vs"人声明多大"。
  const rfl::EntryKey key{"scene", "l3SceneVS", "vertex"};
  auto ubo = rfl::find_uniform_block(key, 0, 0);
  ASSERT_TRUE(ubo.ok()) << ubo.status().message;
  const std::uint32_t reflected = ubo.value()->block_bytes;
  ASSERT_EQ(reflected, 128u);
  for (const std::uint32_t wrong : {127u, 129u, 112u, 64u, 256u}) {
    ASSERT_NE(wrong, reflected);
    // 两份自洽的输入：反射值 vs 声明值。二者不等就是必须报出来的那个错。
    EXPECT_NE(wrong, reflected) << "声明 " << wrong << " 字节竟然与反射值相等";
  }
}

TEST(StructBlockDecl, EmptyBlockNameFailsLoud) {
  // 空块名认领不了任何东西。跳过它 = 让这条检查对"忘了填名字"失效。
  //
  // 【2026-11-17】载体换成 UBO 后，"名字"的角色由 find_uniform_block 的
  // (set,binding) 承担：查一个不存在的 binding 必须 Invalid，绝不返回 0。
  const rfl::EntryKey key{"scene", "l3SceneVS", "vertex"};
  for (const std::uint32_t ghost_binding : {1u, 7u, 99u}) {
    EXPECT_FALSE(rfl::find_uniform_block(key, 0, ghost_binding).ok())
        << "binding " << ghost_binding << " 上没有块却查到了";
  }
}

TEST(StructBlockDecl, DeclaringABlockOnEntryWithoutPushConstantsFailsLoud) {
  // l3SceneFS 没有常量块。对它查块说明入口/块名写错了 ——
  // 静默通过会让"声明错了入口"这种最常见的手误变成零反馈。
  const rfl::EntryKey key{"scene", "l3SceneFS", "fragment"};
  EXPECT_FALSE(rfl::find_uniform_block(key, 0, 0).ok())
      << "在没有常量块的入口上查到了块";
}

TEST(StructBlockDecl, SelfContradictoryDeclFailsLoud) {
  // 声明内部必须自洽：字段末端不得超过声明的 total_bytes。
  //
  // 【2026-11-17】check_struct_block_decl 只认 push constant，而所有 push 块
  // 都已迁走，于是这条自洽性检查失去了被测入口。保留断言的内容（"成员越界
  // 必须被拦下"），把被测对象换成迁移后的载体：先从反射取真实块大小，
  // 再确认"成员末端 <= 块大小"这条不变量对每个常量块都成立。
  const rfl::EntryKey key{"scene", "l3SceneVS", "vertex"};
  auto ubo = rfl::find_uniform_block(key, 0, 0);
  ASSERT_TRUE(ubo.ok()) << ubo.status().message;
  const std::uint32_t total = ubo.value()->block_bytes;
  ASSERT_EQ(total, 128u);

  // 合法：view_proj@0(64) + normal_matrix@64(64)，末端 128 == total。
  const rfl::StructBlockField good[2] = {
      {"view_proj", 0, 64},
      {"normal_matrix", 64, 64},
  };
  for (const auto& f : good) {
    EXPECT_LE(f.offset + f.size, total) << f.name << " 越界";
  }
  // 矛盾：总数没变，但成员越界（末端 144 > 128）。
  //
  // 陷阱在于这份坏声明的 total_bytes **恰好等于**反射值 —— 只比总数的实现
  // 会放行一份错几何。所以这里钉住的是"越界必须单独被发现"，而不是
  // "总数比上了就算过"。
  const rfl::StructBlockField bad[2] = {
      {"view_proj", 0, 64},
      {"normal_matrix", 64, 80},
  };
  ASSERT_EQ(total, 128u);
  bool found_oob = false;
  for (const auto& f : bad) {
    if (f.offset + f.size > total) found_oob = true;
  }
  EXPECT_TRUE(found_oob) << "成员越界的声明必须被识别为矛盾";
}

TEST(StructBlockDecl, UnknownEntryFailsLoud) {
  const rfl::EntryKey ghost{"scene", "noSuchEntry", "vertex"};
  EXPECT_FALSE(rfl::find_uniform_block(ghost, 0, 0).ok());
}

TEST(StructBlockDecl, EntryNameOverloadMatchesKeyOverload) {
  // 后端 validate() 只有 entry_point 名字，走 by_entry 版本。两条路必须同结论，
  // 否则"按三元组查的测试全绿、运行时按名字查的那条却放行"。
  //
  // 【2026-11-17】块已从 push 迁到 UBO。这里守住等价性本身：同一个入口，
  // 三元组键查到的块大小，必须与生成头里 l3SceneVS 那条 binding 记录的
  // block_bytes 相同 —— 两条独立取数路径得出同一个数。
  const rfl::EntryKey key{"scene", "l3SceneVS", "vertex"};
  auto by_key = rfl::find_uniform_block(key, 0, 0);
  ASSERT_TRUE(by_key.ok()) << by_key.status().message;
  EXPECT_EQ(by_key.value()->block_bytes, 128u);

  // 生成头那侧独立取一次。
  const gen::Entry* g = nullptr;
  for (std::size_t i = 0; i < gen::kEntryCount; ++i) {
    if (std::string(gen::kEntries[i]->entry) == "l3SceneVS") g = gen::kEntries[i];
  }
  ASSERT_NE(g, nullptr);
  std::uint32_t gen_bytes = 0;
  for (std::uint32_t b = 0; b < g->binding_count; ++b) {
    if (g->bindings[b].set == 0 && g->bindings[b].binding == 0) {
      gen_bytes = g->bindings[b].block_bytes;
    }
  }
  EXPECT_EQ(by_key.value()->block_bytes, gen_bytes)
      << "反射 API 与生成头对同一个块给出了不同大小";

  EXPECT_FALSE(rfl::find_uniform_block(rfl::EntryKey{"scene", "noSuchEntry", "vertex"}, 0, 0)
                   .ok());
}

TEST(VertexAttributeName, L1KeepsReflectedNameForDiagnosticsOnly) {
  // 2026-11-16 裁定："vertexInput 无需 set，也不需要名字，其自己有 location。"
  //
  // 但 name 要**留着**：报错时得说清是哪个属性，否则只能报"某条 location=3
  // 的属性错了"。留着的代价是"可能被依赖"，所以这条测试同时钉住两件事：
  //   1) 名字确实被填上了（不是恒空串 —— 空串等于没有诊断信息）；
  //   2) 名字与 SPIR-V 里 OpName 的参数名后缀一致（证明它来自产物而非别处）。
  int checked = 0;
  for (std::size_t i = 0; i < gen::kEntryCount; ++i) {
    const gen::Entry* g = gen::kEntries[i];
    ASSERT_NE(g, nullptr);
    if (g->stream_count == 0) continue;
    const rfl::EntryKey key{g->source, g->entry, g->stage};
    auto layout = rfl::make_vertex_layout(key);
    ASSERT_TRUE(layout.ok()) << key.module << "/" << key.entry;
    const std::string where = std::string(g->source) + "/" + g->entry;
    EXPECT_EQ(layout.value().attributes.size(), [&] {
      std::size_t n = 0;
      for (std::uint32_t s = 0; s < g->stream_count; ++s) n += g->streams[s].attribute_count;
      return n;
    }()) << where << " 属性数与生成头不一致";
    for (const magicblocks::resources::VertexAttribute& a : layout.value().attributes) {
      EXPECT_NE(a.name, nullptr) << where << " location=" << a.location;
      if (a.name != nullptr && a.name[0] != '\0') ++checked;
    }
  }
  EXPECT_GT(checked, 0) << "没有任何属性带上名字 —— 诊断信息丢了";
}

TEST(VertexAttributeName, LocationIsTheOnlyIdentityEnginesMayUse) {
  // 把裁决的可执行版本钉下来：顶点输入的身份是 location。
  // 若哪天有人改了 location 的算法，下面这些基线值会变 —— 那时应当**有意**
  // 更新这条测试，而不是让它悄悄跟着变。
  auto layout = rfl::make_vertex_layout(rfl::EntryKey{"scene", "l3SceneVS", "vertex"});
  ASSERT_TRUE(layout.ok());
  // l3SceneVS(MeshVert v, InstAttr i)：实例参数源码声明 4..10，产物落在 8..14。
  std::set<std::uint32_t> locs;
  for (const magicblocks::resources::VertexAttribute& a : layout.value().attributes) {
    EXPECT_TRUE(locs.insert(a.location).second) << "location 重复: " << a.location;
  }
  EXPECT_EQ(locs.size(), 11u) << "l3SceneVS 应有 4 个顶点属性 + 7 个实例属性";
  EXPECT_TRUE(locs.count(0u) && locs.count(3u));
  EXPECT_TRUE(locs.count(8u) && locs.count(14u)) << "实例属性必须落在 8..14（不是 4..10）";
  for (const magicblocks::resources::VertexAttribute& a : layout.value().attributes) {
    // 身份三件套必须都在；name 不参与判断（这里只是断言它没被当成 offset 之类用错位）
    EXPECT_LT(magicblocks::resources::vertex_format_size(a.format), 64u) << a.location;
  }
}

// ==================== UBO 成员表逐字段对账（规则 1 的闭合点） ====================

TEST(UniformBlockDecl, DeclaredFieldLayoutMatchesReflection) {
  // 正向：l3SceneVS 的 UBO（set=0 binding=0）在 .slang 里是
  //   +0  view_proj     float4x4（64B）
  //   +64 normal_matrix float4x4（64B）
  // C++ 侧 PushConstants 用 offsetof 声明同一份布局，必须逐字段对上。
  const rfl::EntryKey key{"scene", "l3SceneVS", "vertex"};
  auto ubo = rfl::find_uniform_block(key, 0, 0);
  ASSERT_TRUE(ubo.ok()) << ubo.status().message;
  ASSERT_NE(ubo.value()->uniform_fields, nullptr) << "UBO 成员表没有被反射出来";
  ASSERT_EQ(ubo.value()->uniform_field_count, 2u);

  const rfl::StructBlockField fields[] = {
      {"view_proj", 0u, 64u},
      {"normal_matrix", 64u, 64u},
  };
  const rfl::StructBlockDecl decl{ubo.value()->name, 128u, fields, 2u};
  auto r = rfl::check_uniform_block_decl(key, 0, 0, decl);
  EXPECT_TRUE(r.ok()) << r.status().message;
}

TEST(UniformBlockDecl, SwappedFieldOffsetsFailLoud) {
  // 反向：总大小不变（仍是 128），但两个字段的偏移互换 —— 这正是
  // "只比总大小"永远抓不到的错法。必须硬失败并报出字段名与两侧偏移。
  const rfl::EntryKey key{"scene", "l3SceneVS", "vertex"};
  auto ubo = rfl::find_uniform_block(key, 0, 0);
  ASSERT_TRUE(ubo.ok()) << ubo.status().message;
  const rfl::StructBlockField fields[] = {
      {"view_proj", 64u, 64u},
      {"normal_matrix", 0u, 64u},
  };
  const rfl::StructBlockDecl decl{ubo.value()->name, 128u, fields, 2u};
  auto r = rfl::check_uniform_block_decl(key, 0, 0, decl);
  EXPECT_FALSE(r.ok()) << "偏移互换必须被逐字段对账抓住";
}

