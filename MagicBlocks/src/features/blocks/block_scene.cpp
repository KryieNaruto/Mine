// MagicBlocks L4 —— 魔法积木(F-BL)：文档 → IWorld 实体镜像实现
//
// 逐条实现 block_scene.h 顶部的契约。要点只有两条：
//   1. **差量**：只 spawn/despawn/写变化过的字段，绝不重建整批；
//   2. **同步后对账**：`world.entity_count()` 必须等于 `doc.block_count()`，
//      不等即报错。这是"漏删/漏建"的唯一机械判据。
#include "magicblocks/features/blocks/block_scene.h"

#include <cstring>
#include <map>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "magicblocks/primitives/material.h"

namespace magicblocks::features::blocks {

namespace {

// 材质槽位 → 颜色的反查表：同一个颜色只 intern 一次。
//
// 为什么不在每次 sync 里无条件 intern：
//   `IMaterialTable::intern()` 对相同 desc 返回同一槽位（已去重），
//   所以即便每次都调也不会多占槽位 —— 但它会走一遍 `hash_material_desc`，
//   而 sync 是**每帧**调用的。缓存让稳态只剩一次 map 查找。
//
// 为什么用 `std::map` 而不是 `unordered_map`：
//   这里的键是颜色量化后的 32 位整数，元素数 = 实际用到的颜色数（通常 < 16）。
//   map 的遍历序稳定，调试时打印出来也稳定；性能差异在本规模下不可测。
class ColorSlotCache {
 public:
  mbp::Result<mbp::MaterialSlot> intern(const mbp::Color4& c, mbp::IMaterialTable* table) {
    const std::uint32_t key = color_material_key(c);
    const auto it = slots_.find(key);
    if (it != slots_.end()) return it->second;

    mbp::MaterialDesc md;
    md.params.base_color[0] = c.r;
    md.params.base_color[1] = c.g;
    md.params.base_color[2] = c.b;
    md.params.base_color[3] = c.a;
    // 与 L3 CLI 的 blocks 子命令同口径（shader 选型 + 顶点法线标志）。
    // 两处不同的话，同一个颜色会在合批器里被当成两种材质 → 多一次管线切换，
    // 画面看不出来，但 draw 预算统计会莫名超标。
    md.shader = mbp::make_shader_key(mbp::shader_names::kStandardPbr,
                                     mbp::kShaderFlagVertexNormal);
    auto slot = table->intern(md);
    if (!slot.ok()) return slot;
    slots_.emplace(key, slot.value());
    return slot;
  }

  std::size_t size() const { return slots_.size(); }

 private:
  std::map<std::uint32_t, mbp::MaterialSlot> slots_;
};

class BlockScene final : public IBlockScene {
 public:
  device::Status bind(mbp::IWorld* world, const BlockMeshSet* meshes,
                      mbp::IMaterialTable* materials) override {
    if (world == nullptr) return device::Status::Invalid("BlockScene::bind: world 为空");
    if (meshes == nullptr) return device::Status::Invalid("BlockScene::bind: meshes 为空");
    if (materials == nullptr) return device::Status::Invalid("BlockScene::bind: materials 为空");
    // 内置外形必须齐全，否则"某种积木画不出来"。Imported 允许缺失（没导入就是没有）。
    for (std::uint8_t i = 0; i < static_cast<std::uint8_t>(BlockShape::Imported); ++i) {
      const BlockShape s = static_cast<BlockShape>(i);
      if (!meshes->available(s)) {
        return device::Status::Invalid(std::string("BlockScene::bind: 网格集缺少内置外形 ") +
                                       block_shape_name(s));
      }
    }
    world_ = world;
    meshes_ = meshes;
    materials_ = materials;
    // 重新 bind 时必须清掉旧镜像的记账：实体属于旧的 world，
    // 继续拿旧映射去 despawn 会打到一个不认识的 world 上。
    entities_.clear();
    grid_bound_ = false;
    grid_ = mbp::GridSpec{};
    return device::Status::Ok_();
  }

