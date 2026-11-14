// MagicBlocks L4 —— F-BL BlockDocument 单元测试
//
// 设计依据:design §4.3 / §4.4 / §11 A1。
//
// 这一组测试盯的是**三条不变量**,而不是"功能跑得通":
//   I1 blocks() 的顺序 = 绘制顺序,且与 hash 绑定
//   I2 BlockId 单调递增且永不复用
//   I3 同格唯一
// 这三条错了都不会崩:顺序错 → 半透明混色略变;id 复用 → 幽灵状态;
// 同格双块 → 穿模。全部只在特定序列里显形,所以必须靠断言钉死。

#include <gtest/gtest.h>

#include <algorithm>
#include <set>
#include <string>
#include <type_traits>
#include <vector>

#include "magicblocks/features/blocks/block_document.h"
#include "magicblocks/features/blocks/block_types.h"
#include "magicblocks/primitives/world_grid.h"

namespace mbf = magicblocks::features::blocks;
namespace mbp = magicblocks::primitives;

namespace {

mbf::Block make_block(int x, int y, int z, mbf::BlockShape shape = mbf::BlockShape::Cube) {
  mbf::Block b;
  b.cell = mbf::Cell{x, y, z};
  b.shape = shape;
  return b;
}

mbp::Color4 rgb(float r, float g, float b) { return mbp::Color4{r, g, b, 1.0f}; }

}  // namespace

// ------------------------------------------------------------------

TEST(BlockDoc, AddAssignsMonotonicIds) {
  // I2 的最小验证:连续 add 拿到的 id 必须严格递增。
  mbf::BlockDocument doc;
  std::vector<mbf::BlockId> ids;
  for (int i = 0; i < 8; ++i) {
    const mbf::BlockId id = doc.add(make_block(i, 0, 0));
    ASSERT_TRUE(id.valid()) << "第 " << i << " 次 add 失败";
    ids.push_back(id);
  }
  for (std::size_t i = 1; i < ids.size(); ++i) {
    EXPECT_LT(ids[i - 1].value, ids[i].value) << "第 " << i << " 个 id 没有严格递增";
  }
  EXPECT_EQ(doc.block_count(), 8u);
}

TEST(BlockDoc, IdsAreNeverReusedAfterUndo) {
  // I2 的关键场景:add → undo → add。第二次拿到的必须是**新** id,
  // 否则"撤销栈里的 id"与"画布上的 id"撞车,重做会把两块当成一块。
  mbf::BlockDocument doc;
  const mbf::BlockId a = doc.add(make_block(0, 0, 0));
  ASSERT_TRUE(a.valid());
  ASSERT_TRUE(doc.undo());
  EXPECT_EQ(doc.block_count(), 0u);

  const mbf::BlockId b = doc.add(make_block(0, 0, 0));
  ASSERT_TRUE(b.valid());
  EXPECT_NE(a.value, b.value) << "撤销后再 add 复用了旧 id —— I2 被破坏";
  EXPECT_LT(a.value, b.value);
}

TEST(BlockDoc, ClearDoesNotResetIdCounter) {
  // clear() 只清内容,不清 id 计数器。否则"清空后重新铺"会与
  // 旧文档里的 id 撞车,若将来支持"撤销清空"就会出现两块同 id。
  mbf::BlockDocument doc;
  const mbf::BlockId a = doc.add(make_block(0, 0, 0));
  const std::uint64_t next_before = doc.next_block_id();
  doc.clear();
  EXPECT_EQ(doc.block_count(), 0u);
  EXPECT_EQ(doc.next_block_id(), next_before) << "clear() 不该重置 id 计数器";
  const mbf::BlockId b = doc.add(make_block(0, 0, 0));
  ASSERT_TRUE(b.valid());
  EXPECT_GT(b.value, a.value);
}

