// MagicBlocks L4 —— 魔法积木(F-BL)值类型
//
// 设计依据:docs/superpowers/specs/2026-11-09-magicblocks-l4-fbl-blocks-design.md §4.2
//
// 分层纪律(design §3.2.1 / Q-BL-9):
//   - `Cell` 与 `GridSpec` **归 L3**,定义在 `primitives/world_grid.h`,本站只 include。
//     下面两条 static_assert 是机械保证:若有人在 L4 另声明一份,编译直接失败。
//   - 本头**不依赖设备、不依赖相机**,所以 `BlockDocument` 能脱离引擎做纯逻辑单测。
//
// 为什么文档存整数格点而不是浮点矩阵(design §4.1 / Q-BL-2):
//   | 方案 | 撤销精度 | 哈希 | 漂移 |
//   | 存 float 矩阵 | 每步都是新值 | 不稳定 | 同一次点击两次可能差 1e-7 |
//   | 存 int32 格点 | 精确 | 稳定 | 无 |
//   15 字节的整数远比 64 字节的矩阵便宜,而且"点空地落一格"这种操作
//   本来就没有连续量 —— 用浮点存等于凭空引入舍入。
#pragma once

#include <cstddef>
#include <cstdint>
#include <type_traits>

#include "magicblocks/device/result.h"
#include "magicblocks/device/types.h"
#include "magicblocks/primitives/types.h"
#include "magicblocks/primitives/world_grid.h"

namespace magicblocks::features::blocks {

// ---- 借用 L3 的格点类型(唯一定义处,见 world_grid.h)----
using primitives::Cell;
using primitives::GridSpec;

// ---- FNV-1a 64:确定性哈希的原语 ----
// 不用 std::hash:它的实现随编译器/标准库而变,`hash()` 会因此不稳定,
// 而 golden 与命令流回放都依赖"同输入 → 同输出**逐位**相同"。
inline constexpr std::uint64_t kHashSeed = 1469598103934665603ull;
inline constexpr std::uint64_t kHashPrime = 1099511628211ull;

inline std::uint64_t hash_bytes(std::uint64_t h, const void* data, std::size_t n) {
  const auto* p = static_cast<const unsigned char*>(data);
  for (std::size_t i = 0; i < n; ++i) {
    h ^= static_cast<std::uint64_t>(p[i]);
    h *= kHashPrime;
  }
  return h;
}

template <typename T>
std::uint64_t hash_value(std::uint64_t h, const T& v) {
  static_assert(std::is_trivially_copyable_v<T>, "只哈希平凡可拷贝的值");
  return hash_bytes(h, &v, sizeof(T));
}

// ---------------------------------------------------------------- 外形

// 积木外形。用枚举而不是字符串:命令流要能序列化,哈希要稳定。
// 与 L3 的 IMeshFactory 一一对应,但**不是**把工厂搬过来 ——
// 这里只表达"要哪种外形",几何由 L3 生成(design §7)。
enum class BlockShape : std::uint8_t {
  Cube = 0,       // 正方体 1×1×1
  Brick = 1,      // 长方体 2×1×1(文档:长方体)
  Cylinder = 2,   // 圆柱
  Sphere = 3,     // 球
  Prism = 4,      // 三棱柱(文档:三角体)
  Trapezoid = 5,  // 棱台(文档:梯形)
  Imported = 6,   // IMeshLoader 导入的 OBJ(文档:导入 OBJ)
  // 平行四边形、圆锥在 mesh_factory 里没有现成原语,首轮不提供它们 ——
  // 缺就明确不列,不做一个"看起来是圆锥其实是棱柱"的冒名项(D8)。
};

inline constexpr std::size_t kBlockShapeCount = 7;

inline const char* block_shape_name(BlockShape s) {
  switch (s) {
    case BlockShape::Cube: return "cube";
    case BlockShape::Brick: return "brick";
    case BlockShape::Cylinder: return "cylinder";
    case BlockShape::Sphere: return "sphere";
    case BlockShape::Prism: return "prism";
    case BlockShape::Trapezoid: return "trapezoid";
    case BlockShape::Imported: return "imported";
  }
  return "unknown";
}

inline bool block_shape_from_name(const char* name, BlockShape* out) {
  if (name == nullptr || out == nullptr) return false;
  for (std::size_t i = 0; i < kBlockShapeCount; ++i) {
    const auto s = static_cast<BlockShape>(i);
    const char* n = block_shape_name(s);
    std::size_t k = 0;
    while (name[k] != '\0' && n[k] != '\0' && name[k] == n[k]) ++k;
    if (name[k] == '\0' && n[k] == '\0') {
      *out = s;
      return true;
    }
  }
  return false;
}

// ---------------------------------------------------------------- 身份

// 积木身份。**单调递增、永不复用**(与 F-SK 的 StrokeId 同语义,design I2):
// 撤销后重做会拿新 id,"撤销栈里的 id"与"画布上的 id"永不撞车。
// 复用 id 会产生只在特定序列才复现的"幽灵状态"。
struct BlockId {
  std::uint64_t value = 0;
  bool valid() const { return value != 0; }
  bool operator==(const BlockId& o) const { return value == o.value; }
  bool operator!=(const BlockId& o) const { return value != o.value; }
  bool operator<(const BlockId& o) const { return value < o.value; }
};

// 绕 +Y 的 90° 步进。首轮恒 0,接口预留(文档:选中后支持旋转)。
inline constexpr std::uint8_t kMaxRotQuarter = 3;

// ---------------------------------------------------------------- 一块积木

struct Block {
  BlockId id{};
  Cell cell{};                      // 格坐标(格心,见 world_grid.h 的坐标约定)
  std::uint8_t rot_quarter = 0;     // 绕 +Y 的 90° 步进 [0,3]
  BlockShape shape = BlockShape::Cube;
  primitives::Color4 color{0.85f, 0.42f, 0.30f, 1.0f};
  std::uint16_t shape_variant = 0;  // Imported 时指向网格槽位;其余恒 0

