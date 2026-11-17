// MagicBlocks —— Vulkan 后端:L1 立方体贴图(R1 扩展,整块图像页)
//
// 与 VulkanTexture 同源(ruling 2:R1 的内存一律来自分页分配器),差别在"形状":
//
//   **一张 6 层 VkImage + 一整块图像页 + 一个 VIEW_TYPE_CUBE 视图。**
//
// 为什么走**图像页**(allocate_image_page)而不是 Texture 桶的桶内子分配:
//   第一版用 `allocate(MemoryKind::Texture, 24 MiB)` 给 1024²×6 面的立方体要内存,
//   被 "单资源超过整页 8 MiB" 拦下 —— 那条限制针对的是**桶内子分配**
//   (多个小资源共用一页的 Texture/Vertex/Index 桶)。
//   立方体贴图和 L0 的离屏附件是同一类东西:**整块图像**,它的内存本来就该
//   按 `VkMemoryRequirements` 要一整页(见 vulkan_target.cpp 的离屏附件,
//   走的正是 allocate_image_page + bind_image_page)。
//   C7 的原文是"不裸调 vkAllocateMemory / vmaAllocateMemory",不是
//   "所有资源都必须塞进 8 MiB 的 Host 页";而硬件上的 cube 视图又要求六层
//   在**同一张 image** 里(六张单层图拼不成 cube 视图)——
//   所以"分页到六张图"在这条硬件约束下不成立,正确的形态就是整块图像页。
//
// 内存账(1024² RGBA8):6 × 4 MiB = 24 MiB = 一张图像页。
//
// 内存类型(t44 修正):图像页是 **DEVICE_LOCAL**,不是 HostVisible。
//   原先写 `req.device_local = false`(理由"纹理一律 HostVisible")在 NVIDIA 上
//   永远分配不出来:6 层 RGBA8 图的 memoryTypeBits=0x3 只接受 type0(flags=0x0)
//   与 type1(flags=0x1),而 HOST_VISIBLE 分支要求 HOST_VISIBLE|HOST_COHERENT,
//   两者交集为空 → VMA 的 FindMemoryTypeIndex 候选集为空 → VK_ERROR_FEATURE_NOT_PRESENT。
//   VulkanTexture 之所以躲过这条死路,是因为它走桶内子分配、桶页用
//   memoryTypeBits=0xFFFFFFFF,从不拿图像自己的 bits 去约束 VMA。
//
// 上传:upload_face 把单面像素写进 **Staging 桶**的一块 CPU 可写缓冲;
//   flush() 为每个待上传面建一张临时 VkBuffer 绑到该块,用一次
//   vkCmdCopyBufferToImage(每面一个区域)+ 一次整图布局转换
//   (UNDEFINED/READ_ONLY → TRANSFER_DST → SHADER_READ_ONLY)把像素搬进图像,
//   随后立刻销毁临时缓冲并退回暂存块。
//
// 没有 readback / mip / samples / 其它用途:这些在公共接口里根本不存在,
// 所以这里也不需要任何"不支持"分支(能力边界是结构性的)。
#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "backend/vulkan/vk_common.h"
#include "backend/vulkan/vulkan_allocator.h"
#include "backend/vulkan/vulkan_target.h"
#include "magicblocks/resources/texture.h"

namespace magicblocks::backend {

using resources::CubeFace;
using resources::CubeMapDesc;
using resources::ICubeMap;
using resources::ResourceId;

class VulkanCubeMap final : public ICubeMap {
 public:
  // 纯软件态:只建映射存储,不建 VkImage(单测在没有设备的机器上也能验校验逻辑)。
  VulkanCubeMap(resources::IMemoryAllocator* allocator, const CubeMapDesc& desc);
  // 设备态:额外建 6 层 VkImage + cube 视图,并整块绑定到一张图像页。
  VulkanCubeMap(const VulkanContext& ctx, resources::IMemoryAllocator* allocator,
                const CubeMapDesc& desc);

  ~VulkanCubeMap() override;

  VulkanCubeMap(const VulkanCubeMap&) = delete;
  VulkanCubeMap& operator=(const VulkanCubeMap&) = delete;

  // 两段式创建:构造只存参数,init() 返回具体错误(非法描述 → Invalid/Unsupported)。
  device::Status init();

  // ------------------------------------------------------------ ICubeMap(R1)
  // 立方体的句柄:用 kSamplerPage 之外的保留页号表达"整块图像资源",id 是槽位号。
  ResourceId id() const override { return id_; }
  const CubeMapDesc& desc() const override { return desc_; }
  u64 face_size() const override { return face_bytes_; }
  device::Status upload_face(CubeFace face, const void* data, u64 size_bytes) override;
  device::Status flush() override;
  bool face_uploaded(CubeFace face) const override;

  // ------------------------------------------------------------ 后端查询(单测/提交器用)
  bool has_vk_image() const { return vk_image_ != VK_NULL_HANDLE; }
  VkImageView vk_view() const { return vk_view_; }
  VkFormat vk_format() const { return vk_format_; }
  // 整图占用的图像页(0 个或多个;一个 24 MiB 的立方体 = 1 页)。
  u32 image_page_id() const { return image_page_; }
  // 整图字节数(六面合计,= VkMemoryRequirements::size 的上界)。
  u64 total_bytes() const { return face_bytes_ * resources::kCubeFaceCount; }
  // 待提交的面数(flush 之后归零)。
  u32 pending_face_count() const { return static_cast<u32>(pending_.size()); }
  // 最近一次 flush 失败原因(空 = 成功)。
  const std::string& flush_error() const { return flush_error_; }

 private:
  struct PendingFace {
    CubeFace face = CubeFace::PositiveX;
  };

  device::Status allocate_storage();
  device::Status create_image_object();

  VulkanContext ctx_{};
  bool has_ctx_ = false;
  resources::IMemoryAllocator* allocator_ = nullptr;

  CubeMapDesc desc_{};
  ResourceId id_{};
  u32 image_page_ = ResourceId::kInvalidPage;
  // 软件态下的映射存储(设备态用图像页的常驻映射)。
  std::vector<std::uint8_t> software_storage_;
  std::uint8_t* mapped_ = nullptr;
  u64 face_bytes_ = 0;

  VkFormat vk_format_ = VK_FORMAT_UNDEFINED;
  VkImage vk_image_ = VK_NULL_HANDLE;
  VkImageView vk_view_ = VK_NULL_HANDLE;

  bool face_dirty_[resources::kCubeFaceCount] = {false, false, false, false, false, false};
  std::vector<PendingFace> pending_;
  // 设备态暂存:**单块**可复用 Scratch(Staging 桶,CPU 可写)。
  // 图像页是 DEVICE_LOCAL、CPU 不可写,像素先落到这里再由 flush() 拷进图像。
  // 只保留一块 —— 暂存占用恒为"一面",与立方体总面数无关(1024² 时一面 4 MiB,
  // 六面各一块会让 8 MiB 的 Host 页装不下,逼调用方预留 4 张 Staging 页)。
  ResourceId scratch_{};
  std::uint8_t* scratch_mapped_ = nullptr;
  CubeFace scratch_face_ = CubeFace::PositiveX;
  bool scratch_dirty_ = false;
  // flush 是否成功跑过至少一次(决定后续 flush 的 oldLayout)。
  bool flushed_once_ = false;
  std::string flush_error_;
};

}  // namespace magicblocks::backend