TEST(BlockDoc, CellIsUniquePerDocument) {
  // I3:同格唯一。第二次往同格 add 必须**失败且不改文档**。
  mbf::BlockDocument doc;
  const mbf::BlockId first = doc.add(make_block(2, 3, 4));
  ASSERT_TRUE(first.valid());
  const std::uint64_t hash_before = doc.hash();
  const std::size_t undo_before = doc.undo_depth();

  const mbf::BlockId second = doc.add(make_block(2, 3, 4));
  EXPECT_FALSE(second.valid()) << "同格第二次 add 必须返回无效 id";
  EXPECT_EQ(doc.block_count(), 1u);
  EXPECT_EQ(doc.hash(), hash_before) << "失败的 add 不能改文档";
  EXPECT_EQ(doc.undo_depth(), undo_before) << "失败的 add 不能压撤销栈(D8:不留半成品)";

  const mbf::Block* at = doc.block_at(mbf::Cell{2, 3, 4});
  ASSERT_NE(at, nullptr);
  EXPECT_EQ(at->id, first) << "原块必须完好,不能被覆盖";
}

TEST(BlockDoc, OutOfBoundsAddIsRejectedNotClamped) {
  // D8:越界格明确拒绝。**不 clamp 到边界**(那会把用户的放置意图悄悄挪走),
  // 也不扩容(渲染的地面只有 ±half_extent,扩容就"看到的格子≠落的格子")。
  mbp::GridSpec spec;
  spec.half_extent = 2;  // x,z ∈ [-2, 1];y >= 0
  mbf::BlockDocument doc(spec);

  for (const mbf::Cell c : {mbf::Cell{2, 0, 0}, mbf::Cell{-3, 0, 0}, mbf::Cell{0, 0, 2},
                            mbf::Cell{0, 0, -3}, mbf::Cell{0, -1, 0}}) {
    const mbf::BlockId id = doc.add(make_block(c.x, c.y, c.z));
    EXPECT_FALSE(id.valid()) << "格 {" << c.x << "," << c.y << "," << c.z << "} 越界却接受了";
  }
  EXPECT_EQ(doc.block_count(), 0u) << "越界的 add 一个都不该留下";
  EXPECT_EQ(doc.undo_depth(), 0u);

  // 边界内侧必须能放(证明越界判定没写宽)。
  EXPECT_TRUE(doc.add(make_block(1, 0, 1)).valid());
  EXPECT_TRUE(doc.add(make_block(-2, 0, -2)).valid());
  EXPECT_EQ(doc.block_count(), 2u);
}

TEST(BlockDoc, MoveRejectsOccupiedTarget) {
  mbf::BlockDocument doc;
  const mbf::BlockId a = doc.add(make_block(0, 0, 0));
  const mbf::BlockId b = doc.add(make_block(1, 0, 0));
  ASSERT_TRUE(a.valid());
  ASSERT_TRUE(b.valid());
  const std::uint64_t hash_before = doc.hash();

  EXPECT_FALSE(doc.move(a, mbf::Cell{1, 0, 0})) << "移进已被占的格必须失败";
  EXPECT_EQ(doc.hash(), hash_before) << "失败的 move 不能改文档";
  EXPECT_EQ(doc.undo_depth(), 2u) << "失败的 move 不能压撤销栈";

  // 移到空格必须成功。
  EXPECT_TRUE(doc.move(a, mbf::Cell{0, 1, 0}));
  const mbf::Block* moved = doc.find(a);
  ASSERT_NE(moved, nullptr);
  EXPECT_EQ(moved->cell, (mbf::Cell{0, 1, 0}));
  EXPECT_EQ(doc.block_at(mbf::Cell{0, 0, 0}), nullptr) << "旧格的索引必须被清掉";
}

