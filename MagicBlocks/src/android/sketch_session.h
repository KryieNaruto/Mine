// MagicBlocks —— Android 上屏侧的「魔法涂鸦」会话
//
// ============================ 这一层在解决什么 ============================
// L4（src/features/sketch/）已经把涂鸦的**全部语义**交付了：
//
//   Canvas          屏幕像素 → 画布平面求交（走 ICamera::screen_to_ray ∩ 平面）
//   SketchDocument  笔画真源（撤销 / 重做 / 改色）
//   build_meshes()  文档 → 挤出实体（每笔一片水密网格）
//
// 但它不知道"Android 上屏"这件事：没有 swapchain、也不该认识 VkPipeline。
// 本文件就是那条缝的**唯一**装配点：
//
//   触摸(x,y) → StrokeEvent → Canvas::feed() → SketchDocument::add_stroke()
//                              → build_meshes() → 每笔 vb/ib + 实例属性
//   每帧 render_frame() 只做一次 indexed draw（N 个实例，一次提交）。
//
// ============================ 为什么只有一个 draw ============================
// 所有笔画的网格**合并**成一对 vb/ib（顶点偏移 + first_index 平移），
// 每笔一条 InstanceAttribs（世界矩阵=单位阵，基色=笔画颜色）。
// 于是无论画了几笔，一帧都只有**一次** indexed draw + 一次 submit（UIG2）。
//
// 不做合并的替代方案（逐笔 bind + draw）在 CLI 里是对的（离屏一次性出图），
// 但上屏是 60fps 常驻循环，每帧几十次 bind 是不必要的开销。
//
// ============================ 不上屏的中间产物 ============================
// 拖笔过程中**不重算网格**：只有 End（或隐式结束）才把一笔提交并重建几何。
// 中间过程零 GPU 工作 —— 拖动期间帧率不会被"每移动一像素重建一次网格"拖垮。
#pragma once

#include <cstdint>
#include <memory>
#include <vector>

#include "magicblocks/device/render_device.h"
#include "magicblocks/features/sketch/sketch_canvas.h"
#include "magicblocks/features/sketch/sketch_document.h"
#include "magicblocks/features/sketch/sketch_pipeline.h"
#include "magicblocks/primitives/batch.h"
#include "magicblocks/primitives/camera.h"
#include "magicblocks/primitives/types.h"
#include "magicblocks/resources/buffer.h"
#include "magicblocks/resources/command.h"
#include "magicblocks/resources/pipeline.h"

namespace magicblocks::android {

namespace dev = magicblocks::device;
namespace res = magicblocks::resources;
namespace prim = magicblocks::primitives;
namespace featsketch = magicblocks::features::sketch;

class SketchSession {
 public:
  SketchSession() = default;
  ~SketchSession();

  SketchSession(const SketchSession&) = delete;
  SketchSession& operator=(const SketchSession&) = delete;

  // 建会话所需的 GPU 缓冲（一次）。失败时不留半成品，可重试。
  //
  // `params` 决定画布尺寸/厚度/是否夹取 —— 屏幕可见范围由 render_frame 传入的
  // 相机决定，画布本身是与屏幕无关的世界平面（这正是文档能跨分辨率回放的前提）。
  bool init(dev::IRenderDevice* device, const featsketch::CanvasParams& params,
            std::string* err);

  bool initialized() const { return device_ != nullptr; }

  // 设置"屏幕上"的相机。
  //
  // 参数与 SceneRenderer::render_frame 完全同口径（四元数姿态 + 缩放 + 平移），
  // 相机公式与 record_into 里那一份**逐字一致** —— 触摸求交必须与画面用同一个
  // 相机，否则"手指点在 A、笔画出现在 B"。宽度/高度是**交换链图像**的像素尺寸
  // （即视口），不是屏幕物理尺寸。
  void set_camera_pose(float qx, float qy, float qz, float qw, float scale, float pan_x,
                       float pan_y, int viewport_w, int viewport_h);

  // 一个屏幕像素事件（按下 / 移动 / 抬起 / 取消）。
  //
  // 返回 true 表示**文档发生了变化**（一笔刚提交）。调用方（SceneRenderer）
  // 在 true 时才知道要重建网格 —— 中间过程返回 false，零 GPU 工作。
  bool feed_screen(float px, float py, prim::StrokeEventKind kind);