  device::Status sync(const BlockDocument& doc) override {
    if (world_ == nullptr || meshes_ == nullptr || materials_ == nullptr) {
      return device::Status::Invalid("BlockScene::sync: 尚未 bind");
    }
    if (!grid_bound_) {
      // 第一次 sync 绑上网格。**只在第一次**绑定：
      // 镜像一旦用某套网格建过实体，后面文档换网格时旧实体的位置就都是错的，
      // 而"悄悄把 grid_ 换掉再重算"只在实体全部还在时才成立 —— 一旦中途
      // 有实体被外部改过就无从判断。所以宁可报错要求调用方重新 bind。
      grid_ = doc.grid();
      grid_bound_ = true;
    } else if (!(doc.grid() == grid_)) {
      // 逐字段核对：origin / cell_size / half_extent 任一不同都要响。
      // 用自己记的 `grid_` 而不是"每次都信任 doc.grid()"。
      return device::Status::Invalid(
          "BlockScene::sync: 文档的 GridSpec 与镜像绑定的不一致"
          "（origin/cell_size/half_extent 任一不同都会让积木整体错位）");
    }

    stats_ = SyncStats{};

    // ---- 1) 遍历真源，按 BlockId 定位实体；没有就 spawn ----
    std::map<BlockId, mbp::EntityId> next;
    for (std::size_t i = 0; i < doc.block_count(); ++i) {
      const Block& b = doc.blocks()[i];

      // 外形必须可用。文档允许放一个 Imported 而网格集没导入 —— 那是文档层的
      // 合法状态，到了镜像层就必须报错（D8），不能悄悄换成 Cube。
      const mbp::MeshData* md = meshes_->find(b.shape);
      if (md == nullptr) {
        return device::Status::Invalid(
            std::string("BlockScene::sync: 积木 ") + std::to_string(b.id.value) + " 的外形 " +
            block_shape_name(b.shape) + " 在网格集里不可用（缺网格就不画，不换成别的形状）");
      }
      const mbp::MeshId mesh_id = meshes_->mesh_id(b.shape);
      if (mesh_id == mbp::kInvalidMeshId) {
        return device::Status::Invalid(std::string("BlockScene::sync: 外形 ") +
                                       block_shape_name(b.shape) + " 没有 MeshId");
      }

      auto slot = color_cache_.intern(b.color, materials_);
      if (!slot.ok()) {
        return device::Status::Invalid("BlockScene::sync: 登记材质失败: " + slot.message());
      }
      const mbp::MaterialSlot material = slot.value();

      // 目标字段先算好，再与实体上的现值比较 —— 只写真的变了的那几项。
      float center[3] = {0, 0, 0};
      block_world_center(grid_, b.cell, center);
      float scale[3] = {1, 1, 1};
      block_world_scale(grid_, b.shape, default_mesh_options().brick_ratio, scale);

      const auto it = entities_.find(b.id);
      if (it == entities_.end()) {
        mbp::Result<mbp::EntityId> e = world_->spawn();
        if (!e.ok()) {
          return device::Status::OOM("BlockScene::sync: spawn 失败: " + e.message());
        }
        const mbp::EntityId id = e.value();
        for (const mbp::ComponentKind kind :
             {mbp::TransformComp::kComponentKind, mbp::MeshRefComp::kComponentKind,
              mbp::MaterialRefComp::kComponentKind}) {
          if (auto s = world_->add_component(id, kind); !s.ok()) {
            return device::Status::Invalid("BlockScene::sync: add_component 失败: " + s.message);
          }
        }
        auto* tf = world_->get<mbp::TransformComp>(id);
        auto* mr = world_->get<mbp::MeshRefComp>(id);
        auto* mat = world_->get<mbp::MaterialRefComp>(id);
        if (tf == nullptr || mr == nullptr || mat == nullptr) {
          return device::Status::Invalid("BlockScene::sync: 取组件指针失败（标准组件未注册？）");
        }
        std::memcpy(tf->translation, center, sizeof(center));
        std::memcpy(tf->scale, scale, sizeof(scale));
        tf->rotation[0] = 0.0f;
        tf->rotation[1] = 0.0f;
        tf->rotation[2] = 0.0f;
        tf->rotation[3] = 1.0f;  // Q-BL-7：首轮恒不旋转
        mr->mesh = mesh_id;
        mat->material = material;
        entities_.emplace(b.id, id);
        next.emplace(b.id, id);
        ++stats_.spawned;
        continue;
      }

      const mbp::EntityId id = it->second;
      next.emplace(b.id, id);
      auto* tf = world_->get<mbp::TransformComp>(id);
      auto* mr = world_->get<mbp::MeshRefComp>(id);
      auto* mat = world_->get<mbp::MaterialRefComp>(id);
      if (tf == nullptr || mr == nullptr || mat == nullptr) {
        return device::Status::Invalid("BlockScene::sync: 实体缺组件（镜像被外部改过？）");
      }
      bool changed = false;
      if (std::memcmp(tf->translation, center, sizeof(center)) != 0) {
        std::memcpy(tf->translation, center, sizeof(center));
        changed = true;
      }
      if (std::memcmp(tf->scale, scale, sizeof(scale)) != 0) {
        std::memcpy(tf->scale, scale, sizeof(scale));
        changed = true;
      }
      if (mr->mesh != mesh_id) {
        mr->mesh = mesh_id;
        changed = true;
      }
      if (mat->material != material) {
        mat->material = material;
        changed = true;
      }
      if (changed) {
        ++stats_.updated;
      } else {
        ++stats_.untouched;
      }
    }

    // ---- 2) 文档里没了的实体 → despawn ----
    //
    // 必须先收集再删：在遍历 `entities_` 的过程中 erase 会让迭代器失效。
    std::vector<BlockId> gone;
    for (const auto& kv : entities_) {
      if (next.find(kv.first) == next.end()) gone.push_back(kv.first);
    }
    for (const BlockId id : gone) {
      const mbp::EntityId e = entities_[id];
      // despawn 返回 false = 实体本就不存在。那意味着镜像已经被外部破坏，
      // 继续下去只会累积不一致，所以报错而不是"当成成功"。
      if (!world_->despawn(e)) {
        return device::Status::Invalid("BlockScene::sync: despawn 失败（实体已不存在，镜像被外部改过）");
      }
      // ⚠️ 这里**不能** erase 之后又 `entities_ = std::move(next)`：
      // next 本来就不含被删的 id，所以两者等价；但保留删除步骤让
      // "gone 列表被真正处理过"这件事在代码里可见（而不是靠 next 的副作用）。
      entities_.erase(id);
      ++stats_.despawned;
    }

    entities_ = std::move(next);
    stats_.material_slots = static_cast<std::uint32_t>(color_cache_.size());

    // ---- 3) 对账（唯一的机械判据）----
    if (world_->entity_count() != doc.block_count()) {
      return device::Status::Invalid(
          "BlockScene::sync: 镜像与文档不一致 —— world 里有 " +
          std::to_string(world_->entity_count()) + " 个实体，文档有 " +
          std::to_string(doc.block_count()) +
          " 块积木（world 里可能还有不属于本玩法的实体；若确实如此，请用独立的 world）");
    }
    return device::Status::Ok_();
  }

