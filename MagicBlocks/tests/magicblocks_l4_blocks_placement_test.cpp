// MagicBlocks L4 —— F-BL 落块吸附测试
//
// 设计依据:design §6.3 的 6 条吸附规则 + §6.4 的洪水找空位。
//
// 这一组测试的眼线是"点两下出三块"这类错位:吸附规则若把点到的格算偏一格,
// 或者命中被占格时"贴心地"返回最后一个空位,用户看到的是积木跳位置,
// 而程序不会报任何错。所以每条规则一条断言,以及一条"失败必须说不清原因"的断言。

#include <gtest/gtest.h>

#include <cmath>
#include <memory>
#include <vector>

#include "magicblocks/features/blocks/block_placement.h"
#include "magicblocks/primitives/camera.h"
#include "magicblocks/primitives/picker.h"
#include "magicblocks/primitives/world_grid.h"

namespace mbf = magicblocks::features::blocks;
namespace mbp = magicblocks::primitives;

namespace {

// 一个从上往下、略带俯角的相机,看向原点。
std::unique_ptr<mbp::ICamera> top_camera(int w = 200, int h = 160) {
  auto cam = mbp::create_camera();
  mbp::CameraDesc d;
  d.kind = mbp::ProjectionKind::Perspective;
  d.fov_y_degrees = 50.0f;
  d.near_plane = 0.1f;
  d.far_plane = 200.0f;
  d.viewport.width = static_cast<mbp::u32>(w);
  d.viewport.height = static_cast<mbp::u32>(h);
  EXPECT_TRUE(cam->set_desc(d).ok());
  mbp::CameraPose pose;
  pose.position = {0.0f, 12.0f, 0.0f};
  pose.target = {0.0f, 0.0f, 0.0f};
  pose.up = {0.0f, 0.0f, -1.0f};
  EXPECT_TRUE(cam->set_pose(pose).ok());
  return cam;
}

mbf::GridSpec default_spec() {
  mbf::GridSpec s;
  s.origin = {0.0f, 0.0f, 0.0f};
  s.cell_size = 0.5f;
  s.half_extent = 16;
  return s;
}

mbf::PlacementHit ground_hit(float x, float y, float z) {
  mbf::PlacementHit h;
  h.kind = mbf::PlacementHit::Kind::Ground;
  h.point = {x, y, z};
  h.normal = {0.0f, 1.0f, 0.0f};
  h.normal_known = true;
  h.distance = 1.0f;
  return h;
}

mbf::PlacementHit block_hit(int cx, int cy, int cz, float nx, float ny, float nz,
                            bool normal_known = true) {
  mbf::PlacementHit h;
  h.kind = mbf::PlacementHit::Kind::Block;
  h.block = mbf::BlockId{7};
  h.block_cell = mbf::Cell{cx, cy, cz};
  h.point = {static_cast<float>(cx) * 0.5f, static_cast<float>(cy) * 0.5f,
             static_cast<float>(cz) * 0.5f};
  h.normal = {nx, ny, nz};
  h.normal_known = normal_known;
  h.distance = 2.0f;
  return h;
}

}  // namespace

// ------------------------------------------------------------------

TEST(Placement, GroundHitSnapsToCellYZero) {
  const mbf::GridSpec spec = default_spec();
  // 点 (0.7, 0.0, -0.3):格心基准下 x=0.7 → 第 1.4 格 → 第 1 格;
  // z=-0.3 → 第 -0.6 格 → 第 -1 格。
  const mbf::SnapResult r =
      mbf::BlockPlacement::snap(spec, ground_hit(0.7f, 0.0f, -0.3f), mbf::BlockPlacement::SnapMode::Ground);
  ASSERT_TRUE(r.ok) << r.reason;
  EXPECT_EQ(r.cell, (mbf::Cell{1, 0, -1})) << "地面吸附算错了格";
  EXPECT_EQ(r.cell.y, 0) << "命中地面必须强制 y=0";
}

TEST(Placement, SelectedSameBlockStacksOnTop) {
  // design §6.3:**不看命中面法线**。点侧面也堆到上面。
  const mbf::GridSpec spec = default_spec();
  const mbf::SnapResult side =
      mbf::BlockPlacement::snap(spec, block_hit(2, 3, 4, 1.0f, 0.0f, 0.0f),
                                mbf::BlockPlacement::SnapMode::StackOnTop);
  ASSERT_TRUE(side.ok) << side.reason;
  EXPECT_EQ(side.cell, (mbf::Cell{2, 4, 4}))
      << "叠放必须恒定 +Y,不能跟着侧面法线跑到旁边";

  const mbf::SnapResult top =
      mbf::BlockPlacement::snap(spec, block_hit(2, 3, 4, 0.0f, 1.0f, 0.0f),
                                mbf::BlockPlacement::SnapMode::StackOnTop);
  ASSERT_TRUE(top.ok) << top.reason;
  EXPECT_EQ(top.cell, (mbf::Cell{2, 4, 4})) << "顶面与侧面叠放必须给出同一格";
}

