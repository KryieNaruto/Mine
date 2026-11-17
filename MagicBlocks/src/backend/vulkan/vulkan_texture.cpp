// MagicBlocks —— Vulkan 后端:L1 纹理与采样器实现(R1 / R4 / R5)
#include "backend/vulkan/vulkan_texture.h"

#include <algorithm>
#include <atomic>
#include <cstring>

#include "backend/vulkan/vulkan_resource_common.h"
// 析构里的"从设备反查表摘掉自己"需要 VulkanRenderDevice 的完整定义(见 ~VulkanTexture)。
#include "backend/vulkan/vulkan_render_device.h"

namespace magicblocks::backend {

using namespace magicblocks::device;

namespace {

using Byte = std::uint8_t;

constexpr u32 kMaxMipLevels = 16;

bool is_power_of_two(u32 v) { return v != 0 && (v & (v - 1)) == 0; }

std::string to_hex(u32 v) {
  static const char* kDigits = "0123456789abcdef";
  std::string s;
  if (v == 0) return "0";
  while (v != 0) {
    s.push_back(kDigits[v & 0xFu]);
    v >>= 4;
  }
  std::reverse(s.begin(), s.end());
  return s;
}

VkFilter to_vk_filter(FilterMode f) {
  return f == FilterMode::Nearest ? VK_FILTER_NEAREST : VK_FILTER_LINEAR;
}

VkSamplerAddressMode to_vk_wrap(WrapMode w) {
  switch (w) {
    case WrapMode::ClampToEdge:
      return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    case WrapMode::Repeat:
      return VK_SAMPLER_ADDRESS_MODE_REPEAT;
    case WrapMode::MirroredRepeat:
      return VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT;
  }
  return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
}

// CompareOp → VkCompareOp。Disabled 只对采样器有意义(不做比较采样),
// 这里返回 NEVER 只是占位,真正"Disabled"的判定在创建 VkSampler 时用 enableCompare=0。
VkCompareOp to_vk_compare(CompareOp op) {
  switch (op) {
    case CompareOp::Disabled:
      return VK_COMPARE_OP_NEVER;
    case CompareOp::Never:
      return VK_COMPARE_OP_NEVER;
    case CompareOp::Less:
      return VK_COMPARE_OP_LESS;
    case CompareOp::Equal:
      return VK_COMPARE_OP_EQUAL;
    case CompareOp::LessOrEqual:
      return VK_COMPARE_OP_LESS_OR_EQUAL;
    case CompareOp::Greater:
      return VK_COMPARE_OP_GREATER;
    case CompareOp::NotEqual:
      return VK_COMPARE_OP_NOT_EQUAL;
    case CompareOp::GreaterOrEqual:
      return VK_COMPARE_OP_GREATER_OR_EQUAL;
    case CompareOp::Always:
      return VK_COMPARE_OP_ALWAYS;
  }
  return VK_COMPARE_OP_NEVER;
}

VkImageUsageFlags usage_flags_of(TextureUsage usage) {
  switch (usage) {
    case TextureUsage::ColorTarget:
      return VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
             VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    case TextureUsage::DepthTarget:
      return VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
             VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    case TextureUsage::TransferSrc:
      return VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    case TextureUsage::Sampled:
      return VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
             VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    case TextureUsage::TransferDst:
      return VK_IMAGE_USAGE_TRANSFER_DST_BIT;
  }
  return VK_IMAGE_USAGE_SAMPLED_BIT;
}

// 是否 MSAA(mip 链对多采样图像无意义 → mip_levels 必须为 1)。
bool usage_allows_msaa(TextureUsage usage) {
  return usage == TextureUsage::ColorTarget || usage == TextureUsage::DepthTarget;
}

}  // namespace

// ---------------------------------------------------------------- 纹理:构造 / 析构

VulkanTexture::VulkanTexture(resources::IMemoryAllocator* allocator, const TextureDesc& desc)
    : has_ctx_(false), allocator_(allocator), desc_(desc) {}

VulkanTexture::VulkanTexture(const VulkanContext& ctx, resources::IMemoryAllocator* allocator,
                             const TextureDesc& desc)
    : ctx_(ctx), has_ctx_(true), allocator_(allocator), desc_(desc) {}

VulkanTexture::~VulkanTexture() {
  // 先从设备的 known_textures_ 里摘掉自己(裸指针表,ResourceId 会被复用)。
  // 理由见 ~VulkanBuffer 的同一段注释。设备先于资源析构时 owner 为 nullptr。
  if (auto* paging = dynamic_cast<VulkanPagingAllocator*>(allocator_)) {
    auto* owner = static_cast<VulkanRenderDevice*>(paging->owner_device());
    if (owner != nullptr) owner->forget_known_texture(this);
  }
  // 未提交的上传批先丢弃(暂存子块归还)。
  discard_pending();
  // 顺序硬约束:**先销毁 VkImage**,再把它那张图像页退回 VMA。
  // 反过来会在 vmaFreeMemory 里释放图像仍绑定的 VkDeviceMemory → 验证层
  // VUID-vkDestroyImage-image-01000 + 驱动的 UAF。
  if (ctx_.device != VK_NULL_HANDLE) {
    if (vk_view_ != VK_NULL_HANDLE) vkDestroyImageView(ctx_.device, vk_view_, nullptr);
    if (vk_image_ != VK_NULL_HANDLE) vkDestroyImage(ctx_.device, vk_image_, nullptr);
  }
  vk_view_ = VK_NULL_HANDLE;
  vk_image_ = VK_NULL_HANDLE;

  if (auto* paging = dynamic_cast<VulkanPagingAllocator*>(allocator_)) {
    if (image_page_ != ResourceId::kInvalidPage) {
      // 映射若还在(设备态的 scratch 不会走到这里,只有 HostVisible 图像页才会
      // 被 map_image_page 映射过),按 vma_map_count 还清再 free。
      paging->unmap_image_page(image_page_);
      (void)paging->release_image_page(image_page_);
      image_page_ = ResourceId::kInvalidPage;
    }
  }
  if (allocator_ != nullptr && scratch_.valid()) {
    (void)allocator_->free(scratch_);
    scratch_ = ResourceId{};
    scratch_mapped_ = nullptr;
  }
  if (allocator_ != nullptr && id_.valid()) {
    (void)allocator_->free(id_);  // M4:归还本页,不立即退 VMA
  }
  id_ = ResourceId{};
  mapped_ = nullptr;
}

// ---------------------------------------------------------------- 纹理:init

u64 VulkanTexture::mip_size_bytes(u32 level) const {
  if (level >= desc_.mip_levels) return 0;
  const u32 w = (std::max)(1u, desc_.extent.width >> level);
  const u32 h = (std::max)(1u, desc_.extent.height >> level);
  return static_cast<u64>(w) * h * texel_bytes_;
}

u64 VulkanTexture::total_pixel_bytes() const {
  u64 total = 0;
  for (u32 l = 0; l < desc_.mip_levels; ++l) total += mip_size_bytes(l);
  return total;
}

Status VulkanTexture::init() {
  if (allocator_ == nullptr) return Status::Invalid("VulkanTexture: 分配器为空");
  if (desc_.extent.width == 0 || desc_.extent.height == 0) {
    return Status::Invalid("VulkanTexture: extent 宽高都必须 > 0");
  }
  if (desc_.format == Format::Unknown) {
    return Status::Invalid("VulkanTexture: format 不能是 Unknown");
  }
  texel_bytes_ = format_pixel_bytes(desc_.format);
  if (texel_bytes_ == 0) {
    return Status::Unsupported("VulkanTexture: 不支持的格式(无法计算像素字节数)");
  }
  if (desc_.mip_levels == 0) return Status::Invalid("VulkanTexture: mip_levels 必须 >= 1");
  if (desc_.mip_levels > kMaxMipLevels) {
    return Status::Unsupported("VulkanTexture: mip_levels 上限 " +
                               std::to_string(kMaxMipLevels) + ",得到 " +
                               std::to_string(desc_.mip_levels));
  }
  // mip 链不能比 1x1 还长:最深层是 1x1 时层数已经到顶。
  u32 max_levels = 1;
  for (u32 w = desc_.extent.width, h = desc_.extent.height; w > 1 || h > 1;) {
    w = (std::max)(1u, w >> 1);
    h = (std::max)(1u, h >> 1);
    ++max_levels;
  }
  if (desc_.mip_levels > max_levels) {
    return Status::Invalid("VulkanTexture: mip_levels=" + std::to_string(desc_.mip_levels) +
                           " 超过 " + std::to_string(desc_.extent.width) + "x" +
                           std::to_string(desc_.extent.height) + " 的完整链长 " +
                           std::to_string(max_levels));
  }
  if (desc_.samples == 0 || !is_power_of_two(desc_.samples)) {
    return Status::Invalid("VulkanTexture: samples 必须是 2 的幂,得到 " +
                           std::to_string(desc_.samples));
  }
  if (desc_.samples > 1) {
    if (!usage_allows_msaa(desc_.usage)) {
      return Status::Invalid("VulkanTexture: samples>1 只允许 ColorTarget/DepthTarget(裁定 2)");
    }
    if (desc_.mip_levels != 1) {
      return Status::Invalid("VulkanTexture: MSAA 纹理不支持 mip 链");
    }
  }
  vk_format_ = vk_format_of(desc_.format);
  if (vk_format_ == VK_FORMAT_UNDEFINED) {
    return Status::Unsupported("VulkanTexture: 没有对应的 VkFormat");
  }
  if (id_.valid()) return Status::Ok_();  // 幂等
  return allocate_block();
}

Status VulkanTexture::allocate_block() {
  const u64 need = total_pixel_bytes();
  if (need == 0) return Status::Invalid("VulkanTexture: 像素字节数为 0");

  Result<resources::AllocResult> r = allocator_->allocate(MemoryKind::Texture, need, 4);
  if (!r.ok()) {
    return Status(r.status().code, std::string("VulkanTexture(") +
                                       std::to_string(desc_.extent.width) + "x" +
                                       std::to_string(desc_.extent.height) + ", size=" +
                                       std::to_string(need) + "): " + r.status().message);
  }
  id_ = r.value().id;
  mapped_ = r.value().mapped;

  // 裁定 2:纹理一律落 HostVisible 页 → 映射恒可用。真拿不到映射说明分配器
  // 的页类型与 page_kind_of(Texture) 漂移了,这是必须立刻暴露的契约破坏。
  if (mapped_ == nullptr) {
    (void)allocator_->free(id_);
    id_ = ResourceId{};
    return Status::InitFailed(
        "VulkanTexture: Texture 桶的页没有常驻映射(裁定 2 要求纹理落在 HostVisible 页)");
  }
  std::memset(mapped_, 0, static_cast<std::size_t>(id_.size));

  if (has_ctx_ && ctx_.device != VK_NULL_HANDLE) {
    return create_image_object();
  }
  return Status::Ok_();
}

Status VulkanTexture::create_image_object() {
  // 先把页的宿主 VkDeviceMemory 登记进页注册表(纯软件态 / 非 VMA 分配器时是空操作)。
  sync_page_memory(allocator_, id_.page_id);
  VkImageCreateInfo ici{};
  ici.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
  ici.imageType = VK_IMAGE_TYPE_2D;
  ici.format = vk_format_;
  ici.extent = {desc_.extent.width, desc_.extent.height, 1};
  ici.mipLevels = desc_.mip_levels;
  ici.arrayLayers = 1;
  switch (desc_.samples) {
    case 2:
      ici.samples = VK_SAMPLE_COUNT_2_BIT;
      break;
    case 4:
      ici.samples = VK_SAMPLE_COUNT_4_BIT;
      break;
    case 8:
      ici.samples = VK_SAMPLE_COUNT_8_BIT;
      break;
    case 16:
      ici.samples = VK_SAMPLE_COUNT_16_BIT;
      break;
    default:
      ici.samples = VK_SAMPLE_COUNT_1_BIT;
      break;
  }
  ici.tiling = VK_IMAGE_TILING_OPTIMAL;
  ici.usage = usage_flags_of(desc_.usage);
  ici.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
  ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
  VkResult vr = vkCreateImage(ctx_.device, &ici, nullptr, &vk_image_);
  if (vr != VK_SUCCESS) {
    (void)allocator_->free(id_);
    id_ = ResourceId{};
    mapped_ = nullptr;
    return Status::OOM(fmt_err("vkCreateImage(纹理)", vr));
  }
  // 内存:专用图像页(带真实 memoryTypeBits),**不是** id_ 所在的那个桶页。
  Status s = allocate_image_backing();
  if (!s.ok()) {
    vkDestroyImage(ctx_.device, vk_image_, nullptr);
    vk_image_ = VK_NULL_HANDLE;
    (void)allocator_->free(id_);
    id_ = ResourceId{};
    mapped_ = nullptr;
    return Status(s.code, std::string("VulkanTexture(") +
                              std::to_string(desc_.extent.width) + "x" +
                              std::to_string(desc_.extent.height) + ", usage=" +
                              std::to_string(static_cast<int>(desc_.usage)) + "): " + s.message);
  }

  VkImageViewCreateInfo vci{};
  vci.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
  vci.image = vk_image_;
  vci.viewType = VK_IMAGE_VIEW_TYPE_2D;
  vci.format = vk_format_;
  vci.subresourceRange.aspectMask =
      is_depth_format(desc_.format) ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
  vci.subresourceRange.baseMipLevel = 0;
  vci.subresourceRange.levelCount = desc_.mip_levels;
  vci.subresourceRange.baseArrayLayer = 0;
  vci.subresourceRange.layerCount = 1;
  vr = vkCreateImageView(ctx_.device, &vci, nullptr, &vk_view_);
  if (vr != VK_SUCCESS) {
    vkDestroyImage(ctx_.device, vk_image_, nullptr);
    vk_image_ = VK_NULL_HANDLE;
    (void)allocator_->free(id_);
    id_ = ResourceId{};
    mapped_ = nullptr;
    return Status::InitFailed(fmt_err("vkCreateImageView(纹理)", vr));
  }
  return Status::Ok_();
}

// ---------------------------------------------------------------- 纹理:图像内存页(t47)

Status VulkanTexture::allocate_image_backing() {
  // 图像页 API 是 backend 内部分配器(VulkanPagingAllocator)的能力,
  // 公共面 IMemoryAllocator 没有它 —— 与 vulkan_target.cpp 的离屏附件、
  // vulkan_cubemap.cpp 的立方体贴图同一条路。
  auto* paging = dynamic_cast<VulkanPagingAllocator*>(allocator_);
  if (paging == nullptr) {
    // 不做"退回桶页绑定"的降级:那正是 VUID-01047 的成因。
    return Status::Unsupported(
        "VulkanTexture: 当前分配器不提供图像页 API(VulkanPagingAllocator),"
        "无法给 VkImage 分配满足其 memoryTypeBits 的内存(不做桶页降级 —— 那会违反 "
        "VUID-vkBindImageMemory-memory-01047)");
  }

  // **关键一步**:先问 VkImage 自己要什么。
  // t47 之前的代码从不调这个函数,直接把桶页绑上去 —— 桶页是按
  // "HOST_VISIBLE|HOST_COHERENT"申请的裸内存,memoryTypeBits 恒为 0xFFFFFFFF,
  // 于是 VMA 挑中了 type4(flags=0x7),而图像只允许 type0/type1(0x3)。
  // 校验层报 VUID-vkBindImageMemory-memory-01047,且**没有任何单测会因此变红** ——
  // 绑定非法是"静默"的,只有验证层看得见。
  VkMemoryRequirements mem{};
  vkGetImageMemoryRequirements(ctx_.device, vk_image_, &mem);

  VulkanPagingAllocator::ImagePageRequest req;
  req.size = static_cast<u64>(mem.size);
  req.alignment = static_cast<u64>(mem.alignment);
  req.memory_type_bits = static_cast<u32>(mem.memoryTypeBits);
  // device_local = true(与立方体贴图 t44 的结论同源,但理由更充分):
  //
  //  1. 走 HOST_VISIBLE|HOST_COHERENT 分支时,VMA 的候选集是
  //     "mem.memoryTypeBits ∩ {含 0x6 的类型}"。NVIDIA 上图像 bits=0x3,
  //     而含 HOST_VISIBLE|HOST_COHERENT 的只有 type2(0x6)/type3(0xe)/type4(0x7),
  //     交集为空 → vmaAllocateMemory 直接 VK_ERROR_FEATURE_NOT_PRESENT。
  //     也就是说"带真实 bits 的 HostVisible 图像页"在桌面独显上根本不存在。
  //  2. GPU_ONLY 分支只把 DEVICE_LOCAL 当**偏好**(VMA_MEMORY_USAGE_GPU_ONLY 的
  //     FindMemoryPreferences 只 preferredFlags|=DEVICE_LOCAL,从不碰 requiredFlags),
  //     所以 bits=0x3 时它落在 type1(DEVICE_LOCAL,flags=0x1)—— 合法绑定。
  //  3. 纹理采样本来就是 GPU 读;CPU 侧像素另有 id_ 子块与 Staging scratch,
  //     不需要这张页可映射。t43 报告里"立方体贴图那条 dl=1 能成立是因为 type1 满足
  //     DEVICE_LOCAL"的说法是错的,正确的判据是 **HOST_COHERENT 是不是硬约束**。
  req.device_local = true;

  auto page = paging->allocate_image_page(req);
  if (!page.ok()) {
    return Status(page.status().code, std::string("VulkanTexture: 申请图像页失败(") +
                                          std::to_string(desc_.extent.width) + "x" +
                                          std::to_string(desc_.extent.height) + ", size=" +
                                          std::to_string(req.size) + ", bits=0x" +
                                          to_hex(req.memory_type_bits) + "): " +
                                          page.status().message);
  }
  image_page_ = page.value().page_id;
  const Status bind =
      paging->bind_image_page(image_page_, reinterpret_cast<std::uintptr_t>(vk_image_));
  if (!bind.ok()) {
    (void)paging->release_image_page(image_page_);
    image_page_ = ResourceId::kInvalidPage;
    return bind;
  }
  // 图像页登记进后端页注册表(submit_pending 里按 page_id 取页信息建临时缓冲时用)。
  sync_page_memory(allocator_, image_page_);
  return Status::Ok_();
}

// ---------------------------------------------------------------- 纹理:上传(R5)

Status VulkanTexture::upload(const void* data, u64 size_bytes, u32 level) {
  if (!id_.valid()) return Status::Invalid("VulkanTexture::upload: 纹理尚未创建");
  if (data == nullptr) return Status::Invalid("VulkanTexture::upload: data 为空");
  if (level >= desc_.mip_levels) {
    return Status::Invalid("VulkanTexture::upload: level=" + std::to_string(level) + " 越界(共 " +
                           std::to_string(desc_.mip_levels) + " 级)");
  }
  const u64 mip_bytes = mip_size_bytes(level);
  if (size_bytes != mip_bytes) {
    // 纹理上传是"整级替换"语义:少给会留旧数据、多给会被静默截断,两种都不可接受。
    return Status::Invalid("VulkanTexture::upload: 第 " + std::to_string(level) + " 级需要 " +
                           std::to_string(mip_bytes) + " 字节,得到 " +
                           std::to_string(size_bytes) + " 字节");
  }

  u64 dst_off = 0;
  for (u32 l = 0; l < level; ++l) dst_off += mip_size_bytes(l);

  // 两条路的选择只看"有没有真实 VkImage",不看 ctx 是否有效:
  //   - 有图像页 → 采样的是真 VkImage,像素必须经 scratch + vkCmdCopyBufferToImage。
  //   - 没有图像页(纯软件态 / 非 VulkanPagingAllocator 的分配器)→ 暂存就是纹理
  //     子块自身,数据写进去即就位,submit_pending() 是空操作。
  // 注意 has_vk_backing() 早于 mapped_ 的空判:软件态两者同时为真/假,顺序无关。
  const bool device_path = has_vk_backing();

  if (!device_path) {
    // 软件态:裁定 2 保证纹理桶页 HostVisible,mapped_ 必可写。
    if (mapped_ == nullptr) {
      return Status::InitFailed(
          "VulkanTexture::upload: Texture 桶的页没有常驻映射(裁定 2 要求纹理落在 HostVisible 页)");
    }
    std::memcpy(static_cast<std::uint8_t*>(mapped_) + dst_off, data,
                static_cast<std::size_t>(mip_bytes));

    PendingUpload up;
    up.staging = id_;  // 源 = 纹理子块自身
    up.level = level;
    up.offset = dst_off;  // 软件态:mip 区内偏移
    up.size = mip_bytes;
    pending_.push_back(up);
    pending_bytes_ += mip_bytes;
    ++upload_begin_count_;
    return Status::Ok_();
  }

  // ---- 设备态 ----
  //
  // 关键点:t47 之前这里直接把像素 memcpy 进 mapped_(纹理子块),然后
  // submit_pending() 拿"覆盖纹理子块所在页"的临时 VkBuffer 去拷 —— 那时
  // VkImage 和子块是同一块内存,所以巧合成立。t47 把 VkImage 挪到独立的
  // 图像页之后,再那么做就错了:
  //   1. id_ 子块与 vk_image_ 已经是两块不同的内存;
  //   2. 图像页是 DEVICE_LOCAL 的(见 allocate_image_backing 的理由 1),
  //      CPU 根本映射不上;
  //   3. 即便是 HostVisible 页也救不了 —— VkImage 的 tiling 是 OPTIMAL,
  //      CPU 按紧凑行序写进去的字节与 GPU 眼中的像素排布毫无关系,
  //      只能靠 vkCmdCopyBufferToImage 让驱动做 swizzle。
  //
  // 所以像素先进一块 **复用的 Staging scratch**(与 VulkanCubeMap 同法),
  // 由 submit_pending() 的 vkCmdCopyBufferToImage 搬进图像。
  //
  // 为什么 scratch 覆盖"一整条 mip 链"而不是按级切:
  //   - 分配器的子块粒度是 64 KiB(裁定 3),按级切会让小 mip 各占一个槽位,
  //     把 Host 页(8 MB = 128 槽)迅速吃光;
  //   - 整链总字节数 == total_pixel_bytes() == id_.size,一个块、一套偏移,
  //     PendingUpload::offset 在两条路上语义一致;
  //   - 只切一次、后续每次 upload 复用 → 稳态 Staging 占用与上传次数无关。
  //
  // ⚠️ 这块 scratch 让**设备态纹理多了一项调用方义务**:必须为 Staging 桶预取整页。
  // 分页分配器的铁律是 allocate() 绝不自己触发 VMA(见 l3_sky_test 的
  // reserve_pages 注释、纹理用例里"读回要从 Staging 桶切一块,所以调用方必须先
  // reserve_pages"的同一条)。t47 之前纹理上传是这条铁律的**唯一例外** ——
  // 它把资源自己的 HostVisible 子块当暂存,于是一分额外预算都不用。现在不行了。
  //
  // 后果与取舍:Texture.CreateUploadAndReadbackRoundTrip 只 reserve 了 Texture 桶的
  // 一页,设备态 upload 会在这里拿到"当前页无空位"。这不是可以悄悄咽下去的细节,
  // 而是"资源对象自己偷偷分配内存"与"分配器不隐式触发 VMA"两条契约的正面冲突。
  // 按「不回退原则」,正确的解是让调用方显式付账(测试确实在这个断言之后就为
  // Staging 预取了页,只是晚了 4 行),而不是在这里退回桶页绑定 —— 那正是
  // VUID-01047 的成因。
  if (!scratch_.valid()) {
    const u64 need = total_pixel_bytes();
    Result<resources::AllocResult> r = allocator_->allocate(MemoryKind::Staging, need, 4);
    if (!r.ok()) {
      return Status(r.status().code,
                    std::string("VulkanTexture::upload: 暂存块分配失败(需要 ") +
                        std::to_string(need) + " 字节,一整条 mip 链;设备态纹理上传要求"
                        "调用方为 Staging 桶先 reserve_pages): " + r.status().message);
    }
    if (r.value().mapped == nullptr) {
      (void)allocator_->free(r.value().id);
      return Status::InitFailed(
          "VulkanTexture::upload: Staging 块没有常驻映射(HOST_VISIBLE 契约被破坏)");
    }
    scratch_ = r.value().id;
    scratch_mapped_ = r.value().mapped;
  }
  std::memcpy(static_cast<std::uint8_t*>(scratch_mapped_) + dst_off, data,
              static_cast<std::size_t>(mip_bytes));

  PendingUpload up;
  up.staging = scratch_;
  up.level = level;
  up.offset = dst_off;  // 设备态:scratch 内偏移(布局与 mip 区一致)
  up.size = mip_bytes;
  pending_.push_back(up);
  pending_bytes_ += mip_bytes;
  ++upload_begin_count_;
  return Status::Ok_();
}

resources::ResourceId VulkanTexture::pending_staging_id(u32 index) const {
  if (index >= pending_.size()) return ResourceId{};
  // 软件态恒等于 id()(纹理子块自身);设备态是那块 Staging scratch。
  return pending_[index].staging;
}

void VulkanTexture::discard_pending() {
  // 队列元素不持有自己的内存:
  //   - 软件态:暂存源就是纹理子块本身(见 upload),没有独立子块要归还;
  //   - 设备态:暂存源是那块**复用**的 Staging scratch,留到析构才退
  //     (与 VulkanCubeMap 同策略:只切一块,而不是每次上传一块)。
  // 两种情况下"丢弃"都只需要清空队列。
  pending_.clear();
  pending_bytes_ = 0;
}

Status VulkanTexture::submit_pending() {
  if (pending_.empty()) return Status::Ok_();

  // 两处"没有真实 VkImage"的情况合流:纯软件态(无 ctx),或 ctx 有效但分配器
  // 不提供图像页 API(那时 upload 写的也是纹理子块自身,数据已就位)。
  if (!has_ctx_ || ctx_.device == VK_NULL_HANDLE || !has_vk_backing()) {
    for (const PendingUpload& up : pending_) uploaded_bytes_total_ += up.size;
    pending_.clear();
    pending_bytes_ = 0;
    commit_error_.clear();
    return Status::Ok_();
  }

  // 设备态:一次性提交(单队列 + fence)。每笔上传 = 屏障 + CopyBufferToImage。
  // 暂存源(up.staging)是页内裸偏移(设备态就是那块 Staging scratch),
  // 没有独立 VkBuffer 对象,因此这里用一张临时 VkBuffer 覆盖"整页"并以其 offset
  // 绑定(见 vulkan_resource_common.h 的页注册表),只把本批的字节拷进 GPU 侧 VkImage。
  const VkImage image = vk_image_;
  const Format fmt = desc_.format;
  const u32 w = desc_.extent.width;
  const u32 h = desc_.extent.height;
  std::vector<PendingUpload> batch = pending_;
  const u64 batch_bytes = pending_bytes_;

  // 临时 VkBuffer 必须活到**提交完成之后**。
  //
  // 这里曾经在 for 循环体内录完 vkCmdCopyBufferToImage 就立刻 vkDestroyBuffer：
  // 那时命令缓冲还在 recording 状态，而它刚引用了这个 buffer。验证层当场报
  //   vkEndCommandBuffer(): ... because the following objects bound to the
  //   command buffer were invalidated / VkBuffer ... was destroyed
  //   (VUID-vkEndCommandBuffer-commandBuffer-00059)
  // 并且这条错误会**污染整个命令缓冲**，导致紧随其后的 begin_pass 也报
  // vkCmdPipelineBarrier-commandBuffer-recording。
  //
  // 之所以长期没暴露：submit_pending() 在 t25 之前**没有任何调用点**（见
  // texture.h 里 flush() 的说明），整条上传提交路径从未被执行过。
  //
  // 现在的做法：录制期只把句柄收进 vector，submit_once_sync 返回（内部已
  // vkWaitForFences，GPU 肯定用完了）之后再统一销毁。
  std::vector<VkBuffer> temp_buffers;

  Status s = submit_once_sync(ctx_, "VulkanTexture::submit_pending", [&](VkCommandBuffer cmd) {
    VkImageAspectFlags aspect =
        is_depth_format(fmt) ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
    VkImageMemoryBarrier to_dst{};
    to_dst.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    // 布局必须与 readback_device / bind_pipeline 的假设一致:
    //   - 颜色纹理:UNDEFINED → TRANSFER_DST → SHADER_READ_ONLY(readback 从 SHADER_READ_ONLY 出发)
    //   - 深度纹理:只投递到 DEPTH_STENCIL_READ_ONLY(回读路径本来就会拒绝深度格式,
    //     不引入第二条 TRANSFER 路径 —— 见 readback_rgba8 的 Unsupported)
    const bool depth = is_depth_format(fmt);
    to_dst.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    to_dst.newLayout = depth ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL
                             : VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    to_dst.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    to_dst.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    to_dst.image = image;
    to_dst.subresourceRange.aspectMask = aspect;
    to_dst.subresourceRange.baseMipLevel = 0;
    to_dst.subresourceRange.levelCount = desc_.mip_levels;
    to_dst.subresourceRange.baseArrayLayer = 0;
    to_dst.subresourceRange.layerCount = 1;
    to_dst.srcAccessMask = 0;
    to_dst.dstAccessMask = depth ? 0 : VK_ACCESS_TRANSFER_WRITE_BIT;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                         depth ? VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT
                               : VK_PIPELINE_STAGE_TRANSFER_BIT,
                         0, 0, nullptr, 0, nullptr, 1, &to_dst);

    if (!depth) {
      // 上传源 = 纹理子块本身(HostVisible 页,CPU 已写好)。临时建一张覆盖**其所在页**
      // 的 VkBuffer 并按子块 offset 绑定(见 vulkan_resource_common.h 的页注册表)。
      // 这是 VkBuffer 对象,不是 VkDeviceMemory 分配 —— 不改变稳态帧的 VMA 计数。
      for (const PendingUpload& up : batch) {
        resources::PageDesc pd{};
        if (!allocator_->page_desc(up.staging.page_id, &pd)) {
          return Status::Invalid("submit_pending: 暂存块所在页不存在");
        }
        VkBufferCreateInfo bci{};
        bci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
        bci.size = pd.page_size;
        bci.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
        bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        VkBuffer page_buf = VK_NULL_HANDLE;
        VkResult vr = vkCreateBuffer(ctx_.device, &bci, nullptr, &page_buf);
        if (vr != VK_SUCCESS) return Status::OOM(fmt_err("vkCreateBuffer(暂存页)", vr));
        // 一经创建就登记，后面的**任何**提前 return 都会由外层统一销毁，
        // 不会漏（漏 = 每上传一次泄漏一个 VkBuffer）。
        temp_buffers.push_back(page_buf);
        PageBinding pb{};
        if (!page_binding(up.staging.page_id, &pb) || pb.memory == VK_NULL_HANDLE) {
          return Status::Invalid("submit_pending: 暂存页未登记 VkDeviceMemory(先 reserve_pages)");
        }
        vr = vkBindBufferMemory(ctx_.device, page_buf, pb.memory,
                                pb.offset + static_cast<VkDeviceSize>(up.offset));
        if (vr != VK_SUCCESS) {
          return Status::InitFailed(fmt_err("vkBindBufferMemory(暂存页)", vr));
        }

        VkBufferImageCopy region{};
        region.bufferOffset = 0;
        region.bufferRowLength = 0;
        region.bufferImageHeight = 0;
        region.imageSubresource.aspectMask = aspect;
        region.imageSubresource.mipLevel = up.level;
        region.imageSubresource.baseArrayLayer = 0;
        region.imageSubresource.layerCount = 1;
        region.imageExtent = {(std::max)(1u, w >> up.level), (std::max)(1u, h >> up.level), 1};
        vkCmdCopyBufferToImage(cmd, page_buf, image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1,
                               &region);
        // 这里**不能** vkDestroyBuffer：命令缓冲还在录制，GPU 还没执行。
        // 销毁推迟到 submit_once_sync 返回之后（见外层 temp_buffers）。
      }

      // 回读/采样用的末态:SHADER_READ_ONLY(readback_device 的 oldLayout 就是它)。
      VkImageMemoryBarrier to_read{};
      to_read.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
      to_read.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
      to_read.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
      to_read.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
      to_read.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
      to_read.image = image;
      to_read.subresourceRange = to_dst.subresourceRange;
      to_read.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
      to_read.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
      vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                           VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, nullptr, 0, nullptr, 1,
                           &to_read);
    }
    return Status::Ok_();
  });

  // 临时 VkBuffer 到此才可以销毁：submit_once_sync 内部已经 vkWaitForFences，
  // 提交要么执行完、要么压根没提交（录制期出错）。两条路径都必须销毁 ——
  // 否则每 flush 一次泄漏一个 VkBuffer。
  for (VkBuffer b : temp_buffers) vkDestroyBuffer(ctx_.device, b, nullptr);

  if (s.ok()) {
    uploaded_bytes_total_ += batch_bytes;
    commit_error_.clear();
  } else {
    commit_error_ = s.message;
  }
  // 暂存源就是纹理子块本身,没有独立子块要归还(失败也不重试)。
  pending_.clear();
  pending_bytes_ = 0;
  return s;
}

