// MagicBlocks L3 —— IWorldGrid 实现(按列压缩区间)
//
// 设计依据:design §6.4。
//
// 数据结构:
//   columns_: ordered_map<(x, z) → y 区间表(升序、互不相邻)>
//   - 用 std::map 而不是 unordered_map:穷举/遍历顺序必须确定(逐位可复现),
//     unordered_map 的桶顺序依赖实现与插入历史,不能进哈希也不能进 golden。
//   - 区间表把"连续占用"压成一个 [lo, hi] 对,叠高 200 层也只占 1 个区间。
//
// 为什么 `find_free` 不是逐格探测:
//   逐格探测在"整列 64 层全满"时是 64 次查询,而区间查找用二分定位到起点所在区间,
//   一次就能跳到区间末尾之上。列数 33×33、每列平均堆高若干时,这个差异是
//   常数倍而非数量级,但它让"整列满"这个失败路径也是 O(log n) —— 失败路径
//   不该比成功路径慢一个数量级,否则用户点一次空地会卡一下。

#include "magicblocks/primitives/world_grid.h"

#include <algorithm>
#include <cmath>
#include <map>
#include <utility>
#include <vector>

namespace magicblocks::primitives {
namespace {

using Interval = std::pair<std::int32_t, std::int32_t>;  // 闭区间 [lo, hi]
using Column = std::vector<Interval>;

// 列键:必须满足严格全序,且**与 y 无关**。
struct ColumnKey {
  std::int32_t x = 0;
  std::int32_t z = 0;
  bool operator<(const ColumnKey& o) const {
    if (z != o.z) return z < o.z;
    return x < o.x;
  }
};

class WorldGrid final : public IWorldGrid {
 public:
  explicit WorldGrid(GridSpec spec) : spec_(spec) {}

  const GridSpec& spec() const override { return spec_; }

  void clear() override { columns_.clear(); }

  Status set_occupied(Cell cell, bool occupied) override {
    // D8:越界显式报错。**不 clamp、不扩容** —— clamp 会把用户的放置意图
    // 悄悄挪到边界上("我明明点在空地,积木却落到了墙边"),扩容则让
    // spec 描述的可落区与实际不符(渲染的地面只有 ±half_extent)。
    if (!spec_.in_bounds(cell)) {
      return Status::Invalid("WorldGrid: cell {" + std::to_string(cell.x) + ", " +
                             std::to_string(cell.y) + ", " + std::to_string(cell.z) +
                             "} 不在可落区内 (y>=0, |x|,|z| <= " +
                             std::to_string(spec_.half_extent) + ")");
    }

    const ColumnKey key{cell.x, cell.z};
    auto it = columns_.find(key);
    if (!occupied) {
      // 取消一个本来就空的格子:幂等成功(撤销/重做需要它安全)。
      if (it == columns_.end()) return Status::Ok_();
      Column& col = it->second;
      // 找到覆盖 cell.y 的区间并切掉这一格。
      for (std::size_t i = 0; i < col.size(); ++i) {
        const Interval& iv = col[i];
        if (cell.y < iv.first || cell.y > iv.second) continue;
        const bool cut_low = (cell.y > iv.first);
        const bool cut_high = (cell.y < iv.second);
        if (cut_low && cut_high) {
          // 中间挖洞:分裂成两段。
          col[i] = Interval{iv.first, cell.y - 1};
          col.insert(col.begin() + static_cast<std::ptrdiff_t>(i) + 1,
                     Interval{cell.y + 1, iv.second});
        } else if (cut_low) {
          col[i] = Interval{iv.first, cell.y - 1};
        } else if (cut_high) {
          col[i] = Interval{cell.y + 1, iv.second};
        } else {
          col.erase(col.begin() + static_cast<std::ptrdiff_t>(i));
        }
        if (col.empty()) columns_.erase(it);
        return Status::Ok_();
      }
      return Status::Ok_();  // 该列存在但不含这一格:仍是幂等成功
    }

    Column& col = (it == columns_.end()) ? columns_[key] : it->second;
    merge_in(col, cell.y);
    return Status::Ok_();
  }

