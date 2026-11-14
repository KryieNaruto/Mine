// MagicBlocks L4 —— F-BL 交互会话(BlockSession)测试
//
// 设计依据:design §8.1(InputIntent)/ §8.2(状态机)/ A7 / A8 验收项。
//
// 这一组测试盯的是"语义优先级"这类错:Q-BL-10 若把 Tap 命中块做成"叠放",
// 用户就永远选不中;Q-BL-4 若把选中态点空地做成"只清选中不落块",
// 用户会觉得点了没反应。两者都不会崩、不会报错,只会让交互手感莫名。
// 所以每条状态转移一条断言,失败必须能说出原因。
//
// 相机用一个正俯视 —— 屏幕坐标到世界格的换算就是线性的,断言可以直接写死像素。

#include <gtest/gtest.h>

#include <memory>
#include <string>
#include <vector>

#include "magicblocks/features/blocks/block_document.h"
#include "magicblocks/features/blocks/block_placement.h"
#include "magicblocks/features/blocks/block_session.h"
#include "magicblocks/primitives/camera.h"
#include "magicblocks/primitives/world_grid.h"

namespace mbf = magicblocks::features::blocks;
namespace mbp = magicblocks::primitives;

namespace {

// 正俯视相机:从 (0,12,0) 看向原点,up = -Z。
// 于是屏幕 x → 世界 +X,屏幕 y → 世界 +Z,像素与世界单位成线性关系。
std::unique_ptr<mbp::ICamera> top_camera(int w = 200, int h = 200) {
  auto cam = mbp::create_camera();
  mbp::CameraDesc d;
  d.kind = mbp::ProjectionKind::Perspective;
  d.fov_y_degrees = 50.0f;
  d.near_plane = 0.1f;
  d.far_plane = 200.0f;
  d.viewport.width = static_cast<mbp::u32>(w);
  d.viewport.height = static_cast<mbp::u32>(h);
  if (!cam->set_desc(d).ok()) return nullptr;
  mbp::CameraPose pose;
  pose.position = {0.0f, 12.0f, 0.0f};
  pose.target = {0.0f, 0.0f, 0.0f};
  pose.up = {0.0f, 0.0f, -1.0f};
  if (!cam->set_pose(pose).ok()) return nullptr;
  return cam;
}

mbf::GridSpec default_spec() {
  mbf::GridSpec s;
  s.origin = {0.0f, 0.0f, 0.0f};
  s.cell_size = 0.5f;
  s.half_extent = 16;
  return s;
}

// 一个把"会话 + 文档 + 放置 + 相机"打包的夹具,
// 免得每个用例重复 4 行构造、还容易漏掉某个成员为 nullptr。
struct Rig {
  std::unique_ptr<mbp::ICamera> camera;
  mbf::BlockDocument doc;
  mbf::BlockPlacement placement;
  std::unique_ptr<mbf::BlockSession> session;

  explicit Rig(mbf::GridSpec spec = default_spec())
      : camera(top_camera()), doc(spec), placement(spec) {
    session = std::make_unique<mbf::BlockSession>(&doc, &placement, camera.get());
  }