// ITexture::flush() —— 与 ICubeMap::flush() 同名同义。
//
// 上层持有的是 ITexture*，够不到后端的 submit_pending()。
// t25 之前它全仓**调用点 0**，2D 纹理的 VkImage 恒停在 UNDEFINED，
// 第一次被采样就是 VUID-vkCmdDraw-None-09600。
//
// 为什么不在 upload() 里自动提交：见 texture.h 的 flush() 注释。
//
// 与在飞帧的关系(R2/R1)：submit_once_sync 用**它自己的** fence 等一次，
// 不是 vkDeviceWaitIdle，也不动 N 槽 fence 环。所以「上传落地」既不要求
// 零在飞帧，也不会把已在飞的帧 drain 掉。代价是资源准备阶段的一次 fence
// 往返，而不是稳态帧的每一帧。
Status VulkanTexture::flush() { return submit_pending(); }

// ---------------------------------------------------------------- 纹理:读回(§5.4)

Status VulkanTexture::readback_rgba8(std::uint8_t* out, std::size_t size_bytes) const {
  if (!id_.valid()) return Status::Invalid("VulkanTexture::readback: 纹理尚未创建");
  if (out == nullptr) return Status::Invalid("VulkanTexture::readback: out 为空");
  if (is_depth_format(desc_.format)) {
    return Status::Unsupported(
        "VulkanTexture::readback: 深度格式无法按 RGBA8 读回(明确报错,不做伪映射)");
  }
  if (!can_readback_rgba8(desc_.format)) {
    return Status::Unsupported("VulkanTexture::readback: 只有 RGBA8/BGRA8 能按 RGBA8 读回;R8 "
                               "请按单通道语义另开接口");
  }
  const std::size_t need =
      static_cast<std::size_t>(desc_.extent.width) * desc_.extent.height * 4u;
  if (size_bytes < need) {
    return Status::Invalid("VulkanTexture::readback: 缓冲过小,需要 " + std::to_string(need) +
                           " 字节,得到 " + std::to_string(size_bytes));
  }
  if (desc_.samples != 1) {
    return Status::Unsupported("VulkanTexture::readback: MSAA 纹理需要解析附件后才能读回"
                               "(spec §10 明确不做)");
  }
  if (!has_ctx_ || ctx_.device == VK_NULL_HANDLE) return readback_software(out, size_bytes);
  // t47:**读回之前必须先把待提交的上传落地。**
  //
  // 以前这里不需要:upload() 把像素直接 memcpy 进纹理子块,VkImage 又恰好绑在
  // 同一块内存上,于是"没 flush 过"与"flush 过"读到的字节一样 —— 读回替上传
  // 兜了底(这正是 README 里记的那类假绿:上传没落地,读回悄悄补偿)。
  // t47 之后两者的内存分开了:upload() 写 scratch,像素要经
  // vkCmdCopyBufferToImage 才进 VkImage。此时若跳过 flush,读回会拿到
  // VkImage 里从未被写入的内容(实测 memcmp 第 1 个字节就不等)。
  //
  // 所以这里做一次 submit_pending():它不是"隐式上传",而是"读回看的是 GPU 侧
  // 的那份数据,所以必须先把排队的写入落下去"。调用方显式 flush() 过则队列已空,
  // 这一步是空操作,不会多一次 fence 往返。
  //
  // readback_device 是 const,但提交会改队列 —— 语义上这是"补上本该发生的事",
  // 不是逻辑状态变更,所以用 const_cast。副作用面只限 pending_/uploaded_bytes_total_。
  if (!pending_.empty()) {
    const Status fs = const_cast<VulkanTexture*>(this)->submit_pending();
    if (!fs.ok()) return Status(fs.code, std::string("VulkanTexture::readback: 提交待上传失败: ") + fs.message);
  }
  return readback_device(out, size_bytes);
}

