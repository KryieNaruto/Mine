// MagicBlocks —— Vulkan 后端:交换链(D3)
//
// 平台差异只在 surface 创建处:Win32 / Xcb 各一个 TU,公共面零平台宏。
#pragma once

#include <memory>
#include <vector>

#include "backend/vulkan/vk_common.h"
#include "backend/vulkan/vulkan_target.h"
#include "magicblocks/device/swapchain.h"

namespace magicblocks::backend {

class VulkanSyncCore;

// 不透明句柄探针:让 UI 层(`src/ui/`)能在**不认识 Vk*** 的前提下问到
// "当前 swapchain image 的句柄值"。句柄值只被当成不透明整数转发给后端内部,
// G3 分层因此保持干净(G3 只看源码里有没有 Vk 字样,这里只是一个 uint64)。
class SwapchainImageProbe {
 public:
  virtual ~SwapchainImageProbe() = default;
  virtual std::uint64_t current_image_value() const = 0;
};

class VulkanSwapchain final : public device::ISwapchain, public SwapchainImageProbe {
 public:
  VulkanSwapchain(const VulkanContext& ctx, const device::NativeSurface& surface);
  ~VulkanSwapchain() override;

  // 建 surface + swapchain。失败返回 Unsupported/InitFailed,不静默降级。
  device::Status init(device::Extent2D extent);

  device::Extent2D extent() const override { return extent_; }
  device::Format format() const override { return format_; }
  device::PresentMode present_mode() const override { return present_mode_; }
  std::vector<device::PresentMode> supported_present_modes() const override { return modes_; }

  device::Status rebuild(device::Extent2D new_extent) override;
  device::IRenderTarget* current_target() override;
  // 当前颜色附件的 Vulkan 句柄(交给 UI 层的帧渲染桩做离屏/上屏录制用)。
  // **backend 私有**:公共面看不到它,G3 分层不受影响。
  VkImage current_image() const {
    return current_index_ < images_.size() ? images_[current_index_] : VK_NULL_HANDLE;
  }
  std::uint32_t current_index() const { return current_index_; }
  // ISwapchain:见基类注释(跳过整屏 clear 时按图记内容)。
  std::uint32_t current_image_key() const override { return current_index_; }
  std::uint64_t current_image_value() const override {
    return static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(current_image()));
  }

  // 内部:surface 是否已失效(lifecycle SurfaceDestroyed 后为 true)
  bool surface_alive() const { return surface_ != VK_NULL_HANDLE; }

  // 该 swapchain 的 preTransform（VkSurfaceTransformFlagBitsKHR 位值）。
  // **backend 私有**：只有 Android 渲染层用它补偿屏幕旋转造成的
  // 宽高比失真与手势方向错位。0 表示没取到（视同 IDENTITY）。
  std::uint32_t pre_transform() const { return pre_transform_; }

  // ---- MSAA ----
  //
  // 为什么不能直接给 VkSwapchainKHR 开多重采样：Vulkan 规范里交换链的
  // VkSwapchainCreateInfoKHR **没有** sampleCount 这一项，交换链图永远是单采样。
  //
  // 所以多采样只能走"另开一张共享 MS 图"：
  //   1) 用分页分配器建一张 samples=N 的 color image（G4：零裸分配）；
  //   2) frame_color_image() 返回这张 MS 图 → render pass 把它当颜色附件画；
  //   3) frame_resolve_image() 返回交换链图 → pass 末尾由 GPU resolve 回去。
  // 全程在 GPU 上完成，**零 CPU 回读**（UIG1），也仍然只有一次 submit（UIG2）。
  //
  // 必须在 init() 之前调用 set_requested_msaa()：采样数决定 MS 图怎么建。
  void set_requested_msaa(std::uint32_t n) { requested_msaa_ = n == 0 ? 1u : n; }

