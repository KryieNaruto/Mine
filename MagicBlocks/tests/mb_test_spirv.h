// 测试侧 SPIR-V 极简读取器 —— **独立于 build 期反射工具**的真值来源。
//
// ============================ 为什么必须自己实现 ============================
//
// MagicBlocks 的反射有两个参与者：
//
//   mb_shader_tool（构建期）  读 .slang → 产出 SPIR-V 字节 + 生成头的数值
//   测试                     校验"生成头的数值"是否正确
//
// 问题在于：生成头的数值是**工具对 SPIR-V 的解读**。如果测试去复用工具的
// 解析器、或者只读工具输出的中间量，那么"工具把 location 算错"这件事就会
// 在两边同时发生、同时通过 —— 那正是 2026-11-14 事故的形态：
//
//   slangc 把 `InstAttr i` 从源码声明的 4..10 改写到产物里的 8..14，
//   手写表照抄了源码值 4..10，27 个用例全绿，画面全空、零报错。
//
//     ★ 任何"反射校验反射"「工具校验工具自己」的断言都不构成证据。
//     ★ 校验必须引入独立于被测系统的真值源。
//
// 所以这个文件**刻意不复用 tools/mb_shader_tool.cpp 的任何代码**，连常量都
// 重新写一遍。两套实现各自出错才有机会被发现；共用一份则同时出错。
//
// 真值来源是 slangc 的产物本身：生成头 `Entry::words` 直指 magicblocks_shaders.h
// 里的字节数组。那是编译器的输出，工具只是搬运工。
//
// ============================ 注意 G3 门控 ============================
//
// tests/ 也在"禁止 Vk 前缀标识符"的扫描范围内，所以这里不 include 任何
// Vulkan 头，SPIR-V 枚举一律写裸整数并在注释里说明含义。

#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <map>
#include <string>
#include <utility>
#include <vector>

