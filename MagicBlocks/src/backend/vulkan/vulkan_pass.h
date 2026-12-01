// MagicBlocks —— Vulkan 后端:render pass 形状与共享 pass 缓存
//
// 为什么单独一个头:
//   管线(VkPipeline)与提交期的 pass(VkRenderPass)必须**逐项兼容**,否则每条
//   vkCmdDraw 都是 VUID-vkCmdDraw-renderPass-02684 —— 而且**像素断言照样绿**,
//   只有校验层能发现。所以"pass 长什么样"这件事必须只有一处定义:
//
//     PassShape + create_pass()  ← 本文件(原先藏在 vulkan_device_frame.cpp 的匿名命名空间里)
//     pass_compatible()          ← 兼容性判据,与 create_pass 的附件排布一一对应
//     acquire_cached_pass()      ← 共享缓存:同形状只建一张,提交期与管线创建期共用
//
// 这解决了 t2 的真实难题:IShaderProgram 的图形管线**不带自带 pass**
// (vulkan_program.cpp 里 pci.renderPass 就是 VK_NULL_HANDLE),而 Vulkan 要求
// 图形管线在创建时就知道 pass 的附件格式(或启用 dynamicRendering)。既然设备的
// dynamicRendering 没开(vulkan_render_device.cpp 的 features 查询里没有它,
// 校验层报 VUID-VkGraphicsPipelineCreateInfo-dynamicRendering-06576),就只能
// 用**建管线时就建好的共享 pass**。两者必须是同一张 VkRenderPass 对象,
// 而不是"看起来一样"的两张 —— 所以走同一个缓存。
//
// G3:本头属于 src/backend/**,允许出现 Vk*。
#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "backend/vulkan/vk_common.h"
#include "backend/vulkan/vulkan_target.h"

namespace magicblocks::backend {

// begin_pass 的附件形状(与 create_pass 的附件排布同口径)。
struct PassShape {
  VkFormat color_format = VK_FORMAT_R8G8B8A8_UNORM;
  bool has_depth = false;
  VkFormat depth_format = VK_FORMAT_D16_UNORM;
  // MSAA 采样数。> 1 时 create_pass 会追加一张单采样 resolve 附件,
  // framebuffer 也必须相应多挂一张 resolve 视图(见 begin_pass 分支)。
  std::uint32_t samples = 1;
  // true = 颜色附件来自交换链图像。交换链图像 acquire 之后处于
  // PRESENT_SRC_KHR 布局,present 之前也必须回到 PRESENT_SRC_KHR,
  // 否则 vkQueuePresentKHR 会因为布局不符而丢帧(哪怕图已经画好了)。
  bool from_swapchain = false;
  // 颜色附件是否在 begin_pass 时 clear。
  //
  // ⚠️ 这**不是**装饰性字段:它直接决定 loadOp。
  // 同一帧内多个 pass 画到**同一个 target**(F-VX 的表面 pass → 内面 pass → 网格
  // 指示 pass)时,只有第一个 pass 该 clear,后面两个必须 LOAD —— 否则第二个
  // pass 一 begin 就把第一个 pass 画好的积木擦成清屏色。
  //
  // 曾经的 bug:这里没有该字段,att[0].loadOp 硬编码 CLEAR,于是无论调用方传
  // clear_color=false 与否都清屏。表现为 `magicblocks-l3-cli stack` 默认参数
  // 下背景恒为 #000000(网格指示 pass 把前两个 pass 的结果擦掉),
  // 而 `--grid-overlay off` 时背景正常 #0f121a —— 因为少了一个 pass 就没人擦。
  bool clear_color = true;
  bool clear_depth = true;
  // 附件内容在本 pass 结束后是否还需要保留。
  //
  // 只在**整帧最后一个** pass 上置 true：MS 颜色附件的内容由 resolve 附件带出去，
  // 深度附件下一帧 begin 时会 CLEAR，所以最后一遍落盘纯属浪费。
  // 真机实测（Mali-G57 MC2，2160×1440，4x MSAA）：MS 颜色 4x 约 50MB/帧、
  // 深度 4x 约 25MB/帧 全写回 DRAM，是把 1x 的 ~2ms 推到 ~21ms 的主因。
  //
  // ⚠️ 中间 pass 绝不能置 true：同一帧后面的 pass 要 LOAD 前面的结果
  // （F-VX 的表面 pass → 内面 pass → 网格指示 pass），丢了就是前一遍被擦成清屏色。
  bool discard_color = false;   // 仅当 samples > 1 时才有意义（1x 时颜色就是上屏图）
  bool discard_depth = false;

  bool operator==(const PassShape& o) const {
    return color_format == o.color_format && has_depth == o.has_depth &&
           depth_format == o.depth_format && samples == o.samples &&
           from_swapchain == o.from_swapchain && clear_color == o.clear_color &&
           clear_depth == o.clear_depth && discard_color == o.discard_color &&
           discard_depth == o.discard_depth;
  }
  bool operator!=(const PassShape& o) const { return !(*this == o); }
};

// 创建一张 render pass。失败返回 VK_NULL_HANDLE 并往 err 里写原因(不静默降级)。
//
// 附件排布:[0]=color, [1]=depth(有深度时), [last]=color resolve(samples>1 时)。
VkRenderPass create_pass(VkDevice device, const PassShape& shape, std::string* err);

// 共享 pass 缓存:同形状只建一张,退出时统一销毁。
//
// 为什么必须共享而不是"每次建一张一样的":
//   1) Vulkan 的 pass 兼容性**不是**按字段比对的语义,而是"同一对象或由
//      renderPassCompatibility 判定等价"。我们既要让管线自带的那张 pass 与提交期
//      begin_pass 用的那张是**同一张**,又不希望每个目标、每一帧都新建;
//   2) 每帧新建 pass 会把对象数推高到 O(帧数),而 pass 的创建本身要几微秒 ——
//      在 iOS/Android 的驱动上更贵。
class PassCache {
 public:
  PassCache() = default;
  ~PassCache();
  PassCache(const PassCache&) = delete;
  PassCache& operator=(const PassCache&) = delete;

  void set_device(VkDevice device) { device_ = device; }

  // 取该形状的 pass(不存在则创建)。失败返回 VK_NULL_HANDLE 并写 err。
  VkRenderPass acquire(const PassShape& shape, std::string* err);

  // 已缓存的 pass 张数(测试/诊断用)。
  std::size_t size() const { return entries_.size(); }

  // 销毁全部缓存的 pass。**只能**在没有在飞帧引用它们时调用(设备析构/teardown)。
  void clear();

 private:
  struct Entry {
    PassShape shape;
    VkRenderPass pass = VK_NULL_HANDLE;
  };
  VkDevice device_ = VK_NULL_HANDLE;
  std::vector<Entry> entries_;
};

// 进程内**设备级**单例缓存:管线创建期与提交期都必须拿到同一张 pass。
//
// 用设备句柄做键而不是全局一张表:同一个进程里可以同时存在多个 Vulkan 设备
// (测试里就是这样),而 VkRenderPass 不能跨设备使用。
PassCache& device_pass_cache(VkDevice device);

// 释放某个设备的缓存(设备析构前调用,先于 vkDestroyDevice)。
void release_device_pass_cache(VkDevice device);

}  // namespace magicblocks::backend
