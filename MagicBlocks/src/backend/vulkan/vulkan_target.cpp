// MagicBlocks —— Vulkan 后端:渲染目标实现(离屏)
#include "backend/vulkan/vulkan_target.h"

#include <cstring>

// 【t52 t20】`[MEMLESS]` 降级日志要用 __android_log_print / ANDROID_LOG_WARN。
// 桌面构建走 std::fprintf 分支，不会用到这个头；但 NDK 构建必须显式包含 ——
// 漏掉时桌面 MSVC 编译**照样通过**（#if defined(__ANDROID__) 整块被预处理掉），
// 只有 gradle 的 NDK 构建才报 `use of undeclared identifier 'ANDROID_LOG_WARN'`。
// 这正是"桌面全绿、真机构建红"的典型盲区：桌面 TU 检查**不能**替代 NDK 构建。
#if defined(__ANDROID__)
#include <android/log.h>
#endif

#include "backend/vulkan/vulkan_allocator.h"
#include "backend/vulkan/vulkan_draw.h"
#include "backend/vulkan/vulkan_resource_common.h"  // to_vk_samples(MSAA 共用唯一一份)
#include "backend/vulkan/vulkan_sync_core.h"        // submit_and_wait_directed / wait_latest_frame

namespace magicblocks::backend {

using namespace magicblocks::device;

VkFormat to_vk_format(Format f) {
  switch (f) {
    case Format::RGBA8_UNORM: return VK_FORMAT_R8G8B8A8_UNORM;
    case Format::BGRA8_UNORM: return VK_FORMAT_B8G8R8A8_UNORM;
    case Format::R8_UNORM: return VK_FORMAT_R8_UNORM;
    case Format::D16_UNORM: return VK_FORMAT_D16_UNORM;
    case Format::D24_UNORM_S8_UINT: return VK_FORMAT_D24_UNORM_S8_UINT;
    case Format::D32_SFLOAT: return VK_FORMAT_D32_SFLOAT;
    default: return VK_FORMAT_UNDEFINED;
  }
}

VkFormat to_vk_depth_format(DepthFormat f) {
  switch (f) {
    case DepthFormat::D16_UNORM: return VK_FORMAT_D16_UNORM;
    case DepthFormat::D24_UNORM_S8_UINT: return VK_FORMAT_D24_UNORM_S8_UINT;
    case DepthFormat::D32_SFLOAT: return VK_FORMAT_D32_SFLOAT;
    default: return VK_FORMAT_D16_UNORM;
  }
}

std::uint32_t find_memory_type(const VulkanContext& ctx, std::uint32_t type_bits,
                               VkMemoryPropertyFlags flags) {
  for (std::uint32_t i = 0; i < ctx.mem.memoryTypeCount; ++i) {
    if ((type_bits & (1u << i)) &&
        (ctx.mem.memoryTypes[i].propertyFlags & flags) == flags) {
      return i;
    }
  }
  return UINT32_MAX;
}

Status create_image(const VulkanContext& ctx, VkFormat fmt, VkImageUsageFlags usage,
                    VkImageLayout initial_layout, std::uint32_t w, std::uint32_t h,
                    VkImage* out_image, std::uint32_t* out_page,
                    VkSampleCountFlagBits samples, const char* name,
                    bool allow_transient_attachment) {
  *out_image = VK_NULL_HANDLE;
  *out_page = 0xFFFFFFFFu;
  if (ctx.allocator == nullptr) {
    return Status::InitFailed("create_image: 后端分配器未接入(L1 之后不允许裸分配)");
  }

  // ---- 【t52 t20-②】memoryless 可行性三道闸门 ----
  //
  // 全部在**建图之前**判断，任何一道不过就降级为普通图像并留日志。理由：memoryless
  // 省的是整整 291,600 KB（4×MSAA颜色 194,400 + 4×深度 97,200），但用错会直接崩
  // 或渲染全黑 —— 那比省内存重要得多，所以判据宁严勿宽。
  //
  // 第一道：VK_FORMAT_FEATURE_TRANSIENT_ATTACHMENT_BIT。
  //   注意 NDK sysroot 的 vulkan_core.h **没有这个宏**（实测 grep 零命中），
  //   但 VK_IMAGE_USAGE_TRANSIENT_ATTACHMENT_BIT(0x40) 与
  //   VK_MEMORY_PROPERTY_LAZILY_ALLOCATED_BIT(0x10) 都有定义。所以这里用字面值，
  //   值取自 Vulkan 1.1 规范 VkFormatFeatureFlagBits：
  //   VK_FORMAT_FEATURE_TRANSIENT_ATTACHMENT_BIT = 0x00000400。
  constexpr VkFormatFeatureFlags kTransientAttachmentFeature = 0x00000400u;
  bool memoryless = false;
  if (allow_transient_attachment) {
    const char* why = nullptr;
    // 闸门一：usage 里不能有传输位。memoryless 图像只能处于 GENERAL /
    // COLOR_ATTACHMENT_OPTIMAL / DEPTH_STENCIL_ATTACHMENT_OPTIMAL，
    // 做不了 vkCmdCopyImage/vkCmdCopyImageToBuffer 的源或目的。
    if ((usage & (VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT)) != 0) {
      why = "usage 里带 TRANSFER_SRC/DST，memoryless 图像不能做传输源/目的";
    } else {
      VkFormatProperties fp{};
      vkGetPhysicalDeviceFormatProperties(ctx.phys, fmt, &fp);
      // 闸门二：格式本身得支持 transient attachment。
      if ((fp.optimalTilingFeatures & kTransientAttachmentFeature) == 0) {
        why = "该格式不支持 VK_FORMAT_FEATURE_TRANSIENT_ATTACHMENT";
      }
    }
    if (why == nullptr) memoryless = true;
    if (!memoryless) {
#if defined(__ANDROID__)
      __android_log_print(ANDROID_LOG_WARN, "MagicBlocks",
                          "[MEMLESS] %s 降级为普通图像，原因: %s",
                          (name != nullptr ? name : "(unnamed)"), why);
#else
      std::fprintf(stderr, "[MEMLESS] %s 降级为普通图像，原因: %s\n",
                   (name != nullptr ? name : "(unnamed)"), why);
#endif
    }
  }
  VkImageUsageFlags effective_usage = usage;
  if (memoryless) effective_usage |= VK_IMAGE_USAGE_TRANSIENT_ATTACHMENT_BIT;

  VkImageCreateInfo ici{};
  ici.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
  ici.imageType = VK_IMAGE_TYPE_2D;
  ici.format = fmt;
  ici.extent = {w, h, 1};
  ici.mipLevels = 1;
  ici.arrayLayers = 1;
  ici.samples = samples;
  ici.tiling = VK_IMAGE_TILING_OPTIMAL;
  ici.usage = effective_usage;
  ici.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
  ici.initialLayout = initial_layout;
  VkResult r = vkCreateImage(ctx.device, &ici, nullptr, out_image);
  if (r != VK_SUCCESS) return Status::OOM(fmt_err("vkCreateImage", r));

  // L1:G4「全仓零裸分配」—— 图像内存一律从分页分配器要专用页(仍是 VMA 分配,
  // 但 VkImage 必须整块绑定到一个 allocation 的 offset 0,不能与别的资源共享)。
  VkMemoryRequirements req{};
  vkGetImageMemoryRequirements(ctx.device, *out_image, &req);

  VulkanPagingAllocator::ImagePageRequest page_req;
  page_req.size = req.size;
  page_req.alignment = req.alignment;
  page_req.memory_type_bits = req.memoryTypeBits;
  page_req.device_local = true;
  page_req.name = name;  // 【t52 t19】溯源名(可为 nullptr)
  // 【t52 t20】用途分类 + 是否真需 CPU 访问。这里的图像全都是附件/采样源：
  // 颜色附件、深度附件、只采样纹理 —— GPU 读或写，CPU 一律不碰。
  // 具体用途由 name 决定（"swapchain.ms" / "swapchain.depth" / 其它→"texture"）。
  if (name != nullptr && std::strstr(name, "swapchain.ms") != nullptr) {
    page_req.purpose = "msaa-color";
  } else if (name != nullptr && std::strstr(name, "swapchain.depth") != nullptr) {
    page_req.purpose = "depth";
  } else {
    page_req.purpose = "texture";
  }
  page_req.needs_cpu_access = false;
  // 【t52 t20-②】上面三道闸门过了才把 memoryless 交给分配器；否则它保持普通路径。
  page_req.memoryless = memoryless;
  if (memoryless) page_req.purpose = "memoryless-attachment";
  auto page = ctx.allocator->allocate_image_page(page_req);
  if (!page.ok()) {
    vkDestroyImage(ctx.device, *out_image, nullptr);
    *out_image = VK_NULL_HANDLE;
    return Status::OOM("create_image: " + page.message());
  }

  Status bind = ctx.allocator->bind_image_page(page.value().page_id,
                                               reinterpret_cast<std::uintptr_t>(*out_image));
  if (!bind.ok()) {
    ctx.allocator->release_image_page(page.value().page_id);
    vkDestroyImage(ctx.device, *out_image, nullptr);
    *out_image = VK_NULL_HANDLE;
    return Status::InitFailed("create_image: " + bind.message);
  }
  *out_page = page.value().page_id;
  return Status::Ok_();
}

// ---------------------------------------------------------------- OffscreenTarget

OffscreenTarget::~OffscreenTarget() {
  // 【必须先等本设备已提交的帧跑完】
  //
  // 本目标的三张 VkImage 会被异步提交的命令缓冲引用(framebuffer → imageView →
  // image)。销毁提前于 GPU 完成就是 VUID-vkDestroyImage-image-01000
  // (实测触发),而且会让引用它的命令缓冲进入 invalid 状态。
  //
  // 用 wait_device_frames_idle(排空 N 个槽位 fence)而不是 vkDeviceWaitIdle:
  // 前者只等本设备登记过的那几次提交。这里不在热路径上(目标销毁是装配期/
  // 用例结束),多帧并行本身不受影响。
  if (ctx_.device != VK_NULL_HANDLE) (void)wait_device_frames_idle(ctx_);
  // 顺序关键:先销毁 image,再把它占的分配器页退回去(页承载着这块 VkDeviceMemory)。
  if (color_) vkDestroyImage(ctx_.device, color_, nullptr);
  if (depth_) vkDestroyImage(ctx_.device, depth_, nullptr);
  if (resolve_) vkDestroyImage(ctx_.device, resolve_, nullptr);
  if (ctx_.allocator != nullptr) {
    if (color_page_ != 0xFFFFFFFFu) ctx_.allocator->release_image_page(color_page_);
    if (depth_page_ != 0xFFFFFFFFu) ctx_.allocator->release_image_page(depth_page_);
    if (resolve_page_ != 0xFFFFFFFFu) ctx_.allocator->release_image_page(resolve_page_);
  }
}

Status OffscreenTarget::init() {
  if (desc_.extent.width == 0 || desc_.extent.height == 0) {
    return Status::Invalid("OffscreenTarget: extent 必须 > 0");
  }
  // MSAA 的合法入口(替代原"L0 只支持 samples=1"那道墙):
  //   1) 采样数必须是 2 的幂(samples=0 按 1 处理,与 PipelineDesc 同口径)
  //   2) 必须在物理设备支持范围内(颜色与深度都要支持,与 collect_msaa 同口径)
  // 不满足 → 明确 Unsupported,**绝不静默降级成 1**。
  const std::uint32_t want_samples = desc_.samples == 0 ? 1u : desc_.samples;
  if (want_samples & (want_samples - 1)) {
    return Status::Unsupported("OffscreenTarget: samples=" + std::to_string(want_samples) +
                               " 不是 2 的幂");
  }
  const VkSampleCountFlagBits vk_samples = to_vk_samples(want_samples);
  // to_vk_samples 对认不出的值会回落到 1 采样(它是给"0/1"这种历史调用兜底的,
  // 不能反过来用它做合法性判断 —— 否则 samples=64 会变成"1 采样 + 放行")。
  // 这里直接按 want_samples 的数值反推它该对应的位,认不出就明确拒绝。
  if (want_samples > 1 && static_cast<std::uint32_t>(vk_samples) != want_samples) {
    return Status::Unsupported("OffscreenTarget: samples=" + std::to_string(want_samples) +
                               " 不是合法的 Vulkan 采样数(只支持 2/4/8/16)");
  }
  if (want_samples > 1) {
    VkPhysicalDeviceProperties props{};
    vkGetPhysicalDeviceProperties(ctx_.phys, &props);
    const VkSampleCountFlags ok = props.limits.framebufferColorSampleCounts &
                                  props.limits.framebufferDepthSampleCounts;
    if ((ok & static_cast<VkSampleCountFlags>(vk_samples)) == 0) {
      return Status::Unsupported("OffscreenTarget: samples=" + std::to_string(want_samples) +
                                 " 不在设备支持范围内(颜色与深度都要支持)");
    }
  }

  const std::uint32_t color_usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                                    VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                                    VK_IMAGE_USAGE_TRANSFER_DST_BIT;
  // 多重采样图像不能做 TransferSrc(Vulkan 硬性规定),所以它的 usage 里不带
  // TRANSFER_SRC —— usage 必须与实际用法一致,否则校验层会报。
  const std::uint32_t ms_usage = (want_samples > 1)
                                     ? (VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                                        VK_IMAGE_USAGE_TRANSFER_DST_BIT)
                                     : color_usage;

  Status s = create_image(ctx_, to_vk_format(desc_.format), ms_usage, VK_IMAGE_LAYOUT_UNDEFINED,
                          desc_.extent.width, desc_.extent.height, &color_, &color_page_,
                          vk_samples);
  if (!s.ok()) return s;

  // MSAA:另建一张**单采样**颜色图像作为 resolve 目标,读回只读它。
  // samples == 1 时不建,resolve_image() 回落到 color_,历史路径零变化。
  if (want_samples > 1) {
    s = create_image(ctx_, to_vk_format(desc_.format), color_usage, VK_IMAGE_LAYOUT_UNDEFINED,
                     desc_.extent.width, desc_.extent.height, &resolve_, &resolve_page_,
                     VK_SAMPLE_COUNT_1_BIT);
    if (!s.ok()) return s;
  }

  if (desc_.with_depth) {
    s = create_image(ctx_, to_vk_depth_format(DepthFormat::D16_UNORM),
                     VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                     VK_IMAGE_LAYOUT_UNDEFINED, desc_.extent.width, desc_.extent.height, &depth_,
                     &depth_page_, vk_samples);
    if (!s.ok()) return s;
  }
  return Status::Ok_();
}

Status OffscreenTarget::draw_selftest(std::uint64_t frame_index, SelftestKind kind) {
  if (!color_) return Status::Unsupported("draw_selftest: 无颜色附件");
  const SelftestShaders s = (kind == SelftestKind::kL2Scene) ? SelftestShaders::L2Scene
                                                             : SelftestShaders::L0Default;
  return draw_selftest_grid(ctx_, this, frame_index, s);
}

AttachmentView OffscreenTarget::color_attachment() const {  AttachmentView v{};
  v.extent = desc_.extent;
  v.format = desc_.format;
  v.valid = color_ != VK_NULL_HANDLE;
  return v;
}

AttachmentView OffscreenTarget::depth_attachment() const {
  AttachmentView v{};
  v.extent = desc_.extent;
  v.format = Format::D16_UNORM;
  v.valid = depth_ != VK_NULL_HANDLE;
  return v;
}

Status OffscreenTarget::readback_rgba8(std::uint8_t* out, std::size_t size_bytes) const {
  if (!out) return Status::Invalid("readback: out 为空");
  const std::size_t need = static_cast<std::size_t>(desc_.extent.width) * desc_.extent.height * 4u;
  if (size_bytes < need) {
    return Status::Invalid("readback: 缓冲过小,需要 " + std::to_string(need) + " 字节");
  }
  if (!color_) return Status::Unsupported("readback: 无颜色附件");

  // 【2026-11-11】读回前必须先等"最近一次提交"完成 —— 现在的 submit 是异步的,
  // 不等就会读到还没写完的像素。改造前 submit_device_frame() 自己同步等 fence,
  // 所以这里不需要;这一层保障被搬到了下面这个调用里。
  //
  // 等待是**定向**的:只等设备当前槽位的 fence(只等我们这一帧),不是
  // vkQueueWaitIdle / vkDeviceWaitIdle 那种全停 —— 其余在飞帧该跑还跑。
  if (Status w = wait_latest_frame(ctx_); !w.ok()) return w;

  // MSAA:读回的是**单采样 resolve 图像**,不是多重采样那张。
  // 多重采样图像禁止做 vkCmdCopyImageToBuffer;样本数 1 时 resolve_image()
  // 等价于 color_,这条路径与历史逐字节一致。
  const VkImage src_image = resolve_image();

  const VkDeviceSize bytes = static_cast<VkDeviceSize>(need);
  VkBufferCreateInfo bci{};
  bci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
  bci.size = bytes;
  bci.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
  VkBuffer buf = VK_NULL_HANDLE;
  VkResult r = vkCreateBuffer(ctx_.device, &bci, nullptr, &buf);
  if (r != VK_SUCCESS) return Status::OOM(fmt_err("vkCreateBuffer", r));

  VkMemoryRequirements req{};
  vkGetBufferMemoryRequirements(ctx_.device, buf, &req);
  // L1:G4「全仓零裸分配」—— 读回缓冲从分页分配器要一块 HOST_VISIBLE 专用页
  // (VkBuffer 与 VkImage 一样只能整块绑定,所以走专用页而非桶内子块)。
  std::uint32_t readback_page = 0xFFFFFFFFu;
  void* mapped = nullptr;
  if (ctx_.allocator == nullptr) {
    vkDestroyBuffer(ctx_.device, buf, nullptr);
    return Status::InitFailed("readback: 后端分配器未接入(L1 之后不允许裸分配)");
  }
  {
    VulkanPagingAllocator::ImagePageRequest page_req;
    page_req.size = req.size;
    page_req.alignment = req.alignment;
    page_req.memory_type_bits = req.memoryTypeBits;
    page_req.device_local = false;  // HOST_VISIBLE|COHERENT,CPU 可读
    page_req.name = "readback.color";  // 【t52 t19】进 VMA stats JSON 的可读名
    // 【t52 t20】用途:读回缓冲 —— **真需要 CPU 访问**(CPU 要读像素)。
    // 注意:读写模式是"GPU 写、CPU 读",规范上应优先 HOST_CACHED 而不是 HOST_COHERENT。
    // 本设备 Type1 = DEVICE_LOCAL|HOST_VISIBLE|HOST_CACHED 正好对应,见改造③。
    page_req.purpose = "readback";
    page_req.needs_cpu_access = true;
    auto page = ctx_.allocator->allocate_image_page(page_req);
    if (!page.ok()) {
      vkDestroyBuffer(ctx_.device, buf, nullptr);
      return Status::OOM("readback: " + page.message());
    }
    readback_page = page.value().page_id;
    Status bind = ctx_.allocator->bind_buffer_page(readback_page,
                                                   reinterpret_cast<std::uintptr_t>(buf));
    if (!bind.ok()) {
      ctx_.allocator->release_image_page(readback_page);
      vkDestroyBuffer(ctx_.device, buf, nullptr);
      return Status::InitFailed("readback: " + bind.message);
    }
    mapped = ctx_.allocator->image_page_mapped_ptr(readback_page);
  }

  // 从这里起,任何失败都必须同时释放 buf 与 readback_page。
  auto cleanup_buffer = [&]() {
    vkDestroyBuffer(ctx_.device, buf, nullptr);
    if (readback_page != 0xFFFFFFFFu) ctx_.allocator->release_image_page(readback_page);
  };

  // 一次性命令:布局转换 → copy → 回 HOST
  VkCommandBufferAllocateInfo cai{};
  cai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
  cai.commandPool = ctx_.cmd_pool;
  cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
  cai.commandBufferCount = 1;
  VkCommandBuffer cmd = VK_NULL_HANDLE;
  if (vkAllocateCommandBuffers(ctx_.device, &cai, &cmd) != VK_SUCCESS || cmd == VK_NULL_HANDLE) {
    cleanup_buffer();
    return Status::InitFailed("readback: vkAllocateCommandBuffers 失败");
  }
  VkCommandBufferBeginInfo bi{};
  bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
  bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
  if (vkBeginCommandBuffer(cmd, &bi) != VK_SUCCESS) {
    vkFreeCommandBuffers(ctx_.device, ctx_.cmd_pool, 1, &cmd);
    cleanup_buffer();
    return Status::InitFailed("readback: vkBeginCommandBuffer 失败");
  }

  VkImageMemoryBarrier to_dst{};
  to_dst.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
  to_dst.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
  to_dst.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
  to_dst.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  to_dst.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  to_dst.image = src_image;
  to_dst.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
  to_dst.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
  to_dst.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
  vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                       VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &to_dst);

