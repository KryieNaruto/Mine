// MagicBlocks L4 —— 魔法积木(F-BL)落块吸附
//
// 设计依据:design §6.1 / §6.3。
//
// 一段话概括:**屏幕点 → 世界射线 → 命中块/地面 → 格点吸附 → 占用查询 → 洪水找空位**。
// 全程纯 CPU、无 GPU 读回,而且**不依赖设备**:只要给一个 `ICamera` 和一个
// 已建好的场景快照就能算出"该落在哪一格",所以能做纯逻辑单测。
//
// 为什么要单独一个模块而不是塞进 session:
//   吸附规则有 6 条分支(地面 / 选中同块 / 顶面 / 侧面 / 底面 / 被占),
//   写进状态机里就变成"读代码才能知道规则",而它们是**可枚举的规格**。
//   独立成函数后,每条规则一条测试,分支漏一个就红。
//
// 落块方向必须来自**真法线**:`IPicker` 的 GAP-P1 已在阶段 1.5 修好
// (`PickNarrow` 带回法线),这里用 `PickHit::normal_known` 判断可信度 ——
// 法线未知时**明确报错**,不猜一个方向出来(D8)。
#pragma once

#include <cstdint>
#include <vector>

#include "magicblocks/device/result.h"
#include "magicblocks/features/blocks/block_types.h"
#include "magicblocks/primitives/camera.h"
#include "magicblocks/primitives/picker.h"
#include "magicblocks/primitives/types.h"
#include "magicblocks/primitives/world_grid.h"

namespace magicblocks::features::blocks {

// 场景里的一个可拾取块(放置模块只读它,不改文档)。
struct PickableBlock {
  BlockId id{};
  Cell cell{};
};

// 一次"点到哪"的结果。
struct PlacementHit {
  enum class Kind : std::uint8_t {
    Nothing,  // 既没命中块也没命中地面
    Ground,   // 命中 y = 0 的网格平面
    Block,    // 命中某块积木
  };
  Kind kind = Kind::Nothing;
  // 命中的块(kind == Block 时有效)。
  BlockId block{};
  Cell block_cell{};
  // 命中点(世界坐标)。
  primitives::Vec3 point{};
  // 命中面法线。kind == Ground 时恒为 +Y。
  primitives::Vec3 normal{0.0f, 1.0f, 0.0f};
  // 法线是否可信。kind == Block 但没有窄相位时为 false。
  bool normal_known = false;
  // 沿射线的距离。
  float distance = -1.0f;

  bool hit() const { return kind != Kind::Nothing; }
};

// 吸附结果。
struct SnapResult {
  // 是否成功算出一个可落格。
  bool ok = false;
  // 落点;`ok == false` 时无意义。
  Cell cell{};
  // 为什么失败(人类可读,D8)。
  const char* reason = "";
};

class BlockPlacement {
 public:
  explicit BlockPlacement(const GridSpec& grid = GridSpec::Default());
  const GridSpec& grid() const { return grid_; }

  // ---- 第一步:点到哪 ----
  //
  // `camera` 求射线;`blocks` 是当前场景快照(放置模块自己登记 AABB);
  // `narrow` 可选:给了就能拿到真法线(顶面 +Y / 侧面 ±X±Z),
  // 不给则只认"命中点 + 地面",并且命中块时 `normal_known = false`。
  //
  // 地面平面取 `y = origin.y`(默认 0,即 0,0,0 网格平面)。
  PlacementHit raycast(const primitives::ICamera& camera, float px, float py,
                       const std::vector<PickableBlock>& blocks,
                       primitives::IPicker::NarrowPhase narrow = nullptr) const;

  // ---- 第二步:吸附到格 ----
  //
  // `mode` 决定"点在哪就往哪放"的具体分支(design §6.3):
  //   Ground       → cell_floor(p), y 强制 0
  //   StackOnTop   → 命中块 + (0,+1,0),不看法线(叠放永远往上堆)
  //   AlongNormal  → 命中块 + 法线方向(顶面 +Y,侧面 ±X±Z);
  //                  法线未知 → 失败(-Y 时若落到 y<0 也失败)
  // `out_reason` 在失败时给出人类可读的原因。
  enum class SnapMode : std::uint8_t {
    Ground,       // 命中地面
    StackOnTop,   // 叠在命中块正上方
    AlongNormal,  // 沿命中面法线贴一块
  };

  // 把命中结果吸附成候选格。**不做越界 clamp**(越界就是失败)。
  static SnapResult snap(const GridSpec& grid, const PlacementHit& hit, SnapMode mode);

  // ---- 第三步:确定最终落点(候选格被占 → 沿 +Y 洪水找空位)----
  //
  // `grid_` 的占用状态由调用方维护(通常就是文档的镜像)。
  // 返回 false 表示"真的没地方放了",此时**不改**占据状态、不返回近似格。
  static SnapResult settle(const primitives::IWorldGrid& occupancy, Cell candidate,
                           std::int32_t max_rise = 64);

 private:
  GridSpec grid_;
};

// 便捷包装:一次调用走完 §6.1 的 7 步,返回最终该落的格。
// 失败时 `Result` 带 `Status::Invalid`,message 说明卡在哪一步。
primitives::Status resolve_placement(const primitives::ICamera& camera, float px, float py,
                                     const std::vector<PickableBlock>& blocks,
                                     const primitives::IWorldGrid& occupancy,
                                     primitives::IPicker::NarrowPhase narrow, Cell* out_cell);

}  // namespace magicblocks::features::blocks