  mbf::InputIntent tap(float px, float py) {
    mbf::InputIntent in;
    in.kind = mbf::InputIntent::Kind::Tap;
    in.px = px;
    in.py = py;
    return in;
  }
  mbf::InputIntent kind(mbf::InputIntent::Kind k) {
    mbf::InputIntent in;
    in.kind = k;
    return in;
  }
  mbf::IntentOutcome feed(const mbf::InputIntent& in) { return session->on_intent(in); }
};

// 找一个"射线正好穿过目标世界点"的屏幕像素。
//
// 不手推投影公式:直接用相机的 view_proj 把世界点投到 NDC 再转像素。
// 这样断言不依赖我脑内的矩阵约定(行/列主序、y 轴朝向),
// 一旦相机约定变了,测试跟着变而不是悄悄测错。
void world_to_screen(const mbp::ICamera& cam, mbp::Vec3 p, float* px, float* py) {
  const mbp::Mat4& vp = cam.view_proj_matrix();
  // Mat4 是列主序:at(col,row) = m[col*4+row]。
  const float x = vp.at(0, 0) * p.x + vp.at(1, 0) * p.y + vp.at(2, 0) * p.z + vp.at(3, 0);
  const float y = vp.at(0, 1) * p.x + vp.at(1, 1) * p.y + vp.at(2, 1) * p.z + vp.at(3, 1);
  const float w = vp.at(0, 3) * p.x + vp.at(1, 3) * p.y + vp.at(2, 3) * p.z + vp.at(3, 3);
  const float iw = (w == 0.0f) ? 1.0f : 1.0f / w;
  *px = (x * iw * 0.5f + 0.5f) * static_cast<float>(cam.desc().viewport.width);
  *py = (1.0f - (y * iw * 0.5f + 0.5f)) * static_cast<float>(cam.desc().viewport.height);
}

// 点在某个格心正上方的屏幕位置(用于"点中已存在的块")。
void screen_of_cell(const Rig& rig, mbf::Cell c, float* px, float* py) {
  world_to_screen(*rig.camera, rig.doc.grid().cell_center(c), px, py);
}

}  // namespace

// ------------------------------------------------------------------ 基础

TEST(BlockSession, ConstructsIdleWithNoSelection) {
  Rig rig;
  EXPECT_EQ(rig.session->state(), mbf::SessionState::Idle);
  EXPECT_FALSE(rig.session->has_selection());
  EXPECT_EQ(rig.session->doc_hash(), rig.doc.hash());
}

TEST(BlockSession, MissingCameraFailsLoudly) {
  mbf::BlockDocument doc(default_spec());
  mbf::BlockPlacement placement(default_spec());
  mbf::BlockSession s(&doc, &placement, nullptr);
  mbf::InputIntent in;
  in.kind = mbf::InputIntent::Kind::Tap;
  const auto out = s.on_intent(in);
  EXPECT_FALSE(out.ok());
  EXPECT_EQ(doc.block_count(), 0u);
}

// A7:Tap 空地 → 落块(Q-BL-10 表中 "Idle + 空地")
TEST(BlockSession, TapOnGroundPlacesBlock) {
  Rig rig;
  float px = 0.0f, py = 0.0f;
  screen_of_cell(rig, mbf::Cell{0, 0, 0}, &px, &py);
  const auto out = rig.feed(rig.tap(px, py));
  EXPECT_TRUE(out.ok()) << out.error;
  EXPECT_TRUE(out.doc_changed);
  EXPECT_EQ(rig.doc.block_count(), 1u);
  // 落在原点上,且 Idle 下点空地**不该**进入选中态。
  EXPECT_EQ(rig.doc.blocks()[0].cell.x, 0);
  EXPECT_EQ(rig.doc.blocks()[0].cell.y, 0);
  EXPECT_EQ(rig.session->state(), mbf::SessionState::Idle);
}

// Q-BL-10:Idle 命中积木 → **选中**,不叠放。
// 若这里叠了,用户就永远选不中(BL-3 死锁),所以这条是状态机的守门测试。
TEST(BlockSession, TapOnExistingBlockSelectsNotStacks) {
  Rig rig;
  // 手工放一块,再点它。
  mbf::Block b;
  b.cell = mbf::Cell{0, 0, 0};
  const mbf::BlockId id = rig.doc.add(b);
  ASSERT_TRUE(id.valid());

  float px = 0.0f, py = 0.0f;
  screen_of_cell(rig, mbf::Cell{0, 0, 0}, &px, &py);
  const auto out = rig.feed(rig.tap(px, py));
  EXPECT_TRUE(out.ok()) << out.error;
  EXPECT_EQ(rig.session->state(), mbf::SessionState::Selected);
  EXPECT_EQ(rig.session->selected(), id);
  // 没有叠块。
  EXPECT_EQ(rig.doc.block_count(), 1u);
}