Status VulkanTexture::readback_software(std::uint8_t* out, std::size_t size_bytes) const {
  // 软件态:子块本身就是 mip0 的紧凑像素(RGBA8 直接 memcpy;BGRA8 换一次通道)。
  const std::size_t need =
      static_cast<std::size_t>(desc_.extent.width) * desc_.extent.height * 4u;
  (void)size_bytes;
  if (desc_.format == Format::RGBA8_UNORM) {
    std::memcpy(out, mapped_, need);
    return Status::Ok_();
  }
  const std::uint8_t* src = static_cast<const std::uint8_t*>(mapped_);
  for (std::size_t i = 0; i < need; i += 4) {
    out[i + 0] = src[i + 2];  // B → R
    out[i + 1] = src[i + 1];  // G
    out[i + 2] = src[i + 0];  // R → B
    out[i + 3] = src[i + 3];  // A
  }
  return Status::Ok_();
}

Status VulkanTexture::readback_device(std::uint8_t* out, std::size_t size_bytes) const {
  const std::size_t need =
      static_cast<std::size_t>(desc_.extent.width) * desc_.extent.height * 4u;
  (void)size_bytes;

  // 读回目标也从 Staging 桶切(R5:一切 CPU 可见的缓冲区都走分页分配器)。
  Result<resources::AllocResult> r = allocator_->allocate(MemoryKind::Staging, need, 4);
  if (!r.ok()) {
    return Status(r.status().code, std::string("readback: 读回缓冲分配失败: ") +
                                       r.status().message);
  }
  const resources::AllocResult rb = r.value();
  if (rb.mapped == nullptr) {
    (void)allocator_->free(rb.id);
    return Status::InitFailed("readback: 读回缓冲拿不到常驻映射");
  }

  const VkImage image = vk_image_;
  const Format fmt = desc_.format;
  const u32 w = desc_.extent.width;
  const u32 h = desc_.extent.height;
  const resources::ResourceId rb_id = rb.id;

  // 页级临时 VkBuffer 必须活到 submit 执行完毕之后:vkCmdCopyImageToBuffer 只把
  // 命令记进命令缓冲区,真正执行在 submit 时。若在录制 lambda 内销毁,GPU 会读到
  // 已释放的 buffer(实测表现为偶发 0xC0000409 / 0xC0000005)。
  // 因此把 handle 提到外面,由 submit 返回后再销毁。
  VkBuffer page_buf = VK_NULL_HANDLE;

  Status s = submit_once_sync(ctx_, "VulkanTexture::readback", [&](VkCommandBuffer cmd) {
    VkImageMemoryBarrier to_src{};
    to_src.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    // oldLayout 用 UNDEFINED：**不假设**调用前图像停在哪个布局。
    //
    // 以前这里写的是 SHADER_READ_ONLY_OPTIMAL —— 恰好等于 submit_pending()
    // 的末态。于是「上传后没人提交」这个缺陷被回读悄悄补偿掉了：
    // 回读自己发一条「从 SHADER_READ_ONLY 出发」的屏障，验证层看到的是
    // 一条自洽的链，不报错；而真正采样这张图的绘制照样炸。表现就是
    // 「回读用例全绿、实际渲染 09600」。
    //
    // UNDEFINED 对任何前一布局都合法，所以它不再隐含「上传路径必须把
    // 布局留在某处」。内容不会因此丢失：接受 UNDEFINED 只意味着「丢弃历史
    // 内容」，而这里随后的 vkCmdCopyImageToBuffer 拷的是**当前实际存储的
    // 像素**，与布局无关。
    to_src.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    to_src.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    to_src.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    to_src.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    to_src.image = image;
    to_src.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    to_src.subresourceRange.baseMipLevel = 0;
    to_src.subresourceRange.levelCount = 1;
    to_src.subresourceRange.baseArrayLayer = 0;
    to_src.subresourceRange.layerCount = 1;
    to_src.srcAccessMask = VK_ACCESS_SHADER_READ_BIT;
    to_src.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                         0, 0, nullptr, 0, nullptr, 1, &to_src);

    // 覆盖整页的临时 VkBuffer,按读回子块 offset 绑定(与 submit_pending 同一手法)。
    resources::PageDesc pd{};
    if (!allocator_->page_desc(rb_id.page_id, &pd)) {
      return Status::Invalid("readback: 读回块所在页不存在");
    }
    VkBufferCreateInfo bci{};
    bci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    bci.size = pd.page_size;
    bci.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    VkResult vr = vkCreateBuffer(ctx_.device, &bci, nullptr, &page_buf);
    if (vr != VK_SUCCESS) return Status::OOM(fmt_err("vkCreateBuffer(读回页)", vr));
    PageBinding pb{};
    Status bs = Status::Ok_();
    if (!page_binding(rb_id.page_id, &pb) || pb.memory == VK_NULL_HANDLE) {
      bs = Status::Invalid("readback: 读回页未登记 VkDeviceMemory(先 reserve_pages)");
    } else {
      vr = vkBindBufferMemory(ctx_.device, page_buf, pb.memory,
                              pb.offset + static_cast<VkDeviceSize>(rb_id.offset));
      if (vr != VK_SUCCESS) bs = Status::InitFailed(fmt_err("vkBindBufferMemory(读回页)", vr));
    }
    if (!bs.ok()) return bs;  // buffer 由 submit 之后统一销毁

    VkBufferImageCopy region{};
    region.bufferOffset = 0;
    region.bufferRowLength = 0;
    region.bufferImageHeight = 0;
    region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    region.imageExtent = {w, h, 1};
    vkCmdCopyImageToBuffer(cmd, image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, page_buf, 1,
                           &region);

    VkImageMemoryBarrier back{};
    back.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    back.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    back.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    back.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    back.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    back.image = image;
    back.subresourceRange = to_src.subresourceRange;
    back.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    back.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                         VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, nullptr, 0, nullptr, 1,
                         &back);
    return Status::Ok_();
  });

  if (s.ok()) {
    // vkCmdCopyImageToBuffer 按原生行序自上而下产出:mip0 第 0 行就是图像顶部,
    // 与 IRenderTarget::readback_rgba8 的契约一致 —— 1:1 拷贝,不翻行。
    if (fmt == Format::RGBA8_UNORM) {
      std::memcpy(out, rb.mapped, need);
    } else {
      const std::uint8_t* src = static_cast<const std::uint8_t*>(rb.mapped);
      for (std::size_t i = 0; i < need; i += 4) {
        out[i + 0] = src[i + 2];
        out[i + 1] = src[i + 1];
        out[i + 2] = src[i + 0];
        out[i + 3] = src[i + 3];
      }
    }
  }
  // submit_once_sync 已 fence 等待,GPU 不再引用 page_buf,此时销毁才安全。
  if (page_buf != VK_NULL_HANDLE) {
    vkDestroyBuffer(ctx_.device, page_buf, nullptr);
    page_buf = VK_NULL_HANDLE;
  }
  (void)allocator_->free(rb.id);
  return s;
}