namespace mb_test_spirv {

// SPIR-V 二进制格式常量（重新写一遍，不 import 工具的）。
inline constexpr std::uint32_t kMagic = 0x07230203u;
inline constexpr std::uint16_t kOpName = 5u;         // OpName: <target> "字符串"
inline constexpr std::uint16_t kOpDecorate = 71u;    // OpDecorate: <target> <decoration> ...
inline constexpr std::uint16_t kOpVariable = 59u;    // OpVariable: <type> <id> <storage> ...
inline constexpr std::uint32_t kDecorationLocation = 30u;
// OpMemberDecorate（opcode 72）：<struct type> <member> <decoration> ...
// 矩阵布局装饰只出现在这一条指令里 —— 它是**成员级**装饰，不是变量级。
inline constexpr std::uint16_t kOpMemberDecorate = 72u;
// Decoration::ColMajor = 5，Decoration::RowMajor = 4。
//
// ★ 这对数字是本项目最容易搞反的一处约定，且反了**不会报任何错**：
//   CPU 侧 Mat4 是 m[col*4+row]（列主序），GPU 必须读到 ColMajor 才同向。
//   读到 RowMajor 时驱动会把同一段内存按"前 4 个 float 是第 1 行"解释，
//   等价于把每个矩阵转置一次；投影矩阵被转置后全部顶点落到裁剪体外，
//   整幅图变成纯背景，而 spirv-val / 校验层 / vkCreateGraphicsPipelines
//   一条错都不报（两种装饰的字节数与 MatrixStride 完全相同）。
inline constexpr std::uint32_t kDecorationRowMajor = 4u;
inline constexpr std::uint32_t kDecorationColMajor = 5u;
inline constexpr std::uint32_t kDecorationMatrixStride = 7u;
// StorageClass::Input = 1。
//
// ★ 必须按它过滤：Location 装饰同时用于 Input 顶点属性与 Output varying，
//   不过滤会把 VS→FS 的输出也算进来，得到一串从 0 连到 14 的假"连续"，
//   把实例流的下界误判成 4 —— 又一次假绿。
inline constexpr std::uint32_t kStorageClassInput = 1u;

struct InputAttribute {
  std::string param;   // 参数名（"v" / "i"）—— 来自 OpName 前缀
  std::string field;   // 字段名（"inPosition" / "inModel0"）
  std::uint32_t location = 0;
};

struct Module {
  std::map<std::uint32_t, std::string> names;           // id → OpName
  std::map<std::uint32_t, std::uint32_t> locations;     // id → Location 装饰值
  std::map<std::uint32_t, std::uint32_t> storage_class; // id → StorageClass
  // 成员级矩阵布局：struct id → member index → ColMajor 计数 / RowMajor 计数。
  // 用"计数"而不是 bool：同一个成员被打两次相反装饰是非法模块，
  // 但这里只负责如实统计，判断留给断言。
  std::map<std::uint32_t, std::map<std::uint32_t, std::uint32_t>> member_col_major;
  std::map<std::uint32_t, std::map<std::uint32_t, std::uint32_t>> member_row_major;
  std::map<std::uint32_t, std::map<std::uint32_t, std::uint32_t>> member_matrix_stride;
  bool ok = false;
  std::string error;
};

namespace detail {

inline std::uint32_t WordAt(const std::uint32_t* words, std::size_t index) {
  return words[index];
}

// OpName 的最后一段："v.inPosition" → "inPosition"。
inline std::string LastSegment(const std::string& s) {
  const std::size_t dot = s.rfind('.');
  return dot == std::string::npos ? s : s.substr(dot + 1);
}

// OpName 的第一段："v.inPosition" → "v"。无点则返回空串。
inline std::string FirstSegment(const std::string& s) {
  const std::size_t dot = s.find('.');
  return dot == std::string::npos ? std::string() : s.substr(0, dot);
}

}  // namespace detail

// 解析一个 SPIR-V 模块，只抠三条指令（OpName / OpDecorate / OpVariable）。
inline Module Parse(const std::uint32_t* words, std::size_t word_count) {
  Module m;
  if (words == nullptr || word_count < 5) {
    m.error = "SPIR-V 短于最小头（5 words）或指针为空";
    return m;
  }
  if (words[0] != kMagic) {
    m.error = "magic 不是 0x07230203";
    return m;
  }

  std::size_t offset = 5;  // magic / version / generator / bound / schema
  while (offset < word_count) {
    const std::uint32_t head = detail::WordAt(words, offset);
    const std::uint32_t opcode = head & 0xFFFFu;
    const std::uint32_t length = (head >> 16) & 0xFFFFu;
    if (length == 0 || offset + length > word_count) {
      m.error = "指令长度越界（offset=" + std::to_string(offset) + "）";
      return m;
    }
    const std::size_t operands = length - 1;

    if (opcode == kOpName && operands >= 2) {
      const std::uint32_t target = detail::WordAt(words, offset + 1);
      std::string name;
      for (std::size_t i = 2; i <= operands; ++i) {
        const std::uint32_t w = detail::WordAt(words, offset + i);
        for (int b = 0; b < 4; ++b) {
          const char c = static_cast<char>((w >> (8 * b)) & 0xFFu);
          if (c == '\0') break;
          name += c;
        }
      }
      m.names[target] = name;
    } else if (opcode == kOpDecorate && operands >= 2) {
      const std::uint32_t target = detail::WordAt(words, offset + 1);
      const std::uint32_t decoration = detail::WordAt(words, offset + 2);
      if (decoration == kDecorationLocation && operands >= 3) {
        m.locations[target] = detail::WordAt(words, offset + 3);
      }
    } else if (opcode == kOpMemberDecorate && operands >= 3) {
      // 操作数：<struct type> <member> <decoration> [extra]
      const std::uint32_t target = detail::WordAt(words, offset + 1);
      const std::uint32_t member = detail::WordAt(words, offset + 2);
      const std::uint32_t decoration = detail::WordAt(words, offset + 3);
      if (decoration == kDecorationColMajor) {
        ++m.member_col_major[target][member];
      } else if (decoration == kDecorationRowMajor) {
        ++m.member_row_major[target][member];
      } else if (decoration == kDecorationMatrixStride && operands >= 4) {
        m.member_matrix_stride[target][member] = detail::WordAt(words, offset + 4);
      }
    } else if (opcode == kOpVariable && operands >= 2) {
      // 操作数：Result Type, Result Id, Storage Class, [Initializer]
      m.storage_class[detail::WordAt(words, offset + 2)] =
          detail::WordAt(words, offset + 3);
    }

    offset += length;
  }
  m.ok = true;
  return m;
}

// 取模块里所有**顶点输入**属性：StorageClass == Input，且 OpName 带参数前缀。
//
// 三个过滤条件缺一不可（各自的后果见 kStorageClassInput 处注释）：
//   1. StorageClass == Input
//   2. OpName 含 '.'（描述符/push constant 变量名没有点）
//   3. 有 Location 装饰
inline std::vector<InputAttribute> InputAttributes(const Module& m) {
  std::vector<InputAttribute> out;
  for (const auto& [id, location] : m.locations) {
    const auto sc = m.storage_class.find(id);
    if (sc == m.storage_class.end() || sc->second != kStorageClassInput) continue;
    const auto nm = m.names.find(id);
    if (nm == m.names.end()) continue;
    if (nm->second.find('.') == std::string::npos) continue;
    out.push_back(InputAttribute{detail::FirstSegment(nm->second),
                                 detail::LastSegment(nm->second), location});
  }
  return out;
}

// 全模块的矩阵布局统计：返回 (ColMajor 装饰数, RowMajor 装饰数)。
//
// 只关心"这个模块整体把矩阵解释成哪种布局"。一个模块里两种装饰混用是反常的
// （slang 的会话级 defaultMatrixLayoutMode 是全局的），所以计数足够定位问题。
inline std::pair<std::uint32_t, std::uint32_t> MatrixLayoutCounts(const Module& m) {
  std::uint32_t col = 0;
  std::uint32_t row = 0;
  for (const auto& [target, members] : m.member_col_major) {
    (void)target;
    for (const auto& [member, n] : members) {
      (void)member;
      col += n;
    }
  }
  for (const auto& [target, members] : m.member_row_major) {
    (void)target;
    for (const auto& [member, n] : members) {
      (void)member;
      row += n;
    }
  }
  return {col, row};
}

}  // namespace mb_test_spirv
