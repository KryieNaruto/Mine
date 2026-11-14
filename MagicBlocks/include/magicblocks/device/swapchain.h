// MagicBlocks SDK —— 交换链(D3)
//
// 平台差异只体现在 NativeSurface::kind 与 backend 的 TU 划分上,
// 本头不出现任何平台宏或平台类型(spec §9:iOS 走同一抽象)。
#pragma once

#include <memory>
#include <string>
#include <vector>

#include "magicblocks/device/result.h"
#include "magicblocks/device/types.h"

namespace magicblocks::device {

class IRenderTarget;

class ISwapchain {
 public:
  virtual ~ISwapchain() = default;

  virtual Extent2D extent() const = 0;
  virtual Format format() const = 0;
  virtual PresentMode present_mode() const = 0;
  virtual std::vector<PresentMode> supported_present_modes() const = 0;

  // 旋转/窗口尺寸变化时重建。失败必须返回明确错误,不静默沿用旧尺寸。
  virtual Status rebuild(Extent2D new_extent) = 0;

  // 取下当前帧的渲染目标(由 swapchain 拥有,不可 Delete)。
  virtual IRenderTarget* current_target() = 0;

  // 按索引取渲染目标(由 swapchain 拥有,不可 Delete)。
  //
  // 语义写成**默认实现**而不是纯虚:current_target() 的契约就是
  // 「返回最近一次 acquire 到的那张」,所以 target_at(i) 作默认实现能让
  // 所有后端立刻获得一致行为,也不破坏已有的第三方实现。
  //
  // 越界返回 nullptr(不返回 0 号图 —— 那会把"索引算错"伪装成正常结果)。
  //
  // 存在理由:交换链图数 > 1 时,current_target() 若硬编码 views_[0],
  // 上屏会拿到错的那张。把"索引 → 目标"的映射单独暴露出来,测试就能在
  // 没有真实多图交换链(软件驱动可能永远只给 0 号)的环境里验证索引语义。
  //
  // !! 默认实现**忽略 index**,恒返回 current_target()。
  //    单图后端可以接受;多图后端**必须覆写**,否则 target_at(i) 对任意 i
  //    都返回「当前那张」,调用方会以为自己读到了第 i 张。
  virtual IRenderTarget* target_at(std::uint32_t index) {
    (void)index;  // 默认实现不支持按索引取图,见上方说明。
    return current_target();
  }

  // ---- 上屏三件事(2026-11 补:此前 acquire/present 在后端根本没有实现)----
  //
  // acquire 从交换链取下一张可写 image;present 把已渲染的那张交给显示端。
  // 这两个动作**只做取图/呈现**,不碰像素 —— 因此上屏路径零 CPU 回读。
  //
  // 失败语义必须明确:
  //   AcquireOutOfDate / PresentOutOfDate → 调用方 rebuild 后重试这一帧
  //   SurfaceLost                        → 壳层 surface 已销毁,停下等重建

  enum class ImageStatus : std::uint8_t {
    Ok = 0,
    OutOfDate = 1,  // 交换链与 surface 不匹配,需要 rebuild
    SurfaceLost = 2,  // surface 已失效(Android 上 SurfaceHolder.surfaceDestroyed)
    Unsupported = 3,  // 该平台不支持(silently 沿旧图是禁止的)
    Failed = 4,
  };

  struct ImageResult {
    ImageStatus status = ImageStatus::Failed;
    IRenderTarget* target = nullptr;  // 仅 status==Ok 时有效,由 swapchain 拥有
    std::string message;
  };

  // 取下一张可写 image。超时由实现内部决定(不允许永久阻塞 UI 线程)。
  virtual ImageResult acquire_next_image() = 0;

  // 把当前 image 呈现到显示端。
  virtual ImageStatus present_current() = 0;

  // 把"已 acquire 但**没有提交任何命令**"的当前 image 还给显示端。
  //
  // 为什么需要这个:acquire 拿到的 presentable image 只有 present 过才会回到
  // BufferQueue。如果调用方在 acquire 之后因为录制失败直接返回,这张图就被永久
  // 吞掉;攒够 N 张(N = swapchain image 数)之后 acquire 永远超时,画面冻死,
  // 而且唯一可见的错误变成了"acquire 超时"——真正的原因被它盖住。
  //
  // 与 present_current 的区别:**不等 render_finished 信号量**。那条路径的前提是
  // "本帧 submit 过、信号量会被 signal";没 submit 时去等它就是永久阻塞。
  //
  // 默认实现返回 Unsupported(不是所有实现都需要它):调用方据此知道
  // "这个后端没有归还能力",不要把它当成功。
  virtual ImageStatus present_without_submit() { return ImageStatus::Unsupported; }

  // 本帧 acquire 到的是**第几张**图(0..image_count)。
  //
  // 存在的唯一理由:判断"屏幕上的内容还是不是我上次画的那份"。交换链有 N 张图,
  // 跳过整屏 clear 时那个"上一帧内容"是**按图分别保存**的 —— 用单一份记录去比,
  // 会把 0 号图的状态套到 2 号图上,得到"画面没变"的错误结论,于是 2 号图残留
  // 两帧前的内容显示出来。
  //
  // 不知道(单图后端/实现不追踪索引)就返回 0:所有帧都落到同一个槽里,
  // 语义退化成"只记一份",仍然正确,只是少一点优化机会。
  virtual std::uint32_t current_image_key() const { return 0; }
};

}  // namespace magicblocks::device