  // ---- 深度附件 ----
  //
  // 交换链图像自己**不能**带深度：VkSwapchainCreateInfoKHR 没有深度附件这一项，
  // 交换链图永远是纯颜色。所以"上屏也能做深度测试"只能走和 MSAA 同一条思路：
  // 给**每张**交换链图另建一张共享的深度图（尺寸/M 采样数都跟交换链对齐），
  // pass 挂上它、管线打开 depthTest/depthWrite。
  //
  // 为什么必须每张一份，而不是共用一张：和 MS 图完全同因 —— N 张图轮转出帧时，
  // 共用一张深度缓冲会让下一帧的 clear 抹掉上一帧还在飞的那个 pass 的深度。
  //
  // 必须在 init() 之前调用。默认关闭：历史路径（只画立方体/模型，无遮挡需求）
  // 的 pass 形状逐字节不变，golden 不受影响。
  void set_requested_depth(bool on) { requested_depth_ = on; }
  bool requested_depth() const { return requested_depth_; }
  // 深度图是否真的建出来了（关掉或建失败 → false，pass 必须按无深度走）。
  bool has_depth() const { return !depth_images_.empty(); }
  std::uint32_t requested_msaa() const { return requested_msaa_; }
  // 实际生效的采样数。设备不支持或建 MS 图失败时**静默退回 1**，
  // 绝不因为 MSAA 不可用而挡住上屏。
  std::uint32_t msaa_samples() const { return msaa_samples_; }

  // 只重建 MS/深度图与 image view，**交换链与 surface 完全不动**。
  // MSAA / 深度开关变化必须走这里：真机在同一 Surface 上重建交换链必崩。
  device::Status reconfigure_attachments(std::uint32_t samples, bool with_depth);

  // ---- 给测试用的无 Vk 探针（G3：backend 之外不许出现 Vk* 类型名）----
  //
  // 为什么需要它们：per-image MSAA 的正确性就是"每张交换链图配一张自己的 MS 图"，
  // 这件事只能靠"数量相等"和"句柄互不相同"两个可观测事实来断言。
  // 直接让测试去看 VkImage 会被 tools/check_layer_purity.py 挡下，所以在这里
  // 把它们投影成 std::size_t / std::uint64_t / bool。

  // 【t52 P0'/D1】当前存活的 VulkanSwapchain 对象数（进程级）。
  //
  // 为什么必须能看见这个数：D1 的现场是「GL mtrack 从 394 MB 涨到 4,600 MB」，
  // 而一条完整交换链集合（2160x1440 + 4x MSAA + 深度）只有约 267 MB，
  // 差了 15 倍。已有的 WholeObjectRecreateReleasesVram 测的是
  // 「作用域结束时对象析构 → 页全部还回去」，它一直是绿的，可真机照样漏——
  // 因为真机上旧交换链**根本没有被析构**，从来没走到那个析构函数。
  // 所以要抓的是"同时活着几条"，而不是"析构时放得干不干净"。
  // 正常状态下任何时刻都只应有 0 或 1 条。
  static int live_swapchain_count();
  // 进程累计创建过多少条（只增）。与上一项相减即"漏着没析构的条数"。
  static int created_swapchain_count();

