// MagicBlocks L4 —— 魔法积木(F-BL)落块吸附实现
//
// 设计依据:design §6.1 / §6.3 / §6.4。
//
// 这里只做**纯粹的空间推理**:屏幕点进、格点出。不碰文档、不碰渲染,
// 所以每条吸附规则都能被单独写成一条断言。
#include "magicblocks/features/blocks/block_placement.h"

#include <cmath>
#include <string>

namespace magicblocks::features::blocks {
namespace {

using primitives::Box;
using primitives::Cell;
using primitives::IPicker;
using primitives::PickHit;
using primitives::Plane;
using primitives::Ray;
using primitives::Vec3;

// 一块积木在世界空间的 AABB(**格心 ± 半格**,与 world_grid.h 的
// "格 c 占据 [格心-半格, 格心+半格)"一致 —— 两者用同一个约定才不会出现
// "渲染看起来在里面、拾取却打不到"。
Box block_aabb(const GridSpec& grid, Cell c) {
  const Vec3 ctr = grid.cell_center(c);
  const float h = grid.cell_size * 0.5f;
  return Box{Vec3{ctr.x - h, ctr.y - h, ctr.z - h}, Vec3{ctr.x + h, ctr.y + h, ctr.z + h}, false};
}

// 地面平面:y = origin.y。
Plane ground_plane(const GridSpec& grid) {
  Plane p;
  p.normal = Vec3{0.0f, 1.0f, 0.0f};
  p.d = -grid.origin.y;
  return p;
}

// 把法线量化成**最近的轴**(±X / ±Y / ±Z)。
// 为什么不用浮点近似比较:法线来自三角形的叉积,数值上可能是
// (0.99999994, 0, 0);用轴量化后 `cell + n` 是整数加法,不会有累积误差。
// 若法线不是轴向的(斜着打到一个非盒形网格上),返回 false —— 此时
// "沿法线贴一块"没有明确定义,必须让调用方失败而不是随便挑个轴。
bool axis_of(const Vec3& n, Cell* out_axis_units) {
  const float ax = std::fabs(n.x);
  const float ay = std::fabs(n.y);
  const float az = std::fabs(n.z);
  // 容差:轴的绝对值必须显著大于另两个方向(0.9 的门槛对应约 25 度以内)。
  if (ax > 0.9f && ax > ay && ax > az) {
    *out_axis_units = Cell{n.x > 0.0f ? 1 : -1, 0, 0};
    return true;
  }
  if (ay > 0.9f && ay > ax && ay > az) {
    *out_axis_units = Cell{0, n.y > 0.0f ? 1 : -1, 0};
    return true;
  }
  if (az > 0.9f && az > ax && az > ay) {
    *out_axis_units = Cell{0, 0, n.z > 0.0f ? 1 : -1};
    return true;
  }
  return false;
}

}  // namespace

// ---------------------------------------------------------------- 构造

BlockPlacement::BlockPlacement(const GridSpec& grid) : grid_(grid) {}

// ---------------------------------------------------------------- 第一步:点到哪

PlacementHit BlockPlacement::raycast(const primitives::ICamera& camera, float px, float py,
                                     const std::vector<PickableBlock>& blocks,
                                     IPicker::NarrowPhase narrow) const {
  PlacementHit out;

  auto picker = primitives::create_picker();
  if (!picker) return out;  // 理论上不会失败;不静默继续

  picker->begin_scene();
  // 实体号用**块下标 + 1**(0 留给"纯几何"),回头好把 entity 映射回 BlockId。
  for (std::size_t i = 0; i < blocks.size(); ++i) {
    const auto entity = static_cast<std::uint32_t>(i + 1);
    picker->add_object(entity, block_aabb(grid_, blocks[i].cell));
  }

  PickHit hit;
  if (picker->pick_scene(camera, px, py, &hit, narrow)) {
    const std::size_t idx = static_cast<std::size_t>(hit.entity - 1);
    if (hit.entity == 0 || idx >= blocks.size()) {
      // 命中了一个不该存在的实体号:说明映射错了,明确报"没点到"
      // 而不是拿 blocks[越界] 去用。
      return out;
    }
    out.kind = PlacementHit::Kind::Block;
    out.block = blocks[idx].id;
    out.block_cell = blocks[idx].cell;
    out.point = hit.point;
    out.normal = hit.normal;
    out.normal_known = hit.normal_known;
    out.distance = hit.distance;
    return out;
  }

  // 没命中块 → 与地面平面求交(design §6.1 第二步)。
  const Ray ray = camera.screen_to_ray(px, py);
  float t = 0.0f;
  if (picker->intersect_plane(ray, ground_plane(grid_), &t)) {
    out.kind = PlacementHit::Kind::Ground;
    out.point = ray.origin + ray.direction * t;
    out.normal = Vec3{0.0f, 1.0f, 0.0f};
    out.normal_known = true;
    out.distance = t;
  }
  return out;
}

// ---------------------------------------------------------------- 第二步:吸附

SnapResult BlockPlacement::snap(const GridSpec& grid, const PlacementHit& hit, SnapMode mode) {
  SnapResult r;
  switch (mode) {
    case SnapMode::Ground: {
      if (hit.kind != PlacementHit::Kind::Ground) {
        r.reason = "Ground 吸附要求命中地面";
        return r;
      }
      Cell c = grid.cell_floor(hit.point);
      // 命中地面必然落在 y=0 那口井里;强制归 0 是为了挡住
      // "点在网格平面边缘、浮点把它算到 y=-1 或 y=+1"这种越界漂移。
      c.y = 0;
      r.cell = c;
      r.ok = true;
      return r;
    }

    case SnapMode::StackOnTop: {
      if (hit.kind != PlacementHit::Kind::Block) {
        r.reason = "StackOnTop 吸附要求命中积木";
        return r;
      }
      // design §6.3:**不看命中面法线**,叠放永远是 +Y。
      // 用户点顶面、侧面、底面都期望"堆到这块上面",而不是"贴在旁边"。
      r.cell = Cell{hit.block_cell.x, hit.block_cell.y + 1, hit.block_cell.z};
      r.ok = true;
      return r;
    }

    case SnapMode::AlongNormal: {
      if (hit.kind != PlacementHit::Kind::Block) {
        r.reason = "AlongNormal 吸附要求命中积木";
        return r;
      }
      if (!hit.normal_known) {
        // D8:法线未知时不猜方向。猜错的表现是"点顶面却往旁边长",
        // 不崩不报错,是这个玩法最难查的一类问题。
        r.reason = "命中的是积木但法线未知(未提供窄相位),无法决定贴块方向";
        return r;
      }
      Cell axis{};
      if (!axis_of(hit.normal, &axis)) {
        r.reason = "命中面法线不是轴向的,沿法线贴块无定义";
        return r;
      }
      const Cell c{hit.block_cell.x + axis.x, hit.block_cell.y + axis.y,
                   hit.block_cell.z + axis.z};
      // 命中积木底面(法线 -Y)时允许往下贴,但**地面以下不可放**。
      if (!grid.in_bounds(c)) {
        r.reason = "沿法线得到的格落在可落区外(地面以下或超出 ±half_extent)";
        return r;
      }
      r.cell = c;
      r.ok = true;
      return r;
    }
  }
  r.reason = "未知的吸附模式";
  return r;
}

// ---------------------------------------------------------------- 第三步:找空位

SnapResult BlockPlacement::settle(const primitives::IWorldGrid& occupancy, Cell candidate,
                                  std::int32_t max_rise) {
  SnapResult r;

  // 候选格本身越界 → 直接失败,不进洪水搜索。
  // 若拿越界格去 `find_free`,`find_free` 也会判 false,
  // 但那样错误来源说不清;在这里分开报,调用方能区分
  // "点到边界外"和"这一列真的满了"。
  if (!occupancy.spec().in_bounds(candidate)) {
    r.reason = "候选格在可落区外";
    return r;
  }

  if (!occupancy.is_occupied(candidate)) {
    r.cell = candidate;
    r.ok = true;
    return r;
  }

  // 被占用 → 沿 +Y 洪水搜索(design §6.4)。
  primitives::GridQuery q;
  q.start = candidate;
  q.max_rise = max_rise;
  q.only_up = true;
  Cell found{};
  if (!occupancy.find_free(q, &found)) {
    // 找不到就**如实失败**:不返回"最后一个能放的位置",那等于
    // 把用户的放置意图悄悄挪到别处,而用户看不出发生了什么。
    r.reason = "该列从候选格起已堆满(超出 max_rise)";
    return r;
  }
  r.cell = found;
  r.ok = true;
  return r;
}

// ---------------------------------------------------------------- 一次走完

primitives::Status resolve_placement(const primitives::ICamera& camera, float px, float py,
                                     const std::vector<PickableBlock>& blocks,
                                     const primitives::IWorldGrid& occupancy,
                                     primitives::IPicker::NarrowPhase narrow, Cell* out_cell) {
  if (out_cell == nullptr) return primitives::Status::Invalid("resolve_placement: out_cell 为空");

  const BlockPlacement bp(occupancy.spec());
  const PlacementHit hit = bp.raycast(camera, px, py, blocks, narrow);
  if (!hit.hit()) {
    return primitives::Status::Invalid("resolve_placement: 该像素既没命中积木也没命中地面");
  }

  // 命中地面 → Ground;命中积木 → 沿法线贴(叠放在 session 层另走 StackOnTop)。
  const BlockPlacement::SnapMode mode = (hit.kind == PlacementHit::Kind::Ground)
                                            ? BlockPlacement::SnapMode::Ground
                                            : BlockPlacement::SnapMode::AlongNormal;
  const SnapResult snapped = BlockPlacement::snap(occupancy.spec(), hit, mode);
  if (!snapped.ok) {
    return primitives::Status::Invalid(std::string("resolve_placement: 吸附失败: ") +
                                       snapped.reason);
  }

  const SnapResult settled = BlockPlacement::settle(occupancy, snapped.cell);
  if (!settled.ok) {
    return primitives::Status::Invalid(std::string("resolve_placement: 找空位失败: ") +
                                       settled.reason);
  }
  *out_cell = settled.cell;
  return primitives::Status::Ok_();
}

}  // namespace magicblocks::features::blocks