// Q-BL-10:选中同一块 → 在它**上面**叠一块(BL-2)。
TEST(BlockSession, TapSameBlockAgainStacksOnTop) {
  Rig rig;
  mbf::Block b;
  b.cell = mbf::Cell{0, 0, 0};
  const mbf::BlockId id = rig.doc.add(b);
  ASSERT_TRUE(id.valid());

  float px = 0.0f, py = 0.0f;
  screen_of_cell(rig, mbf::Cell{0, 0, 0}, &px, &py);
  ASSERT_TRUE(rig.feed(rig.tap(px, py)).ok());  // 第一次:选中

  const auto out = rig.feed(rig.tap(px, py));  // 第二次:叠放
  EXPECT_TRUE(out.ok()) << out.error;
  EXPECT_TRUE(out.doc_changed);
  ASSERT_EQ(rig.doc.block_count(), 2u);
  // 新块在 y+1,且仍然选中原来那块(不是新块、也没被取消)。
  EXPECT_EQ(rig.session->selected(), id);
  EXPECT_EQ(rig.session->state(), mbf::SessionState::Selected);
  EXPECT_NE(rig.doc.block_at(mbf::Cell{0, 1, 0}), nullptr);
}

// Q-BL-10:选中 A 后点 B → 切换选中,不叠。
TEST(BlockSession, TapOtherBlockSwitchesSelection) {
  Rig rig;
  mbf::Block a;
  a.cell = mbf::Cell{0, 0, 0};
  mbf::Block b;
  b.cell = mbf::Cell{2, 0, 0};
  const mbf::BlockId ida = rig.doc.add(a);
  const mbf::BlockId idb = rig.doc.add(b);
  ASSERT_TRUE(ida.valid() && idb.valid());

  float ax = 0.0f, ay = 0.0f, bx = 0.0f, by = 0.0f;
  screen_of_cell(rig, mbf::Cell{0, 0, 0}, &ax, &ay);
  screen_of_cell(rig, mbf::Cell{2, 0, 0}, &bx, &by);

  ASSERT_TRUE(rig.feed(rig.tap(ax, ay)).ok());
  EXPECT_EQ(rig.session->selected(), ida);

  const auto out = rig.feed(rig.tap(bx, by));
  EXPECT_TRUE(out.ok()) << out.error;
  EXPECT_EQ(rig.session->selected(), idb);
  EXPECT_EQ(rig.doc.block_count(), 2u);  // 没有叠块
}

// A7 / Q-BL-4:选中态点空地 → **落块 + 清选中**,两条都要满足。
TEST(BlockSession, TapEmptyWhileSelectedPlacesAndClearsSelection) {
  Rig rig;
  mbf::Block a;
  a.cell = mbf::Cell{0, 0, 0};
  const mbf::BlockId ida = rig.doc.add(a);
  ASSERT_TRUE(ida.valid());

  float ax = 0.0f, ay = 0.0f;
  screen_of_cell(rig, mbf::Cell{0, 0, 0}, &ax, &ay);
  ASSERT_TRUE(rig.feed(rig.tap(ax, ay)).ok());
  ASSERT_EQ(rig.session->selected(), ida);

  // 点在别处的空地。
  float ex = 0.0f, ey = 0.0f;
  screen_of_cell(rig, mbf::Cell{3, 0, 2}, &ex, &ey);
  const auto out = rig.feed(rig.tap(ex, ey));
  EXPECT_TRUE(out.ok()) << out.error;
  EXPECT_TRUE(out.doc_changed);
  // 落块(2 块)且清选中。
  EXPECT_EQ(rig.doc.block_count(), 2u);
  EXPECT_FALSE(rig.session->has_selection());
  EXPECT_EQ(rig.session->state(), mbf::SessionState::Idle);
}