TEST(BlockDoc, MoveToSameCellIsIdempotentNoOp) {
  // 原地移动是幂等成功,且**不压栈** —— 否则用户点一下不动也占一步撤销。
  mbf::BlockDocument doc;
  const mbf::BlockId a = doc.add(make_block(1, 1, 1));
  ASSERT_TRUE(a.valid());
  const std::size_t depth = doc.undo_depth();
  const std::uint64_t h = doc.hash();

  EXPECT_TRUE(doc.move(a, mbf::Cell{1, 1, 1}));
  EXPECT_EQ(doc.undo_depth(), depth) << "原地移动不该占一步撤销";
  EXPECT_EQ(doc.hash(), h);
}

TEST(BlockDoc, UndoRedoRestoresHashExactly) {
  // 最核心的一条:任何操作序列,undo 全部再 redo 全部,
  // hash 必须**逐位**回到原值。这一条把 I1(顺序)+ 索引维护 + 状态一起钉住。
  mbf::BlockDocument doc;
  doc.add(make_block(0, 0, 0));
  doc.add(make_block(1, 0, 0, mbf::BlockShape::Sphere));
  doc.add(make_block(2, 0, 0, mbf::BlockShape::Cylinder));

  const mbf::BlockId target = doc.blocks()[1].id;
  doc.set_color(target, rgb(0.1f, 0.7f, 0.3f));
  doc.move(target, mbf::Cell{1, 2, 0});
  doc.remove(doc.blocks()[0].id);

  const std::uint64_t expected = doc.hash();
  const std::size_t n = doc.block_count();

  std::size_t steps = 0;
  while (doc.can_undo()) {
    ASSERT_TRUE(doc.undo());
    ++steps;
    ASSERT_LT(steps, 32u) << "撤销栈疑似死循环";
  }
  EXPECT_EQ(doc.block_count(), 0u) << "撤销到底必须回到空文档";

  std::size_t redos = 0;
  while (doc.can_redo()) {
    ASSERT_TRUE(doc.redo());
    ++redos;
    ASSERT_LT(redos, 32u);
  }
  EXPECT_EQ(redos, steps) << "重做步数必须等于撤销步数";
  EXPECT_EQ(doc.block_count(), n);
  EXPECT_EQ(doc.hash(), expected) << "undo→redo 之后 hash 没有逐位回到原值";
}

TEST(BlockDoc, UndoRedoPreservesDrawOrder) {
  // I1:重做必须**插回原处**。用"删中间那块再撤销"来验证 ——
  // 若重做/撤销把块追加到尾部,绘制顺序变了,半透明混色就会不同。
  mbf::BlockDocument doc;
  doc.add(make_block(0, 0, 0));
  doc.add(make_block(1, 0, 0));
  doc.add(make_block(2, 0, 0));
  const std::vector<mbf::BlockId> original = {doc.blocks()[0].id, doc.blocks()[1].id,
                                              doc.blocks()[2].id};

  ASSERT_TRUE(doc.remove(original[1]));  // 删中间那块
  ASSERT_EQ(doc.block_count(), 2u);
  ASSERT_TRUE(doc.undo());               // 撤销删除 → 必须回到下标 1
  ASSERT_EQ(doc.block_count(), 3u);

  EXPECT_EQ(doc.blocks()[0].id, original[0]);
  EXPECT_EQ(doc.blocks()[1].id, original[1]) << "撤销删除没有把块插回原位置,I1 被破坏";
  EXPECT_EQ(doc.blocks()[2].id, original[2]);

  // 再走一次 redo/undo 组合,顺序仍然稳定。
  ASSERT_TRUE(doc.redo());
  ASSERT_EQ(doc.block_count(), 2u);
  ASSERT_TRUE(doc.undo());
  ASSERT_EQ(doc.block_count(), 3u);
  EXPECT_EQ(doc.blocks()[1].id, original[1]);
}

