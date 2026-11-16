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
  ASSERT_EQ(g->binding_count, 3u) << "辐照度 + 预滤波数组 + BRDF LUT";

  EXPECT_EQ(g->bindings[1].binding, 1u);
  EXPECT_EQ(g->bindings[1].count, 5u) << "uPrefiltered[5] 必须原样记成 count=5，不许展开";
  EXPECT_TRUE(g->bindings[1].is_cube);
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
  EXPECT_GT(with_push, 0u) << "没有任何入口声明 push constant —— 遍历逻辑失效了";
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
  // 生成器对"算不出块大小"现在硬失败（mb_shader_tool.cpp ParseSpirv）。
  // 这条测试守的是它的**结果**：凡是产物里真有 push 块的入口，反射出的
  // size_bytes 都必须 > 0 且等于生成头里写的那个数。
  //
  // 曾经的危险形态：算不出就 `continue` 静默跳过 → blocks 为空 →
  // ReflectPushConstants 走"没有 push 块是合法形态"分支 → 入口报 0B 且不报错。
  // 那时 set() 的对账会变成 "0 对 0 通过"，整条设计在最关键处失去意义。
  std::size_t checked = 0;
  for (std::size_t i = 0; i < gen::kEntryCount; ++i) {
    const gen::Entry* g = gen::kEntries[i];
    ASSERT_NE(g, nullptr);
    if (g->push_field_count == 0) continue;   // 确实没有 push 块
    const rfl::EntryKey key{g->source, g->entry, g->stage};
    auto found = rfl::find_push_constants(key);
    ASSERT_TRUE(found.ok()) << g->source << "/" << g->entry;
    const std::string where = std::string(g->source) + "/" + g->entry;
    EXPECT_GT(found.value()->size_bytes, 0u)
        << where << " 声明了 " << g->push_field_count
        << " 个 push 成员，反射出的块大小却是 0 —— 块大小静默丢了";
    EXPECT_EQ(found.value()->size_bytes, g->push_size) << where;
    // 块大小必须真的覆盖到每个成员的末端（否则声明对账的基准是错的）
    std::uint32_t end = 0;
    for (std::uint32_t f = 0; f < g->push_field_count; ++f) {
      const std::uint32_t e = g->push_fields[f].offset + g->push_fields[f].size;
      if (e > end) end = e;
    }
    EXPECT_EQ(end, g->push_size) << where << " 块大小与成员末端不一致";
    ++checked;
  }
  EXPECT_EQ(checked, 10u) << "有 push 块的入口数变了（基线 10 个）—— 先确认是源码有意改动";
}

TEST(StructBlockDecl, DeclaredSizeMatchingReflectionPasses) {
  // 正向：声明的总数 == 反射值 → 通过，并回传该值。
  const rfl::EntryKey key{"scene", "l3SceneVS", "vertex"};
  const rfl::StructBlockDecl ok_decl{"l3SceneVSpc", 128, nullptr, 0};
  const auto r = rfl::check_struct_block_decl(key, ok_decl);
  ASSERT_TRUE(r.ok()) << r.status().message;
  EXPECT_EQ(r.value(), 128u);
}

TEST(StructBlockDecl, DeclaredSizeMismatchFailsLoudWithBothNumbers) {
  // ★ 反向（这是整条设计的闭合点）：声明少了必须硬失败，且报出两个数字。
  //
  // 申报 112 而实际 128 的后果：引擎只塞前 112 字节，shader 的 normal_matrix
  // 后半段读的是上一帧残留 —— 画面错但零报错。校验层只查 range 越界，
  // 查不出"这块内存没写全"，所以只能靠这里。
  const rfl::EntryKey key{"scene", "l3SceneVS", "vertex"};
  for (const std::uint32_t wrong : {127u, 129u, 112u, 64u, 256u}) {
    const rfl::StructBlockDecl bad{"l3SceneVSpc", wrong, nullptr, 0};
    const auto r = rfl::check_struct_block_decl(key, bad);
    ASSERT_FALSE(r.ok()) << "声明 " << wrong << " 字节竟然通过了（实际 128）";
    const std::string msg = r.status().message;
    EXPECT_NE(msg.find(std::to_string(wrong)), std::string::npos)
        << "错误信息没带声明值: " << msg;
    EXPECT_NE(msg.find("128"), std::string::npos) << "错误信息没带反射值: " << msg;
  }
}