// A7:Delete 删掉选中块并回到 Idle。
TEST(BlockSession, DeleteRemovesSelectedAndReturnsToIdle) {
  Rig rig;
  mbf::Block a;
  a.cell = mbf::Cell{0, 0, 0};
  const mbf::BlockId ida = rig.doc.add(a);
  ASSERT_TRUE(ida.valid());

  float ax = 0.0f, ay = 0.0f;
  screen_of_cell(rig, mbf::Cell{0, 0, 0}, &ax, &ay);
  ASSERT_TRUE(rig.feed(rig.tap(ax, ay)).ok());
  ASSERT_EQ(rig.session->selected(), ida);

  const auto out = rig.feed(rig.kind(mbf::InputIntent::Kind::DeleteSelected));
  EXPECT_TRUE(out.ok()) << out.error;
  EXPECT_TRUE(out.doc_changed);
  EXPECT_EQ(rig.doc.block_count(), 0u);
  EXPECT_EQ(rig.session->state(), mbf::SessionState::Idle);
  EXPECT_FALSE(rig.session->has_selection());
}

// Delete 在没有选中时必须报错,而不是静默成功。
TEST(BlockSession, DeleteWithoutSelectionFailsLoudly) {
  Rig rig;
  const auto out = rig.feed(rig.kind(mbf::InputIntent::Kind::DeleteSelected));
  EXPECT_FALSE(out.ok());
  EXPECT_FALSE(out.error.empty());
}

// SetShape / SetColor 影响随后落的块。
TEST(BlockSession, SetShapeAndColorAffectNextPlacement) {
  Rig rig;
  mbf::InputIntent sh;
  sh.kind = mbf::InputIntent::Kind::SetShape;
  sh.shape = static_cast<std::uint8_t>(mbf::BlockShape::Cylinder);
  ASSERT_TRUE(rig.feed(sh).ok());
  EXPECT_EQ(rig.session->pending_shape(), mbf::BlockShape::Cylinder);

  mbf::InputIntent co;
  co.kind = mbf::InputIntent::Kind::SetColor;
  co.color = {0.1f, 0.2f, 0.3f, 1.0f};
  ASSERT_TRUE(rig.feed(co).ok());
  EXPECT_FLOAT_EQ(rig.session->pending_color().g, 0.2f);

  float px = 0.0f, py = 0.0f;
  screen_of_cell(rig, mbf::Cell{0, 0, 0}, &px, &py);
  ASSERT_TRUE(rig.feed(rig.tap(px, py)).ok());
  ASSERT_EQ(rig.doc.block_count(), 1u);
  EXPECT_EQ(rig.doc.blocks()[0].shape, mbf::BlockShape::Cylinder);
  EXPECT_FLOAT_EQ(rig.doc.blocks()[0].color.b, 0.3f);
}

// 越界的形状枚举与颜色分量必须被拒,不能静默 clamp
// (静默 clamp 会让脚本里的期望值对不上却不报错)。
TEST(BlockSession, SetShapeAndColorRejectInvalidValues) {
  Rig rig;
  mbf::InputIntent sh;
  sh.kind = mbf::InputIntent::Kind::SetShape;
  sh.shape = 200;
  EXPECT_FALSE(rig.feed(sh).ok());

  mbf::InputIntent co;
  co.kind = mbf::InputIntent::Kind::SetColor;
  co.color = {5.0f, 0.0f, 0.0f, 1.0f};
  EXPECT_FALSE(rig.feed(co).ok());
}

