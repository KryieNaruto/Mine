// MagicBlocks —— Vulkan 后端:交换链实现
#include "backend/vulkan/vulkan_swapchain.h"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>

#if defined(__ANDROID__)
#include <android/log.h>
#endif

#include "backend/vulkan/vulkan_allocator.h"
#include "backend/vulkan/vulkan_frame_target.h"
#include "backend/vulkan/vulkan_resource_common.h"  // color_format_supports_samples(MSAA 兜底防线)
#include "backend/vulkan/vulkan_swapchain_android.h"
#include "backend/vulkan/vulkan_swapchain_win32.h"
#include "backend/vulkan/vulkan_swapchain_xcb.h"
#include "backend/vulkan/vulkan_sync_core.h"

namespace magicblocks::backend {

using namespace magicblocks::device;

namespace {

// surface 图像只读视图:swapchain 拥有图像,这里只描述大小/格式。
// 同时实现 IFrameTargetImage —— submit_device_frame 需要拿到这张 VkImage
// 才能把 render pass 建在它上面(pad 上的主渲染路径)。
class SwapchainImageView final : public IRenderTarget, public IFrameTargetImage {
 public:
  // msaa = 交换链图中的那张"GPU 侧 resolve 目标"；samples>1 时
  // frame_color_image() 改报独立的多采样图，由 render pass 在末尾 resolve 回 msaa。
  // depth = 本图专用的深度图（set_requested_depth(true) 时才有）。
  SwapchainImageView(Extent2D e, VkImage image, Format fmt, VkImage msaa = VK_NULL_HANDLE,
                     u32 samples = 1, VkImage depth = VK_NULL_HANDLE)
      : extent_(e), image_(image), format_(fmt), msaa_(msaa), samples_(samples), depth_(depth) {}
  TargetDesc::Kind kind() const override { return TargetDesc::Kind::Window; }
  Extent2D extent() const override { return extent_; }
  // 必须报**真实**格式：管线创建时用这个格式建 render pass，
  // 若这里写死 BGRA8 而实际交换链是 RGBA8，管线与 pass 不兼容，
  // vkCmdDraw 会被静默丢弃（表现为纯清屏色）。
  Format color_format() const override { return format_; }
  u32 samples() const override { return samples_; }
  AttachmentView color_attachment() const override {
    return AttachmentView{extent_, format_, true};
  }
  // 深度附件。交换链图自己不可能有深度（见 set_requested_depth 的说明），
  // 有就报"本图专用的那张深度图"，没有就报无效 —— submit_device_frame 只按
  // depth_attachment().valid 决定挂不挂深度附件，两边口径必须一致。
  AttachmentView depth_attachment() const override {
    AttachmentView v{};
    v.extent = extent_;
    v.format = Format::D16_UNORM;
    v.valid = depth_ != VK_NULL_HANDLE;
    return v;
  }
  Status readback_rgba8(std::uint8_t*, std::size_t) const override {
    return Status::Unsupported("swapchain 图像不支持 CPU 读回;离屏渲染请用 create_offscreen_target");
  }

  // IFrameTargetImage。交换链图像由 VkSwapchainKHR 持有，这里只借用句柄。
  //
  // 开了 MSAA 后这两个必须分开报，否则 MSAA 等于没开：
  //   frame_color_image()   → 多采样图（render pass 往这里画，每像素 N 个采样）
  //   frame_resolve_image() → 交换链图（pass 末尾 resolve 的目标，也是上屏的那张）
  // 拿到的是**同一张**的话，pass 会退化成单采样，棱边照旧是锯齿。
  VkImage frame_color_image() const override {
    return samples_ > 1 && msaa_ != VK_NULL_HANDLE ? msaa_ : image_;
  }
  VkImage frame_resolve_image() const override { return image_; }
  // 交换链图自身无深度；有的话指的是 set_requested_depth(true) 时另建的那张
  // 本图专用深度图（每张图一份，与 MS 图同规矩）。
  VkImage frame_depth_image() const override { return depth_; }
  bool frame_from_swapchain() const override { return true; }

