// MagicBlocks L3 —— IWorldGrid(总 spec P10)单元测试
//
// 设计依据:design §3.2.1 / §6.4 / §11 A1。
//
// 这一组测试的立场:**`find_free` 是会改用户意图的函数**。
// 它一旦"贴心地"返回最后一个能放的位置,用户的点击就会被悄悄挪走 ——
// 不崩、不报错、只在用户觉得"积木怎么跳了一下"时显形。
// 所以这里的断言围绕三条纪律:
//   1. 越界必须**报错**(Status::Invalid),不能 clamp、不能静默忽略;
//   2. 找不到必须**返回 false 且不写 out**,不能返回"近似值";
//   3. 同样的输入必须给出**逐位相同**的答案(穷举比对两遍)。

#include <gtest/gtest.h>

#include <set>
#include <type_traits>
#include <vector>

#include "magicblocks/device/result.h"
#include "magicblocks/primitives/types.h"
#include "magicblocks/primitives/world_grid.h"

namespace mbp = magicblocks::primitives;

namespace {

mbp::GridSpec small_spec() {
  mbp::GridSpec s;
  s.origin = {0.0f, 0.0f, 0.0f};
  s.cell_size = 0.5f;
  s.half_extent = 2;  // x,z ∈ [-2, 1]
  return s;
}

bool set_ok(mbp::IWorldGrid& g, int x, int y, int z, bool occ = true) {
  const mbp::Status st = g.set_occupied(mbp::Cell{x, y, z}, occ);
  return st.code == magicblocks::device::StatusCode::Ok;
}

std::set<mbp::Cell> all_cells(const mbp::GridSpec& spec, int y_max) {
  std::set<mbp::Cell> cells;
  for (int y = 0; y <= y_max; ++y) {
    for (int z = -spec.half_extent; z < spec.half_extent; ++z) {
      for (int x = -spec.half_extent; x < spec.half_extent; ++x) cells.insert(mbp::Cell{x, y, z});
    }
  }
  return cells;
}

}  // namespace

// ------------------------------------------------------------------

TEST(WorldGrid, EmptyFindFree) {
  auto g = mbp::create_world_grid(small_spec());
  ASSERT_NE(g, nullptr);
  EXPECT_EQ(g->occupied_count(), 0u);

  mbp::GridQuery q;
  q.start = mbp::Cell{0, 0, 0};
  mbp::Cell out{-99, -99, -99};
  ASSERT_TRUE(g->find_free(q, &out)) << "空网格上找不到空位,说明 find_free 根本不工作";
  EXPECT_EQ(out, (mbp::Cell{0, 0, 0})) << "空网格上 find_free 必须原样返回起点";
}

TEST(WorldGrid, SkipsOccupiedColumn) {
  auto g = mbp::create_world_grid(small_spec());
  ASSERT_TRUE(set_ok(*g, 0, 0, 0));
  ASSERT_TRUE(set_ok(*g, 0, 1, 0));
  ASSERT_TRUE(set_ok(*g, 0, 2, 0));
  EXPECT_EQ(g->occupied_count(), 3u);

  mbp::GridQuery q;
  q.start = mbp::Cell{0, 0, 0};
  mbp::Cell out{};
  ASSERT_TRUE(g->find_free(q, &out));
  EXPECT_EQ(out, (mbp::Cell{0, 3, 0})) << "必须跳到已占用区间之上,而不是逐格返回第一个被占的格";

  // 中间挖洞:0,1,3 被占,2 空 → 必须返回 2。
  ASSERT_TRUE(set_ok(*g, 0, 2, 0, false));
  EXPECT_EQ(g->occupied_count(), 2u);
  q.start = mbp::Cell{0, 0, 0};
  ASSERT_TRUE(g->find_free(q, &out));
  EXPECT_EQ(out, (mbp::Cell{0, 2, 0})) << "列中间的洞必须被找到";
}

