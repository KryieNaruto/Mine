// MagicBlocks L4 —— 魔法积木(F-BL)交互会话
//
// 设计依据:design §8.1(InputIntent)/ §8.2(BlockSession 状态机)/ §8.3(gizmo 接线)。
//
// 一段话概括:F-BL 的交互面只暴露**意图**,不暴露"怎么画的"。
// Android 手势识别 / 桌面鼠标 / 测试脚本各自把平台事件翻成 `InputIntent`,
// 然后都喂进这里同一个状态机 —— 于是 **CLI 与真机走同一条路径**,
// 测试也不用碰设备就能驱动完整交互。
//
// ============================ 为什么是"意图"而不是 L0 事件 ============================
// `device::InputEvent` 是平台事件(触摸点 / 键码 / 时间戳),那是 L0 的事实。
// F-BL 需要的是"用户想干什么"(点一下 / 拖 / 删 / 换形)。若直接把 L0 事件
// 灌进玩法层,那么"一次点击"在 Android 上是 Up-after-short-hold、
// 在桌面是 click、在脚本里是一个数字 —— 三种平台各自长出一套判定逻辑,
// 而**回放**要求这三者产出完全相同的文档哈希。所以转换必须留在调用方。
//
// `InputIntent` 里**没有时间戳**:F-BL 的任何行为都不读时钟(总 spec §5.3)。
// 需要时间的地方(拖拽节流)由调用方的刷新率决定,不影响文档 hash。
//
// ============================ 状态机(design §8.2 逐条落地) ============================
//
//   Idle     ──Tap 命中块──────► Selected(选中它,**不叠**)
//   Idle     ──Tap 空地/地面───► Idle(落块)
//   Selected ──Tap 同一块──────► Selected(在它**上面叠一块**,BL-2)
//   Selected ──Tap 其他块──────► Selected(切换选中,**不叠**)
//   Selected ──Tap 空地/地面───► Idle(先落块,再清选中 ← Q-BL-4)
//   Selected ──DragBegin───────► Dragging ──DragEnd──► Selected(吸附整格后提交一次)
//   Selected ──DragBegin(未命中 gizmo)→ DragFailed ──DragEnd→ 放弃
//   Selected ──Delete──────────► Idle
//
// **Q-BL-10(必须先读)**:BL-2 说"点已有积木顶面 → 上面再叠一块",
// §8.2 又说"Tap 命中块 → 选中"。同一个输入两种语义,上一版没有裁决。
// 现在写死为:`Tap` = "点了一个东西 → 处理那个东西";
// `叠放` 是"**对当前选中块**再点一次"。这样 BL-1 / BL-2 / BL-3 三种语义不重叠,
// 且不需要"长按/右键/模式开关"。
// **为什么不反过来(Tap 命中就叠)**:那样用户想选中却叠了一块,而且
// 选中根本无从进入(第一次点就叠了)—— 会让 BL-3 死锁。
//
// **Q-BL-4(用户 2026-11-09 裁定)**:选中态点空地 → **在屏幕→世界的命中位置落块**。
// 落地细则(全部在实现里遵守,漏一条就是 bug):
//   1. **先落块、再清选中**。反过来写,落块用的 shape/color 若将来做成
//      "跟随选中块",清选中后会退化成默认值 —— 这类顺序 bug 只在联调暴露。
//   2. 两条落块路径**共用同一个函数** `commit_place_at(px, py)`,
//      Idle 与 Selected 分支只差"落完是否清选中"。禁止复制两份吸附逻辑。
//   3. "屏幕转世界"链路:screen_to_ray → IPicker 求交 → PickHit.point → §6.3 吸附。
//      文档只认 int32 cell(Q-BL-2),落地用的是**吸附后的整格**。
//   4. 落块失败(越界/超 max_rise)→ 报错并**保留选中**。
//      用户在编辑一个具体物体,失败要响,但不该连带丢掉选中态。
//
// **Q-BL-5**:gizmo 拖拽产生连续世界坐标,积木只认整格。
// 拖拽期间**不写文档**(否则一次拖拽上百次 move,撤销栈被淹没),
// `DragEnd` 时才吸附到整格并提交一次。
//
// ============================ 本文件不碰的东西 ============================
// 不碰设备、不碰 Vulkan、不读时钟(G3/G4/G8 门控)。
// gizmo 是**可选**依赖:没接 gizmo 时 `on_intent` 依然能跑完整个状态机,
// 只是 Selected──DragBegin 会直接进 DragFailed(因为拖不住任何轴)。
#pragma once

#include <cstdint>
#include <string>

#include "magicblocks/device/result.h"
#include "magicblocks/features/blocks/block_document.h"
#include "magicblocks/features/blocks/block_placement.h"
#include "magicblocks/features/blocks/block_types.h"
#include "magicblocks/primitives/camera.h"
#include "magicblocks/primitives/gizmo.h"
#include "magicblocks/primitives/picker.h"
#include "magicblocks/primitives/types.h"
#include "magicblocks/primitives/world_grid.h"

