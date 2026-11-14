// MagicBlocks L4 —— 魔法积木(F-BL)：一帧出图（design §9.1 的 7 步）
//
// ============================ 一帧由什么组成 ============================
//  1) `IBlockScene::sync`     文档 → IWorld 实体镜像（差量，稳态零结构变更）
//  2) `build_draw_requests`   world + 相机 + mesh_info → DrawRequest（供统计与合批）
//  3) 每个**可用外形**一次 `draw_mesh_instanced`（单位网格 + N 条实例矩阵）
//  4) 网格底面 + 网格线（可选，走同一个 scene 管线）
//  5) 选中虚线框（可选，屏幕空间覆盖层，独立一次 draw）
//  6) **不 submit** —— 一帧一次提交由调用方做（UIG2）
//
// ============================ 为什么按外形分组而不是按块 ============================
// Q-BL-3：不做几何合并。`BlockShape` 只有 7 种，所以 draw 次数 =
// "实际出现的不同外形种数"（≤ 7），而不是块数。
// 每组的实例矩阵从 `IBlockScene` 的实体里取 —— 但**不读 IWorld 反查**，
// 而是直接按文档顺序烘：`build_draw_requests` 已把矩阵算进 out_matrices，
// 这里复用同一份，保证"画的矩阵"与"统计的矩阵"是同一个来源。
//
// ============================ 稳态零 VMA（A11） ============================
// 实例数据走 `IPrimitiveRenderer::draw_mesh_instanced` 的**复用实例缓冲**：
// 首帧按容量建一次，之后每帧只 `write()` 同一块 Host 可见内存。
// 因此稳态帧里 `create_buffer` 调用数为 0。
// 这是本模块选 `draw_mesh_instanced` 而不是"自己建实例缓冲 + draw_indexed"的
// **唯一**理由：后者每帧 `create_buffer`，VMA 调用数随帧数线性增长。
//
// ============================ 本模块不碰的东西 ============================
// 不调 `vkCmd*`、不 include 后端私有头（G3）、不做任何读回（UIG1）。
// 读回与写 PNG 在 CLI 层（`src/l3_cli/main.cpp`），因为那是"出图"而不是"渲染"。
#pragma once

#include <cstdint>
#include <memory>
#include <vector>

#include "magicblocks/features/blocks/block_meshes.h"
#include "magicblocks/features/blocks/block_scene.h"
#include "magicblocks/features/blocks/block_types.h"
#include "magicblocks/primitives/camera.h"
#include "magicblocks/device/render_device.h"
#include "magicblocks/primitives/mesh.h"
#include "magicblocks/primitives/overlay2d.h"
#include "magicblocks/primitives/primitive_renderer.h"
#include "magicblocks/primitives/types.h"
#include "magicblocks/primitives/world.h"
#include "magicblocks/resources/command.h"
#include "magicblocks/resources/pipeline.h"