  mbp::EntityId entity_of(BlockId id) const override {
    const auto it = entities_.find(id);
    return it == entities_.end() ? mbp::kInvalidEntity : it->second;
  }

  std::uint32_t mirrored_count() const override {
    return static_cast<std::uint32_t>(entities_.size());
  }

  const SyncStats& stats() const override { return stats_; }

 private:
  mbp::IWorld* world_ = nullptr;
  const BlockMeshSet* meshes_ = nullptr;
  mbp::IMaterialTable* materials_ = nullptr;
  mbp::GridSpec grid_{};
  bool grid_bound_ = false;  // grid_ 是否已被首次 sync 绑定过
  std::map<BlockId, mbp::EntityId> entities_;
  ColorSlotCache color_cache_;
  SyncStats stats_{};
};

}  // namespace

// ---------------------------------------------------------------- 纯函数

void block_world_center(const mbp::GridSpec& grid, const mbp::Cell& cell, float out[3]) {
  // 委托给 L3 的 `GridSpec::cell_center`（world_grid.h 的唯一定义），不在这里重算。
  // 重算就会分叉：L3 的口径是"格心 = origin + c*cell_size"，
  // 而"origin + (c+0.5)*cell_size"是另一套（差半格），
  // 两套混用的表现是"落块落对了、画出来偏半格"。
  const mbp::Vec3 c = grid.cell_center(cell);
  out[0] = c.x;
  out[1] = c.y;
  out[2] = c.z;
}

void block_world_scale(const mbp::GridSpec& grid, BlockShape shape, std::uint32_t brick_ratio,
                       float out[3]) {
  float ratio[3] = {1, 1, 1};
  block_shape_scale(shape, brick_ratio, ratio);
  // 单位网格近似落在 [-0.5, +0.5]³，所以"一格大小"= cell_size * 1.0。
  // 乘 ratio 得到 Brick 的非均匀伸展。
  out[0] = grid.cell_size * ratio[0];
  out[1] = grid.cell_size * ratio[1];
  out[2] = grid.cell_size * ratio[2];
}

std::uint32_t color_material_key(const mbp::Color4& c) {
  // 量化到 8 位：材质表里最终也是 8 位（batched instance color 是 UByte4Norm）。
  // 量化必须**四舍五入**而不是截断 —— 截断会把 0.999 和 1.000 拆成两个槽位，
  // 而它们在 UByte4Norm 之后都是 255，等于凭空多一次管线切换。
  const auto q = [](float v) -> std::uint32_t {
    if (!(v > 0.0f)) return 0u;  // NaN 也走这里：当成 0，不让 NaN 进键
    if (v >= 1.0f) return 255u;
    return static_cast<std::uint32_t>(v * 255.0f + 0.5f);
  };
  return (q(c.r) << 24) | (q(c.g) << 16) | (q(c.b) << 8) | q(c.a);
}

std::unique_ptr<IBlockScene> create_block_scene() { return std::make_unique<BlockScene>(); }

}  // namespace magicblocks::features::blocks