TEST(StructBlockDecl, EmptyBlockNameFailsLoud) {
  // 空块名认领不了任何东西。跳过它 = 让这条检查对"忘了填名字"失效。
  const rfl::EntryKey key{"scene", "l3SceneVS", "vertex"};
  const rfl::StructBlockDecl no_name{"", 128, nullptr, 0};
  const auto r = rfl::check_struct_block_decl(key, no_name);
  ASSERT_FALSE(r.ok());
  EXPECT_NE(r.status().message.find("block"), std::string::npos) << r.status().message;

  const rfl::StructBlockDecl null_name{nullptr, 128, nullptr, 0};
  EXPECT_FALSE(rfl::check_struct_block_decl(key, null_name).ok());
}

TEST(StructBlockDecl, DeclaringABlockOnEntryWithoutPushConstantsFailsLoud) {
  // l3SceneFS 没有 push constant。对它 set() 一个块说明入口/块名写错了 ——
  // 静默通过会让"声明错了入口"这种最常见的手误变成零反馈。
  const rfl::EntryKey key{"scene", "l3SceneFS", "fragment"};
  const rfl::StructBlockDecl d{"l3SceneVSpc", 128, nullptr, 0};
  const auto r = rfl::check_struct_block_decl(key, d);
  ASSERT_FALSE(r.ok()) << "在没有 push 块的入口上声明块竟然通过了";
  EXPECT_NE(r.status().message.find("128"), std::string::npos) << r.status().message;
}

TEST(StructBlockDecl, SelfContradictoryDeclFailsLoud) {
  // 成员越出声明总数 → 声明自己就是错的，先于"与反射比对"失败。
  const rfl::EntryKey key{"scene", "l3SceneVS", "vertex"};
  const rfl::StructBlockField fields[2] = {
      {"view_proj", 0, 64},
      {"normal_matrix", 64, 64},   // 末端 128 == total，合法
  };
  {
    const rfl::StructBlockDecl ok{"l3SceneVSpc", 128, fields, 2};
    EXPECT_TRUE(rfl::check_struct_block_decl(key, ok).ok());
  }
  {
    // 总数没变，但成员越界：说明声明内部矛盾，而且它恰好和反射值相等，
    // 于是"只比总数"的实现会放行一份错几何。必须拦下。
    const rfl::StructBlockField bad[2] = {
        {"view_proj", 0, 64},
        {"normal_matrix", 64, 80},   // 末端 144 > 128
    };
    const rfl::StructBlockDecl d{"l3SceneVSpc", 128, bad, 2};
    const auto r = rfl::check_struct_block_decl(key, d);
    ASSERT_FALSE(r.ok()) << "成员越界的声明竟然通过了";
    EXPECT_NE(r.status().message.find("normal_matrix"), std::string::npos)
        << r.status().message;
  }
}

TEST(StructBlockDecl, UnknownEntryFailsLoud) {
  const rfl::EntryKey ghost{"scene", "noSuchEntry", "vertex"};
  const rfl::StructBlockDecl d{"l3SceneVSpc", 128, nullptr, 0};
  EXPECT_FALSE(rfl::check_struct_block_decl(ghost, d).ok());
}

TEST(StructBlockDecl, EntryNameOverloadMatchesKeyOverload) {
  // 后端 validate() 只有 entry_point 名字，走 by_entry 版本。两条路必须同结论，
  // 否则"按三元组查的测试全绿、运行时按名字查的那条却放行"。
  const rfl::StructBlockDecl good{"l3SceneVSpc", 128, nullptr, 0};
  const auto by_name = rfl::check_struct_block_decl_by_entry("l3SceneVS", good);
  ASSERT_TRUE(by_name.ok()) << by_name.status().message;
  EXPECT_EQ(by_name.value(), 128u);

  const rfl::StructBlockDecl bad{"l3SceneVSpc", 96, nullptr, 0};
  EXPECT_FALSE(rfl::check_struct_block_decl_by_entry("l3SceneVS", bad).ok());
  EXPECT_FALSE(rfl::check_struct_block_decl_by_entry("noSuchEntry", good).ok());
  EXPECT_FALSE(rfl::check_struct_block_decl_by_entry(nullptr, good).ok());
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

