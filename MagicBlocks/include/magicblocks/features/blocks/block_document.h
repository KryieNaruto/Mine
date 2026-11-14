// MagicBlocks L4 —— 魔法积木(F-BL)文档
//
// 设计依据:design §4.3 / §4.4。
//
// 一句话:`BlockDocument` 是"一串整格坐标 + 撤销栈 + 一个确定性指纹"。
// 它不画、不拾取、不认识相机,所以能脱离引擎做纯逻辑单测。
//
// 三条不变量(design §4.4,全部都机械可测):
//   I1 `blocks()` 的顺序 **就是**绘制顺序,且与 `hash()` 绑定 ——
//      顺序变了哈希就变,回放像素不稳会被立刻发现。
//   I2 `BlockId` 单调递增且永不复用 —— 撤销/重做拿新 id,
//      "栈里的 id"与"画布上的 id"永不撞车。
//   I3 同格唯一:任意 cell 至多一块 —— 这是"不穿模"的最简保证,
//      也让 `block_at` 变成一次查找而不是线性扫描。
#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

#include "magicblocks/device/result.h"
#include "magicblocks/features/blocks/block_types.h"
#include "magicblocks/primitives/types.h"
#include "magicblocks/primitives/world_grid.h"

namespace magicblocks::features::blocks {

class BlockDocument {
 public:
  // 网格常量进 hash,且**创建后不可变**(design §5.1):
  // 允许中途改 cell_size,就等于让已有布局在语义上悄悄改变位置。
  explicit BlockDocument(const GridSpec& grid = GridSpec::Default());
  const GridSpec& grid() const { return grid_; }

  // ---- 实例 ----

  // I1:本顺序**就是**绘制顺序,并且进入 hash。不要按 id 或坐标重排。
  const std::vector<Block>& blocks() const { return blocks_; }
  std::size_t block_count() const { return blocks_.size(); }

  // 找不到返回 nullptr(不是"返回一块默认积木")。
  const Block* find(BlockId id) const;
  // I3:同格至多一块。找不到返回 nullptr。
  const Block* block_at(Cell c) const;

  // ---- 编辑(全部压撤销栈;一次调用 = 一步用户操作)----

  // 新增。格已被占用 / 格在可落区外 / 形状枚举非法 → 返回无效 id 且
  // **文档不变、撤销栈不变**(D8:报错不留半成品)。
  BlockId add(Block b);

  // 把已有块移到 `to`。目标格被占 / 越界 / id 不存在 → false 且无副作用。
  bool move(BlockId id, Cell to);

  bool set_color(BlockId id, primitives::Color4 c);

  bool remove(BlockId id);

  // ---- 撤销 / 重做 ----

  bool can_undo() const { return !undo_.empty(); }
  bool can_redo() const { return !redo_.empty(); }
  bool undo();
  bool redo();

  // ---- 确定性指纹 ----
  // 覆盖:grid 常量(origin / cell_size / half_extent)+ 每块的
  // id/cell/rot/shape/color/variant。**逐位**混合,不用 epsilon。
  std::uint64_t hash() const;

  // 下一个会被分配的 id(只读观察用;分配发生在 `add`)。
  std::uint64_t next_block_id() const { return next_id_; }

  // 撤销栈深度与重做栈深度(测试与诊断用)。
  std::size_t undo_depth() const { return undo_.size(); }
  std::size_t redo_depth() const { return redo_.size(); }

  // 清空文档(**不**重置 id 计数器 —— id 永不复用跨越清空)。
  void clear();

 private:
  // I3 的索引:(x, y, z) → blocks_ 下标。重排 blocks_ 时必须同步。
  struct CellSlot {
    Cell cell;
    std::size_t index = 0;
  };

  std::size_t index_of(BlockId id) const;
  std::size_t slot_of(Cell c) const;
  void insert_at(std::size_t index, const Block& b);
  void erase_at(std::size_t index);
  // 按 blocks_ 整表重建 slots_(唯一真相在 blocks_ 里)。
  void reindex_from(std::size_t index);

  GridSpec grid_;
  std::vector<Block> blocks_;
  std::vector<CellSlot> slots_;  // 按 (y,z,x) 升序,二分查找
  std::uint64_t next_id_ = 1;    // I2:只增不减,clear() 也不重置
  std::vector<BlockEdit> undo_;
  std::vector<BlockEdit> redo_;
};

}  // namespace magicblocks::features::blocks