TEST(Placement, TopFaceSnapsAboveAlongNormal) {
  const mbf::GridSpec spec = default_spec();
  const mbf::SnapResult r =
      mbf::BlockPlacement::snap(spec, block_hit(0, 0, 0, 0.0f, 1.0f, 0.0f),
                                mbf::BlockPlacement::SnapMode::AlongNormal);
  ASSERT_TRUE(r.ok) << r.reason;
  EXPECT_EQ(r.cell, (mbf::Cell{0, 1, 0})) << "顶面法线 +Y 应贴在正上方";
}

TEST(Placement, SideFacesSnapAlongNormal) {
  const mbf::GridSpec spec = default_spec();
  struct Case {
    float nx, ny, nz;
    mbf::Cell expect;
    const char* what;
  };
  const Case cases[] = {
      {1.0f, 0.0f, 0.0f, {1, 0, 0}, "+X 面"},
      {-1.0f, 0.0f, 0.0f, {-1, 0, 0}, "-X 面"},
      {0.0f, 0.0f, 1.0f, {0, 0, 1}, "+Z 面"},
      {0.0f, 0.0f, -1.0f, {0, 0, -1}, "-Z 面"},
  };
  for (const Case& c : cases) {
    const mbf::SnapResult r = mbf::BlockPlacement::snap(
        spec, block_hit(0, 0, 0, c.nx, c.ny, c.nz), mbf::BlockPlacement::SnapMode::AlongNormal);
    ASSERT_TRUE(r.ok) << c.what << ": " << r.reason;
    EXPECT_EQ(r.cell, c.expect) << c.what << " 贴块方向错了";
  }
}

TEST(Placement, BottomFaceBelowGroundIsRejected) {
  const mbf::GridSpec spec = default_spec();
  // 命中 y=0 那块的底面 → 沿 -Y 得到 y=-1,在地面以下 → 必须失败。
  const mbf::SnapResult r =
      mbf::BlockPlacement::snap(spec, block_hit(0, 0, 0, 0.0f, -1.0f, 0.0f),
                                mbf::BlockPlacement::SnapMode::AlongNormal);
  EXPECT_FALSE(r.ok) << "地面以下不允许落块(文档:积木不能移动到 Y=0 平面以下)";
  EXPECT_STRNE(r.reason, "") << "失败必须给出原因,不能静默返回一个格";

  // 但 y=1 那块的底面 → y=0,允许。
  const mbf::SnapResult above =
      mbf::BlockPlacement::snap(spec, block_hit(0, 1, 0, 0.0f, -1.0f, 0.0f),
                                mbf::BlockPlacement::SnapMode::AlongNormal);
  ASSERT_TRUE(above.ok) << above.reason;
  EXPECT_EQ(above.cell, (mbf::Cell{0, 0, 0}));
}

TEST(Placement, OccupiedCellFloodsUpward) {
  const mbf::GridSpec spec = default_spec();
  auto grid = mbp::create_world_grid(spec);
  ASSERT_TRUE(grid->set_occupied(mbf::Cell{0, 0, 0}, true).ok());
  ASSERT_TRUE(grid->set_occupied(mbf::Cell{0, 1, 0}, true).ok());

  const mbf::SnapResult r = mbf::BlockPlacement::settle(*grid, mbf::Cell{0, 0, 0});
  ASSERT_TRUE(r.ok) << r.reason;
  EXPECT_EQ(r.cell, (mbf::Cell{0, 2, 0})) << "被占时必须沿 +Y 找到第一个空位";

  // 空格则原样返回(不搜索)。
  const mbf::SnapResult free_cell = mbf::BlockPlacement::settle(*grid, mbf::Cell{1, 0, 0});
  ASSERT_TRUE(free_cell.ok) << free_cell.reason;
  EXPECT_EQ(free_cell.cell, (mbf::Cell{1, 0, 0}));
}