  // 【t52 D1】建链时把这条链的**字节账**打出来一行（真机唯一能直读的判据）。
  //
  // 真机 2026-11-18 实测：存活 = 1 条、累计创建 = 1 次，而 GL mtrack 已经是
  // 4,600,332 KB —— 所以"对象没析构"不是全部，必须能读出**单条链实付多少字节**。
  // 分页分配器的五个桶**看不见**图像页（bytes_in_use 恒 0），这里改用
  // total_page_bytes() 把它实际付出的页字节对齐到 meminfo 的 GL mtrack。
  // 日志里同时给：本链按 bpp×采样数算的下限、活页字节、累计申请/归还次数。
  // 判读：活页字节 ≈ 下限而 meminfo 仍暴涨 ⇒ 不在本分配器账上（VMA 块/驱动侧）；
  //       活页字节本身就是 GB 级 ⇒ 重复分配或 release_image_page 没还真。
  void log_chain_footprint(std::uint32_t image_count) const;
  // 【t52 t20】LAZILY_ALLOCATED / TRANSIENT_ATTACHMENT 能力探针（只读，不改状态）。
  //
  // 打三件事：设备 feature、逐 memoryType 的真实 flags、逐格式的
  // optimalTilingFeatures（重点看 VK_FORMAT_FEATURE_TRANSIENT_ATTACHMENT_BIT）。
  // MSAA 颜色 + 深度共 291,600 KB 全在 Type0；能否改 memoryless 完全取决于这份读数。
  void log_transient_attachment_probe() const;
  std::size_t swapchain_image_count() const { return views_.size(); }
  std::size_t msaa_image_count() const { return msaa_images_.size(); }
  // 越界返回 0（0 不是合法的 VkImage 句柄值）。
  std::uint64_t msaa_image_value(std::size_t i) const {
    if (i >= msaa_images_.size()) return 0;
    return static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(msaa_images_[i]));
  }
  // 深度图张数：必须等于交换链图张数（每张图一份，理由见 set_requested_depth）。
  std::size_t depth_image_count() const { return depth_images_.size(); }
  // 越界返回 0（0 不是合法的 VkImage 句柄值）。
  std::uint64_t depth_image_value(std::size_t i) const {
    if (i >= depth_images_.size()) return 0;
    return static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(depth_images_[i]));
  }
  // 任意两张 MS 图句柄相同即返回 false。
  bool msaa_images_are_distinct() const {
    for (std::size_t i = 0; i < msaa_images_.size(); ++i) {
      if (msaa_images_[i] == VK_NULL_HANDLE) return false;
      for (std::size_t j = i + 1; j < msaa_images_.size(); ++j) {
        if (msaa_images_[i] == msaa_images_[j]) return false;
      }
    }
    return true;
  }
  // 分页分配器页号：必须与 msaa_images_ 等长且没有重复、没有 0xFFFFFFFF。
  bool msaa_pages_are_distinct() const {
    for (std::size_t i = 0; i < msaa_pages_.size(); ++i) {
      if (msaa_pages_[i] == 0xFFFFFFFFu) return false;
      for (std::size_t j = i + 1; j < msaa_pages_.size(); ++j) {
        if (msaa_pages_[i] == msaa_pages_[j]) return false;
      }
    }
    return true;
  }
  // 深度图的同一组事实：任意两张相同即 false；页号重复或未分配即 false。
  bool depth_images_are_distinct() const {
    for (std::size_t i = 0; i < depth_images_.size(); ++i) {
      if (depth_images_[i] == VK_NULL_HANDLE) return false;
      for (std::size_t j = i + 1; j < depth_images_.size(); ++j) {
        if (depth_images_[i] == depth_images_[j]) return false;
      }
    }
    return true;
  }
  bool depth_pages_are_distinct() const {
    for (std::size_t i = 0; i < depth_pages_.size(); ++i) {
      if (depth_pages_[i] == 0xFFFFFFFFu) return false;
      for (std::size_t j = i + 1; j < depth_pages_.size(); ++j) {
        if (depth_pages_[i] == depth_pages_[j]) return false;
      }
    }
    return true;
  }


  // 上屏三件事(见 device/swapchain.h)
  device::ISwapchain::ImageResult acquire_next_image() override;
  device::ISwapchain::ImageStatus present_current() override;
  // 把已 acquire、但本帧没提交命令的图还给显示端（不等 render_finished）。
  device::ISwapchain::ImageStatus present_without_submit() override;

  // ---- 帧环探针(给测试用;G3:backend 之外不许出现 Vk* 类型)----
  // 最近一次 acquire 是否走了设备的 N 槽同步核心,用的哪个槽,N 是多少。
  bool frame_aligned_with_sync_core() const { return probe_.aligned; }
  std::uint32_t frame_slot() const { return probe_.slot; }
  std::uint32_t in_flight_slots() const { return probe_.in_flight; }

  // 索引 → 目标视图。越界返回 nullptr(**不**回退到 0 号图：把索引算错伪装成正常结果，
  // 正是 current_target() 硬编码 views_[0] 那个 bug 能潜伏这么久的原因)。
  // current_target() 就是 target_at(current_index_)。
  device::IRenderTarget* target_at(std::uint32_t index) override;

 private:
  device::Status destroy_swapchain();
  // old_swapchain 非空时走 VkSwapchainCreateInfoKHR::oldSwapchain 交接：
  // 新链创建成功后由调用方销毁旧链，创建期间旧链始终保持有效。
  device::Status create_swapchain_objects(device::Extent2D extent,
                                          VkSwapchainKHR old_swapchain = VK_NULL_HANDLE);

  // 按 requested_msaa_/requested_depth_ 创建 MS 与深度图（每张交换链图一份）。
  // create_swapchain_objects() 与 reconfigure_attachments() 共用。
  device::Status create_attachments();

  // 本交换链的"帧环"是否与设备的同步核心对齐(acquire 拿到了信号量)。
  //
  // 为什么需要这个探针:acquire/present 的同步正确性只能靠"句柄来自哪里"来断言,
  // 而 Vk* 类型不许出现在 backend 之外(G3)。所以把事实投影成两个布尔 + 一个整数。
  struct FrameSyncProbe {
    bool aligned = false;         // 最近一次 acquire 走了设备同步核心的槽位
    std::uint32_t slot = 0;       // 用的哪个槽位
    std::uint32_t in_flight = 0;  // N(>=2 才叫多帧并行)
  };

  VulkanContext ctx_;
  device::NativeSurface native_{};
  VkSurfaceKHR surface_ = VK_NULL_HANDLE;
  VkSwapchainKHR swapchain_ = VK_NULL_HANDLE;
  std::vector<VkImage> images_;
  std::uint32_t current_index_ = 0;
  device::Extent2D extent_{};
  device::Format format_ = device::Format::BGRA8_UNORM;
  // 交换链真实颜色格式。重建附件（MS/深度图）时要用，故单独留存。
  VkFormat image_format_ = VK_FORMAT_UNDEFINED;
  device::PresentMode present_mode_ = device::PresentMode::Fifo;
  std::vector<device::PresentMode> modes_;
  // 每张 image 包一个只读 IRenderTarget 视图(不拥有图像)
  std::vector<std::unique_ptr<device::IRenderTarget>> views_;
  // acquire 用 fence:保证覆盖写之前 GPU 已经用完这张图。
  VkFence acquire_fence_ = VK_NULL_HANDLE;
  // 本帧 acquire / submit / present 用的设备同步核心槽位(非拥有;核心归设备)。
  //
  // 改造前三件事都不成立:
  //   acquire 传 VK_NULL_HANDLE/VK_NULL_HANDLE,拿不到"图可写"的信号量;
  //   present 从不设 pWaitSemaphores;
  //   于是 GPU 还在画这张图,展示端就已经拿到它了。
  VulkanSyncCore* frame_sync_ = nullptr;
  std::uint32_t frame_slot_ = 0;
  // 本帧是否已经**开始**(begin_frame + acquire 都成功)。present 用它判断
  // render_finished 是否真的会被信号化 —— 没有帧就没有信号量可等。
  bool frame_acquired_ = false;
  // 探针(见上面 FrameSyncProbe 的注释)。
  FrameSyncProbe probe_{};
  bool surface_lost_ = false;
  std::uint32_t pre_transform_ = 0;

  // MS 颜色图。归分页分配器所有：这里只持句柄 + 页号，销毁时必须
  // 把页号还回去（G4 要求图像内存一律走 VulkanPagingAllocator）。
  //
  // ⚠️ **每张交换链图一张**，不是共用一张。
  //   共用一张时，3~4 张交换链图轮流出帧，(N-1) 帧的 GPU 还在往同一块 MS 缓冲里写，
  //   下一帧就把它 clear 了 —— 表现为"一个不生效、多个出鬼影"。
  //   in-flight 帧之间必须各有各的 MS 附件。
  std::uint32_t requested_msaa_ = 1;
  std::uint32_t msaa_samples_ = 1;
  std::vector<VkImage> msaa_images_;
  std::vector<std::uint32_t> msaa_pages_;
  void destroy_msaa_images();

  // 深度图：每张交换链图一张（与 MS 图同一条"每图一份"的规矩）。
  // 归分页分配器所有，这里持句柄 + 页号，销毁时成对释放。
  bool requested_depth_ = false;
  std::vector<VkImage> depth_images_;
  std::vector<std::uint32_t> depth_pages_;
  void destroy_depth_images();
};

}  // namespace magicblocks::backend