TEST(WorldGrid, RespectsMaxRise) {
  auto g = mbp::create_world_grid(small_spec());
  // 把 0..4 占满,天花板设到 5。
  for (int y = 0; y <= 4; ++y) ASSERT_TRUE(set_ok(*g, 1, y, 1));

  mbp::GridQuery q;
  q.start = mbp::Cell{1, 0, 1};
  q.max_rise = 4;  // 只允许到 y=4 — 正好全被占
  mbp::Cell out{-7, -7, -7};
  EXPECT_FALSE(g->find_free(q, &out)) << "max_rise 覆盖范围内全被占,必须返回 false";
  EXPECT_EQ(out, (mbp::Cell{-7, -7, -7})) << "失败时绝不能写 out(否则调用方会拿到假位置)";

  q.max_rise = 5;  // 允许到 y=5
  q.only_up = true;
  ASSERT_TRUE(g->find_free(q, &out));
  EXPECT_EQ(out, (mbp::Cell{1, 5, 1}));
}

TEST(WorldGrid, RejectsBelowGroundAndOutOfExtent) {
  auto g = mbp::create_world_grid(small_spec());

  // y < 0:文档要求"积木不能移动到 Y=0 平面以下" → 越界报错,且不改状态。
  const auto below = g->set_occupied(mbp::Cell{0, -1, 0}, true);
  EXPECT_FALSE(below.ok()) << "y<0 必须报错,不能静默忽略";
  EXPECT_EQ(below.code, magicblocks::device::StatusCode::InvalidArgument);
  EXPECT_FALSE(below.message.empty()) << "错误必须带人类可读的说明(D8)";
  EXPECT_EQ(g->occupied_count(), 0u) << "报错的 set_occupied 不能留下副作用";
  EXPECT_FALSE(g->is_occupied(mbp::Cell{0, -1, 0}));

  // x/z 越界(half_extent=2 → 合法范围 [-2, 1])。
  for (const mbp::Cell c :
       {mbp::Cell{2, 0, 0}, mbp::Cell{-3, 0, 0}, mbp::Cell{0, 0, 2}, mbp::Cell{0, 0, -3}}) {
    const auto st = g->set_occupied(c, true);
    EXPECT_FALSE(st.ok()) << "cell {" << c.x << "," << c.y << "," << c.z << "} 越界必须报错";
    EXPECT_FALSE(g->is_occupied(c));
  }
  EXPECT_EQ(g->occupied_count(), 0u);

  // 边界内侧的格子必须**能**设置(不然就是"越界判定写宽了")。
  EXPECT_TRUE(set_ok(*g, 1, 0, 1));
  EXPECT_TRUE(set_ok(*g, -2, 0, -2));
  EXPECT_EQ(g->occupied_count(), 2u);
}

TEST(WorldGrid, StartInsideOccupiedStillEscapes) {
  auto g = mbp::create_world_grid(small_spec());
  // 整段 0..9 连续占用,起点落在区间**中间**。
  for (int y = 0; y <= 9; ++y) ASSERT_TRUE(set_ok(*g, -1, y, 1));

  mbp::GridQuery q;
  q.start = mbp::Cell{-1, 4, 1};  // 区间正中
  mbp::Cell out{};
  ASSERT_TRUE(g->find_free(q, &out));
  EXPECT_EQ(out, (mbp::Cell{-1, 10, 1})) << "起点在占用区间内部时必须走出整段区间,不能就地返回起点";
}

TEST(WorldGrid, AllFullColumnFailsLoudly) {
  auto g = mbp::create_world_grid(small_spec());
  // 从 0 起连续堆满 max_rise(64)所覆盖的整段 0..64。
  // 若只堆到 31 就没测到"到天花板仍被占"这条路径 —— y=32 是空的,find_free
  // 会正确地返回它,于是测试会因为**自己铺的关卡不够满**而红。
  for (int y = 0; y <= 64; ++y) ASSERT_TRUE(set_ok(*g, 0, y, 0));

  mbp::GridQuery q;
  q.start = mbp::Cell{0, 0, 0};
  mbp::Cell out{-42, -42, -42};
  EXPECT_FALSE(g->find_free(q, &out))
      << "0..64 全占且 max_rise=64,必须返回 false(不是返回最后一个位置)";
  EXPECT_EQ(out, (mbp::Cell{-42, -42, -42})) << "失败时 out 必须原封不动";

  // 让 32 这一格空出来:这才叫"有空位",必须返回它。
  // 这条同时验证上一段的 false 是"真没有空位"而不是"懒得找了"。
  ASSERT_TRUE(set_ok(*g, 0, 32, 0, false));
  q.start = mbp::Cell{0, 0, 0};
  ASSERT_TRUE(g->find_free(q, &out)) << "32 空了却还找不到,说明跳跃逻辑跳过了它";
  EXPECT_EQ(out, (mbp::Cell{0, 32, 0}));
}