 private:
  Extent2D extent_;
  VkImage image_ = VK_NULL_HANDLE;
  Format format_ = Format::RGBA8_UNORM;
  VkImage msaa_ = VK_NULL_HANDLE;
  u32 samples_ = 1;
  VkImage depth_ = VK_NULL_HANDLE;
};

}  // namespace

namespace {
// 【t52 P0' 诊断】交换链存活计数。
//
// 为什么需要它：D1 在真机上是"GL mtrack 从 394 MB 涨到 4,600 MB"，
// 但一条 2160x1440/4x MSAA 的完整交换链集合只有约 267 MB —— 差了 15 倍。
// 光看内存曲线无法区分下面两种完全不同的病因：
//   (a) 创建了十几条交换链、旧的一条都没析构；
//   (b) 只建了 1~2 条，但某处按帧重复分配图像。
// 两者的修法完全不同，所以必须先把这个数字变成可观测的。
//
// 只读原子计数 + 一行日志，零分配、零锁，可长期留在正式版。
std::atomic<int> g_live_swapchains{0};
std::atomic<int> g_created_swapchains{0};
}  // namespace

int VulkanSwapchain::live_swapchain_count() { return g_live_swapchains.load(); }
int VulkanSwapchain::created_swapchain_count() { return g_created_swapchains.load(); }

VulkanSwapchain::VulkanSwapchain(const VulkanContext& ctx, const NativeSurface& surface)
    : ctx_(ctx), native_(surface) {
  const int live = g_live_swapchains.fetch_add(1) + 1;
  const int created = g_created_swapchains.fetch_add(1) + 1;
#if defined(__ANDROID__)
  __android_log_print(ANDROID_LOG_INFO, "MagicBlocks",
                      "[swapchain] +ctor 存活=%d 累计创建=%d", live, created);
#else
  std::fprintf(stderr, "[swapchain] +ctor live=%d created=%d\n", live, created);
#endif
}

VulkanSwapchain::~VulkanSwapchain() {
  {
    const int live = g_live_swapchains.fetch_sub(1) - 1;
#if defined(__ANDROID__)
    __android_log_print(ANDROID_LOG_INFO, "MagicBlocks", "[swapchain] -dtor 存活=%d", live);
#else
    std::fprintf(stderr, "[swapchain] -dtor live=%d\n", live);
#endif
  }
  // 【白名单第 2 处 / 全仓仅剩 2 处 vkDeviceWaitIdle 之一】
  //
  // present 只是把图交给显示队列,GPU 可能还在用它。规范要求销毁交换链前
  // 所有已 acquire 的 presentable image 的使用都已完成,否则校验层报
  //   VUID-vkDestroySwapchainKHR-swapchain-01282: All uses of presentable
  //   images acquired from swapchain must have completed execution
  //
  // 为什么这里**不能**像渲染路径那样改成槽位 fence:
  //   vkAcquireNextImageKHR / vkQueuePresentKHR 是**presentation 引擎**的工作。
  //   我们自己的 in_flight 槽位 fence 只覆盖"我们提交的那几批图形命令",
  //   覆盖不到"展示端还在读这张图"。规范里与之等价的信号是外部 presentation
  //   完成(需要 VK_KHR_present_wait / present fences 扩展,本项目未启用),
  //   所以在"交换链销毁"这个**不可逆、每设备一次**的时刻,device 级全停是唯一
  //   能同时覆盖 graphics 与 presentation 两条引擎的等待。销毁交换链不是每帧
  //   动作(rebuild() 只在 OUT_OF_DATE 触发),代价可接受。
  if (ctx_.device != VK_NULL_HANDLE) {
    vkDeviceWaitIdle(ctx_.device);
  }
  views_.clear();
  destroy_depth_images();  // 深度图也是独立图像，必须先于 swapchain_ 销毁
  destroy_msaa_images();   // 必须先于 swapchain_ 销毁：MS 图是独立图像
  if (acquire_fence_ != VK_NULL_HANDLE) {
    vkDestroyFence(ctx_.device, acquire_fence_, nullptr);
    acquire_fence_ = VK_NULL_HANDLE;
  }
  if (swapchain_) vkDestroySwapchainKHR(ctx_.device, swapchain_, nullptr);
  if (surface_) vkDestroySurfaceKHR(ctx_.instance, surface_, nullptr);
}

Status VulkanSwapchain::init(Extent2D extent) {
  if (native_.kind == NativeSurface::Kind::Headless) {
    return Status::Unsupported("swapchain: Headless surface 不创建交换链,请用离屏渲染目标");
  }

  // 绑定设备的同步核心(非拥有,只登记指针):acquire 要拿它的槽位信号量。
  //
  // 为什么不把它放进 VulkanContext:ctx_ 是纯句柄容器、会被按值复制,
  // 而同步核心持有 VkSemaphore/VkFence/命令缓冲。见 vulkan_sync_core.h 文件头。
  // 找不到时(测试手工拼 VulkanContext 的旁路)acquire 退回"只取图、不带信号量",
  // 那条路径本来也没有 present 侧的等待,语义与改造前一致。
  frame_sync_ = VulkanSyncRegistry::find(ctx_.device);
  probe_.aligned = (frame_sync_ != nullptr && frame_sync_->ready());
  probe_.in_flight = frame_sync_ != nullptr ? frame_sync_->in_flight() : 0;
  probe_.slot = 0;

  // 平台差异只在 surface 创建处:各平台一个 TU,公共面零平台宏。
  // 注意:三个 create_*_surface 在本平台之外也总是有定义(只返回 Unsupported),
  // 这样 init() 不必用 #if 分支,链接也不会因缺符号失败。
  Status s = Status::Unsupported("swapchain: 不支持该 surface kind");
  switch (native_.kind) {
    case NativeSurface::Kind::Win32:
      s = create_win32_surface(ctx_, native_.a, native_.b, &surface_);
      break;
    case NativeSurface::Kind::Xcb:
      s = create_xcb_surface(ctx_, native_.a, native_.b, &surface_);
      break;
    case NativeSurface::Kind::Android:
      s = create_android_surface(ctx_, native_.kind, native_.a, &surface_);
      break;
    case NativeSurface::Kind::Wayland:
    case NativeSurface::Kind::Darwin:
      return Status::Unsupported("swapchain: 本构建未编译 Wayland/Darwin surface");
    case NativeSurface::Kind::Headless:
      break;  // 上面已返回
  }
  if (!s.ok()) return s;

  Status cs = create_swapchain_objects(extent);
  if (!cs.ok()) return cs;

  // acquire 用 fence:保证下一帧覆盖写之前 GPU 已经用完这张图。
  if (acquire_fence_ == VK_NULL_HANDLE) {
    VkFenceCreateInfo fi{};
    fi.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
    fi.flags = VK_FENCE_CREATE_SIGNALED_BIT;  // 首帧不应等待
    const VkResult r = vkCreateFence(ctx_.device, &fi, nullptr, &acquire_fence_);
    if (r != VK_SUCCESS) return Status::InitFailed(fmt_err("vkCreateFence", r));
  }
  return Status::Ok_();
}

Status VulkanSwapchain::create_swapchain_objects(Extent2D extent,
                                                 VkSwapchainKHR old_swapchain) {
  VkSurfaceCapabilitiesKHR caps{};
  VkResult r = vkGetPhysicalDeviceSurfaceCapabilitiesKHR(ctx_.phys, surface_, &caps);
  if (r != VK_SUCCESS) return Status::InitFailed(fmt_err("vkGetPhysicalDeviceSurfaceCapabilitiesKHR", r));

  // present modes
  std::uint32_t n = 0;
  vkGetPhysicalDeviceSurfacePresentModesKHR(ctx_.phys, surface_, &n, nullptr);
  std::vector<VkPresentModeKHR> pm(n);
  if (n) vkGetPhysicalDeviceSurfacePresentModesKHR(ctx_.phys, surface_, &n, pm.data());
  modes_.clear();
  // 优先 MAILBOX：它同样**不会撕裂**(Vulkan 规范里任何 present mode 都禁止撕裂，
  // 见 VkPresentModeKHR 的说明——IMMEDIATE 才是"可能撕裂"的那个，MAILBOX 不是)。
  // 区别只在"谁来丢弃多余帧"：
  //   FIFO    : 每个 vsync 吐一帧，多余的帧**排队**。队列满后 vkQueuePresentKHR 阻塞，
  //             进而 vkAcquireNextImageKHR 也拿不到图 —— 实测 acquire 要等 5.8ms。
  //   MAILBOX : 每个 vsync 吐一帧，多余的帧**被更新的帧顶掉**(只有一个待呈现槽)，
  //             于是 present 永不阻塞、acquire 几乎不等待 —— 实测 0.1ms，帧率 56→100+。
  // 代价是"生产多于刷新率时，被丢掉的帧用户看不到"——这是刻意的(降延迟)，
  // 不是画面错误。若某设备不支持 MAILBOX，按 FIFO 回退(FIFO 恒可用)。
  bool has_mailbox = false;
  bool has_immediate = false;
  for (auto m : pm) {
    if (m == VK_PRESENT_MODE_MAILBOX_KHR) has_mailbox = true;
    if (m == VK_PRESENT_MODE_IMMEDIATE_KHR) has_immediate = true;
  }
  modes_.push_back(PresentMode::Fifo);  // FIFO 恒可用
  if (has_mailbox) modes_.push_back(PresentMode::Mailbox);
  if (has_immediate) modes_.push_back(PresentMode::Immediate);
  // 默认 MAILBOX，不可用时回退 FIFO。见上面关于"MAILBOX 也不撕裂"的说明。
  present_mode_ = has_mailbox ? PresentMode::Mailbox : PresentMode::Fifo;

  // extent：**永远是调用方给的那个**（先夹到 surface 支持的范围里）。
  //
  // 这里刻意**不用** caps.currentExtent。规范对它的定义是"surface 当前像素尺寸"，
  // 直接采纳它等于"上屏分辨率只能是 100%" —— 我们要按比例降分辨率（换取带宽），
  // 而 VkSwapchainCreateInfoKHR::imageExtent 允许取 minImageExtent..maxImageExtent
  // 之间的任意值，与此不等时由显示端把这张图**拉伸铺满** surface。
  // 之前采纳 currentExtent 的后果：交换链仍是 2160x1440，而 viewport 用的是
  // 缩放后的 648x432，画面只画在左上角一小块、其余是清屏色。
  //
  // 夹取是必须的：超出 maxImageExtent 会创建失败，小于 minImageExtent 同样。
  extent_.width = std::clamp(extent.width, caps.minImageExtent.width, caps.maxImageExtent.width);
  extent_.height = std::clamp(extent.height, caps.minImageExtent.height, caps.maxImageExtent.height);
  if (extent_.width == 0 || extent_.height == 0) {
    // 调用方给了 0：退回 surface 的当前尺寸（唯一安全的兜底）。
    if (caps.currentExtent.width != UINT32_MAX) {
      extent_ = {caps.currentExtent.width, caps.currentExtent.height};
    }
  }

  // format
  std::uint32_t fn = 0;
  vkGetPhysicalDeviceSurfaceFormatsKHR(ctx_.phys, surface_, &fn, nullptr);
  std::vector<VkSurfaceFormatKHR> fmts(fn);
  if (fn) vkGetPhysicalDeviceSurfaceFormatsKHR(ctx_.phys, surface_, &fn, fmts.data());
  VkSurfaceFormatKHR chosen{VK_FORMAT_B8G8R8A8_UNORM, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR};
  if (fn > 0) {
    chosen = fmts[0];
    for (const auto& f : fmts) {
      if (f.format == VK_FORMAT_B8G8R8A8_UNORM || f.format == VK_FORMAT_R8G8B8A8_UNORM) {
        chosen = f;
        break;
      }
    }
  }
  format_ = (chosen.format == VK_FORMAT_R8G8B8A8_UNORM) ? Format::RGBA8_UNORM : Format::BGRA8_UNORM;

  std::uint32_t image_count = caps.minImageCount + 1;
  if (caps.maxImageCount > 0 && image_count > caps.maxImageCount) image_count = caps.maxImageCount;

  VkSwapchainCreateInfoKHR scci{};
  scci.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR;
  scci.surface = surface_;
  scci.minImageCount = image_count;
  scci.imageFormat = chosen.format;
  scci.imageColorSpace = chosen.colorSpace;
  scci.imageExtent = {extent_.width, extent_.height};
  scci.imageArrayLayers = 1;
  scci.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
  scci.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
  // preTransform：**恒用 IDENTITY**，让合成器（SurfaceFlinger / DWM）去旋转。
  //
  // 曾经写的是 `scci.preTransform = caps.currentTransform`，而引擎从来没有按
  // preTransform 去旋转自己贴进去的内容 —— 等于向系统**撒谎**"我已经转过 90°，你
  // 别转了"。这台 pad 的面板物理竖置、应用横屏，currentTransform 恰好是
  // ROTATE_90(0x2)，于是合成器按"已旋转"去解读一块**未旋转**的 buffer。
  //
  // 实测症状：SurfaceView 层的 geomBufferSize=[1440 2160] 与
  // geomContentCrop=[2160 1440] 互相矛盾，合成后画面只剩中间一块 720x720 的
  // 死色方块，立方体完全不见 —— 用户看到的就是"旋转无效"，其实是**整帧都没上屏**。
  //
  // Vulkan 允许在 caps.supportedTransforms 里任选一个声明；IDENTITY 几乎恒被支持
  // （不支持时按流程回退到 currentTransform，那种情况下才需要真正实现旋转）。
  // 选 IDENTITY 后 imageExtent 就是 surface 的原始尺寸（2048/2160 等），
  // 内容按未旋转坐标系绘制，由合成器负责转到显示朝向。
  {
    VkSurfaceTransformFlagsKHR supported = caps.supportedTransforms;
    if ((supported & VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR) != 0) {
      scci.preTransform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
    } else {
      scci.preTransform = caps.currentTransform;  // 兜底：只能按当前的来
    }
    pre_transform_ = static_cast<std::uint32_t>(scci.preTransform);
  }
  scci.compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
  // 与上面 present_mode_ 的选择保持一致；MAILBOX 与 FIFO 都不会撕裂，
  // MAILBOX 只是把"多余帧排队"换成"多余帧被顶掉"，从而不再阻塞 acquire。
  scci.presentMode = (present_mode_ == PresentMode::Mailbox)      ? VK_PRESENT_MODE_MAILBOX_KHR
                     : (present_mode_ == PresentMode::Immediate)  ? VK_PRESENT_MODE_IMMEDIATE_KHR
                                                                  : VK_PRESENT_MODE_FIFO_KHR;
  scci.clipped = VK_TRUE;
  scci.oldSwapchain = old_swapchain;
  r = vkCreateSwapchainKHR(ctx_.device, &scci, nullptr, &swapchain_);
  // MAILBOX 虽被 surface 声明支持，个别驱动仍会拒绝它。此时回退 FIFO 重建一次，
  // 而不是让整个 Surface 初始化失败(那样用户看到的是黑屏，比 60fps 严重得多)。
  if (r != VK_SUCCESS && scci.presentMode != VK_PRESENT_MODE_FIFO_KHR) {
    // ★ 失败的 vkCreateSwapchainKHR 会把**无效句柄**写进 swapchain_（实测
    //   VK_ERROR_NATIVE_WINDOW_IN_USE_KHR 后它是 0x1de021314d0 这种非空值）。
    //   必须先置空再重试，否则：
    //     · 重试成功 → 那个无效句柄被覆盖，;但它不影响后续；
    //     · 重试**也**失败 → 下面 return 时 swapchain_ 仍是非空无效值，
    //       析构与 destroy_swapchain() 各自对它再调一次 vkDestroySwapchainKHR，
    //       于是校验层连报三条（t52 D12 实测）：
    //         "swapchain Invalid VkSwapchainKHR Object 0x..."
    //         "Couldn't find VkSwapchainKHR Object 0x..."（两次）
    //       驱动侧则是踩已释放的句柄。
    //   先置空是唯一安全的写法：无效句柄既不属于本对象，也不允许被销毁。
    swapchain_ = VK_NULL_HANDLE;
    scci.presentMode = VK_PRESENT_MODE_FIFO_KHR;
    present_mode_ = PresentMode::Fifo;
    r = vkCreateSwapchainKHR(ctx_.device, &scci, nullptr, &swapchain_);
    if (r != VK_SUCCESS) swapchain_ = VK_NULL_HANDLE;
  }
  if (r != VK_SUCCESS) return Status::InitFailed(fmt_err("vkCreateSwapchainKHR", r));

  std::uint32_t ic = 0;
  vkGetSwapchainImagesKHR(ctx_.device, swapchain_, &ic, nullptr);
  images_.resize(ic);
  if (ic) vkGetSwapchainImagesKHR(ctx_.device, swapchain_, &ic, images_.data());

#if defined(__ANDROID__)
  __android_log_print(ANDROID_LOG_INFO, "MagicBlocks",
                      "[swapchain] %ux%u images=%u preTransform=0x%x",
                      extent_.width, extent_.height, ic, pre_transform_);
#endif

  image_format_ = chosen.format;

  // MS 与深度附件（每张交换链图一份）。抽成 create_attachments()：MSAA 变化时
  // 只重建附件，绝不重建交换链（真机同 Surface 重建交换链必崩）。
  (void)create_attachments();

  views_.clear();
  for (std::uint32_t i = 0; i < ic; ++i) {
    // 每张交换链图像对应一个视图，且必须带上自己的 VkImage ——
    // submit_device_frame 就是靠它把 render pass 建在这张图上。
    // MS 图也按 i 取，不能所有 view 共用 msaa_images_[0]。
    const VkImage msaa_for_i = (i < msaa_images_.size()) ? msaa_images_[i] : VK_NULL_HANDLE;
    const VkImage depth_for_i = (i < depth_images_.size()) ? depth_images_[i] : VK_NULL_HANDLE;
    views_.push_back(std::make_unique<SwapchainImageView>(extent_, images_[i], format_, msaa_for_i,
                                                          msaa_samples_, depth_for_i));
  }
  log_chain_footprint(ic);
  // 【t52 t20】能力探针放在交换链建好之后：此时 chosen.format / extent 都是真值，
  // 探针里的格式清单也只是"设备支持什么"，与本次建链结果并列可读。
  log_transient_attachment_probe();
  return Status::Ok_();
}

// 按 requested_msaa_/requested_depth_ 创建 MS 与深度图（每张交换链图一份）。
// create_swapchain_objects() 与 reconfigure_attachments() 共用。
Status VulkanSwapchain::create_attachments() {
  const std::uint32_t ic = static_cast<std::uint32_t>(images_.size());

  // ---- MSAA：每张交换链图配一张自己的 MS 图 ----
  //
  // 共用一张 MS 图的后果：swapchain 图有 3~4 张，GPU 可能同时持有 2~3 帧在飞。
  // 它们都往同一块 MS 缓冲里画，下一帧 begin 时的 clearLoadOp CLEAR 会把上一帧
  // 还没 resolve 的内容清掉 —— resolve 出去的是别的帧的画面（鬼影）。
  // 所以 MS 附件必须和交换链图一一对应、同生共死。
  (void)destroy_msaa_images();
  msaa_samples_ = 1;
  if (requested_msaa_ > 1) {
    VkSampleCountFlagBits bits = VK_SAMPLE_COUNT_1_BIT;
    switch (requested_msaa_) {
      case 2: bits = VK_SAMPLE_COUNT_2_BIT; break;
      case 4: bits = VK_SAMPLE_COUNT_4_BIT; break;
      case 8: bits = VK_SAMPLE_COUNT_8_BIT; break;
      case 16: bits = VK_SAMPLE_COUNT_16_BIT; break;
      default: bits = VK_SAMPLE_COUNT_1_BIT; break;
    }

    msaa_images_.assign(ic, VK_NULL_HANDLE);
    msaa_pages_.assign(ic, 0xFFFFFFFFu);
    Status msaa_status = Status::Ok_();
    bool ok_msaa = (bits != VK_SAMPLE_COUNT_1_BIT);
    if (!ok_msaa) {
      msaa_status = Status::Unsupported("采样数不是合法的 Vulkan 采样数(只支持 2/4/8/16)");
    }
    // 第二层防线:建图前先按**本交换链真实颜色格式**复核一次采样数支持。
    //
    // 为什么不能只靠 vkCreateImage 的返回值:部分驱动在
    // "格式不支持该采样数"时会**返回 VK_SUCCESS 并给出一个无效图像**,只有验证层
    // 会打印错误 —— 而验证层在正式版和手机上是关闭的。也就是说,光看返回值会在
    // 用户设备上静默降级:UI 显示 8x,实际 MS 图不能用,棱边依旧锯齿且零日志。
    //
    // 这里主动查,不依赖任何调试组件,任何构建、任何设备都生效。
    if (ok_msaa && !color_format_supports_samples(ctx_.phys, image_format_, requested_msaa_)) {
      char buf[192];
      std::snprintf(buf, sizeof(buf),
                    "颜色格式 %u 不支持 %ux 采样(驱动会「成功」返回一张无效图,所以必须在建图前拦)",
                    static_cast<unsigned>(image_format_), static_cast<unsigned>(requested_msaa_));
      msaa_status = Status::Unsupported(buf);
      ok_msaa = false;
    }
    for (std::uint32_t i = 0; ok_msaa && i < ic; ++i) {
      // 【t52 t20-② memoryless：实测否决，不要打开】
      //
      // 能力探针全部通过（本机 Type2 = DEVICE_LOCAL|LAZILY_ALLOCATED 存在；
      // R8G8B8A8_UNORM 与 D16_UNORM 的 optimalTilingFeatures 都带 TRANSIENT_ATTACHMENT；
      // 这条 usage 没有 TRANSFER 位），所以曾经打开过 true，291,600 KB 也确实精确
      // 落进了 Type2。**但真机实测两个口径同向变差**：
      //
      //   口径            | 不打开      | 打开        | 变化
      //   --------------- | ----------- | ----------- | ----------------
      //   VMA blockBytes  | 655,360 KB  | 786,432 KB  | +128 MB
      //   GL mtrack       | 4,600,332KB | 4,629,956KB | +29,624 KB
      //
      // 原因：memoryless 图像仍按 PreferredBlockSize(192 MB) 预留逻辑块，Type2 那两个
      // 块里 unusedBytes=101,616 KB 全是浪费；而驱动的 LAZILY 分配**并没有**真的按需
      // 释放物理页（GL mtrack 是硬证据：它涨了）。
      //
      // ⇒ 结论：在 UMA + 本驱动（Mali-G57 MC2）上，给交换链 MSAA/深度加
      //   TRANSIENT_ATTACHMENT **不能降低实际驻留，反而更贵**。不采用。
      // ⇒ 代码路径保留（含三道闸门与降级日志），这是"精准请求内存"的有价值否证；
      //   换驱动/换设备时可直接改回 true 复测，不必重写。
      msaa_status = create_image(ctx_, image_format_, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT,
                                 VK_IMAGE_LAYOUT_UNDEFINED, extent_.width, extent_.height,
                                 &msaa_images_[i], &msaa_pages_[i], bits, "swapchain.ms",
                                 /*allow_transient_attachment=*/false);
      ok_msaa = msaa_status.ok();
    }

    if (ok_msaa) {
      msaa_samples_ = requested_msaa_;
    } else {
      // 绝不因为 MSAA 建不出来而挡住上屏：退回 1x，但必须留下原因。
      // 以前这里是静默的，用户开了 ×4 发现"还是有锯齿"却查不到为什么，
      // 只能靠盲猜。这条日志就是那种情况下的唯一线索。
      destroy_msaa_images();
      msaa_samples_ = 1;
      const char* why = msaa_status.message.empty() ? "未知原因" : msaa_status.message.c_str();
#if defined(__ANDROID__)
      __android_log_print(ANDROID_LOG_WARN, "MagicBlocks",
                          "[swapchain] MSAA 请求 %ux 但退回 1x，原因: %s", requested_msaa_, why);
#else
      std::fprintf(stderr, "[swapchain] MSAA 请求 %ux 但退回 1x，原因: %s\n", requested_msaa_, why);
#endif
    }
  }

  // ---- 深度：每张交换链图配一张自己的深度图 ----
  //
  // 与 MS 图完全同一条理由（见上面那段注释）：in-flight 帧之间必须各有各的
  // 深度附件，否则下一帧 pass 的 clear 会抹掉上一帧还在飞的深度。
  //
  // 采样数必须与颜色附件一致（render pass 要求所有附件采样数相同）；
  // 格式固定 D16_UNORM —— 与 resources::AttachmentShape 的默认 depth_format、
  // vulkan_device_frame.cpp 的 PassShape::depth_format 是同一个值，
  // 三处只要有一处不同，pass 与管线就不兼容，vkCmdDraw 被静默丢弃。
  (void)destroy_depth_images();
  if (requested_depth_ && ic > 0) {
    const VkSampleCountFlagBits dbits = (msaa_samples_ > 1)
                                            ? static_cast<VkSampleCountFlagBits>(msaa_samples_)
                                            : VK_SAMPLE_COUNT_1_BIT;
    depth_images_.assign(ic, VK_NULL_HANDLE);
    depth_pages_.assign(ic, 0xFFFFFFFFu);
    Status d_status = Status::Ok_();
    for (std::uint32_t i = 0; i < ic; ++i) {
      d_status = create_image(ctx_, VK_FORMAT_D16_UNORM,
                              VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT,
                              VK_IMAGE_LAYOUT_UNDEFINED, extent_.width, extent_.height,
                              &depth_images_[i], &depth_pages_[i], dbits, "swapchain.depth",
                              // 【t52 t20-②】深度图同上：实测否决，见 MSAA 那段的实测数据表。
                              // 不要单独把深度打开 —— 这个否决是"两者一起开"的整组结论，
                              // 拆开测没有意义（Type2 的块浪费与驱动不释放物理页与开哪一张无关）。
                              /*allow_transient_attachment=*/false);
      if (!d_status.ok()) break;
    }
    if (!d_status.ok()) {
      // 深度建不出来**不**挡住上屏：退回"无深度"，但留下原因。
      // 调用方（Android 场景渲染器）用 has_depth() 问，据此决定管线深度开关。
      destroy_depth_images();
      const char* why = d_status.message.empty() ? "未知原因" : d_status.message.c_str();
#if defined(__ANDROID__)
      __android_log_print(ANDROID_LOG_WARN, "MagicBlocks", "[swapchain] 深度图建不出来: %s", why);
#else
      std::fprintf(stderr, "[swapchain] 深度图建不出来: %s\n", why);
#endif
    } else {
      // 成功也留一条：'depth=off' 是个只在 HUD 上一闪而过的字，
      // 而"到底为什么关掉了"往往要跨两次 attach 才能看出（首次 attach 成功、
      // 随后的 surfaceChanged 重建失败之类）。一条 INFO 就能省掉一轮盲猜。
#if defined(__ANDROID__)
      __android_log_print(ANDROID_LOG_INFO, "MagicBlocks",
                          "[swapchain] 深度图 %u 张 @%ux%u samples=%u", ic, extent_.width,
                          extent_.height, static_cast<unsigned>(dbits));
#endif
    }
  }

  return Status::Ok_();
}

// ------------------------------------------------------------------ t52 D1 仪器
//
// 【为什么要有这一行】
// 真机（2026-11-18 22:36，P0' 包）实测：全程只有 1 条交换链（+ctor 存活=1
// 累计创建=1），同一时刻 dumpsys meminfo 报 GL mtrack = 4,600,332 KB。
// 于是"对象没析构"这个方向被实测否掉了 —— 4.49 GB 只可能是**一条链内部**要了
// 远超形状的字节。按 2160x1440 / 4x MSAA 算，本链该要的下限是：
//     MS 颜色 RGBA8 x4 = 48,600 KB/张，深度 D16 x4 = 24,300 KB/张，各 4 张
//     => 4 * (48,600 + 24,300) = 291,600 KB ≈ 285 MB
// 4,493 MB / 285 MB = 15.7 倍。这行日志就是把这 15.7 倍劈成两半的那一句话：
//   · 本行报的页字节 ≈ 285 MB 而 meminfo 仍 4.49 GB
//       => 不是本分配器的账（VMA 块头 / 驱动侧内部 copy / resolve 目标另立）
//   · 本行报的页字节本身就是 GB 级
//       => 本分配器在重复分配，或 release_image_page 没还真
// 分页分配器的五个桶对图像页**完全盲目**（见 vulkan_allocator.cpp「图像页不计入
// 桶占用」），bytes_in_use 恒 0 —— 所以只能靠 total_page_bytes() 这个专门的字节口径。
void VulkanSwapchain::log_chain_footprint(std::uint32_t image_count) const {
  if (ctx_.allocator == nullptr) return;
  auto* paging = dynamic_cast<VulkanPagingAllocator*>(ctx_.allocator);
  if (paging == nullptr) return;
  const resources::AllocatorStats st = paging->stats();

  // 逐张按 bpp x 采样数算**下限**（不含对齐与 mip）：它已经能证明"账对不对"。
  const std::uint64_t px = static_cast<std::uint64_t>(extent_.width) * extent_.height;
  const std::uint64_t scale = (msaa_samples_ > 1) ? msaa_samples_ : 1u;
  const std::uint64_t ms_bytes = px * 4ull * scale * image_count;
  const std::uint64_t depth_bytes = px * 2ull * scale * image_count;
  const std::uint64_t floor_kb = (ms_bytes + depth_bytes) / 1024ull;
  const std::uint64_t paid_kb = paging->total_page_bytes() / 1024ull;
#if defined(__ANDROID__)
  __android_log_print(
      ANDROID_LOG_INFO, "MagicBlocks",
      "[swapchain] 占用 %ux%u images=%u samples=%u 形状下限=%llu KB (MS %llu KB 深度 %llu KB) "
      "| 分配器 活页=%llu 页字节=%llu KB 累计申请=%llu 累计归还=%llu 存活=%d 倍数=%llu/100",
      extent_.width, extent_.height, image_count, static_cast<unsigned>(msaa_samples_),
      static_cast<unsigned long long>(floor_kb),
      static_cast<unsigned long long>(ms_bytes / 1024ull),
      static_cast<unsigned long long>(depth_bytes / 1024ull),
      static_cast<unsigned long long>(st.page_count),
      static_cast<unsigned long long>(paid_kb),
      static_cast<unsigned long long>(st.vma_alloc_count),
      static_cast<unsigned long long>(st.vma_free_count), g_live_swapchains.load(),
      static_cast<unsigned long long>(floor_kb ? paid_kb * 100ull / floor_kb : 0ull));
#else
  std::fprintf(stderr,
               "[swapchain] footprint %ux%u images=%u samples=%u 形状下限=%llu KB "
               "| 分配器 活页=%llu 页字节=%llu KB 累计申请=%llu 累计归还=%llu 存活=%d "
               "倍数=%llu/100\n",
               extent_.width, extent_.height, image_count, static_cast<unsigned>(msaa_samples_),
               static_cast<unsigned long long>(floor_kb),
               static_cast<unsigned long long>(st.page_count),
               static_cast<unsigned long long>(paid_kb),
               static_cast<unsigned long long>(st.vma_alloc_count),
               static_cast<unsigned long long>(st.vma_free_count), g_live_swapchains.load(),
               static_cast<unsigned long long>(floor_kb ? paid_kb * 100ull / floor_kb : 0ull));
#endif

  // 【t52 t19】紧接着打 VMA **自己的**账本 + 落一份逐块 JSON。
  // 上面那行只报"我们的记账"，这一行才是 VMA 实际向驱动要了多少 VkDeviceMemory。
  // 两者放在同一时刻，才能直接和 dumpsys meminfo 的 GL mtrack 对表。
  paging->log_vma_stats("swapchain", /*dump_json=*/true);
}

// ============================================================================
// 【t52 t20】LAZILY_ALLOCATED / TRANSIENT_ATTACHMENT 能力探针
// ============================================================================
//
// 为什么必须先探再改：MSAA 颜色 + 深度一共 291,600 KB 全走 Type 0(普通显存)。
// 若能把它们改成 memoryless(LAZILY_ALLOCATED)，这部分就在 tile memory 里解决、
// 完全不占堆 —— 这是本轮**唯一 291 MB 量级**的潜在收益。
//
// 但 memoryless 有硬条件，任何一条不满足都是"建了也用不了"或"用着就崩"：
//   1. 物理设备必须有 LAZILY_ALLOCATED 类型(本机 Type2，已知存在)；
//   2. 图像必须带 VK_IMAGE_USAGE_TRANSIENT_ATTACHMENT_BIT；
//   3. 该格式的 optimalTilingFeatures 必须含 TRANSIENT_ATTACHMENT 位(见下)；
//   4. 该 usage 组合**不能**同时带任何非 attachment 的 usage
//      (VUID-VkImageCreateInfo-usage-00966 一类的约束)；
//   5. 还要看 vkGetPhysicalDeviceFeatures 的 lazilyAllocated 是否被启用。
//
// 探针只读：不改任何状态，只把逐格式的读数打出来，让"支持/不支持"有据可查，
// 而不是靠猜 Mali-G57 的常见行为。
void VulkanSwapchain::log_transient_attachment_probe() const {
  if (ctx_.phys == VK_NULL_HANDLE) return;

  struct ProbeFmt {
    VkFormat fmt;
    const char* name;
    const char* role;
  };
  // MSAA 颜色候选 + 深度候选。颜色两个:当前交换链选中的那个 + 常见的 8bit/16bit。
  // 深度两个:本仓实际用的 D16_UNORM + 常见的 D24S8/D32_SFLOAT。
  const ProbeFmt probes[] = {
      {VK_FORMAT_R8G8B8A8_UNORM, "R8G8B8A8_UNORM", "msaa-color"},
      {VK_FORMAT_B8G8R8A8_UNORM, "B8G8R8A8_UNORM", "msaa-color"},
      {VK_FORMAT_R16G16B16A16_SFLOAT, "R16G16B16A16_SFLOAT", "msaa-color"},
      {VK_FORMAT_D16_UNORM, "D16_UNORM", "depth"},
      {VK_FORMAT_D24_UNORM_S8_UINT, "D24_UNORM_S8_UINT", "depth"},
      {VK_FORMAT_D32_SFLOAT, "D32_SFLOAT", "depth"},
  };

  // lazilyAllocated 在**本仓用的 Vulkan 头里不存在**。
  //
  // 我原以为它是 VkPhysicalDeviceFeatures 的成员 —— 实测 `error C2039: "lazilyAllocated":
  // 不是 "VkPhysicalDeviceFeatures" 的成员`。规范里 memoryless 的能力**不是**一个
  // 独立的 feature 位，而是由两件事决定：
  //   ① memoryType 里有没有带 VK_MEMORY_PROPERTY_LAZILY_ALLOCATED_BIT 的类型（下面查）；
  //   ② 目标格式的 optimalTilingFeatures 有没有 TRANSIENT_ATTACHMENT 位。
  // 所以这条探针不需要（也没有）feature 开关可查。保留一行显式说明，避免下次又去加。
  // 若将来要在 image 上真用 memoryless，还得在 vkCreateImage 时带
  // VK_IMAGE_USAGE_TRANSIENT_ATTACHMENT_BIT —— 该宏在头里**有**（0x40）。

  // kTransientAttachmentBit 的**字面值**。
  //
  // 为什么不用枚举名：它是 VK_ANDROID_external_memory_android_hardware_buffer /
  // VK_EXT_astc_decode_mode 时期定义的那个位（0x00000400 = bit 10），而本仓编译用的
  // NDK sysroot vulkan_core.h **没有**这个宏（已实测：搜 VK_FORMAT_FEATURE_TRANSIENT
  // 零命中；VK_IMAGE_USAGE_TRANSIENT_ATTACHMENT_BIT 与
  // VK_MEMORY_PROPERTY_LAZILY_ALLOCATED_BIT 都在）。所以这里写数值 + 断言来源，
  // 而不是为了这一个探针去引入新头/新依赖。
  // 出处：Vulkan 规范 VkFormatFeatureFlagBits，"kTransientAttachmentBit
  // = 0x00000400"。旧名 VK_FORMAT_FEATURE_TRANSIENT_ATTACHMENT_BIT。
  constexpr VkFormatFeatureFlags kTransientAttachmentBit = 0x00000400u;

  VkPhysicalDeviceMemoryProperties mp{};
  vkGetPhysicalDeviceMemoryProperties(ctx_.phys, &mp);
  // 找第一个带 LAZILY_ALLOCATED 的类型；没有就是 -1。
  int lazy_type = -1;
  for (std::uint32_t i = 0; i < mp.memoryTypeCount; ++i) {
    if (mp.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_LAZILY_ALLOCATED_BIT) {
      lazy_type = static_cast<int>(i);
      break;
    }
  }

#if defined(__ANDROID__)
  __android_log_print(ANDROID_LOG_INFO, "MagicBlocks",
                      "[LAZY] probe 开始: lazilyAllocated(feature)=%d lazyType=%d heapCount=%u "
                      "typeCount=%u",
                      lazy_type >= 0 ? 1 : 0, lazy_type, mp.memoryHeapCount,
                      mp.memoryTypeCount);
  for (std::uint32_t i = 0; i < mp.memoryTypeCount; ++i) {
    const VkMemoryPropertyFlags f = mp.memoryTypes[i].propertyFlags;
    __android_log_print(ANDROID_LOG_INFO, "MagicBlocks",
                        "[LAZY] device memoryType[%u] heap=%u flags=0x%x%s%s%s%s%s", i,
                        mp.memoryTypes[i].heapIndex, static_cast<unsigned>(f),
                        (f & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) ? "|DEVICE_LOCAL" : "",
                        (f & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) ? "|HOST_VISIBLE" : "",
                        (f & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) ? "|HOST_COHERENT" : "",
                        (f & VK_MEMORY_PROPERTY_HOST_CACHED_BIT) ? "|HOST_CACHED" : "",
                        (f & VK_MEMORY_PROPERTY_LAZILY_ALLOCATED_BIT) ? "|LAZILY_ALLOCATED" : "");
  }
  for (const ProbeFmt& p : probes) {
    VkFormatProperties fp{};
    vkGetPhysicalDeviceFormatProperties(ctx_.phys, p.fmt, &fp);
    const VkFormatFeatureFlags opt = fp.optimalTilingFeatures;
    const bool transient_ok = (opt & kTransientAttachmentBit) != 0;
    const bool color_att = (opt & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT) != 0;
    const bool depth_att = (opt & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT) != 0;
    // 4x MSAA 下做 COLOR_ATTACHMENT 的能力（memoryless 也要能当附件用）
    const bool color_att_blend = (opt & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BLEND_BIT) != 0;
    __android_log_print(
        ANDROID_LOG_INFO, "MagicBlocks",
        "[LAZY] fmt=%s role=%s optimal=0x%x TRANSIENT_ATTACHMENT=%d COLOR_ATT=%d "
        "COLOR_ATT_BLEND=%d DEPTH_STENCIL_ATT=%d",
        p.name, p.role, static_cast<unsigned>(opt), transient_ok ? 1 : 0, color_att ? 1 : 0,
        color_att_blend ? 1 : 0, depth_att ? 1 : 0);
  }
  // 附一条结论行：三项硬条件同时满足才算"能改"。
  __android_log_print(ANDROID_LOG_INFO, "MagicBlocks",
                      "[LAZY] 结论需要同时满足: feature.lazilyAllocated=1(%d) && lazyType>=0(%d) "
                      "&& 目标格式 TRANSIENT_ATTACHMENT=1(见上面逐格式)",
                      lazy_type >= 0 ? 1 : 0, lazy_type >= 0 ? 1 : 0);
#else
  std::fprintf(stderr,
               "[LAZY] probe 开始: lazilyAllocated(feature)=%d lazyType=%d heapCount=%u "
               "typeCount=%u\n",
               lazy_type >= 0 ? 1 : 0, lazy_type, mp.memoryHeapCount, mp.memoryTypeCount);
  for (const ProbeFmt& p : probes) {
    VkFormatProperties fp{};
    vkGetPhysicalDeviceFormatProperties(ctx_.phys, p.fmt, &fp);
    std::fprintf(stderr, "[LAZY] fmt=%s role=%s optimal=0x%x TRANSIENT_ATTACHMENT=%d\n", p.name,
                 p.role, static_cast<unsigned>(fp.optimalTilingFeatures),
                 (fp.optimalTilingFeatures & kTransientAttachmentBit) ? 1 : 0);
  }
#endif
}

Status VulkanSwapchain::destroy_swapchain() {
  // 【2026-11-11】原来是 vkDeviceWaitIdle(ctx_.device) —— 一个 device 级全停,
  // 却只是为了"保证没人在用这些 presentable image / MS 图 / 视图"。
  //
  // 现在改成**等设备自己的在飞帧**:
  //   VulkanSyncCore::drain() 把 N 个槽位的 fence 全等一遍 —— 那正是本设备
  //   对交换链图发起过的全部写入(acquire→submit→present 都在同一队列上),
  //   与"设备在飞帧已排空"语义等价,但不是 queue/device 级全停。
  //
  // 为什么渲染路径可以这样做、而析构路径不行:rebuild() 只发生在 OUT_OF_DATE
  // (转屏 / 软键盘 / 分屏),此时我们自己的提交是唯一的图形使用者;而析构路径要
  // 面对 presentation 引擎仍在读图的情况(VUID-01282),那里仍需 device 级等待
  // (见 ~VulkanSwapchain 的注释)。
  Status idle = wait_device_frames_idle(ctx_);
  frame_acquired_ = false;
  views_.clear();
  destroy_depth_images();
  destroy_msaa_images();
  images_.clear();
  if (swapchain_) {
    vkDestroySwapchainKHR(ctx_.device, swapchain_, nullptr);
    swapchain_ = VK_NULL_HANDLE;
  }
  return idle;
}

// 销毁所有 MS 图并把分页分配器的页全部还回去。
//
// 泄漏点在这里：每张 MS 图都占一个专用页，少 release 一次就是一块显存
// 在 swapchain 重建（转屏/后台恢复）时永久丢失。所以销毁和 release
// 必须在同一个循环里成对出现，不能只写其中一个。
void VulkanSwapchain::destroy_msaa_images() {
  for (std::size_t i = 0; i < msaa_images_.size(); ++i) {
    if (msaa_images_[i] != VK_NULL_HANDLE) {
      vkDestroyImage(ctx_.device, msaa_images_[i], nullptr);
    }
  }
  for (std::size_t i = 0; i < msaa_pages_.size(); ++i) {
    if (msaa_pages_[i] != 0xFFFFFFFFu && ctx_.allocator != nullptr) {
      (void)ctx_.allocator->release_image_page(msaa_pages_[i]);
    }
  }
  msaa_images_.clear();
  msaa_pages_.clear();
  msaa_samples_ = 1;
}

// 销毁所有深度图并把分页分配器的页全部还回去（与 destroy_msaa_images 同一条规矩：
// 销毁与 release 必须成对出现在同一个循环里，少一处就是永久漏页）。
void VulkanSwapchain::destroy_depth_images() {
  for (std::size_t i = 0; i < depth_images_.size(); ++i) {
    if (depth_images_[i] != VK_NULL_HANDLE) {
      vkDestroyImage(ctx_.device, depth_images_[i], nullptr);
    }
  }
  // 深度页和 MS 页一样是专用页：图像销毁后必须显式还给分配器，
  // 否则每重建一次（转屏 / 后台恢复 / 尺寸变化）就永久丢一套深度图显存。
  for (std::size_t i = 0; i < depth_pages_.size(); ++i) {
    if (depth_pages_[i] != 0xFFFFFFFFu && ctx_.allocator != nullptr) {
      (void)ctx_.allocator->release_image_page(depth_pages_[i]);
    }
  }
  depth_images_.clear();
  depth_pages_.clear();
}

Status VulkanSwapchain::reconfigure_attachments(std::uint32_t samples, bool with_depth) {
  if (swapchain_ == VK_NULL_HANDLE) {
    return Status::Invalid("reconfigure_attachments: 交换链未创建");
  }
  requested_msaa_ = samples == 0 ? 1u : samples;
  requested_depth_ = with_depth;
  Status idle = wait_device_frames_idle(ctx_);
  if (!idle.ok()) return idle;
  frame_acquired_ = false;
  destroy_msaa_images();
  destroy_depth_images();
  Status s = create_attachments();
  if (!s.ok()) return s;
  // view 缓存了 MS/深度句柄，必须跟着换。
  views_.clear();
  for (std::uint32_t i = 0; i < static_cast<std::uint32_t>(images_.size()); ++i) {
    const VkImage msaa_for_i = (i < msaa_images_.size()) ? msaa_images_[i] : VK_NULL_HANDLE;
    const VkImage depth_for_i = (i < depth_images_.size()) ? depth_images_[i] : VK_NULL_HANDLE;
    views_.push_back(std::make_unique<SwapchainImageView>(extent_, images_[i], format_,
                                                          msaa_for_i, msaa_samples_, depth_for_i));
  }
  return Status::Ok_();
}

Status VulkanSwapchain::rebuild(Extent2D new_extent) {
  if (new_extent.width == 0 || new_extent.height == 0) {
    return Status::Invalid("rebuild: extent 必须 > 0");
  }
  if (!surface_) return Status::DeviceLost("rebuild: surface 已失效(SurfaceDestroyed 之后需重建)");

  // 【2026-11-30 真机实测】同一块 Surface 上重建交换链后，新链第一帧
  // vkQueuePresentKHR 必崩在 BufferQueueProducer::queueBuffer → Fence::waitForever。
  // 这里仍采用 oldSwapchain 交接（先建后毁，比"先毁后建"更符合规范），
  // 但它**不能**消除上面的崩溃 —— 该崩溃已用"先毁后建 / 保留旧链 / 延迟 /
  // 沿用 image 数量"逐条排除过。正常路径不再走本函数：
  //   · MSAA/深度变化 → reconfigure_attachments()（只重建附件）；
  //   · 同 Surface 尺寸变化 → 上层直接跳过（保留旧链由合成器缩放）；
  //   · 本函数只留给 OUT_OF_DATE 兜底与"新 Surface"以外的极端情形。
  Status idle = wait_device_frames_idle(ctx_);
  frame_acquired_ = false;
  views_.clear();
  destroy_depth_images();
  destroy_msaa_images();
  images_.clear();

  VkSwapchainKHR old = swapchain_;
  swapchain_ = VK_NULL_HANDLE;
  Status s = create_swapchain_objects(new_extent, old);
  if (old != VK_NULL_HANDLE) {
    // 新链已创建成功（oldSwapchain 交接完成），旧链可以立刻销毁。
    vkDestroySwapchainKHR(ctx_.device, old, nullptr);
  }
  return s;
}

IRenderTarget* VulkanSwapchain::current_target() {
  // 必须读 current_index_，不能硬编码 0。
  //
  // acquire_next_image() 返回的是 views_[idx]，idx 由驱动决定，可能不是 0。
  // 这里写死 views_[0] 意味着：只要交换链有 2 张以上图，UI 层拿到的就永远是
  // 最初那张，多帧在飞时渲染到错误的图上（画了但看不见 / 上屏内容串帧）。
  // 曾经的实现就是 views_[0]，且 acquire 里明明已经存了 current_index_ 也没人读它。
  return target_at(current_index_);
}

IRenderTarget* VulkanSwapchain::target_at(std::uint32_t index) {
  // 把"索引 → 目标"单独拎出来（而不是内联在 current_target 里）是为了可测：
  // 软件驱动在隐藏窗口下可能永远只返回 0 号索引，那种环境里
  // current_target() 硬编码 0 也能"碰巧"对上，测试就抓不到。
  // 有了 target_at(i)，测试可以直接问"1 号和 0 号是不是同一个对象"。
  if (index >= views_.size()) return nullptr;
  return views_[index].get();
}

// ---- 上屏三件事:acquire / present ----
//
// 这两个动作此前在后端**完全没有实现**(ISwapchain 只建了 image 就结束了),
// 所以"上屏"一直是空的。Android SurfaceView 必须真的走
// vkAcquireNextImageKHR + vkQueuePresentKHR,这里补上。
//
// 关键约束:**不读回任何像素**。acquire 只取图,present 只交图。

ISwapchain::ImageResult VulkanSwapchain::acquire_next_image() {
  ImageResult out{};
  if (swapchain_ == VK_NULL_HANDLE || !surface_) {
    out.status = ImageStatus::SurfaceLost;
    out.message = "acquire: swapchain/surface 不可用";
    return out;
  }
  if (images_.empty() || images_.size() != views_.size()) {
    out.status = ImageStatus::Failed;
    out.message = "acquire: image 数组不一致";
    return out;
  }

  // ---- 帧环对齐(2026-11-11)----
  //
  // 有设备同步核心时,本帧走它当前槽位:
  //   1) begin_frame():只等**该槽位**的 fence —— N 帧并行就靠这里"只等我这一格";
  //   2) vkAcquireNextImageKHR 把该槽的 image_available 传进去 —— GPU 侧规定
  //      "这张图在被我们写之前,必须等这个信号量",于是 submit 的 waitSemaphore
  //      与 acquire 的 signal 天然配对,不需要任何 CPU 等待。
  VkSemaphore acquire_sem = VK_NULL_HANDLE;
  VulkanSyncCore* core = VulkanSyncRegistry::find(ctx_.device);
  if (core != nullptr && core->ready()) {
    const Status bs = core->begin_frame(1'000'000'000ull);
    if (!bs.ok()) {
      out.status = ImageStatus::Failed;
      out.message = "acquire: " + bs.message;
      return out;
    }
    frame_sync_ = core;
    frame_slot_ = core->current_slot();
    acquire_sem = core->slot(frame_slot_).image_available;
    probe_.aligned = true;
    probe_.slot = frame_slot_;
    probe_.in_flight = core->in_flight();
  } else {
    frame_sync_ = nullptr;
    probe_.aligned = false;
    probe_.in_flight = 0;
  }

  // 用 fence 保证 GPU 已经把旧帧用完再覆盖这张图。
  //
  // ⚠️ 传进 vkAcquireNextImageKHR 的 fence 在调用时必须处于 **unsignaled**
  // 状态(VUID-vkAcquireNextImageKHR-fence-01287)。上一次 acquire 会把它置为
  // signaled,所以每次 acquire 前必须先 wait 再 reset,否则校验层每轮报错。
  //
  // 真机卡 1 秒的根因就在下面这两个等待上(2026-11-11):
  //   fence 建时带 SIGNALED(首帧不该等),于是第一轮 wait 立刻过、reset 后
  //   交给 vkAcquireNextImageKHR。但该调用在"有图可拿"时是**立即返回**的,
  //   并不保证把 fence 置为 signaled —— 驱动把信号化留给了真正完成的那一刻。
  //   下一轮再 wait 就等满 1000ms 超时。表现为稳定 1fps,且 CPU 几乎不耗
  //   (全在 vkWaitForFences 里睡),极易被误判成"渲染慢"。
  // 正解:图可用性本来就不需要 fence 守 —— vkAcquireNextImageKHR 返回成功
  //   就意味着这张图已经归我们独占并且 GPU 早已用完它。真正要等的是
  //   **上一帧的呈现**完成,那由 present 的 fence 负责,不该塞进 acquire。
  //   所以这里**不传 fence**(传 VK_NULL_HANDLE)。
  //
  // 【信号量不是可选的】上面的"不需要 fence"依然成立,但"不需要任何同步"不成立:
  //   Vulkan 要求 presentable image 在被写之前必须等到 acquire 的信号量。
  //   改造前这里传 VK_NULL_HANDLE,等于告诉驱动"我已经有权写了",于是
  //   在 present 还没把上一帧交还之前就可能开始覆盖 —— 校验层不报,画面撕裂/闪帧。
  std::uint32_t idx = 0;
  const VkResult r = vkAcquireNextImageKHR(ctx_.device, swapchain_, 1'000'000'000ull,
                                           acquire_sem, VK_NULL_HANDLE, &idx);
  if (r == VK_ERROR_OUT_OF_DATE_KHR) {
    out.status = ImageStatus::OutOfDate;
    out.message = "acquire: OUT_OF_DATE";
    return out;
  }
  if (r == VK_ERROR_SURFACE_LOST_KHR) {
    out.status = ImageStatus::SurfaceLost;
    out.message = "acquire: SURFACE_LOST";
    surface_lost_ = true;
    return out;
  }
  if (r == VK_TIMEOUT) {
    out.status = ImageStatus::Failed;
    out.message = "acquire: 超时(1s)";
    return out;
  }
  if (r != VK_SUCCESS) {
    out.status = ImageStatus::Failed;
    out.message = fmt_err("vkAcquireNextImageKHR", r);
    return out;
  }

  // 不再需要 post-acquire 的 fence 等待:vkAcquireNextImageKHR 成功返回
  // 即代表这张图已独占;写入时机由上面那颗信号量在 GPU 侧守。

  if (idx >= views_.size()) {
    out.status = ImageStatus::Failed;
    out.message = "acquire: 索引越界";
    return out;
  }
  current_index_ = idx;
  frame_acquired_ = true;
  out.status = ImageStatus::Ok;
  out.target = views_[idx].get();
  return out;
}

device::ISwapchain::ImageStatus VulkanSwapchain::present_current() {
  if (swapchain_ == VK_NULL_HANDLE || !surface_) return ImageStatus::SurfaceLost;

  // ---- 失败即报错：present 的**前提条件**不满足时先在本函数里挡住 ----
  //
  // 【2026-11-13 真机首帧 SIGSEGV 的防线】
  //   现场：signal 11 (SEGV_MAPERR) fault addr 0xc，栈是
  //     libui.so   android::Fence::waitForever
  //     libgui.so  BufferQueueProducer::queueBuffer
  //     libvulkan.so QueuePresentKHR
  //     ← VulkanSwapchain::present_current
  //   也就是说崩溃发生在**驱动/系统侧**：present 时拿到的同步对象是坏的。
  //   能在这里被我们提前发现并拒绝的情形：本帧根本没 acquire 过图
  //   （frame_acquired_ 为假）—— 此时 current_index_ 是**上一帧**的残留值，
  //   present 交出去的是别人的图。这条已经显式判掉并留下日志，
  //   而不是把坏状态交给驱动去崩。
  //
  //   ⚠️ 另一条已知的坏状态（**本轮不具备检测条件**）：对一颗从未被
  //      vkQueueSubmit signal 过的 render_finished 调用 present，会让驱动
  //      等一颗永远不会来的信号量。FrameSlot 目前**没有**"本槽位已提交过"
  //      的标记（`struct FrameSlot` 只有 image_available / render_finished /
  //      in_flight / cmd / retire），所以这里无法判断，只能按"已提交"处理。
  //      不给 FrameSlot 加字段是刻意的：它是多会话共享的同步核心，改字段
  //      等于改 ABI，必须由属主会话统一改并全量重建，不能在一处偷偷加。
  if (!frame_acquired_) {
#if defined(__ANDROID__)
    __android_log_print(ANDROID_LOG_ERROR, "MagicBlocks",
                        "[swapchain] present_current: 本帧没 acquire 过图（index=%u），拒绝 present",
                        current_index_);
#else
    std::fprintf(stderr, "[swapchain] present_current: 本帧没 acquire 过图，拒绝 present\n");
#endif
    return ImageStatus::Failed;
  }

  VkPresentInfoKHR pi{};
  pi.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
  pi.swapchainCount = 1;
  pi.pSwapchains = &swapchain_;
  pi.pImageIndices = &current_index_;
  // 【2026-11-11】这里原来写着"不等待信号量:submit 时已用 fence 保证顺序"。
  // 那句话在改造前勉强成立,只因为 submit_device_frame() **同步**等到 GPU 跑完才返回。
  // 现在提交是异步的,若不设 pWaitSemaphores,展示端会在 GPU 还没画完时就拿走这张图。
  // 正确做法是等本帧槽位的 render_finished(由 vkQueueSubmit 的 signal 段产生)。
  if (frame_sync_ != nullptr) {
    FrameSlot& s = frame_sync_->slot(frame_slot_);
    if (s.render_finished != VK_NULL_HANDLE) {
      pi.waitSemaphoreCount = 1;
      pi.pWaitSemaphores = &s.render_finished;
    }
  }

  const VkResult r = vkQueuePresentKHR(ctx_.queue, &pi);
  // 本帧到此结束:下一个 acquire 会拿到下一个槽位,并只等那个槽位的 fence。
  // (不做任何 CPU 侧等待 —— present 的完成由 presentation 引擎与交换链归属保证。)
  frame_acquired_ = false;
  if (frame_sync_ != nullptr) {
    const Status es = frame_sync_->end_frame(VK_NULL_HANDLE);
    (void)es;  // 推进帧序号失败只会让槽位轮转停住,不影响本帧结果;下次 acquire 会发现。
  }
  if (r == VK_ERROR_OUT_OF_DATE_KHR) return ImageStatus::OutOfDate;
  if (r == VK_ERROR_SURFACE_LOST_KHR) {
    surface_lost_ = true;
    return ImageStatus::SurfaceLost;
  }
  // VK_SUBOPTIMAL_KHR 也是 1000001003（与 VK_ERROR_SURFACE_LOST_KHR 同值但语义相反，
  // 它是**正数** 1000001003，而 SURFACE_LOST 是负的常量比较）。上面那行用常量比较，
  // 只有真正的 SURFACE_LOST 会命中；走到这里若 r == VK_SUBOPTIMAL_KHR：
  //
  //   **这帧已经成功上屏了**，只是 surface 的当前朝向/尺寸与交换链不是最优匹配。
  //   Android 上声明 preTransform = IDENTITY 时必然出现这个返回值（surface 被
  //   旋转过，而交换链选择让合成器去转）。
  //
  // 以前没有这一支，`r != VK_SUCCESS` 把 SUBOPTIMAL 当成 Failed —— 每帧都报
  // "present 失败(status=4)" 并把已经画好、已经上屏的帧当丢弃处理，于是画面
  // 冻在最早那一帧上（表现为"旋转无效"）。SUBOPTIMAL 绝不能算失败。
  if (r == VK_SUBOPTIMAL_KHR) return ImageStatus::Ok;
  if (r != VK_SUCCESS) {
#if defined(__ANDROID__)
    __android_log_print(ANDROID_LOG_WARN, "MagicBlocks", "[swapchain] present VkResult=%d", (int)r);
#endif
    return ImageStatus::Failed;
  }
  return ImageStatus::Ok;
}

// 本帧 acquire 过、但录制失败没提交任何命令 → 把这张图还给显示端。
//
// ⚠️ 这里**不能**走 present_current：它会 pWaitSemaphores = 本槽位的
//    render_finished，而那颗信号量是由 vkQueueSubmit 的 signal 段产生的。
//    本帧没有 submit，它永远是 unsignaled —— present 会永久卡在驱动里，
//    比"吞掉一张图"更糟（直接死锁渲染线程）。
//
// 也不用 fence 等：图像内容未定义无所谓，它马上就要被下一帧覆盖；
// 我们要的只是"把这张 presentable image 交回去"。
ISwapchain::ImageStatus VulkanSwapchain::present_without_submit() {
  if (swapchain_ == VK_NULL_HANDLE || !surface_) {
    frame_acquired_ = false;
    return ImageStatus::SurfaceLost;
  }
  if (!frame_acquired_) {
    // 没 acquire 过就没有图可还。当作成功，避免调用方为此再报一个错。
    return ImageStatus::Ok;
  }

  VkPresentInfoKHR pi{};
  pi.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
  pi.swapchainCount = 1;
  pi.pSwapchains = &swapchain_;
  pi.pImageIndices = &current_index_;
  // waitSemaphoreCount = 0：本帧没提交，没有信号量可以等。

  const VkResult r = vkQueuePresentKHR(ctx_.queue, &pi);
  frame_acquired_ = false;
  // 帧槽位也要推进，否则下一次 acquire 会拿到同一个槽位、等同一颗永不 signal 的
  // render_finished。end_frame 带空信号量 = 只推进轮转，不等待任何 GPU 工作。
  if (frame_sync_ != nullptr) {
    (void)frame_sync_->end_frame(VK_NULL_HANDLE);
  }

  if (r == VK_ERROR_OUT_OF_DATE_KHR) return ImageStatus::OutOfDate;
  if (r == VK_ERROR_SURFACE_LOST_KHR) {
    surface_lost_ = true;
    return ImageStatus::SurfaceLost;
  }
  if (r == VK_SUBOPTIMAL_KHR) return ImageStatus::Ok;  // 同上：已经交回去了
  if (r != VK_SUCCESS) {
#if defined(__ANDROID__)
    __android_log_print(ANDROID_LOG_WARN, "MagicBlocks",
                        "[swapchain] present_without_submit VkResult=%d", (int)r);
#endif
    return ImageStatus::Failed;
  }
  return ImageStatus::Ok;
}

}  // namespace magicblocks::backend