namespace magicblocks::features::blocks {

// ---------------------------------------------------------------- 输入意图(design §8.1)

struct InputIntent {
  enum class Kind : std::uint8_t {
    Tap = 0,         // 点击(选中 / 落块 / 叠放)
    DragBegin = 1,   // 按下(可能是 gizmo 拖拽的开始)
    DragMove = 2,    // 移动
    DragEnd = 3,     // 抬起(提交)
    SetShape = 4,    // 换外形
    SetColor = 5,    // 换颜色
    DeleteSelected = 6,
    Undo = 7,
    Redo = 8,
    // 以下三个是相机操作:本会话**不处理**(相机归调用方),
    // 保留在枚举里是为了让调用方可以"先喂给相机,喂不动再给会话"共用一套流。
    OrbitCamera = 9,
    PanCamera = 10,
    ZoomCamera = 11,
  };
  Kind kind = Kind::Tap;
  float px = 0.0f;  // 屏幕坐标(Tap / Drag*)
  float py = 0.0f;
  std::uint8_t shape = 0;            // SetShape(BlockShape 的值)
  primitives::Color4 color{};        // SetColor
  float scalar = 0.0f;               // 相机增量(本会话不消费)
};

const char* input_intent_kind_name(InputIntent::Kind k);

// ---------------------------------------------------------------- 会话状态

enum class SessionState : std::uint8_t {
  Idle = 0,        // 无选中
  Selected = 1,    // 选中了一块
  Dragging = 2,    // gizmo 拖拽中(文档未写)
  DragFailed = 3,  // 拖拽起手失败,等 DragEnd 放弃
};

const char* session_state_name(SessionState s);

// ---------------------------------------------------------------- 结果

struct IntentOutcome {
  // 意图是否**改变了文档**(供"是否需要重绘"判断;design §8.2)。
  // 相机意图、纯选中变化都不算改变文档。
  bool doc_changed = false;
  // 失败原因(空串 = 成功)。失败时文档可能没变,但状态机可能已变。
  std::string error;
  bool ok() const { return error.empty(); }
};

// ---------------------------------------------------------------- 会话

class BlockSession {
 public:
  // `doc` / `placement` / `camera` 都由调用方持有并保证活过本会话(不转移所有权)。
  // `camera` 可为 nullptr —— 此时所有需要射线求交的意图都明确失败并报错,
  // 而不是"假装点中了某个东西"。
  BlockSession(BlockDocument* doc, BlockPlacement* placement, primitives::ICamera* camera);
  BlockSession(const BlockSession&) = delete;
  BlockSession& operator=(const BlockSession&) = delete;

  // 喂一个意图。**不抛异常**:一切失败都走 `IntentOutcome::error`(D8)。
  IntentOutcome on_intent(const InputIntent& in);

  // ---- 观察 ----
  SessionState state() const { return state_; }
  BlockId selected() const { return selected_; }
  bool has_selection() const { return selected_.valid(); }
  // design §8.2 的签名;等价于 `doc->hash()`,`doc == nullptr` 时为 0。
  std::uint64_t doc_hash() const;

  // 当前待落块的外形/颜色(SetShape / SetColor 改的就是它)。
  BlockShape pending_shape() const { return pending_shape_; }
  primitives::Color4 pending_color() const { return pending_color_; }

  // ---- 可选的 gizmo 接线(design §8.3)----
  //
  // 接了之后:选中变化时把 gizmo 的 target 中心换成选中块的格心;
  // DragBegin 起手命中轴 → Dragging;DragEnd 提交一次 move(吸附整格)。
  // **不接也能跑**:Selected ──DragBegin 会进 DragFailed(拖不住轴)。
  void configure_gizmo(primitives::IGizmoSystem* gizmo);

  // 供脚本/诊断:最近一次落块失败的原因(空串 = 没有失败)。
  const std::string& last_error() const { return last_error_; }

 private:
  // Q-BL-4 细则 2:两条落块路径共用的**唯一**落块函数。
  // 返回是否真的落了块;失败原因写进 `last_error_`。
  bool commit_place_at(float px, float py);
  // 在 `id` 上面叠一块(BL-2)。返回是否成功。
  bool stack_on(BlockId id);

  void set_selected(BlockId id);
  void clear_selection();
  // 把场景快照(块 id + cell)导出给放置模块做拾取。
  std::vector<PickableBlock> snapshot_blocks() const;
  // 命中点必须来自**真法线**才允许贴面落块;法线未知时明确失败。
  bool ensure_camera(const char* what);

  BlockDocument* doc_ = nullptr;
  BlockPlacement* placement_ = nullptr;
  primitives::ICamera* camera_ = nullptr;
  primitives::IGizmoSystem* gizmo_ = nullptr;
  std::uint32_t gizmo_target_ = 0;

  SessionState state_ = SessionState::Idle;
  BlockId selected_{};
  BlockShape pending_shape_ = BlockShape::Cube;
  primitives::Color4 pending_color_{0.90f, 0.25f, 0.22f, 1.0f};
  std::string last_error_;

  // 拖拽中的 gizmo 累计位移(世界坐标,连续)。drag 期间**不写文档**(Q-BL-5)。
  float drag_delta_[3] = {0.0f, 0.0f, 0.0f};
};

}  // namespace magicblocks::features::blocks