// Undo / Redo:文档级撤销,会话同步维护选中态。
TEST(BlockSession, UndoAndRedoRoundTrip) {
  Rig rig;
  float px = 0.0f, py = 0.0f;
  screen_of_cell(rig, mbf::Cell{0, 0, 0}, &px, &py);
  ASSERT_TRUE(rig.feed(rig.tap(px, py)).ok());
  ASSERT_EQ(rig.doc.block_count(), 1u);
  const std::uint64_t after = rig.doc.hash();

  const auto u = rig.feed(rig.kind(mbf::InputIntent::Kind::Undo));
  EXPECT_TRUE(u.ok()) << u.error;
  EXPECT_TRUE(u.doc_changed);
  EXPECT_EQ(rig.doc.block_count(), 0u);

  const auto r = rig.feed(rig.kind(mbf::InputIntent::Kind::Redo));
  EXPECT_TRUE(r.ok()) << r.error;
  EXPECT_EQ(rig.doc.block_count(), 1u);
  EXPECT_EQ(rig.doc.hash(), after);
}

// 撤销栈空时必须报错。
TEST(BlockSession, UndoOnEmptyStackFailsLoudly) {
  Rig rig;
  EXPECT_FALSE(rig.feed(rig.kind(mbf::InputIntent::Kind::Undo)).ok());
}

// 撤销删掉了选中的块 → 选中必须同步失效,
// 否则后续 Delete 会去删一个不存在的 id(而那次失败又会误导用户)。
TEST(BlockSession, UndoRemovingSelectionClearsIt) {
  Rig rig;
  float px = 0.0f, py = 0.0f;
  screen_of_cell(rig, mbf::Cell{0, 0, 0}, &px, &py);

  // 一次落块。
  ASSERT_TRUE(rig.feed(rig.tap(px, py)).ok());
  ASSERT_EQ(rig.doc.block_count(), 1u);
  const mbf::BlockId id = rig.doc.blocks()[0].id;

  // 选中它:先点一次空地让状态回 Idle,再点块(避免落到"叠放"分支)。
  const auto sel = rig.feed(rig.tap(px, py));
  ASSERT_TRUE(sel.ok()) << sel.error;
  // 上一步在 Idle 下点块 → 选中;此处状态应为 Selected 且选中的就是这块。
  ASSERT_EQ(rig.session->state(), mbf::SessionState::Selected);
  ASSERT_EQ(rig.session->selected(), id);

  // 撤销:把它撤销掉。文档里不再有这块。
  ASSERT_TRUE(rig.feed(rig.kind(mbf::InputIntent::Kind::Undo)).ok());
  EXPECT_EQ(rig.doc.find(id), nullptr);

  // 选中必须已随之失效,不能指向一个不存在的 id。
  EXPECT_FALSE(rig.session->has_selection());
  EXPECT_EQ(rig.session->state(), mbf::SessionState::Idle);
}

// 相机意图由调用方处理:会话既不消费也不报错。
TEST(BlockSession, CameraIntentsAreIgnoredBySession) {
  Rig rig;
  mbf::InputIntent in;
  in.kind = mbf::InputIntent::Kind::OrbitCamera;
  in.scalar = 5.0f;
  const auto out = rig.feed(in);
  EXPECT_TRUE(out.ok());
  EXPECT_FALSE(out.doc_changed);
  EXPECT_EQ(rig.session->state(), mbf::SessionState::Idle);
}

// 非法转移必须报错且带上"当前状态 + 拒绝的意图"(§8.2)。
TEST(BlockSession, IllegalTransitionReportsStateAndIntent) {
  Rig rig;
  // Idle 下 DragMove 不合法。
  const auto out = rig.feed(rig.kind(mbf::InputIntent::Kind::DragMove));
  EXPECT_FALSE(out.ok());
  EXPECT_NE(out.error.find("idle"), std::string::npos);
  EXPECT_NE(out.error.find("drag_move"), std::string::npos);
}