TEST(BlockDoc, NewEditClearsRedoStack) {
  // 标准撤销语义:做了新操作,重做栈失效。
  // 不清的话"撤销 A → 做 B → 重做"会把 A 重新放回来,产生用户没做过的状态。
  mbf::BlockDocument doc;
  doc.add(make_block(0, 0, 0));
  doc.add(make_block(1, 0, 0));
  ASSERT_TRUE(doc.undo());
  EXPECT_TRUE(doc.can_redo());
  ASSERT_TRUE(doc.add(make_block(2, 0, 0)).valid());
  EXPECT_FALSE(doc.can_redo()) << "新操作之后重做栈必须清空";
  EXPECT_FALSE(doc.redo());
}

TEST(BlockDoc, HashCoversGridConstants) {
  // design §4.1:grid 常量是文档级常量、进 hash。
  // 两个内容相同但 cell_size 不同的文档,hash 必须不同 ——
  // 否则"改一格大小"这种全局变更不会让回放校验报错。
  mbf::BlockDocument a;
  mbp::GridSpec spec;
  spec.cell_size = 1.0f;
  mbf::BlockDocument b(spec);

  a.add(make_block(0, 0, 0));
  b.add(make_block(0, 0, 0));
  EXPECT_NE(a.hash(), b.hash()) << "cell_size 变了 hash 却没变";

  mbp::GridSpec spec2;
  spec2.origin = mbp::Vec3{1.0f, 0.0f, 0.0f};
  mbf::BlockDocument c(spec2);
  c.add(make_block(0, 0, 0));
  EXPECT_NE(a.hash(), c.hash()) << "origin 变了 hash 却没变";

  mbp::GridSpec spec3;
  spec3.half_extent = 8;
  mbf::BlockDocument d(spec3);
  d.add(make_block(0, 0, 0));
  EXPECT_NE(a.hash(), d.hash()) << "half_extent 变了 hash 却没变";
}

TEST(BlockDoc, HashIsOrderSensitive) {
  // I1:顺序即绘制顺序,那顺序就必须进 hash。
  // 两块同格集合但插入顺序不同的文档,hash 必须不同。
  mbf::BlockDocument a;
  a.add(make_block(0, 0, 0));
  a.add(make_block(1, 0, 0));

  mbf::BlockDocument b;
  b.add(make_block(1, 0, 0));
  b.add(make_block(0, 0, 0));

  EXPECT_NE(a.hash(), b.hash()) << "插入顺序没有进 hash —— I1 的机械保证失效";
}

TEST(BlockDoc, HashIsDeterministicAcrossIdenticalRuns) {
  // 同一条操作序列跑两遍,hash 必须逐位相同。
  // 手动重放一遍(而不是复制对象),确保没有残留状态参与哈希。
  const auto run = [] {
    mbf::BlockDocument doc;
    doc.add(make_block(0, 0, 0));
    doc.add(make_block(0, 1, 0, mbf::BlockShape::Sphere));
    const mbf::BlockId id = doc.blocks()[0].id;
    doc.set_color(id, rgb(0.25f, 0.5f, 0.75f));
    doc.move(id, mbf::Cell{3, 0, 2});
    return doc.hash();
  };
  const std::uint64_t h1 = run();
  const std::uint64_t h2 = run();
  EXPECT_EQ(h1, h2) << "同一序列两次运行 hash 不同 —— 有非确定性状态参与哈希";
}