TEST(WorldGrid, ClearResetsAndFalseReleases) {
  auto g = mbp::create_world_grid(small_spec());
  ASSERT_TRUE(set_ok(*g, 0, 0, 0));
  ASSERT_TRUE(set_ok(*g, 0, 1, 0));
  ASSERT_TRUE(set_ok(*g, 1, 0, -1));
  EXPECT_EQ(g->occupied_count(), 3u);

  // 取消一个本来就空的格子:幂等成功,不改计数。
  EXPECT_TRUE(set_ok(*g, 1, 5, 1, false));
  EXPECT_EQ(g->occupied_count(), 3u);

  // 取消中间一格 → 区间分裂,计数 -1。
  ASSERT_TRUE(set_ok(*g, 0, 0, 0, false));
  EXPECT_EQ(g->occupied_count(), 2u);
  EXPECT_FALSE(g->is_occupied(mbp::Cell{0, 0, 0}));
  EXPECT_TRUE(g->is_occupied(mbp::Cell{0, 1, 0}));

  // clear 之后一切归零,spec 不变。
  const mbp::GridSpec before = g->spec();
  g->clear();
  EXPECT_EQ(g->occupied_count(), 0u);
  EXPECT_FALSE(g->is_occupied(mbp::Cell{0, 1, 0}));
  EXPECT_EQ(g->spec(), before) << "clear 只清占用,不能改 spec";
}

TEST(WorldGrid, DeterministicUnderRepeatedQueries) {
  auto g = mbp::create_world_grid(small_spec());
  // 用固定模式铺一层,让 index 顺序与插入顺序不同(测"顺序不渗透进结果")。
  for (int z = -2; z < 2; ++z) {
    for (int x = -2; x < 2; ++x) {
      if (((x + 2) + (z + 2) * 4) % 3 == 0) ASSERT_TRUE(set_ok(*g, x, 0, z));
    }
  }

  // 正插一遍的结果,与同样的内容**反序**重插一遍的结果,必须逐格相同 ——
  // 且与穷举出的"最小空 y"完全一致。
  const std::set<mbp::Cell> occupied = [&] {
    std::set<mbp::Cell> s;
    for (int z = -2; z < 2; ++z)
      for (int x = -2; x < 2; ++x)
        if (((x + 2) + (z + 2) * 4) % 3 == 0) s.insert(mbp::Cell{x, 0, z});
    return s;
  }();

  auto reverse = mbp::create_world_grid(small_spec());
  std::vector<mbp::Cell> rev(occupied.rbegin(), occupied.rend());
  for (const mbp::Cell& c : rev) ASSERT_TRUE(set_ok(*reverse, c.x, c.y, c.z));
  EXPECT_EQ(reverse->occupied_count(), g->occupied_count());

  int checked = 0;
  for (int z = -2; z < 2; ++z) {
    for (int x = -2; x < 2; ++x) {
      mbp::GridQuery q;
      q.start = mbp::Cell{x, 0, z};
      mbp::Cell a{-1, -1, -1};
      mbp::Cell b{-1, -1, -1};
      const bool ok_a = g->find_free(q, &a);
      const bool ok_b = reverse->find_free(q, &b);
      ASSERT_EQ(ok_a, ok_b);
      ASSERT_TRUE(ok_a);
      EXPECT_EQ(a, b) << "插入顺序改变了 find_free 的结果(x=" << x << ", z=" << z << ")";

      // 穷举判定:该列最矮的空 y。
      int expect_y = 0;
      while (occupied.count(mbp::Cell{x, expect_y, z}) != 0) ++expect_y;
      EXPECT_EQ(a.y, expect_y) << "find_free 与穷举不一致";
      ++checked;
    }
  }
  EXPECT_EQ(checked, 16);

  // 重复查询同一问题 5 次,答案必须逐位相同。
  mbp::GridQuery q;
  q.start = mbp::Cell{0, 0, 0};
  mbp::Cell first{};
  ASSERT_TRUE(g->find_free(q, &first));
  for (int i = 0; i < 5; ++i) {
    mbp::Cell again{};
    ASSERT_TRUE(g->find_free(q, &again));
    EXPECT_EQ(again, first);
  }
}