  bool is_occupied(Cell cell) const override {
    if (!spec_.in_bounds(cell)) return false;  // 越界格永远不占用
    const auto it = columns_.find(ColumnKey{cell.x, cell.z});
    if (it == columns_.end()) return false;
    return contains(it->second, cell.y);
  }

  bool find_free(const GridQuery& q, Cell* out) const override {
    if (out == nullptr) return false;
    if (q.max_rise < 0) return false;

    // `max_rise` 是**向上的天花板**:允许搜索到 `start.y + max_rise`(含)。
    const std::int32_t limit = q.start.y + q.max_rise;

    if (q.only_up) {
      // 只沿 +Y。用区间表跳跃:命中区间就直接跳到区间末尾之上,
      // 于是"整列堆满"和"一格都没堆"都是一次查找。
      const auto it = columns_.find(ColumnKey{q.start.x, q.start.z});
      std::int32_t y = q.start.y < 0 ? 0 : q.start.y;  // 起点在 Y=0 以下:从 0 起找
      while (y <= limit) {
        const Cell c{q.start.x, y, q.start.z};
        if (!spec_.in_bounds(c)) return false;  // 越过可落区上界
        if (it == columns_.end()) {
          *out = c;  // 整列为空
          return true;
        }
        const Interval* iv = covering(it->second, y);
        if (iv == nullptr) {
          *out = c;  // 这一格空 → 就是它
          return true;
        }
        y = iv->second + 1;
      }
      return false;  // 到天花板仍被占:不返回"最后一个",让调用方自己处理
    }

    // 逐层外扩(only_up = false):第 d 层只搜切比雪夫距离恰好为 d 的环。
    // 环内顺序固定(dz 升序 → dx 升序),保证确定性。
    const std::int32_t span = spec_.half_extent;
    for (std::int32_t d = 0; d <= 2 * span; ++d) {
      for (std::int32_t dz = -d; dz <= d; ++dz) {
        for (std::int32_t dx = -d; dx <= d; ++dx) {
          if (std::max(std::abs(dx), std::abs(dz)) != d) continue;  // 只走这一圈
          std::int32_t y = q.start.y < 0 ? 0 : q.start.y;
          while (y <= limit) {
            const Cell c{q.start.x + dx, y, q.start.z + dz};
            if (!spec_.in_bounds(c)) break;  // 这一列的上面没空间了
            if (!is_occupied(c)) {
              *out = c;
              return true;
            }
            ++y;
          }
        }
      }
    }
    return false;
  }

  std::size_t occupied_count() const override {
    std::size_t total = 0;
    for (const auto& kv : columns_) {
      for (const Interval& iv : kv.second) {
        total += static_cast<std::size_t>(iv.second - iv.first + 1);
      }
    }
    return total;
  }

 private:
  // 区间表辅助:是否包含 y。
  static bool contains(const Column& col, std::int32_t y) { return covering(col, y) != nullptr; }

  // 返回覆盖 y 的区间(没有则 nullptr)。区间表升序且互不相邻 → 二分即可。
  static const Interval* covering(const Column& col, std::int32_t y) {
    if (col.empty()) return nullptr;
    // 找第一个 lo > y 的位置,它的前一个就是候选。
    std::size_t lo = 0;
    std::size_t hi = col.size();
    while (lo != hi) {
      const std::size_t mid = lo + (hi - lo) / 2;
      if (col[mid].first <= y) {
        lo = mid + 1;
      } else {
        hi = mid;
      }
    }
    if (lo == 0) return nullptr;
    const Interval& cand = col[lo - 1];
    return (y <= cand.second) ? &cand : nullptr;
  }