  bool operator==(const Block& o) const {
    return id == o.id && cell == o.cell && rot_quarter == o.rot_quarter && shape == o.shape &&
           color == o.color && shape_variant == o.shape_variant;
  }
  bool operator!=(const Block& o) const { return !(*this == o); }
};

// ---------------------------------------------------------------- 撤销栈项

// 撤销栈项(值语义,可平凡拷贝)。`index` 记录该块在 `blocks_` 里的位置:
// 重做必须**插回原处**,否则绘制顺序(design I1)在撤销/重做后发生变化,
// 半透明混合的结果随之改变 —— 表现为"撤销再重做,画面颜色略微不同"。
struct BlockEdit {
  enum class Kind : std::uint8_t { Add, Remove, Move, Recolor };

  Kind kind = Kind::Add;
  Block before{};        // Remove/Add 时存整块
  Cell to{};             // Move 的目标格
  primitives::Color4 color{};  // Recolor 的新值
  std::size_t index = 0;       // 在 blocks_ 里的位置

  bool operator==(const BlockEdit& o) const {
    return kind == o.kind && before == o.before && to == o.to && color == o.color &&
           index == o.index;
  }
};

// ---------------------------------------------------------------- L3 归属校验

// design Q-BL-9:Cell / GridSpec 只在 L3 有一处定义。
static_assert(std::is_same_v<Cell, primitives::Cell>,
              "F-BL 的 Cell 必须是 L3 primitives::Cell,不许在 L4 另声明一份");
static_assert(std::is_same_v<GridSpec, primitives::GridSpec>,
              "F-BL 的 GridSpec 必须是 L3 primitives::GridSpec,不许在 L4 另声明一份");

}  // namespace magicblocks::features::blocks