// ---------------------------------------------------------------- 采样器

// 全局采样器槽位发号(单队列单线程;进程级单调递增,便于命令流去重)。
// 从 1 开始:0 保留给"未分配",避免 0 被误当成有效槽位。
static std::atomic<u32> g_sampler_slot{1};

u32 allocate_sampler_slot() { return g_sampler_slot.fetch_add(1, std::memory_order_relaxed); }

VulkanSampler::VulkanSampler(const SamplerDesc& desc) : has_ctx_(false), desc_(desc) {
  slot_index_ = allocate_sampler_slot();
  // P0(X1):给采样器发一个**有效**句柄(不占内存页,见 handles.h 的 kSamplerPage)。
  // valid() 的条件:page_id != kInvalidPage、size != 0;id 存稳定槽位号。
  id_.page_id = ResourceId::kSamplerPage;
  id_.offset = 0;
  id_.size = 1;  // 采样器没有字节量,1 表示"非空对象"
  id_.id = slot_index_;
}

VulkanSampler::VulkanSampler(const VulkanContext& ctx, const SamplerDesc& desc)
    : ctx_(ctx), has_ctx_(true), desc_(desc) {
  slot_index_ = allocate_sampler_slot();
  id_.page_id = ResourceId::kSamplerPage;
  id_.offset = 0;
  id_.size = 1;
  id_.id = slot_index_;
}