TEST(WorldGrid, CellAndGridSpecAreL3Owned) {
  // design Q-BL-9:Cell / GridSpec **只有 L3 一处定义**。L4 若另声明一份,
  // 这两条断言会直接编译失败 —— 这比任何文档都可靠。
  // 未来 `features::blocks` 落地后,同一组断言会在那边再写一遍(见 F-BL 测试)。
  static_assert(std::is_same_v<decltype(mbp::GridSpec::half_extent), std::int32_t>);
  static_assert(std::is_same_v<decltype(mbp::Cell::x), std::int32_t>);
  // 纯 POD(可直接 memcpy、跨编译器布局稳定)。
  static_assert(std::is_standard_layout_v<mbp::Cell>);
  static_assert(std::is_standard_layout_v<mbp::GridSpec>);
  static_assert(std::is_trivially_copyable_v<mbp::Cell>);

  // 格坐标 ↔ 世界坐标必须自洽:用格心反解回来就是原格(正负格都算上)。
  // 这条是负格杀手 —— 以最小角为基准的实现会在 x<0 处归到相邻格。
  const mbp::GridSpec spec = mbp::GridSpec::Default();
  EXPECT_EQ(spec.cell_size, 0.5f);
  EXPECT_EQ(spec.half_extent, 16);
  for (int y = 0; y < 4; ++y) {
    for (int z = -3; z <= 3; ++z) {
      for (int x = -3; x <= 3; ++x) {
        const mbp::Cell c{x, y, z};
        EXPECT_EQ(spec.cell_floor(spec.cell_center(c)), c)
            << "cell_center/cell_floor 不自洽 (" << x << "," << y << "," << z << ")";
      }
    }
  }
  // 格最小角落在**格线上**,归到哪一侧不作要求(容差正是为此存在),
  // 但必须稳定:同一格的最小角两次查询给出同一格。
  for (int x = -3; x <= 3; ++x) {
    const mbp::Cell c{x, 0, 0};
    EXPECT_EQ(spec.cell_floor(spec.cell_min(c)), spec.cell_floor(spec.cell_min(c)));
  }

  // 容差:格线上有 ±eps 的噪声时,两次查询必须归到**同一格**。
  // 注意不能断言"落在下侧"或"落在上侧" —— 契约只是"稳定"。
  const mbp::Vec3 on_line{1.0f, 0.0f, 0.0f};  // x = 1.0 是第 2 格与第 3 格的分界
  const mbp::Vec3 on_line_lo{on_line.x - spec.cell_size * 1e-6f, 0.0f, 0.0f};
  const mbp::Vec3 on_line_hi{on_line.x + spec.cell_size * 1e-6f, 0.0f, 0.0f};
  EXPECT_EQ(spec.cell_floor(on_line), spec.cell_floor(on_line_lo));
  EXPECT_EQ(spec.cell_floor(on_line), spec.cell_floor(on_line_hi))
      << "格线上的点必须稳定归到同一格,不能随浮点误差在两侧抖动";
  // 远离开格线的点必须落在正确的格。基准是**格心**(origin + c*cell_size),
  // 所以 0.45 属于第 1 格(它的区间是 [0.25, 0.75)),0.95 属于第 2 格。
  const mbp::Vec3 in_cell_1{0.45f, 0.0f, 0.0f};
  EXPECT_EQ(spec.cell_floor(in_cell_1).x, 1);
  const mbp::Vec3 in_cell_2{0.95f, 0.0f, 0.0f};
  EXPECT_EQ(spec.cell_floor(in_cell_2).x, 2);
}