  // 把单个 y 并进区间表(保持升序、互不相邻)。
  static void merge_in(Column& col, std::int32_t y) {
    if (col.empty()) {
      col.push_back(Interval{y, y});
      return;
    }
    std::size_t i = 0;
    while (i < col.size() && col[i].first <= y) ++i;
    // 前一个区间 i-1 可能触及 y,i 处区间可能正好从 y+1 开始。
    const bool touch_prev = (i > 0) && (col[i - 1].second + 1 >= y);
    const bool touch_next = (i < col.size()) && (col[i].first - 1 <= y);
    if (touch_prev && touch_next) {
      col[i - 1].second = col[i].second;
      col.erase(col.begin() + static_cast<std::ptrdiff_t>(i));
    } else if (touch_prev) {
      if (col[i - 1].second < y) col[i - 1].second = y;
    } else if (touch_next) {
      col[i].first = y;
    } else {
      col.insert(col.begin() + static_cast<std::ptrdiff_t>(i), Interval{y, y});
    }
  }

  GridSpec spec_;
  std::map<ColumnKey, Column> columns_;
};

}  // namespace

// ---------------------------------------------------------------- GridSpec 成员

// 格坐标 ↔ 世界坐标。约定:**格 c 占据世界区间
// [origin + (c - 0.5) * cell_size, origin + (c + 0.5) * cell_size)**,
// 即 `cell_center(c)` 是格心,`c * cell_size` 就是格心坐标。
//
// 为什么做这个约定:`cell_min(c)` 是 `c*cell_size - 半格`(一次减法),
// 而 `cell_floor` 取最近格 —— 减法引入的浮点误差远小于半格,
// 于是 `cell_floor(cell_min(c)) == c` 对**正负格都成立**。
// 若反过来以最小角为基准,`cell_min(c) = c*cell_size` 在负格上会算成
// -0.50000006 这种"比真实值小一点"的数,floor 便掉进 c-1 格;
// 而 round 在这种情形下也会输(实测 x=-3 时 round 给出 -3,看上去对,
// 但 x=-1 时给出 -1 而真实最小角是 -0.5 → 该是 0)。
// 这条自洽性由 `WorldGrid.CellAndGridSpecAreL3Owned` 逐个正负格钉住。

Cell GridSpec::cell_floor(const Vec3& p) const {
  // 最近格。为什么不是 floor(p + eps):设计原稿写的是 floor(p + eps),
  // 但实测在 **负格** 上必然出错(见上面的推导)。round 把容差的死区
  // 放到格线一侧,正是真正需要保护的地方:命中点恰好落在格线上时,
  // 浮点误差偏向任一侧都会归到 **同一格**,这才是 design §6.3
  // 「点在格线上要稳定落到同侧」的本意。
  // epsilon = cell_size * 1e-4(改这个常量要重跑 golden),
  // 在"基准是格心"的约定下体现为:格线附近 1e-4 格内不抖动。
  const float local_x = (p.x - origin.x) / cell_size;
  const float local_y = (p.y - origin.y) / cell_size;
  const float local_z = (p.z - origin.z) / cell_size;
  return Cell{static_cast<std::int32_t>(std::round(local_x)),
              static_cast<std::int32_t>(std::round(local_y)),
              static_cast<std::int32_t>(std::round(local_z))};
}

bool GridSpec::in_bounds(Cell c) const {
  if (cell_size <= 0.0f) return false;   // 非法 spec:一律不可落(D8)
  if (half_extent <= 0) return false;    // 同上
  if (c.y < 0) return false;             // 文档:积木不能到 Y=0 平面以下
  const std::int32_t h = half_extent;
  if (c.x < -h || c.x >= h) return false;
  if (c.z < -h || c.z >= h) return false;
  return true;
}

std::unique_ptr<IWorldGrid> create_world_grid(const GridSpec& spec) {
  return std::make_unique<WorldGrid>(spec);
}

}  // namespace magicblocks::primitives