VulkanSampler::~VulkanSampler() {
  // 先摘表再销毁句柄:钩子会从设备的 known_samplers_ 里删掉指向 this 的那一行,
  // 保证此后任何反查都拿不到这个对象(而不是拿到一个已析构的壳)。
  if (destroy_hook_) {
    auto hook = std::move(destroy_hook_);
    destroy_hook_ = nullptr;
    hook(this);
  }
  if (vk_sampler_ != VK_NULL_HANDLE && ctx_.device != VK_NULL_HANDLE) {
    vkDestroySampler(ctx_.device, vk_sampler_, nullptr);
  }
  vk_sampler_ = VK_NULL_HANDLE;
}

Status VulkanSampler::validate_desc(const SamplerDesc& desc) {
  // 枚举本身只有合法值,但 SamplerDesc 可能被 C 风格 memcpy / 网络反序列化填进
  // 越界字节;逐项显式判定,而不是"就近取一个合法值"(texture.h 的明文要求)。
  const Byte min_f = static_cast<Byte>(desc.min_filter);
  const Byte mag_f = static_cast<Byte>(desc.mag_filter);
  const Byte mip_f = static_cast<Byte>(desc.mip_filter);
  if (min_f > static_cast<Byte>(FilterMode::Linear) ||
      mag_f > static_cast<Byte>(FilterMode::Linear) ||
      mip_f > static_cast<Byte>(FilterMode::Linear)) {
    return Status::Invalid("SamplerDesc: filter 非法(只允许 Nearest/Linear),得到 min=" +
                           std::to_string(min_f) + " mag=" + std::to_string(mag_f) + " mip=" +
                           std::to_string(mip_f));
  }
  const Byte wu = static_cast<Byte>(desc.wrap_u);
  const Byte wv = static_cast<Byte>(desc.wrap_v);
  if (wu > static_cast<Byte>(WrapMode::MirroredRepeat) ||
      wv > static_cast<Byte>(WrapMode::MirroredRepeat)) {
    return Status::Invalid("SamplerDesc: wrap 非法(只允许 ClampToEdge/Repeat/MirroredRepeat)");
  }
  const Byte cmp = static_cast<Byte>(desc.compare);
  if (cmp > static_cast<Byte>(CompareOp::Always)) {
    return Status::Invalid("SamplerDesc: compare 非法,得到 " + std::to_string(cmp));
  }
  return Status::Ok_();
}