  VkBufferImageCopy region{};
  region.bufferOffset = 0;
  region.bufferRowLength = 0;
  region.bufferImageHeight = 0;
  region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
  region.imageExtent = {desc_.extent.width, desc_.extent.height, 1};
  vkCmdCopyImageToBuffer(cmd, src_image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, buf, 1, &region);

  VkImageMemoryBarrier back{};
  back.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
  back.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
  back.newLayout = VK_IMAGE_LAYOUT_GENERAL;
  back.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  back.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  back.image = src_image;
  back.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
  back.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
  // dstAccessMask 里有 SHADER_READ(采样阶段可见)与 COLOR_ATTACHMENT_READ(继续当附件),
  // 因此 dstStageMask 必须**同时**覆盖 FRAGMENT_SHADER 与 COLOR_ATTACHMENT_OUTPUT。
  // 只写其一会被校验层拒:
  //   VUID-vkCmdPipelineBarrier-pImageMemoryBarriers-02820
  //   (dstAccessMask SHADER_READ 不被 COLOR_ATTACHMENT_OUTPUT 阶段支持)
  // 这类错的后果不是崩溃而是**同步失效**:下一帧读这张图时没有正确的可见性保证。
  back.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_READ_BIT;
  vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                       VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT |
                           VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                       0, 0, nullptr, 0, nullptr, 1, &back);
  r = vkEndCommandBuffer(cmd);
  if (r == VK_SUCCESS) {
    // 【2026-11-11】原来是 vkQueueSubmit(…, VK_NULL_HANDLE) + vkQueueWaitIdle:
    // 一个 queue 级全停,连别的在飞帧也一起停住。
    // 现在改成"提交并**定向等待这一次提交**":有设备同步核心时借用它的槽位 fence,
    // 没有时用临时 fence —— 两种都不碰设备/队列级别的全局停止。
    Status sub = submit_and_wait_directed(ctx_, cmd, 1'000'000'000ull);
    // 这条路径的 cmd 是**临时**分配的(不是同步核心的持久命令缓冲),用完即还。
    vkFreeCommandBuffers(ctx_.device, ctx_.cmd_pool, 1, &cmd);
    if (!sub.ok()) {
      cleanup_buffer();
      return Status::InitFailed("readback 提交: " + sub.message);
    }
  } else {
    vkFreeCommandBuffers(ctx_.device, ctx_.cmd_pool, 1, &cmd);
    cleanup_buffer();
    return Status::InitFailed(fmt_err("readback 提交", r));
  }

  // Host 页 MAPPED 常驻(spec §6.2-7):无需 vkMapMemory,直接读指针。
  //
  // 【2026-11-14 修正：这里**不能**翻行】
  //
  // 旧版本在这里逐行翻转，理由是「vkCmdCopyImageToBuffer 的区域 origin 在图像
  // 左下角，产出第 0 行是图像底部行」。**这个前提是错的**：Vulkan 的图像坐标系
  // origin 在**左上角**（与 D3D/Metal 一致，只有 OpenGL 才在左下角），
  // vkCmdCopyImageToBuffer 复制出的第 0 行就是图像的**顶部行**，与
  // IRenderTarget::readback_rgba8 的"行序自左上角"契约本来就一致。
  //
  // 后果是真 bug：L3 的 make_perspective 已经把"世界 +y 向上"翻成"NDC +y 向下"
  // （见 primitives/types.cpp 的 Y 轴约定），再多翻这一次等于**翻转两次**，
  // 画面上下颠倒。实测证据：StackRender 单格立方体在 CPU 侧复算的中心是
  // (160, 137)，GPU 读回却在 (159, 102) —— 而 240-137 = 103，正是上下颠倒。
  // 这类错不报任何 vk-ERROR，只有像素断言能抓。
  Status out_status = Status::Ok_();
  if (mapped != nullptr) {
    const std::size_t row = static_cast<std::size_t>(desc_.extent.width) * 4u;
    const std::size_t rows = desc_.extent.height;
    std::memcpy(out, mapped, row * rows);
  } else {
    out_status = Status::InitFailed("readback: 读回页未建立 CPU 映射");
  }
  cleanup_buffer();
  return out_status;
}

}  // namespace magicblocks::backend