TEST(Placement, FullColumnReportsFailureNotLastCell) {
  // 这一条是"静默贴心地返回最后一个能放的位置"的守门人。
  const mbf::GridSpec spec = default_spec();
  auto grid = mbp::create_world_grid(spec);
  for (int y = 0; y <= 8; ++y) ASSERT_TRUE(grid->set_occupied(mbf::Cell{0, y, 0}, true).ok());

  const mbf::SnapResult r = mbf::BlockPlacement::settle(*grid, mbf::Cell{0, 0, 0}, /*max_rise=*/8);
  EXPECT_FALSE(r.ok) << "整列占满必须失败,不能返回 y=8 那种'最后一个'位置";
  EXPECT_STRNE(r.reason, "");

  // 越界候选格也要分开报错(不是"这一列满了")。
  const mbf::SnapResult oob = mbf::BlockPlacement::settle(*grid, mbf::Cell{99, 0, 0});
  EXPECT_FALSE(oob.ok);
}

TEST(Placement, UnsnappableNormalFailsLoudly) {
  // 法线未知(没给窄相位)时不能猜方向 —— 猜错的表现为"点顶面却往旁边长"。
  const mbf::GridSpec spec = default_spec();
  const mbf::SnapResult unknown = mbf::BlockPlacement::snap(
      spec, block_hit(0, 0, 0, 0.0f, 1.0f, 0.0f, /*normal_known=*/false),
      mbf::BlockPlacement::SnapMode::AlongNormal);
  EXPECT_FALSE(unknown.ok) << "法线未知必须失败,不许猜";
  EXPECT_STRNE(unknown.reason, "");

  // 非轴向法线(斜着打到曲面上)同样无定义。
  const mbf::SnapResult diagonal = mbf::BlockPlacement::snap(
      spec, block_hit(0, 0, 0, 0.577f, 0.577f, 0.577f), mbf::BlockPlacement::SnapMode::AlongNormal);
  EXPECT_FALSE(diagonal.ok) << "斜法线沿法线贴块没有定义,必须失败";
  EXPECT_STRNE(diagonal.reason, "");
}

TEST(Placement, RaycastFindsGroundAndBlocks) {
  // 集成一小段:相机 → 射线 → 命中判定。
  const mbf::GridSpec spec = default_spec();
  const mbf::BlockPlacement bp(spec);
  auto cam = top_camera();

  // 空场景 → 点屏幕中心必然命中地面(相机正对原点)。
  const std::vector<mbf::PickableBlock> empty;
  const mbf::PlacementHit ground = bp.raycast(*cam, 100.0f, 80.0f, empty);
  EXPECT_EQ(ground.kind, mbf::PlacementHit::Kind::Ground) << "空场景中心点应该命中地面";
  EXPECT_EQ(ground.normal, (mbp::Vec3{0.0f, 1.0f, 0.0f}));
  EXPECT_TRUE(ground.normal_known);

  // 在原点放一块 → 中心点应命中它(且挡住地面)。
  const std::vector<mbf::PickableBlock> one = {{mbf::BlockId{1}, mbf::Cell{0, 0, 0}}};
  const mbf::PlacementHit block = bp.raycast(*cam, 100.0f, 80.0f, one);
  EXPECT_EQ(block.kind, mbf::PlacementHit::Kind::Block) << "原点有块时中心点应该命中积木";
  EXPECT_EQ(block.block_cell, (mbf::Cell{0, 0, 0}));
  EXPECT_LT(block.distance, ground.distance) << "积木在原点上方,应比地面更近";

  // 没给窄相位 → 法线未知(不编造)。这条把 GAP-P1 的修复钉在这里:
  // 落块逻辑依赖 normal_known 而不是盲信 normal。
  EXPECT_FALSE(block.normal_known) << "没给窄相位时命中积木必须标法线未知";
}

TEST(Placement, ResolvePlacementEndToEndPicksAnEmptyCell) {
  // 把 §6.1 的 7 步串起来跑一次,确认不会在集成处丢东西。
  const mbf::GridSpec spec = default_spec();
  auto cam = top_camera();
  auto grid = mbp::create_world_grid(spec);

  // 先占住地面中心那格,看看 resolve 会不会把落点抬上去。
  const mbf::PlacementHit probe =
      mbf::BlockPlacement(spec).raycast(*cam, 100.0f, 80.0f, {});
  ASSERT_EQ(probe.kind, mbf::PlacementHit::Kind::Ground);
  const mbf::Cell center = mbf::BlockPlacement::snap(spec, probe, mbf::BlockPlacement::SnapMode::Ground).cell;
  ASSERT_TRUE(grid->set_occupied(center, true).ok());

  mbf::Cell out{};
  const mbp::Status st = mbf::resolve_placement(*cam, 100.0f, 80.0f, {}, *grid, nullptr, &out);
  ASSERT_TRUE(st.ok()) << st.message;
  EXPECT_EQ(out.x, center.x);
  EXPECT_EQ(out.z, center.z);
  EXPECT_EQ(out.y, center.y + 1) << "中心格被占时 resolve 应该把落点沿 +Y 抬一格";
}