  // 整条折线一次入文档（2D 画布画完之后）。
  //
  // `points` 是**归一化**坐标，长度 = 2 * point_count：
  //   x ∈ [0,1] 沿画布宽、y ∈ [0,1] 沿画布高（原点左上）。
  //   width_ratio 是笔宽相对画布高度的比例。
  //   rgba 是这一笔的颜色（0..1，Alpha 放最后）；传 nullptr 用默认色。
  //
  // 与 feed_screen 的区别只在"一次给多少点"：这条不经过画笔的手写状态机，
  // 直接把整条折线映射到画布平面上的世界坐标。
  //
  // 返回 false = 折线被拒绝（点数不足 2 / 坐标含 NaN），**文档不变**。
  bool push_stroke(const float* points, std::size_t point_count, float width_ratio,
                   const float rgba[4], std::string* err);

  // 当前笔画数（HUD/日志用）。
  std::size_t stroke_count() const { return doc_.stroke_count(); }

  // 撤销最后一笔（UI 的"撤销"按钮）。
  bool undo();

  // 清空全部笔画（UI 的"清空"按钮）。
  void clear();

  // 文档 → GPU 网格。显式调用：init 之后、以及每笔提交之后。
  // 失败（管线报错）时**保留旧网格**并返回 false —— 画面不该因为一笔画坏而变黑；
  // 原因在 err 里。
  bool rebuild(std::string* err);

  // 把这一批实体录进已经 begin_pass 的命令列表。要求调用方已 bind_pipeline。
  // 返回 false 表示录制失败（原因在 err）。
  //
  // `pipeline_hash` 只用于命令回放的一致性标记，与像素无关。
  bool record_draw(res::ICommandList* cmd, const float view_proj[16], std::uint64_t pipeline_hash,
                   std::string* err);

  // 实例化 3D 图元的管线描述（顶点 48B / 实例 112B，与 primitives::mesh_vertex_layout()
  // 和 primitives::InstanceAttribs 逐字节一致）。
  //
  // ⚠️ 深度开关由 `has_depth` 决定，**必须**与目标/pass 同口径：
  //   目标带深度 → true（挤出体是实体，不测深度会穿帮）
  //   目标无深度 → false（否则管线与 pass 不兼容，vkCmdDraw 被静默丢弃）
  static res::PipelineDesc pipeline_desc(res::u32 samples, bool has_depth);

  std::string status_text() const;

 private:
  bool upload_meshes(const featsketch::SketchMeshSet& set, std::string* err);
  void release_gpu();

  dev::IRenderDevice* device_ = nullptr;
  std::unique_ptr<prim::ICamera> camera_;
  featsketch::CanvasParams params_{};
  featsketch::Canvas canvas_{params_};
  featsketch::SketchDocument doc_;
  featsketch::BuildOptions build_{};

  // 合并后的几何：所有笔画共用一对 vb/ib，靠 first_index 切片。
  std::unique_ptr<res::IBuffer> vertex_buffer_;
  std::unique_ptr<res::IBuffer> index_buffer_;
  // 每笔一条实例属性（世界矩阵 / 基色 / 粗糙度 / 金属度）。
  std::unique_ptr<res::IBuffer> instance_buffer_;
  // 视图投影 + 法线矩阵的 UBO（t34 B：原来是 128B push constant）。
  //
  // 为什么必须换成 UBO：l3SceneTexturedVS 的 `PushConstants` 块在 .slang 里已经是
  // `layout(std140, binding = 1) uniform`，反射里该入口的 push_size 为 0。
  // 管线没有 push 块 → `push_constant_stage_mask()` 返回 0 →
  // `ICommandList::push_constants` 在 vulkan_command.cpp:466 直接拒绝
  // （"stage_mask 只允许 Vertex|Fragment，得到 0"）。
  //
  // 按 reflect 给的 binding 1 绑定（binding 0 是 uStampTex 采样器）。
  std::unique_ptr<res::IBuffer> ubo_;
  // 反射对账只做一次（结果缓存，不在每帧重算）。
  bool ubo_binding_checked_ = false;
  std::vector<prim::InstanceAttribs> instances_;
  std::vector<std::uint32_t> first_index_;
  std::vector<std::uint32_t> index_count_;
  std::uint32_t total_index_count_ = 0;

  std::uint32_t stroke_width_argb_ = 0;  // 仅供日志/状态展示
  std::string last_error_;
};

}  // namespace magicblocks::android
