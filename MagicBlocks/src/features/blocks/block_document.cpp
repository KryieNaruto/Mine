// MagicBlocks L4 —— 魔法积木(F-BL)文档实现
//
// 设计依据:design §4.3 / §4.4 / §6.4。
//
// 三个数据结构,各自解决一个不变量:
//   blocks_  按**插入顺序**排(除非重做要插回原处)—— 满足 I1(顺序即绘制顺序)。
//            不用 map/set:那些容器的遍历顺序由键决定,会让绘制顺序随剧情漂移。
//   slots_   按 (y, z, x) 升序的 (cell → index) 索引 —— 满足 I3 的 O(log n) 查找。
//    为什么是**有序 vector 而不是 unordered_map**:unordered_map 的迭代顺序
//    依赖实现与插入历史,虽然这里只做查找、不迭代,但有序 vector 在
//    "几十到几百块"的规模上更快(缓存友好)、内存更小,而且不会有人在
//    将来的某次改动里顺手遍历它。
//   next_id_ 只增不减 —— 满足 I2,连 clear() 都不重置。
#include "magicblocks/features/blocks/block_document.h"

#include <algorithm>
#include <string>

namespace magicblocks::features::blocks {
namespace {

using primitives::Color4;

}  // namespace

// ---------------------------------------------------------------- 构造

BlockDocument::BlockDocument(const GridSpec& grid) : grid_(grid) {}

// ---------------------------------------------------------------- 查询

std::size_t BlockDocument::index_of(BlockId id) const {
  for (std::size_t i = 0; i < blocks_.size(); ++i) {
    if (blocks_[i].id == id) return i;
  }
  return blocks_.size();
}

std::size_t BlockDocument::slot_of(Cell c) const {
  std::size_t lo = 0;
  std::size_t hi = slots_.size();
  while (lo != hi) {
    const std::size_t mid = lo + (hi - lo) / 2;
    if (slots_[mid].cell < c) {
      lo = mid + 1;
    } else {
      hi = mid;
    }
  }
  if (lo < slots_.size() && slots_[lo].cell == c) return lo;
  return slots_.size();
}

const Block* BlockDocument::find(BlockId id) const {
  const std::size_t i = index_of(id);
  return i < blocks_.size() ? &blocks_[i] : nullptr;
}

const Block* BlockDocument::block_at(Cell c) const {
  const std::size_t s = slot_of(c);
  if (s >= slots_.size()) return nullptr;
  const std::size_t i = slots_[s].index;
  return i < blocks_.size() ? &blocks_[i] : nullptr;
}

// ---------------------------------------------------------------- 索引维护

// 在 blocks_ 的 `index` 处插入一块,并把 `index` 之后(含)的 slot 下标 +1。
void BlockDocument::insert_at(std::size_t index, const Block& b) {
  blocks_.insert(blocks_.begin() + static_cast<std::ptrdiff_t>(index), b);
  reindex_from(index);

  // 把新格插进有序 slots_(二分定位后插入)。
  const CellSlot entry{b.cell, index};
  const auto pos = std::lower_bound(
      slots_.begin(), slots_.end(), b.cell,
      [](const CellSlot& s, Cell c) { return s.cell < c; });
  slots_.insert(pos, entry);
}

void BlockDocument::erase_at(std::size_t index) {
  const Cell cell = blocks_[index].cell;
  blocks_.erase(blocks_.begin() + static_cast<std::ptrdiff_t>(index));
  const std::size_t s = slot_of(cell);
  if (s < slots_.size()) slots_.erase(slots_.begin() + static_cast<std::ptrdiff_t>(s));
  reindex_from(index);
}

// blocks_ 与 slots_ 的结构可能刚被改过(插入/删除/挪格)。
// 这里**按 blocks_ 整表重建 slots_ 的下标字段**:块数在几百的量级,
// 重建是 O(log n) 的排序,但实现只有一处、不可能漏改。
// 只改单条索引那种写法,漏改一格的结果是"某块积木突然消失或出现在别处",
// 只在特定序列复现,极难定位。宁慢不错。
void BlockDocument::reindex_from(std::size_t /*index*/) {
  slots_.clear();
  slots_.reserve(blocks_.size());
  for (std::size_t i = 0; i < blocks_.size(); ++i) slots_.push_back(CellSlot{blocks_[i].cell, i});
  std::sort(slots_.begin(), slots_.end(),
            [](const CellSlot& a, const CellSlot& b2) { return a.cell < b2.cell; });
}

// ---------------------------------------------------------------- 编辑

BlockId BlockDocument::add(Block b) {
  // 越界格:明确拒绝(D8)。不 clamp、不挪到最近的可落格。
  if (!grid_.in_bounds(b.cell)) {
    return BlockId{0};
  }
  // I3:同格唯一。
  if (block_at(b.cell) != nullptr) {
    return BlockId{0};
  }
  // 形状枚举必须合法(防止 static_cast 出界值被写进文档后污染 hash)。
  if (static_cast<std::uint8_t>(b.shape) >= kBlockShapeCount) {
    return BlockId{0};
  }
  if (b.rot_quarter > kMaxRotQuarter) {
    return BlockId{0};
  }

  b.id = BlockId{next_id_++};  // I2:先分配再插入,失败路径已在上面挡掉
  const std::size_t index = blocks_.size();
  insert_at(index, b);

  BlockEdit e;
  e.kind = BlockEdit::Kind::Add;
  e.before = b;
  e.index = index;
  undo_.push_back(e);
  redo_.clear();  // 新操作使重做栈失效(标准撤销语义)
  return b.id;
}

bool BlockDocument::move(BlockId id, Cell to) {
  const std::size_t i = index_of(id);
  if (i >= blocks_.size()) return false;
  if (!grid_.in_bounds(to)) return false;

  const Cell from = blocks_[i].cell;
  if (from == to) return true;  // 原地:幂等成功,不压栈
  const Block* occupant = block_at(to);
  if (occupant != nullptr && occupant->id != id) return false;  // 目标格被占

  const Block before = blocks_[i];
  // slots_:把 from 那条改成 to,然后重新排序。
  const std::size_t s = slot_of(from);
  if (s < slots_.size()) {
    slots_.erase(slots_.begin() + static_cast<std::ptrdiff_t>(s));
  }
  blocks_[i].cell = to;
  const auto pos = std::lower_bound(
      slots_.begin(), slots_.end(), to, [](const CellSlot& sl, Cell c) { return sl.cell < c; });
  slots_.insert(pos, CellSlot{to, i});
  reindex_from(0);

  BlockEdit e;
  e.kind = BlockEdit::Kind::Move;
  e.before = before;
  e.to = to;
  e.index = i;
  undo_.push_back(e);
  redo_.clear();
  return true;
}

bool BlockDocument::set_color(BlockId id, Color4 c) {
  const std::size_t i = index_of(id);
  if (i >= blocks_.size()) return false;
  if (blocks_[i].color == c) return true;  // 同色:幂等成功,不压栈

  BlockEdit e;
  e.kind = BlockEdit::Kind::Recolor;
  e.before = blocks_[i];
  e.color = c;
  e.index = i;
  blocks_[i].color = c;
  undo_.push_back(e);
  redo_.clear();
  return true;
}

bool BlockDocument::remove(BlockId id) {
  const std::size_t i = index_of(id);
  if (i >= blocks_.size()) return false;

  BlockEdit e;
  e.kind = BlockEdit::Kind::Remove;
  e.before = blocks_[i];
  e.index = i;
  erase_at(i);
  undo_.push_back(e);
  redo_.clear();
  return true;
}

// ---------------------------------------------------------------- 撤销 / 重做

bool BlockDocument::undo() {
  if (undo_.empty()) return false;
  BlockEdit e = undo_.back();
  undo_.pop_back();

  switch (e.kind) {
    case BlockEdit::Kind::Add:
      // 撤销"新增" = 把那块拿掉(它在 blocks_ 里的位置应是 e.index)。
      erase_at(e.index);
      break;
    case BlockEdit::Kind::Remove:
      // 撤销"删除" = 插回原处,保住 I1 的绘制顺序。
      insert_at(std::min(e.index, blocks_.size()), e.before);
      break;
    case BlockEdit::Kind::Move: {
      const std::size_t i = index_of(e.before.id);
      if (i >= blocks_.size()) return false;  // 文档被外部破坏:不静默吞掉
      const Cell from = blocks_[i].cell;
      const std::size_t s = slot_of(from);
      if (s < slots_.size()) slots_.erase(slots_.begin() + static_cast<std::ptrdiff_t>(s));
      blocks_[i].cell = e.before.cell;
      const Cell back = e.before.cell;
      const auto pos = std::lower_bound(slots_.begin(), slots_.end(), back,
                                        [](const CellSlot& sl, Cell c) { return sl.cell < c; });
      slots_.insert(pos, CellSlot{back, i});
      reindex_from(0);
      break;
    }
    case BlockEdit::Kind::Recolor: {
      const std::size_t i = index_of(e.before.id);
      if (i >= blocks_.size()) return false;
      blocks_[i].color = e.before.color;
      break;
    }
  }
  redo_.push_back(e);
  return true;
}

bool BlockDocument::redo() {
  if (redo_.empty()) return false;
  BlockEdit e = redo_.back();
  redo_.pop_back();

  switch (e.kind) {
    case BlockEdit::Kind::Add:
      insert_at(std::min(e.index, blocks_.size()), e.before);
      break;
    case BlockEdit::Kind::Remove:
      erase_at(e.index);
      break;
    case BlockEdit::Kind::Move: {
      const std::size_t i = index_of(e.before.id);
      if (i >= blocks_.size()) return false;
      const Cell from = blocks_[i].cell;
      const std::size_t s = slot_of(from);
      if (s < slots_.size()) slots_.erase(slots_.begin() + static_cast<std::ptrdiff_t>(s));
      blocks_[i].cell = e.to;
      const Cell dest = e.to;
      const auto pos = std::lower_bound(slots_.begin(), slots_.end(), dest,
                                        [](const CellSlot& sl, Cell c) { return sl.cell < c; });
      slots_.insert(pos, CellSlot{dest, i});
      reindex_from(0);
      break;
    }
    case BlockEdit::Kind::Recolor: {
      const std::size_t i = index_of(e.before.id);
      if (i >= blocks_.size()) return false;
      blocks_[i].color = e.color;
      break;
    }
  }
  undo_.push_back(e);
  return true;
}

// ---------------------------------------------------------------- 指纹

std::uint64_t BlockDocument::hash() const {
  std::uint64_t h = kHashSeed;
  // grid 常量(design §4.1:它们是文档级常量、进 hash)。
  h = hash_value(h, grid_.origin.x);
  h = hash_value(h, grid_.origin.y);
  h = hash_value(h, grid_.origin.z);
  h = hash_value(h, grid_.cell_size);
  h = hash_value(h, grid_.half_extent);
  // 块数(让"少一块"与"顺序错位"都能被区分)。
  const std::uint64_t n = static_cast<std::uint64_t>(blocks_.size());
  h = hash_value(h, n);
  // 每块:顺序敏感(design I1)。
  for (const Block& b : blocks_) {
    h = hash_value(h, b.id.value);
    h = hash_value(h, b.cell.x);
    h = hash_value(h, b.cell.y);
    h = hash_value(h, b.cell.z);
    h = hash_value(h, b.rot_quarter);
    h = hash_value(h, b.shape);
    // 颜色逐位哈希:不用 epsilon —— "看起来一样"必须逐位一样,
    // 否则同一次操作两次运行的 hash 会漂。
    h = hash_value(h, b.color.r);
    h = hash_value(h, b.color.g);
    h = hash_value(h, b.color.b);
    h = hash_value(h, b.color.a);
    h = hash_value(h, b.shape_variant);
  }
  return h;
}

// ---------------------------------------------------------------- 其他

void BlockDocument::clear() {
  blocks_.clear();
  slots_.clear();
  undo_.clear();
  redo_.clear();
  // next_id_ **不**重置(design I2:id 永不复用)。
}

}  // namespace magicblocks::features::blocks