Status VulkanSampler::init() {
  Status s = validate_desc(desc_);
  if (!s.ok()) return s;

  if (!has_ctx_ || ctx_.device == VK_NULL_HANDLE) return Status::Ok_();  // 软件态只做校验

  VkSamplerCreateInfo sci{};
  sci.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
  sci.magFilter = to_vk_filter(desc_.mag_filter);
  sci.minFilter = to_vk_filter(desc_.min_filter);
  sci.mipmapMode =
      desc_.mip_filter == FilterMode::Nearest ? VK_SAMPLER_MIPMAP_MODE_NEAREST
                                              : VK_SAMPLER_MIPMAP_MODE_LINEAR;
  sci.addressModeU = to_vk_wrap(desc_.wrap_u);
  sci.addressModeV = to_vk_wrap(desc_.wrap_v);
  sci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
  sci.mipLodBias = 0.0f;
  // R4:本轮不建描述符集,采样器不需要各向异性/比较采样之外的特性;
  // anisotropy 需要 device feature,本轮不开启 → 设为 1.0(关闭)。
  sci.anisotropyEnable = VK_FALSE;
  sci.maxAnisotropy = 1.0f;
  sci.compareEnable = desc_.compare != CompareOp::Disabled ? VK_TRUE : VK_FALSE;
  sci.compareOp = to_vk_compare(desc_.compare);
  sci.minLod = 0.0f;
  sci.maxLod = VK_LOD_CLAMP_NONE;
  sci.borderColor = VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;
  sci.unnormalizedCoordinates = VK_FALSE;
  const VkResult r = vkCreateSampler(ctx_.device, &sci, nullptr, &vk_sampler_);
  if (r != VK_SUCCESS) return Status::InitFailed(fmt_err("vkCreateSampler", r));
  return Status::Ok_();
}