namespace magicblocks::features::blocks {

namespace mbp = magicblocks::primitives;
namespace res = magicblocks::resources;
namespace dev = magicblocks::device;

// 网格平面（BL-7）的几何推导 —— **单一真源**。
//
// design §5.2 的坑：`IMeshFactory::grid(n)` 始终只占 `[-0.5, +0.5]²`
// （1×1 世界单位），`n` 只控制内部剖分数。所以直接用它当 32 格地面，
// 效果是"地面挤在原点附近的 1 个世界单位里"，而网格线按 16 世界单位画 ——
// 两者对不上，画面上是"格子线飘在半空"。
//
// 正确换算：
//   side  = 2 * half_extent * cell_size      （地面边长，世界单位）
//   scale = side / 1.0                       （grid() 的基准边长恒为 1）
//   中心  = origin
// 默认值 half_extent=16、cell_size=0.5 ⇒ side = 16.0，覆盖 [-8, +8]。
struct GridPlaneGeometry {
  float side = 16.0f;       // 世界边长
  float center[3] = {0, 0, 0};  // = GridSpec::origin
  std::uint32_t divisions = 32; // = 2 * half_extent（一格一条线）
};

GridPlaneGeometry grid_plane_geometry(const mbp::GridSpec& grid);

// 网格线端点（世界坐标）。由 `GridSpec` 推导，**与地面缩放共用同一个 spec** ——
// design §5.2 要求"地面网格线与地面缩放共用同一个函数"，否则两处各算一遍必然画歪。
struct GridLine {
  float a[3] = {0, 0, 0};
  float b[3] = {0, 0, 0};
};

// 生成网格线（不含底面）。返回的条数 = 2 * (divisions + 1)。
void build_grid_lines(const mbp::GridSpec& grid, std::vector<GridLine>* out);

// 一帧的输入。
struct BlockFrameDesc {
  const BlockDocument* doc = nullptr;
  // 列主序 view_proj（16 个 float）。与 stack_render.h 同一纪律：
  // 传裸数组而不是 ICamera*，保证"录制用的矩阵"是调用方取的那一刻的快照。
  float view_proj[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
  std::uint32_t width = 640;
  std::uint32_t height = 400;
  float clear_color[4] = {0.06f, 0.07f, 0.10f, 1.0f};

  // 网格平面（BL-7）。缺省**开**：需求原文点名"带网格指示"，
  // 缺省关掉等于需求没落地（与 stack 的 --grid-overlay 缺省口径一致）。
  bool draw_grid_plane = true;
  // 选中块（`BlockId::valid() == false` = 无选中）。画屏幕空间虚线包围盒。
  BlockId selected{};
  // 选中框颜色（虚线 + 无深度）。
  mbp::Color4 selection_color{1.00f, 0.85f, 0.30f, 0.95f};
};

// 一帧的统计 —— 供用例断言 draw 预算与分组行为。
struct BlockRenderStats {
  std::uint32_t draw_calls = 0;         // 场景 draw 数（每外形一次 + 网格一次）
  std::uint32_t pipeline_binds = 0;
  std::uint32_t submit_count = 0;       // 恒 0：本模块**不**提交
  std::uint32_t instances = 0;          // 实例总数（= 块数）
  std::uint32_t shape_groups = 0;       // 实际用到的不同外形种数
  std::uint32_t mesh_switches = 0;      // 换 MeshId 的次数（= shape_groups - 1）
  std::uint32_t grid_draws = 0;         // 0 或 1
  std::uint32_t selection_draws = 0;    // 0 或 1
  std::uint32_t entities_seen = 0;      // build_draw_requests 看到的有网格实体
  std::uint32_t requests_pushed = 0;
  std::uint32_t culled = 0;             // 被视锥剔除掉的块数
  // 本帧是否触发了实例缓冲扩容（A11：稳态帧必须为 0）。
  std::uint32_t instance_buffer_grows = 0;
};

// 渲染器：只**录制**命令，不提交。
class IBlockRenderer {
 public:
  IBlockRenderer() = default;
  IBlockRenderer(const IBlockRenderer&) = delete;
  IBlockRenderer& operator=(const IBlockRenderer&) = delete;
  virtual ~IBlockRenderer() = default;

  // 建场景管线 + 覆盖层管线 + 把 `meshes` 里每个可用外形的网格上传成 `IMesh`。
  //
  // `meshes` 由调用方持有（`BlockMeshSet`），本渲染器在 `create` 期间读它、
  // 之后只持有 `IMesh*`。所以调用方必须保证 `BlockMeshSet` 活得比渲染器久。
  //
  // 失败（设备空、任一可用外形上传失败）：整条链不可用，不降级成"只画立方体"。
  virtual dev::Status create(dev::IRenderDevice* device, const BlockMeshSet* meshes,
                             std::uint32_t samples) = 0;

  // 录制一帧。
  //
  // `cmd` 必须已在 pass 之外（本函数自己 begin_pass / end_pass）。
  // `target` 是渲染目标（**不**由本模块读回）。
  // 返回 Error 时命令列表可能已录了一半 —— 调用方应丢弃它而不是提交。
  virtual dev::Status record_frame(res::ICommandList& cmd, dev::IRenderTarget* target,
                                   const BlockFrameDesc& desc) = 0;

  virtual const BlockRenderStats& stats() const = 0;
  virtual void reset_stats() = 0;

  // 供用例断言"哪个外形拿到了哪个 MeshId"。
  virtual mbp::MeshId mesh_id_of(BlockShape shape) const = 0;
  // 该外形在本帧实际用了多少实例（0 = 没出现）。
  virtual std::uint32_t instance_count_of(BlockShape shape) const = 0;
};

std::unique_ptr<IBlockRenderer> create_block_renderer();

// draw 预算上限（design §7.1 / §10）：外形种数 7 + 网格 1 + 选中框 1。
//
// 这个常量**不是**调优目标，是判据上界：超过它说明"按块 draw"的退路被打开了
// （每块一次 draw），而那是 Q-BL-3 明令禁止的。
inline constexpr std::uint32_t kMaxBlockDrawCalls =
    static_cast<std::uint32_t>(kBlockShapeCount) + 1u + 1u;

}  // namespace magicblocks::features::blocks