TEST(BlockDoc, IndexStaysConsistentAfterManyOperations) {
  // 索引维护是这一层最容易出错的地方(slots_ 必须与 blocks_ 同步)。
  // 用一串增删移的混合操作,每次之后都用**穷举比对**验证 block_at:
  // 对每块断言 block_at(它的 cell) 就是它自己,且没有别的格指向别人。
  mbf::BlockDocument doc;
  std::vector<mbf::BlockId> live;

  auto check_invariants = [&](const char* where) {
    // I3:每块的格子,block_at 必须指回它。
    for (const mbf::Block& b : doc.blocks()) {
      const mbf::Block* at = doc.block_at(b.cell);
      ASSERT_NE(at, nullptr) << where << ": 块 " << b.id.value << " 的格上没有块";
      EXPECT_EQ(at->id, b.id) << where << ": block_at 指向了别的块";
    }
    // 反向:不同块不能占同一格(集合大小必须等于块数)。
    std::set<std::string> cells;
    for (const mbf::Block& b : doc.blocks()) {
      cells.insert(std::to_string(b.cell.x) + "," + std::to_string(b.cell.y) + "," +
                   std::to_string(b.cell.z));
    }
    EXPECT_EQ(cells.size(), doc.block_count()) << where << ": 出现了同格两块(I3 被破坏)";
  };

  for (int i = 0; i < 6; ++i) live.push_back(doc.add(make_block(i, 0, 0)));
  check_invariants("add 之后");

  ASSERT_TRUE(doc.remove(live[2]));
  live.erase(live.begin() + 2);
  check_invariants("remove 中间之后");

  ASSERT_TRUE(doc.move(live[0], mbf::Cell{5, 0, 5}));
  check_invariants("move 到空格之后");

  ASSERT_TRUE(doc.undo());  // 撤销 move
  check_invariants("撤销 move 之后");

  ASSERT_TRUE(doc.redo());
  check_invariants("重做 move 之后");

  ASSERT_TRUE(doc.undo());
  ASSERT_TRUE(doc.undo());  // 撤销 move + 撤销 remove
  check_invariants("撤销两步之后");

  EXPECT_EQ(doc.block_count(), 6u);
}

TEST(BlockDoc, FindAndBlockAtReturnNullptrWhenAbsent) {
  // "找不到"必须是 nullptr,不能返回一块默认构造的积木 ——
  // 后者会让调用方拿着 id=0 / cell=(0,0,0) 的假块继续干活。
  mbf::BlockDocument doc;
  EXPECT_EQ(doc.find(mbf::BlockId{1}), nullptr);
  EXPECT_EQ(doc.block_at(mbf::Cell{0, 0, 0}), nullptr);

  const mbf::BlockId a = doc.add(make_block(0, 0, 0));
  ASSERT_TRUE(a.valid());
  EXPECT_NE(doc.find(a), nullptr);
  EXPECT_EQ(doc.find(mbf::BlockId{a.value + 100}), nullptr);
  EXPECT_EQ(doc.block_at(mbf::Cell{9, 9, 9}), nullptr);
}

TEST(BlockDoc, ShapeNamesRoundTripAndRejectGarbage) {
  // 命令流要序列化形状名,所以名字 ↔ 枚举必须双射。
  for (std::size_t i = 0; i < mbf::kBlockShapeCount; ++i) {
    const auto s = static_cast<mbf::BlockShape>(i);
    const char* n = mbf::block_shape_name(s);
    ASSERT_NE(n, nullptr);
    mbf::BlockShape back{};
    EXPECT_TRUE(mbf::block_shape_from_name(n, &back)) << "名字反解失败: " << n;
    EXPECT_EQ(back, s);
  }
  mbf::BlockShape unused{};
  EXPECT_FALSE(mbf::block_shape_from_name("cone", &unused)) << "不认识的名字必须返回 false";
  EXPECT_FALSE(mbf::block_shape_from_name("", &unused));
}

TEST(BlockDoc, InvalidShapeAndRotationAreRejected) {
  // static_cast 出界的形状/旋转值若被写进文档,会污染 hash 并让渲染
  // 拿着越界枚举去查表。这里在入口就挡掉(D8)。
  mbf::BlockDocument doc;
  mbf::Block bad_shape = make_block(0, 0, 0);
  bad_shape.shape = static_cast<mbf::BlockShape>(200);
  EXPECT_FALSE(doc.add(bad_shape).valid());
  EXPECT_EQ(doc.block_count(), 0u);

  mbf::Block bad_rot = make_block(1, 0, 0);
  bad_rot.rot_quarter = 9;
  EXPECT_FALSE(doc.add(bad_rot).valid());
  EXPECT_EQ(doc.block_count(), 0u);
}