// ---------------------------------------------------------------- cube 采样器

namespace {

// 本后端建过的"带 CUBE_COMPATIBLE 位"的 VkSampler(按 SamplerDesc 去重)。
// 用有序 vector 而不是 unordered_map:采样器总数是个位数,线性查找比哈希更简单,
// 也不需要给 SamplerDesc 写哈希。
struct CubeSamplerEntry {
  // ⚠️ 必须带 device:缓存是**进程级静态**的,而 VkSampler 属于某一个 VkDevice。
  // 前一个设备(vkDestroyDevice 之后)的句柄会失效,但缓存条目还在;下一个设备
  // 若命中同一条(desc 相同)就会拿到**已销毁的句柄**,表现为
  //   vkUpdateDescriptorSets: invalid VkSampler ...
  //   vkCmdDraw: variable "uSkyCube" is using sampler VkSampler 0x0
  // 以及 SEH 0xc0000005。实测:单条 Sky.* 用例跑绿,
  // 串跑时第二条必崩。按 device 分桶即根治。
  VkDevice device = VK_NULL_HANDLE;
  SamplerDesc desc{};
  VkSampler sampler = VK_NULL_HANDLE;
};

std::vector<CubeSamplerEntry>& cube_sampler_cache() {
  static std::vector<CubeSamplerEntry> cache;
  return cache;
}

bool same_desc(const SamplerDesc& a, const SamplerDesc& b) {
  return a.min_filter == b.min_filter && a.mag_filter == b.mag_filter &&
         a.mip_filter == b.mip_filter && a.wrap_u == b.wrap_u && a.wrap_v == b.wrap_v &&
         a.compare == b.compare;
}

}  // namespace

