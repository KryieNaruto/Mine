// MagicBlocks —— Vulkan 后端:render pass 形状、创建与共享缓存
//
// 本文件承载 create_pass 的**唯一**实现。它原先藏在 vulkan_device_frame.cpp 的
// 匿名命名空间里,只有提交期能用到 —— 于是管线创建期没法拿到"提交期会用的那张
// pass",图形管线只能在 renderPass = VK_NULL_HANDLE 下创建,而设备的
// dynamicRendering 没开,校验层直接判:
//   VUID-VkGraphicsPipelineCreateInfo-dynamicRendering-06576
//   "renderPass must not be VK_NULL_HANDLE"
//
// 把形状与创建逻辑提到本 TU 之后:
//   * 提交期(begin_pass)与管线创建期(VulkanShaderPipeline::init)走**同一个**
//     acquire(),拿到的是同一张 VkRenderPass —— 兼容性天然成立,不需要比对;
//   * 同形状只建一张,不会随帧数增长。
#include "backend/vulkan/vulkan_pass.h"

#include <cstddef>

#include "backend/vulkan/vulkan_resource_common.h"

namespace magicblocks::backend {

namespace {

VkAttachmentLoadOp load_op(bool clear) {
  return clear ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD;
}

}  // namespace

VkRenderPass create_pass(VkDevice device, const PassShape& shape, std::string* err) {
  if (device == VK_NULL_HANDLE) {
    if (err != nullptr) *err = "create_pass: 设备未初始化";
    return VK_NULL_HANDLE;
  }
  // 附件排布: [0]=color, [1]=depth(有深度时), [2]=color resolve(MSAA 时)
  // MSAA 的 resolve 附件**必须是最后一个下标**,因为它总是在颜色/深度之后追加。
  VkAttachmentDescription att[3] = {};
  att[0].format = shape.color_format;
  att[0].samples = static_cast<VkSampleCountFlagBits>(shape.samples);
  att[0].loadOp = load_op(shape.clear_color);
  // 最后一遍的 MS 颜色内容由 resolve 附件带出去，本附件无需落盘。
  // 中间 pass 必须 STORE，后面的 pass 才能 LOAD（见 PassShape::discard_color 注释）。
  att[0].storeOp = shape.discard_color ? VK_ATTACHMENT_STORE_OP_DONT_CARE
                                       : VK_ATTACHMENT_STORE_OP_STORE;
  att[0].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
  att[0].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
  if (shape.from_swapchain) {
    // 交换链图像:从 PRESENT_SRC_KHR 来、回到 PRESENT_SRC_KHR 去。
    // loadOp=LOAD 时初态**不得**为 UNDEFINED(VUID-VkAttachmentDescription-format-06699),
    // 只有 CLEAR 时才可以(清屏不读旧内容)。
    att[0].initialLayout = shape.clear_color ? VK_IMAGE_LAYOUT_UNDEFINED
                                             : VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
    att[0].finalLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
  } else {
    att[0].initialLayout = shape.clear_color ? VK_IMAGE_LAYOUT_UNDEFINED
                                             : VK_IMAGE_LAYOUT_GENERAL;
    att[0].finalLayout = VK_IMAGE_LAYOUT_GENERAL;  // 读回的约定末态(见 vulkan_target.cpp)
  }

  std::uint32_t count = 1;
  if (shape.has_depth) {
    att[1].format = shape.depth_format;
    att[1].samples = static_cast<VkSampleCountFlagBits>(shape.samples);
    att[1].loadOp = load_op(shape.clear_depth);
    // 深度同理：最后一遍之后没有 pass 再读它，下一帧 begin 时会 CLEAR。
    att[1].storeOp = shape.discard_depth ? VK_ATTACHMENT_STORE_OP_DONT_CARE
                                         : VK_ATTACHMENT_STORE_OP_STORE;
    att[1].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    att[1].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    // loadOp 与 initialLayout 必须成对自洽(VUID-VkAttachmentDescription-format-06699):
    //   CLEAR → initialLayout 可以 UNDEFINED(清屏不读旧内容)
    //   LOAD  → initialLayout **不得**为 UNDEFINED,必须说明深度当前在哪个布局
    // 同帧第二个及以后的 pass 要保留前序 pass 的深度(clear_depth=false → LOAD),
    // 此时深度图就是处在上一 pass 的末态 GENERAL。
    att[1].initialLayout = shape.clear_depth ? VK_IMAGE_LAYOUT_UNDEFINED
                                             : VK_IMAGE_LAYOUT_GENERAL;
    att[1].finalLayout = VK_IMAGE_LAYOUT_GENERAL;
    count = 2;
  }

  // MSAA resolve 附件。
  //
  // 多重采样颜色图像渲染结束后,必须 resolve 成单采样图像才能读回;
  // 没有 pResolveAttachments 时读回拿到的是未定义内容(或第一个采样点)。
  // 位置固定在 count(即最后一个),与 vulkan_draw.cpp / vulkan_pipeline.cpp 一致。
  const bool resolve = shape.samples > 1;
  std::uint32_t resolve_index = 0;
  if (resolve) {
    resolve_index = count;
    att[resolve_index].format = shape.color_format;
    att[resolve_index].samples = VK_SAMPLE_COUNT_1_BIT;
    att[resolve_index].loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;  // resolve 会覆盖
    att[resolve_index].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    att[resolve_index].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    att[resolve_index].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    att[resolve_index].initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    // 末态与单采样时颜色附件完全一致,保证读回路径不用分支。
    att[resolve_index].finalLayout = att[0].finalLayout;
    ++count;
  }

  VkAttachmentReference color_ref{0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
  VkAttachmentReference depth_ref{1, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL};
  VkAttachmentReference resolve_ref{resolve_index, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
  VkSubpassDescription sub{};
  sub.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
  sub.colorAttachmentCount = 1;
  sub.pColorAttachments = &color_ref;
  sub.pDepthStencilAttachment = shape.has_depth ? &depth_ref : nullptr;
  sub.pResolveAttachments = resolve ? &resolve_ref : nullptr;

  // subpass 依赖(2026-11-11 补全:原来只有 1 条 EXTERNAL→0,缺出口依赖与深度写 mask)。
  //
  // ⚠️ **入口依赖 EXTERNAL→0 只能补、不能删**:没有它,loadOp=CLEAR 与随后的着色写入
  // 之间没有任何同步点,Vulkan 规范里这是"隐性竞争",实测表现为整片被清掉
  // (画不出东西),而且**不会报错** —— 与"render pass 不兼容"同属最难查的一类。
  //
  // 三条依赖各管一件事:
  //   1) EXTERNAL→0:进入 pass 前(clear / load / layout 转换)必须等上一步的写完成。
  //      srcStage 从 TOP_OF_PIPE 起(而不是 COLOR_ATTACHMENT_OUTPUT):上游可能是
  //      TRANSFER(vkCmdClearColorImage)、也可能是别的 pass 的 COLOR_ATTACHMENT_OUTPUT。
  //      dstAccessMask 补上 DEPTH_STENCIL_ATTACHMENT_WRITE —— 原来只有颜色写,
  //      深度清屏/深度写没有对应的可见性保证。
  //   2) 0→EXTERNAL:pass 末尾的写(以及 MSAA resolve)必须对后续访问可见:
  //      离屏路径后续是 TRANSFER_READ(读回)、交换链路径是 vkQueuePresentKHR。
  //      少了这条,读回/上屏可能看到旧的或部分写入的内容。
  //   3) 为什么与"进 pass 前的手动 barrier"不冲突:两者是**串联**的 ——
  //      手动 barrier 负责**布局转换**,它在 vkCmdBeginRenderPass 之前就完成了布局切换;
  //      本依赖负责**执行/可见性**(srcAccessMask/dstAccessMask),不涉及布局。
  VkSubpassDependency deps[2] = {};
  deps[0].srcSubpass = VK_SUBPASS_EXTERNAL;
  deps[0].dstSubpass = 0;
  deps[0].srcStageMask = VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT;
  deps[0].dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
                         VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT |
                         VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
  deps[0].srcAccessMask = 0;
  deps[0].dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
  if (shape.has_depth) {
    // 深度:清屏与深度测试都要看到"上一步写完"的缓冲,写深度也必须被同步。
    deps[0].dstAccessMask |= VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT |
                             VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT;
  }
  deps[0].dependencyFlags = 0;

  // 出口依赖。交换链图上 present 由**信号量**守(submit 的 render_finished),
  // 但 render pass 内的写对后续 TRANSFER_READ(读回)仍需要显式的可见性保证。
  deps[1].srcSubpass = 0;
  deps[1].dstSubpass = VK_SUBPASS_EXTERNAL;
  deps[1].srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
  deps[1].srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
  deps[1].dstStageMask = VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT;
  deps[1].dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
  if (shape.has_depth) {
    deps[1].srcStageMask |= VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
    deps[1].srcAccessMask |= VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
  }
  deps[1].dependencyFlags = 0;

  VkRenderPassCreateInfo ci{};
  ci.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
  ci.attachmentCount = count;
  ci.pAttachments = att;
  ci.subpassCount = 1;
  ci.pSubpasses = &sub;
  ci.dependencyCount = 2;
  ci.pDependencies = deps;
  VkRenderPass rp = VK_NULL_HANDLE;
  const VkResult r = vkCreateRenderPass(device, &ci, nullptr, &rp);
  if (r != VK_SUCCESS) {
    if (err != nullptr) *err = fmt_err("create_pass: vkCreateRenderPass", r);
    return VK_NULL_HANDLE;
  }
  return rp;
}

// ---------------------------------------------------------------- PassCache

PassCache::~PassCache() { clear(); }

VkRenderPass PassCache::acquire(const PassShape& shape, std::string* err) {
  if (device_ == VK_NULL_HANDLE) {
    if (err != nullptr) *err = "PassCache::acquire: 设备未设置";
    return VK_NULL_HANDLE;
  }
  for (const Entry& e : entries_) {
    if (e.shape == shape) return e.pass;  // 命中:同一张 pass
  }
  VkRenderPass rp = create_pass(device_, shape, err);
  if (rp == VK_NULL_HANDLE) return VK_NULL_HANDLE;
  entries_.push_back(Entry{shape, rp});
  return rp;
}

void PassCache::clear() {
  if (device_ != VK_NULL_HANDLE) {
    for (const Entry& e : entries_) {
      if (e.pass != VK_NULL_HANDLE) vkDestroyRenderPass(device_, e.pass, nullptr);
    }
  }
  entries_.clear();
}

// ---------------------------------------------------------------- 设备级单例

namespace {

struct DevicePassEntry {
  VkDevice device = VK_NULL_HANDLE;
  PassCache cache;
};

// 有意**不**做析构清理:静态对象的析构发生在进程退出,那时 VkDevice 早已销毁,
// vkDestroyRenderPass 会撞已死的设备(实测 0xC0000005)。缓存必须由
// release_device_pass_cache() 在设备析构**之前**显式释放。
std::vector<DevicePassEntry*>& device_caches() {
  static std::vector<DevicePassEntry*>* list = new std::vector<DevicePassEntry*>();
  return *list;
}

}  // namespace

PassCache& device_pass_cache(VkDevice device) {
  std::vector<DevicePassEntry*>& list = device_caches();
  for (DevicePassEntry* e : list) {
    if (e->device == device) return e->cache;
  }
  auto* e = new DevicePassEntry();
  e->device = device;
  e->cache.set_device(device);
  list.push_back(e);
  return e->cache;
}

void release_device_pass_cache(VkDevice device) {
  if (device == VK_NULL_HANDLE) return;
  std::vector<DevicePassEntry*>& list = device_caches();
  for (std::size_t i = 0; i < list.size(); ++i) {
    if (list[i]->device != device) continue;
    list[i]->cache.clear();
    delete list[i];
    list.erase(list.begin() + static_cast<std::ptrdiff_t>(i));
    return;
  }
}

}  // namespace magicblocks::backend