// 没接 gizmo 时 DragBegin 在选中态下失败并进 DragFailed,
// DragEnd 放弃后回到 Selected —— 不静默当成功。
TEST(BlockSession, DragWithoutGizmoFailsAndRecoversOnDragEnd) {
  Rig rig;
  mbf::Block a;
  a.cell = mbf::Cell{0, 0, 0};
  const mbf::BlockId ida = rig.doc.add(a);
  ASSERT_TRUE(ida.valid());
  float ax = 0.0f, ay = 0.0f;
  screen_of_cell(rig, mbf::Cell{0, 0, 0}, &ax, &ay);
  ASSERT_TRUE(rig.feed(rig.tap(ax, ay)).ok());
  ASSERT_EQ(rig.session->state(), mbf::SessionState::Selected);

  const auto d = rig.feed(rig.kind(mbf::InputIntent::Kind::DragBegin));
  EXPECT_FALSE(d.ok());  // 拖不住轴,必须响
  EXPECT_EQ(rig.session->state(), mbf::SessionState::DragFailed);
  EXPECT_EQ(rig.doc.block_count(), 1u);  // 文档没动

  const auto e = rig.feed(rig.kind(mbf::InputIntent::Kind::DragEnd));
  EXPECT_TRUE(e.ok());
  EXPECT_EQ(rig.session->state(), mbf::SessionState::Selected);
  EXPECT_EQ(rig.session->selected(), ida);
}

// Idle 下的 DragBegin 只是"按下",没有东西可拖,不改变状态也不报错。
TEST(BlockSession, DragBeginInIdleIsHarmless) {
  Rig rig;
  const auto out = rig.feed(rig.kind(mbf::InputIntent::Kind::DragBegin));
  EXPECT_TRUE(out.ok());
  EXPECT_EQ(rig.session->state(), mbf::SessionState::Idle);
}

// 落块失败(点到完全没东西的地方)必须报错并**保留选中**(Q-BL-4 细则 4)。
TEST(BlockSession, PlaceFailureKeepsSelection) {
  Rig rig;
  mbf::Block a;
  a.cell = mbf::Cell{0, 0, 0};
  const mbf::BlockId ida = rig.doc.add(a);
  ASSERT_TRUE(ida.valid());
  float ax = 0.0f, ay = 0.0f;
  screen_of_cell(rig, mbf::Cell{0, 0, 0}, &ax, &ay);
  ASSERT_TRUE(rig.feed(rig.tap(ax, ay)).ok());
  ASSERT_EQ(rig.session->selected(), ida);

  // 屏幕最角上:射线指向天空,既不碰块也不碰地。
  // 注意像素 (0,0) **不是**好选择 —— 正俯视相机下它仍落在地面网格上,
  // 会正常落块。用一个远超视口范围、射线指向相机后方/高空的点更可靠。
  const auto out = rig.feed(rig.tap(-100000.0f, -100000.0f));
  EXPECT_FALSE(out.ok());
  EXPECT_FALSE(out.error.empty());
  // 失败不清选中。
  EXPECT_EQ(rig.session->selected(), ida);
  EXPECT_EQ(rig.doc.block_count(), 1u);
}

// on_intent 是纯函数式的:同一串意图从空文档重跑,必须得到同一个 hash
// (design §9.2 "复现"的依据)。
TEST(BlockSession, ReplayingSameIntentsYieldsSameHash) {
  auto run = [] {
    Rig rig;
    float x0 = 0.0f, y0 = 0.0f, x1 = 0.0f, y1 = 0.0f;
    screen_of_cell(rig, mbf::Cell{0, 0, 0}, &x0, &y0);
    screen_of_cell(rig, mbf::Cell{2, 0, 1}, &x1, &y1);
    rig.feed(rig.tap(x0, y0));
    rig.feed(rig.tap(x0, y0));  // 叠放
    rig.feed(rig.tap(x1, y1));
    return rig.doc.hash();
  };
  const std::uint64_t h1 = run();
  const std::uint64_t h2 = run();
  EXPECT_EQ(h1, h2);
  EXPECT_NE(h1, 0u);
}