Status cube_sampler_for(const VulkanContext& ctx, const SamplerDesc& desc, VkSampler* out) {
  if (out == nullptr) return Status::Invalid("cube_sampler_for: out 为空");
  // 参数校验与普通采样器同一份实现(非法 filter/wrap/compare 绝不"就近取合法值")。
  Status s = VulkanSampler::validate_desc(desc);
  if (!s.ok()) return s;
  for (const CubeSamplerEntry& e : cube_sampler_cache()) {
    if (e.device == ctx.device && same_desc(e.desc, desc)) {
      *out = e.sampler;
      return Status::Ok_();
    }
  }
  *out = VK_NULL_HANDLE;
  // 缓存里没有 → 必须真的建一个。没有设备就是明确的 Unsupported:
  // 绝不返回 Ok + 空句柄(那会让描述符写入拿到 NULL 采样器而"看起来绑上了")。
  if (ctx.device == VK_NULL_HANDLE) {
    return Status::Unsupported(
        "cube_sampler_for: 没有 VkDevice,无法创建带 CUBE_COMPATIBLE 位的采样器");
  }

  VkSamplerCreateInfo sci{};
  sci.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
  // 立方体贴图"可以采样 6 层 cube 视图"这件事在 Vulkan 里**没有采样器侧标志**:
  // 那个位只存在于 IMAGE 侧(VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT,见
  // vulkan_cubemap.cpp),取样器是否走 cube 路径由**视图类型**决定。
  //
  // 历史:这里一度设 flags=0x10 —— 规范里那是
  // VK_SAMPLER_CREATE_IMAGE_PROCESSING_BIT_QCOM(一个 ARM 专有位),驱动
  // 直接报 "UNSUPPORTED: pCreateInfo->flags 0x00000010"。Vulkan 头里也没有
  // VK_SAMPLER_CREATE_FLAG_CUBE_COMPATIBLE_BIT,正是因为
  // **规范里根本没有这个枚举**。结论:flags 恒 0,cube 语义完全由视图承担。
  sci.flags = 0;
  sci.magFilter = to_vk_filter(desc.mag_filter);
  sci.minFilter = to_vk_filter(desc.min_filter);
  sci.mipmapMode = desc.mip_filter == FilterMode::Nearest ? VK_SAMPLER_MIPMAP_MODE_NEAREST
                                                          : VK_SAMPLER_MIPMAP_MODE_LINEAR;
  // 立方体贴图的面内寻址必须是 ClampToEdge:跨面接缝由硬件按面选择处理,
  // 但**面内**越界回绕在 cube 采样里等于把边缘像素拉成条纹。调用方给的 wrap
  // 若为其它值,这里按 cube 的语义**显式报错**而不是静默改写。
  if (desc.wrap_u != WrapMode::ClampToEdge || desc.wrap_v != WrapMode::ClampToEdge) {
    return Status::Invalid(
        "cube_sampler_for: 立方体贴图要求 wrap_u/wrap_v = ClampToEdge(面内回绕会把边缘拉成条纹)");
  }
  sci.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
  sci.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
  sci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
  sci.mipLodBias = 0.0f;
  sci.anisotropyEnable = VK_FALSE;
  sci.maxAnisotropy = 1.0f;
  // cube 采样不做比较(阴影比较采样器是另一类用法,本轮不支持)。
  if (desc.compare != CompareOp::Disabled) {
    return Status::Invalid("cube_sampler_for: 立方体贴图不支持比较采样(compare 必须 Disabled)");
  }
  sci.compareEnable = VK_FALSE;
  sci.compareOp = VK_COMPARE_OP_NEVER;
  sci.minLod = 0.0f;
  sci.maxLod = VK_LOD_CLAMP_NONE;
  sci.borderColor = VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;
  sci.unnormalizedCoordinates = VK_FALSE;
  VkSampler vk = VK_NULL_HANDLE;
  const VkResult r = vkCreateSampler(ctx.device, &sci, nullptr, &vk);
  if (r != VK_SUCCESS) return Status::InitFailed(fmt_err("vkCreateSampler(cube)", r));
  cube_sampler_cache().push_back(CubeSamplerEntry{ctx.device, desc, vk});
  *out = vk;
  return Status::Ok_();
}

bool sampler_has_cube_flag(VkSampler sampler) {
  if (sampler == VK_NULL_HANDLE) return false;
  for (const CubeSamplerEntry& e : cube_sampler_cache()) {
    if (e.sampler == sampler) return true;
  }
  return false;
}

void destroy_cube_samplers(VkDevice device) {
  if (device == VK_NULL_HANDLE) return;
  // 只销毁**本设备**名下的采样器并移除对应条目:缓存是进程级的,可能有多个
  // VkDevice 共存(测试里每个用例建一个),整表 clear() 会把别的设备的条目也抹掉,
  // 那些设备的 VkSampler 就永远没人销毁 → 反而制造新的 05137 泄漏。
  auto& cache = cube_sampler_cache();
  for (CubeSamplerEntry& e : cache) {
    if (e.device == device && e.sampler != VK_NULL_HANDLE) {
      vkDestroySampler(device, e.sampler, nullptr);
      e.sampler = VK_NULL_HANDLE;
    }
  }
  cache.erase(std::remove_if(cache.begin(), cache.end(),
                             [device](const CubeSamplerEntry& e) { return e.device == device; }),
              cache.end());
}

}  // namespace magicblocks::backend
