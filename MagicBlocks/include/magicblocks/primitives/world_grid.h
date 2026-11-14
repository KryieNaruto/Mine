#pragma once
// MagicBlocks L3 —— IWorldGrid（总 spec P10「均匀网格占用查询 + 洪水找空位」）
//
// 设计依据:docs/superpowers/specs/2026-11-09-magicblocks-l4-fbl-blocks-design.md §3.1 / §3.2.1 / §6.4
//
// 为什么在 L3 而不是玩法层:
//   1. 它本来就是总 spec 已立项的通用能力(P10),不是"因为某个玩法需要才临时补进来";
//   2. 至少有两个客户:积木(点击自动找空位)与叠叠乐/印章(格点落位);
//   3. 它是纯 CPU 的**空间占用查询**,不含相机、不含设备、不含渲染 ——
//      放 L3 与其它 primitives 同层,跨层依赖方向正确。
//
// 硬约束:
//   - **零 Vk\* 类型**(G3 口径):本头只依赖 L0 的值类型。
//   - **不读时钟、不用 std::hash**:查询结果必须逐位可复现(golden 依赖它)。
//   - **失败即报错(D8)**:越界 `set_occupied` 返回 `Status::Invalid`,绝不 clamp、
//     绝不静默扩容。`find_free` 超过 `max_rise` 返回 false,绝不返回"最后一个格子"
//     —— 那等于静默改用户意图。
//   - **`Cell` / `GridSpec` 唯一定义在这里**(design Q-BL-9)。L4 只 `#include`,
//     不许另声明一份;`tests/magicblocks_l3_world_grid_test.cpp` 用 `static_assert`
//     机械校验这条。
//
// 坐标约定(与 primitives 全局一致):
//   - 右手系,+Y 向上。格点索引 `Cell{x, y, z}` 为**整数格坐标**,
//     `cell_center(c) = origin + c * cell_size` 是格心;
//     格 c 占据 [格心 - 半格, 格心 + 半格)。于是 y=0 的地面砖
//     跨 [-半格, +半格] —— 与"地面正好在 Y=0 平面上下各半格"一致,
//     而**任何格子的格心 y >= 0**(文档要求"积木不能移动到 Y=0 平面以下",
//     这里收紧成"格心不低于 0",即最底面不低于 -半格)。
//   - 可落区:`x, z ∈ [-half_extent, +half_extent - 1]`,`y >= 0`。
//     `y < 0` 永远不可落。

#include <cstddef>
#include <cstdint>
#include <memory>

#include "magicblocks/device/result.h"
#include "magicblocks/device/types.h"
#include "magicblocks/primitives/types.h"

namespace magicblocks::primitives {

// ---------------------------------------------------------------- 格点与网格规格

// 整数格坐标。**列主序无关**:只用值语义。
struct Cell {
  std::int32_t x = 0;
  std::int32_t y = 0;
  std::int32_t z = 0;

  bool operator==(const Cell& o) const { return x == o.x && y == o.y && z == o.z; }
  bool operator!=(const Cell& o) const { return !(*this == o); }
  // 全序:(y, z, x)。**y 优先**是刻意的 —— 一列一列往上堆,按 y 优先排序时
  // 同一列的相邻格子天然相邻,哈希与绘制顺序都更稳。
  bool operator<(const Cell& o) const {
    if (y != o.y) return y < o.y;
    if (z != o.z) return z < o.z;
    return x < o.x;
  }
};

// 网格规格。**唯一权威来源**:渲染用的地面与落块判定必须用同一个 spec
// (design §5.1:"看到的格子 = 落的格子")。
struct GridSpec {
  Vec3 origin{0.0f, 0.0f, 0.0f};  // 0 号格点左下前角的世界坐标
  float cell_size = 0.5f;         // 一格边长(世界单位)
  std::int32_t half_extent = 16;  // 可落区 ±16 格

  static GridSpec Default() { return GridSpec{}; }

  bool operator==(const GridSpec& o) const {
    return origin == o.origin && cell_size == o.cell_size && half_extent == o.half_extent;
  }
  bool operator!=(const GridSpec& o) const { return !(*this == o); }

  // 格坐标 → 世界坐标:格心。格 c 占据 [格心 - 半格, 格心 + 半格)。
  Vec3 cell_center(Cell c) const {
    return Vec3{origin.x + static_cast<float>(c.x) * cell_size,
                origin.y + static_cast<float>(c.y) * cell_size,
                origin.z + static_cast<float>(c.z) * cell_size};
  }
  // 格坐标 → 世界坐标:格最小角(= 格心 - 半格)。
  Vec3 cell_min(Cell c) const {
    const float h = cell_size * 0.5f;
    const Vec3 ctr = cell_center(c);
    return Vec3{ctr.x - h, ctr.y - h, ctr.z - h};
  }
  // 世界坐标 → 格坐标(最近格,格线处稳定归到同一格)。
  // 为什么不是 floor:`cell_min(c)` 的浮点乘法在**负格**上可能得到略小的值,
  // floor 会掉进 c-1 格;round 把容差死区放到格线一侧,保证
  // `cell_floor(cell_min(c)) == c` 对全部正负格都成立(测试钉住)。
  Cell cell_floor(const Vec3& p) const;
  // 格坐标是否落在可落区内(x/z 在 ±half_extent 内且 y >= 0)。
  bool in_bounds(Cell c) const;
};

// `find_free` 的入参。
struct GridQuery {
  Cell start{};                    // 起点格(通常就是"点击处")
  std::int32_t max_rise = 64;      // 最多往上找多少格
  bool only_up = true;             // true = 只沿 +Y(首轮口径);false = 逐层螺旋外扩
};

// ---------------------------------------------------------------- 接口

// 按列压缩区间的占用表:key = (x, z),value = 该列已占用 y 的紧凑区间表。
// 查询 O(log n)。为什么不做三维哈希:格子天然"一列一列往上堆",
// 按列压缩既省内存,又让 `find_free` 变成区间查找而不是逐格探测。
class IWorldGrid {
 public:
  IWorldGrid() = default;
  IWorldGrid(const IWorldGrid&) = delete;
  IWorldGrid& operator=(const IWorldGrid&) = delete;
  virtual ~IWorldGrid() = default;

  virtual const GridSpec& spec() const = 0;

  // 清空所有占用。spec 不变。
  virtual void clear() = 0;

  // 标记 / 取消标记一个格子。
  // **越界(不在可落区内)返回 `Status::Invalid`,不做任何修改。**
  // 取消标记一个本来就空的格子是**幂等成功**,不是错误 —— 调用方(撤销/重做)
  // 需要它安全。
  virtual Status set_occupied(Cell cell, bool occupied) = 0;

  // 越界格一律返回 false(与 `set_occupied` 的越界错误相呼应:
  // 越界格"永远不占用",查询方据此可以直接判定"这里落不了")。
  virtual bool is_occupied(Cell cell) const = 0;

  // 从 `q.start` 起找第一个**未占用且在可落区内**的格子,写进 `*out` 并返回 true。
  // 找不到(超出 `max_rise` / 越过 `half_extent` 上界)返回 false,
  // 且**不写 `*out`** —— 调用方必须自行处理"没地方放了"。
  virtual bool find_free(const GridQuery& q, Cell* out) const = 0;

  // 当前被占用的格子数。
  virtual std::size_t occupied_count() const = 0;
};

std::unique_ptr<IWorldGrid> create_world_grid(const GridSpec& spec = GridSpec::Default());

}  // namespace magicblocks::primitives
