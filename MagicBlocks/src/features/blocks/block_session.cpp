// MagicBlocks L4 —— 魔法积木(F-BL)交互会话实现
//
// 设计依据:design §8.1 / §8.2 / §8.3。
// 契约与状态机图在 block_session.h 顶部,这里只讲"为什么这么写"。
#include "magicblocks/features/blocks/block_session.h"

#include <cmath>
#include <cstdio>

namespace magicblocks::features::blocks {

namespace {

// 各状态允许的意图。
//
// 为什么要把这张表写成函数而不是散落在 switch 里:
//   §8.2 的状态图是**规格**。规格若只存在于控制流的默认分支里,
//   "某个状态收到某个意图该怎么办"就没人能一眼答出来,也没法单测。
//   写成一个可独立调用的纯函数后,每条格子都能被断言。
// 注意这里**只判"这个状态收不收这个意图"**,具体动作仍在 on_intent 里,
// 因为动作需要相机/文档,纯函数给不了。
bool intent_allowed_in(SessionState st, InputIntent::Kind k) {
  using K = InputIntent::Kind;
  switch (st) {
    case SessionState::Idle:
      // Idle 下没有东西可删/可拖,但撤销/重做/换形换色/点击都有效。
      return k == K::Tap || k == K::SetShape || k == K::SetColor || k == K::Undo ||
             k == K::Redo || k == K::DragBegin || k == K::OrbitCamera || k == K::PanCamera ||
             k == K::ZoomCamera;
    case SessionState::Selected:
      // 选中态多出 Delete 与拖拽。
      return k == K::Tap || k == K::SetShape || k == K::SetColor || k == K::Undo ||
             k == K::Redo || k == K::DragBegin || k == K::DeleteSelected ||
             k == K::OrbitCamera || k == K::PanCamera || k == K::ZoomCamera;
    case SessionState::Dragging:
      // 拖拽中只认 DragMove/DragEnd;Undo 之类会把文档从脚下抽走。
      return k == K::DragMove || k == K::DragEnd;
    case SessionState::DragFailed:
      // 起手失败后唯一出路是 DragEnd(放弃),不接 DragMove。
      return k == K::DragEnd;
  }
  return false;
}

// 拖拽位移 → 整格吸附(design §8.3 / Q-BL-5)。
// 连续世界位移除以格宽后四舍五入 —— "拖过半格才算挪一格",
// 这与 §6.3 的格心约定一致(格心 = origin + cell*cell_size)。
Cell snap_delta_to_cells(const GridSpec& g, const float delta[3]) {
  auto rnd = [](float v) {
    // 不依赖 std::round 的实现细节,自己算,保证确定性。
    return static_cast<std::int32_t>(v >= 0.0f ? v + 0.5f : v - 0.5f);
  };
  Cell d{};
  d.x = rnd(delta[0] / g.cell_size);
  d.y = rnd(delta[1] / g.cell_size);
  d.z = rnd(delta[2] / g.cell_size);
  return d;
}

}  // namespace

const char* input_intent_kind_name(InputIntent::Kind k) {
  switch (k) {
    case InputIntent::Kind::Tap: return "tap";
    case InputIntent::Kind::DragBegin: return "drag_begin";
    case InputIntent::Kind::DragMove: return "drag_move";
    case InputIntent::Kind::DragEnd: return "drag_end";
    case InputIntent::Kind::SetShape: return "set_shape";
    case InputIntent::Kind::SetColor: return "set_color";
    case InputIntent::Kind::DeleteSelected: return "delete_selected";
    case InputIntent::Kind::Undo: return "undo";
    case InputIntent::Kind::Redo: return "redo";
    case InputIntent::Kind::OrbitCamera: return "orbit_camera";
    case InputIntent::Kind::PanCamera: return "pan_camera";
    case InputIntent::Kind::ZoomCamera: return "zoom_camera";
  }
  return "unknown";
}

const char* session_state_name(SessionState s) {
  switch (s) {
    case SessionState::Idle: return "idle";
    case SessionState::Selected: return "selected";
    case SessionState::Dragging: return "dragging";
    case SessionState::DragFailed: return "drag_failed";
  }
  return "unknown";
}

BlockSession::BlockSession(BlockDocument* doc, BlockPlacement* placement,
                           primitives::ICamera* camera)
    : doc_(doc), placement_(placement), camera_(camera) {}

std::uint64_t BlockSession::doc_hash() const { return doc_ == nullptr ? 0u : doc_->hash(); }

void BlockSession::configure_gizmo(primitives::IGizmoSystem* gizmo) {
  gizmo_ = gizmo;
  gizmo_target_ = 0;
  // 已经选中的块要立刻接上去,否则"先选中再 configure"的调用顺序下
  // gizmo 会停在旧位置,看着像选中框飘了。
  if (gizmo_ != nullptr && has_selection() && doc_ != nullptr) {
    const Block* b = doc_->find(selected_);
    if (b != nullptr) {
      primitives::GizmoTargetDesc td;
      const primitives::Vec3 c = doc_->grid().cell_center(b->cell);
      td.center[0] = c.x;
      td.center[1] = c.y;
      td.center[2] = c.z;
      gizmo_target_ = gizmo_->configure(td);
    }
  }
}

std::vector<PickableBlock> BlockSession::snapshot_blocks() const {
  std::vector<PickableBlock> out;
  if (doc_ == nullptr) return out;
  const std::vector<Block>& bs = doc_->blocks();
  out.reserve(bs.size());
  for (const Block& b : bs) {
    PickableBlock pb;
    pb.id = b.id;
    pb.cell = b.cell;
    out.push_back(pb);
  }
  return out;
}

bool BlockSession::ensure_camera(const char* what) {
  if (camera_ != nullptr) return true;
  last_error_ = std::string(what) + ": 会话没有相机,无法把屏幕坐标转成世界射线";
  return false;
}

void BlockSession::set_selected(BlockId id) {
  selected_ = id;
  state_ = id.valid() ? SessionState::Selected : SessionState::Idle;
  // design §8.3:选中变化时把 gizmo 的 target 中心换成选中块的格心。
  if (gizmo_ != nullptr && doc_ != nullptr) {
    if (selected_.valid()) {
      const Block* b = doc_->find(selected_);
      if (b != nullptr) {
        primitives::GizmoTargetDesc td;
        const primitives::Vec3 c = doc_->grid().cell_center(b->cell);
        td.center[0] = c.x;
        td.center[1] = c.y;
        td.center[2] = c.z;
        if (gizmo_target_ == 0) {
          gizmo_target_ = gizmo_->configure(td);
        } else {
          gizmo_->update_target(gizmo_target_, td);
        }
        return;
      }
    }
    // 取消选中:释放 target,免得 gizmo 轴还画在一个已经不存在的块上。
    if (gizmo_target_ != 0) {
      gizmo_->release(gizmo_target_);
      gizmo_target_ = 0;
    }
  }
}

void BlockSession::clear_selection() { set_selected(BlockId{}); }

// ------------------------------------------------------------------ 落块(Q-BL-4 细则 2)

bool BlockSession::commit_place_at(float px, float py) {
  last_error_.clear();
  if (doc_ == nullptr || placement_ == nullptr) {
    last_error_ = "落块: 会话缺少文档或放置模块";
    return false;
  }
  if (!ensure_camera("落块")) return false;

  // "屏幕转世界"链路(细则 3):screen_to_ray → 求交 → 命中点 → §6.3 吸附。
  // 这里传 nullptr 窄相位:落块只需要**命中点**,不需要面法线
  // (方向由 SnapMode 决定,不是由法线决定)。
  const std::vector<PickableBlock> blocks = snapshot_blocks();
  const PlacementHit hit = placement_->raycast(*camera_, px, py, blocks, nullptr);
  if (!hit.hit()) {
    last_error_ = "落块: 屏幕点没有命中任何积木或地面";
    return false;
  }

  // 命中块 → 沿法线贴一块;命中地面 → 落在该格。
  // 注意"叠放在命中块上面"**不**走这里,那是 BL-2 的 stack_on(用户显式意图),
  // 而这里点的是空地/别处,语义是"把这个新块放在我点的地方"。
  const BlockPlacement::SnapMode mode = (hit.kind == PlacementHit::Kind::Block)
                                            ? BlockPlacement::SnapMode::AlongNormal
                                            : BlockPlacement::SnapMode::Ground;
  const SnapResult snapped = BlockPlacement::snap(doc_->grid(), hit, mode);
  if (!snapped.ok) {
    last_error_ = std::string("落块: 吸附失败 - ") + snapped.reason;
    return false;
  }

  // 第三/四步:候选格被占 → 沿 +Y 找空位(不返回近似格)。
  // 占用状态取自文档自身的镜像 —— 文档是唯一真相,不能另建一份容易失同步的副本。
  auto occupancy = primitives::create_world_grid(doc_->grid());
  if (!occupancy) {
    last_error_ = "落块: 创建占用网格失败";
    return false;
  }
  for (const Block& b : doc_->blocks()) {
    // 越界块不可能存在于文档里(BlockDocument::add 已拒绝),
    // 所以这里的 Status 失败只可能是"网格实现坏了",让它响。
    if (auto s = occupancy->set_occupied(b.cell, true); !s.ok()) {
      last_error_ = "落块: 回填占用失败 - " + s.message;
      return false;
    }
  }
  const SnapResult settled = BlockPlacement::settle(*occupancy, snapped.cell);
  if (!settled.ok) {
    last_error_ = std::string("落块: 没有可用空位 - ") + settled.reason;
    return false;
  }

  Block nb;
  nb.cell = settled.cell;
  nb.shape = pending_shape_;
  nb.color = pending_color_;
  // `add` 内部校验越界/重复/非法 shape,失败时文档与撤销栈都不变(D8)。
  const BlockId id = doc_->add(nb);
  if (!id.valid()) {
    last_error_ = "落块: 文档拒绝了这个格(越界 / 已被占用 / 非法外形)";
    return false;
  }
  return true;
}

// ------------------------------------------------------------------ 叠放(BL-2)

bool BlockSession::stack_on(BlockId id) {
  last_error_.clear();
  if (doc_ == nullptr) {
    last_error_ = "叠放: 会话缺少文档";
    return false;
  }
  const Block* b = doc_->find(id);
  if (b == nullptr) {
    last_error_ = "叠放: 选中的块不在文档里";
    return false;
  }
  // §6.3:**叠放永远往上堆**,不看命中面法线。
  // 用户点顶面、侧面、底面都堆到上面 —— 这是 BL-2 的规格。
  Cell target = b->cell;
  target.y += 1;

  auto occupancy = primitives::create_world_grid(doc_->grid());
  if (!occupancy) {
    last_error_ = "叠放: 创建占用网格失败";
    return false;
  }
  for (const Block& o : doc_->blocks()) {
    if (auto s = occupancy->set_occupied(o.cell, true); !s.ok()) {
      last_error_ = "叠放: 回填占用失败 - " + s.message;
      return false;
    }
  }
  // 正上方被占(比如旁边有块悬在那)时,沿 +Y 继续找 —— 与落块同一套 settle 规则,
  // 免得叠放在这种情形下无声失败。
  const SnapResult settled = BlockPlacement::settle(*occupancy, target);
  if (!settled.ok) {
    last_error_ = std::string("叠放: 没有可用空位 - ") + settled.reason;
    return false;
  }

  Block nb;
  nb.cell = settled.cell;
  nb.shape = pending_shape_;
  nb.color = pending_color_;
  if (!doc_->add(nb).valid()) {
    last_error_ = "叠放: 文档拒绝了目标格";
    return false;
  }
  return true;
}

// ------------------------------------------------------------------ 状态机

IntentOutcome BlockSession::on_intent(const InputIntent& in) {
  IntentOutcome out;

  if (doc_ == nullptr) {
    out.error = "会话没有文档";
    last_error_ = out.error;
    return out;
  }

  // 相机意图归调用方处理;会话**不消费也不报错**(design §8.1 的取舍:
  // 让调用方能只用一条流喂相机和玩法)。
  using K = InputIntent::Kind;
  if (in.kind == K::OrbitCamera || in.kind == K::PanCamera || in.kind == K::ZoomCamera) {
    return out;
  }

  // §8.2:非法转移一律报错,不做"忽略这一下"、不做"自动补一个抬笔"。
  if (!intent_allowed_in(state_, in.kind)) {
    char buf[192];
    std::snprintf(buf, sizeof(buf), "状态 %s 不接受意图 %s", session_state_name(state_),
                  input_intent_kind_name(in.kind));
    out.error = buf;
    last_error_ = out.error;
    return out;
  }

  switch (in.kind) {
    case K::Tap: {
      if (placement_ == nullptr) {
        out.error = "会话缺少放置模块";
        last_error_ = out.error;
        return out;
      }
      if (!ensure_camera("点击")) {
        out.error = last_error_;
        return out;
      }

      const std::vector<PickableBlock> blocks = snapshot_blocks();
      // 点地面时只需要命中点,不需要法线,所以窄相位传 nullptr。
      const PlacementHit hit = placement_->raycast(*camera_, in.px, in.py, blocks, nullptr);

      // ---- Q-BL-10 的语义优先级表,逐格照抄 ----
      if (hit.kind == PlacementHit::Kind::Block) {
        if (!has_selection()) {
          // Idle ──Tap 命中块──► Selected(选中,不叠)
          set_selected(hit.block);
        } else if (hit.block != selected_) {
          // Selected ──Tap 其他块──► Selected(切换,不叠)
          set_selected(hit.block);
        } else {
          // Selected ──Tap 同一块──► Selected(在它上面叠一块,BL-2)
          if (stack_on(hit.block)) {
            out.doc_changed = true;
          } else {
            out.error = last_error_;
          }
        }
        return out;
      }

      // 空地 / 地面 / 什么都没点到。
      if (hit.kind == PlacementHit::Kind::Nothing) {
        out.error = "点击没有命中任何积木或地面";
        last_error_ = out.error;
        // 失败保留选中(细则 4),状态不变。
        return out;
      }

      // ---- 两条落块路径共用 commit_place_at(细则 2)----
      const bool placed = commit_place_at(in.px, in.py);
      if (placed) {
        out.doc_changed = true;
        // 细则 1:先落块、再清选中 —— 顺序写死,不要调换。
        if (has_selection()) clear_selection();
      } else {
        out.error = last_error_;
        // 细则 4:落块失败保留选中,不清。
      }
      return out;
    }

    case K::SetShape: {
      const auto s = static_cast<std::size_t>(in.shape);
      if (s >= kBlockShapeCount) {
        out.error = "SetShape 的外形枚举越界";
        last_error_ = out.error;
        return out;
      }
      pending_shape_ = static_cast<BlockShape>(in.shape);
      return out;
    }

    case K::SetColor: {
      // 颜色分量越界直接拒:静默 clamp 会让脚本里的期望值对不上而不报错。
      const float* c = &in.color.r;
      for (int i = 0; i < 4; ++i) {
        if (!(c[i] >= 0.0f && c[i] <= 1.0f)) {
          out.error = "SetColor 的分量必须在 [0,1] 内";
          last_error_ = out.error;
          return out;
        }
      }
      pending_color_ = in.color;
      return out;
    }

    case K::DeleteSelected: {
      if (!has_selection()) {
        out.error = "DeleteSelected: 当前没有选中块";
        last_error_ = out.error;
        return out;
      }
      if (!doc_->remove(selected_)) {
        out.error = "DeleteSelected: 文档拒绝了这次删除";
        last_error_ = out.error;
        return out;
      }
      out.doc_changed = true;
      clear_selection();  // Selected ──Delete──► Idle
      return out;
    }

    case K::Undo: {
      if (!doc_->undo()) {
        out.error = "Undo: 撤销栈为空";
        last_error_ = out.error;
        return out;
      }
      out.doc_changed = true;
      // 撤销可能删掉了当前选中的块 —— 选中必须跟着失效,
      // 否则后续 DeleteSelected 会去删一个 id 已经不存在的块。
      if (has_selection() && doc_->find(selected_) == nullptr) {
        clear_selection();
      }
      return out;
    }

    case K::Redo: {
      if (!doc_->redo()) {
        out.error = "Redo: 重做栈为空";
        last_error_ = out.error;
        return out;
      }
      out.doc_changed = true;
      return out;
    }

    case K::DragBegin:
    case K::DragMove:
    case K::DragEnd:
      break;  // 见下方统一处理
    default:
      out.error = "未处理的意图";
      last_error_ = out.error;
      return out;
  }

  // ---- 拖拽:Q-BL-5 拖拽期间不写文档,DragEnd 提交一次 ----
  if (in.kind == K::DragBegin) {
    // Idle 下的 DragBegin 只是"按下",没有东西可拖 —— 不改变状态。
    if (!has_selection()) return out;
    if (gizmo_ == nullptr || gizmo_target_ == 0 || !ensure_camera("拖拽")) {
      // 拖不住轴:进 DragFailed,等 DragEnd 放弃(不静默当成功)。
      state_ = SessionState::DragFailed;
      out.error = "拖拽起手失败: 没有可用的 gizmo 轴";
      last_error_ = out.error;
      return out;
    }
    drag_delta_[0] = drag_delta_[1] = drag_delta_[2] = 0.0f;
    state_ = SessionState::Dragging;
    return out;
  }

  if (in.kind == K::DragMove) {
    // 位移由 gizmo 通过 IGizmoListener 累计;这里只保证状态正确。
    return out;
  }

  // DragEnd
  if (state_ == SessionState::Dragging) {
    const Block* b = doc_->find(selected_);
    if (b != nullptr) {
      const Cell d = snap_delta_to_cells(doc_->grid(), drag_delta_);
      if (!(d.x == 0 && d.y == 0 && d.z == 0)) {
        Cell to = b->cell;
        to.x += d.x;
        to.y += d.y;
        to.z += d.z;
        if (doc_->move(selected_, to)) {
          out.doc_changed = true;
        } else {
          // 目标格被占 / 越界:报错但**保留选中**(用户还在编辑这块)。
          out.error = "拖拽提交失败: 目标格越界或已被占用";
          last_error_ = out.error;
        }
      }
    }
    drag_delta_[0] = drag_delta_[1] = drag_delta_[2] = 0.0f;
    state_ = has_selection() ? SessionState::Selected : SessionState::Idle;
    return out;
  }

  // DragEnd 出 DragFailed:放弃这次拖拽,回到选中态。
  state_ = has_selection() ? SessionState::Selected : SessionState::Idle;
  return out;
}

}  // namespace magicblocks::features::blocks
