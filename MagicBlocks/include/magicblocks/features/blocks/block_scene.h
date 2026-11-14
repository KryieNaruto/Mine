// MagicBlocks L4 —— 魔法积木(F-BL)：文档 → `IWorld` 实体镜像（design §7.3 / §9.1 步 1）
//
// ============================ 为什么需要这一层 ============================
// `BlockDocument` 是**真源**（`Cell` 整数 + `BlockShape` + 颜色），它刻意不认识
// `IWorld` / `MeshId` / 实例矩阵 —— 那正是"文档纯逻辑可单测"（A1）的来源。
// 而 L3 的出图链路（`build_draw_requests` → `IBatchBuilder` → `IPrimitiveRenderer`）
// 只认 `IWorld` 里的实体。
// 本模块就是这两者之间**唯一**的桥：文档里的每块积木 ↔ `IWorld` 里的一个实体。
//
// ============================ 差量，不是重建（§7.3） ============================
// 落一块积木**不允许**重建整个镜像：
//   · L3 的 `IMesh` 不可变；实体重建 = 新 `EntityId` = 整帧重录；
//   · 稳态零 VMA（A11）的前提是"每帧只写组件、不建资源"。
// 所以 `sync()` 走差量：
//   1. 遍历文档（真源顺序），对每块积木：
//      · 没有实体   → `spawn` + 加 3 个组件（一次性）
//      · 有实体     → 只写发生变化的组件字段
//      · 文档里没了 → `despawn`
//   2. **同步后校验** `world.entity_count() == doc.block_count()`：
//      不等即报错。这条断言是"镜像漏删/漏建"的唯一机械判据 ——
//      漏删的表现是"删掉的积木还在画面上"，不崩也不报错。
//
// ============================ 稳定性：EntityId 不跟着文档顺序走 ============================
// `BlockId` 是文档侧的稳定身份（永不复用，Q-BL-8）。镜像用
// `std::map<BlockId, EntityId>` 记映射，**不是**按下标对位 ——
// 下标对位在"中间删了块、后面的块整体前移"时会把整批实体的
// 位置/外形/颜色互相错配，而画面上只是"积木好像串位了"。
#pragma once

#include <cstdint>
#include <map>
#include <string>

#include "magicblocks/features/blocks/block_document.h"
#include "magicblocks/features/blocks/block_meshes.h"
#include "magicblocks/features/blocks/block_types.h"
#include "magicblocks/primitives/material.h"
#include "magicblocks/primitives/types.h"
#include "magicblocks/primitives/world.h"

namespace magicblocks::features::blocks {

class IBlockScene {
 public:
  IBlockScene() = default;
  IBlockScene(const IBlockScene&) = delete;
  IBlockScene& operator=(const IBlockScene&) = delete;
  virtual ~IBlockScene() = default;

  // 绑定 world / 网格集 / 材质表。三者都由调用方持有，本模块只借用。
  //
  // `materials` 由本模块在 sync 时 `intern()` 保证"每种颜色一个槽"，
  // 因此调用方不需要预先知道有几种颜色 —— 但**必须先
  // `register_standard_components(world)`**，否则 `add_component` 会报错。
  //
  // 失败（任一指针为空、网格集缺内置外形）即整条渲染链不可用，不降级。
  virtual device::Status bind(mbp::IWorld* world, const BlockMeshSet* meshes,
                              mbp::IMaterialTable* materials) = 0;

  // 把文档增量镜像进 world。
  //
  // `grid` 必须与 `doc.grid()` **逐字段相同** —— 不同意味着"格点换算用的是另一套尺寸"，
  // 画面上的积木会整体偏移/缩放，不报错。这里显式核对并报错。
  virtual device::Status sync(const BlockDocument& doc) = 0;

  // 某块积木对应的实体（没有返回 kInvalidEntity）。
  virtual mbp::EntityId entity_of(BlockId id) const = 0;

  // 当前镜像里的实体数（= 上一次成功 sync 时文档的块数）。
  virtual std::uint32_t mirrored_count() const = 0;

  // 同步统计 —— 供用例断言"落一块只 spawn 一个"（差量生效），
  // 而不是"每次 sync 都重建全部"。
  struct SyncStats {
    std::uint32_t spawned = 0;       // 本次新建的实体数
    std::uint32_t despawned = 0;     // 本次销毁的实体数
    std::uint32_t updated = 0;       // 本次改写了字段的实体数（位置/外形/颜色任一变化）
    std::uint32_t untouched = 0;     // 本次完全没动的实体数
    std::uint32_t material_slots = 0;  // 材质表里累积的槽位数
  };
  virtual const SyncStats& stats() const = 0;
};

std::unique_ptr<IBlockScene> create_block_scene();

// `Cell` + `GridSpec` → 该积木的世界中心（与 block_placement.cpp 的 AABB 同口径）。
//
// 单一真源原则：`cell_center()` 在 L3 `world_grid.h` 里已经定义了
// "格 c 占据 [cell_center ± 半格)"。本函数只是把它导到 float[3]，
// **不**在这里重新推导一遍 —— 两处各算一次就必然分叉。
void block_world_center(const mbp::GridSpec& grid, const mbp::Cell& cell, float out[3]);

// 该积木的 `TransformComp` 缩放（世界单位，已乘 cell_size 与外形缩放）。
void block_world_scale(const mbp::GridSpec& grid, BlockShape shape, std::uint32_t brick_ratio,
                       float out[3]);

// 颜色的稳定材质键。同一颜色必须映射到同一槽位（不要求跨进程稳定 ——
// 材质槽位不参与 `doc.hash()`，也不参与 golden 比对）。
std::uint32_t color_material_key(const mbp::Color4& c);

}  // namespace magicblocks::features::blocks
