// MagicBlocks —— Vulkan 后端:设备帧提交器实现(L3 的"命令流真正出图"通路)
//
// 见 vulkan_device_frame.h 的背景说明。本文件的职责就一件事:
//   **把 `VulkanCommandList::recorded()` 里的 11 类命令逐条翻译成 vkCmd* 并提交。**
//
// 翻译表(spec R3 的 11 类,一条不多一条不少):
//   BindPipeline       → vkCmdBindPipeline(图形)
//   BindVertexBuffer   → vkCmdBindVertexBuffers(binding, 1, &vk_buffer, &offset)
//   BindIndexBuffer    → vkCmdBindIndexBuffer(vk_buffer, offset, VkIndexType)
//   Draw               → vkCmdDraw
//   DrawIndexed        → vkCmdDrawIndexed
//   DrawInstanced      → vkCmdDraw(interleaved 形式,first_instance)
//   PushConstants      → vkCmdPushConstants
//   SetViewport        → vkCmdSetViewport
//   SetScissor         → vkCmdSetScissor
//   BeginPass          → vkCmdBeginRenderPass(按目标形状建/复用 framebuffer)
//   EndPass            → vkCmdEndRenderPass
//
// 三层索引修正(与 L0 的"双翻行"教训同源,务必逐条对上):
//   1. 读回端(readback_rgba8)1:1 拷贝,不翻行 → 契约"行序自左上"。
//   2. 视口:Vulkan 的 +y 在视口里向下为正(与像素坐标原点左上一致);
//      **VkViewport::height 设为负** 会把 NDC 的 +y 映射到屏幕上方 ——
//      L0/L2 的着色器是 NDC 直出(不做 y 翻转),因此这里必须用**负高度视口**,
//      否则整个画面上下颠倒,而 readback 又不会翻回来。
//   3. 裁剪:VkRect2D 的 y 仍是像素坐标,y 必须与视口约定一致地取
//      `height - (rect.y + rect.height)` 作为偏移……但本引擎的 set_scissor 传入的
//      是"像素坐标原点左上",而 Vulkan 的 scissor 矩形 y 恒以**上边缘**计 ——
//      因此 scissor 不需要翻转,直接使用。
//
// 关于负高度视口的取舍(重要):GLSL 里 NDC +y 朝上,像素坐标 +y 朝下。
//   若 viewport.height > 0:NDC(+1) → 屏幕顶部?(不对,是底部)
//   Vulkan 规定:viewport 高度为正时,NDC y=-1 映射到 viewport.y,**y 轴向下增长**,
//   即 NDC(+1) 在上。这与"像素坐标原点左上"完全一致,因此
//   **高度取正即可,不需要负高度**。本文件在 RenderPass 之后显式 set_viewport
//   的原因仅是为了 cast 精度与"未显式设置时给默认值"的稳健性。
#pragma once

#include "backend/vulkan/vulkan_device_frame.h"

#include <cstring>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

#include "backend/vulkan/vulkan_buffer.h"
#include "backend/vulkan/vulkan_command.h"
#include "backend/vulkan/vulkan_frame_target.h"
#include "backend/vulkan/vulkan_pipeline.h"
#include "backend/vulkan/vulkan_resource_common.h"
#include "backend/vulkan/vulkan_texture.h"

namespace magicblocks::backend {

using namespace magicblocks::device;

using ResourceId = magicblocks::resources::ResourceId;

namespace {

Status fail_cmd(std::uint32_t index, const char* what, const std::string& why) {
  return Status::Invalid("submit_device_frame: 第 " + std::to_string(index) + " 条命令(" + what +
                         ")" + why);
}

VkAttachmentLoadOp load_op(bool clear) {
  return clear ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD;
}

VkIndexType to_vk_index(IndexFormat f) {
  return f == IndexFormat::UInt16 ? VK_INDEX_TYPE_UINT16 : VK_INDEX_TYPE_UINT32;
}

// begin_pass 的附件形状(与 vulkan_pipeline.cpp 的 create_render_pass 同口径:// color 恒 RGBA8;有深度附件时第二张附件挂 D16;MSAA 时再追加一张 resolve)。
struct PassShape {
  VkFormat color_format = VK_FORMAT_R8G8B8A8_UNORM;
  bool has_depth = false;
  VkFormat depth_format = VK_FORMAT_D16_UNORM;
  // MSAA 采样数。> 1 时 create_pass 会追加一张单采样 resolve 附件,
  // framebuffer 也必须相应多挂一张 resolve 视图(见 begin_pass 分支)。
  std::uint32_t samples = 1;
  // true = 颜色附件来自交换链图像。交换链图像 acquire 之后处于
  // PRESENT_SRC_KHR 布局，present 之前也必须回到 PRESENT_SRC_KHR，
  // 否则 vkQueuePresentKHR 会因为布局不符而丢帧（哪怕图已经画好了）。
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
};

VkRenderPass create_pass(VkDevice device, const PassShape& shape, std::string* err) {
  // 附件排布: [0]=color, [1]=depth(有深度时), [2]=color resolve(MSAA 时)
  // MSAA 的 resolve 附件**必须是最后一个下标**,因为它总是在颜色/深度之后追加。
  VkAttachmentDescription att[3] = {};
  att[0].format = shape.color_format;
  att[0].samples = static_cast<VkSampleCountFlagBits>(shape.samples);
  att[0].loadOp = load_op(shape.clear_color);
  att[0].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
  att[0].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
  att[0].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
  if (shape.from_swapchain) {
    // 交换链图像：从 PRESENT_SRC_KHR 来、回到 PRESENT_SRC_KHR 去。
    // loadOp=LOAD 时初态**不得**为 UNDEFINED(VUID-VkAttachmentDescription-format-06699)，
    // 只有 CLEAR 时才可以（清屏不读旧内容）。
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
    att[1].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    att[1].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    att[1].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    // loadOp 与 initialLayout 必须成对自洽（VUID-VkAttachmentDescription-format-06699）：
    //   CLEAR → initialLayout 可以 UNDEFINED（清屏不读旧内容）
    //   LOAD  → initialLayout **不得**为 UNDEFINED，必须说明深度当前在哪个布局
    // 同帧第二个及以后的 pass 要保留前序 pass 的深度（clear_depth=false → LOAD），
    // 此时深度图就是处在上一 pass 的末态 GENERAL。
    att[1].initialLayout = shape.clear_depth ? VK_IMAGE_LAYOUT_UNDEFINED
                                             : VK_IMAGE_LAYOUT_GENERAL;
    att[1].finalLayout = VK_IMAGE_LAYOUT_GENERAL;
    count = 2;
  }

  // MSAA resolve 附件(断点 B)。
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
  // 之间没有任何同步点,Vulkan 规范里这是"隐性竞争",SwiftShader 上表现为整片被清掉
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
  //      手动 barrier(如 vulkan_ui_overlay.cpp 里的 UNDEFINED→GENERAL→COLOR_ATTACHMENT_OPTIMAL)
  //      负责**布局转换**,它在 vkCmdBeginRenderPass 之前就完成了布局切换;
  //      本依赖负责**执行/可见性**(srcAccessMask/dstAccessMask),不涉及布局。
  //      当 attachment 的 initialLayout 与执行 barrier 得到的布局一致时,规范规定
  //      render pass 内不再插入隐式布局转换,依赖里也就不需要 layout 字段。
  //      submit_device_frame 这一路是 initialLayout 由 pass 自己声明(UNDEFINED/GENERAL/
  //      PRESENT_SRC),隐式转换发生在 subpass 的第一次访问点 —— 由依赖 1 守。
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
    *err = fmt_err("submit_device_frame: vkCreateRenderPass", r);
    return VK_NULL_HANDLE;
  }
  return rp;
}

}  // namespace

Status submit_device_frame(const VulkanContext& ctx, const VulkanCommandList& list,
                           DeviceFrameStats* out_stats, VulkanSyncCore* core,
                           VkBuffer fallback_index_vb) {
  DeviceFrameStats stats{};
  if (ctx.device == VK_NULL_HANDLE || ctx.queue == VK_NULL_HANDLE) {
    return Status::InitFailed("submit_device_frame: 设备未初始化");
  }
  if (core == nullptr || !core->ready()) {
    return Status::InitFailed(
        "submit_device_frame: 需要设备的多帧同步核心(N 槽 semaphore/fence/持久命令缓冲);"
        "无核心时无法记录『这一批提交由哪个信号量表示渲染完成』,present 就会与渲染竞争");
  }

  const std::vector<RecordedCommand>& cmds = list.recorded();
  if (cmds.empty()) {
    if (out_stats != nullptr) *out_stats = stats;
    return Status::Ok_();  // 空帧是合法的(与 L1 submit_and_wait 同口径)
  }

  // ---- 取本帧槽位并开始 ----
  //
  // 【改造前的串行点】这里是每帧 vkAllocateCommandBuffers + submit 后同步
  // vkWaitForFences(1s) + 返回前 cleanup() 销毁全部帧内对象。
  // 现在:命令缓冲来自槽位(只分配过一次,vkResetCommandBuffer 复用);
  // begin_frame 只等**本槽**的 fence,并顺带销毁该槽"上一轮(N 帧前)"的退休对象。
  const std::uint32_t slot_index = core->current_slot();
  FrameSlot& slot = core->slot(slot_index);
  constexpr std::uint64_t kFrameTimeoutNs = 1'000'000'000ull;
  Status s = core->begin_frame(kFrameTimeoutNs);
  if (!s.ok()) return s;
  const VkCommandBuffer cmd = slot.cmd;
  VkResult vr = VK_SUCCESS;  // 逐 pass 的 Vk 调用返回值(镜头/深度/解析视图与 framebuffer 用)

  VkCommandBufferBeginInfo bi{};
  bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
  // ONE_TIME_SUBMIT 仍然正确:本命令缓冲这一轮只会被提交一次。
  // (复用靠的是每轮 vkResetCommandBuffer,而不是同一条缓冲多次提交。)
  bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
  {
    // 原实现没有检查这个返回值。若它失败,之后所有 vkCmd* 都是空操作,
    // 而函数仍会一路走到 vkQueueSubmit 并返回 Ok —— 正是"清屏色对、几何全空"。
    const VkResult br = vkBeginCommandBuffer(cmd, &bi);
    if (br != VK_SUCCESS) {
      return Status::InitFailed(fmt_err("submit_device_frame: vkBeginCommandBuffer", br));
    }
  }

  // 每个 pass 一套资源:这些对象被命令缓冲引用,必须活到执行完成之后。
  //
  // 【延迟销毁】本帧建的对象一律压到**本槽位的退休栈**上,由
  // VulkanSyncCore::begin_frame 在该槽位 fence 信号之后销毁 —— 不再
  // "返回前删掉",所以不再需要在返回前等 GPU。
  struct PassResources {
    VkRenderPass rp = VK_NULL_HANDLE;
    VkFramebuffer fb = VK_NULL_HANDLE;
    // false = 这个 render pass 是**借来的**(复用管线的内建 pass),
    // 生命周期归 VulkanPipeline 所有,这里绝不能销毁。
    bool rp_owned = true;
    std::vector<VkImageView> views;
  };
  std::vector<PassResources> passes;
  // 失败路径用:把本帧已建的对象销毁掉(这时它们还没被提交,可以立刻销毁)。
  auto destroy_now = [&]() {
    for (PassResources& p : passes) {
      for (VkImageView v : p.views) {
        if (v != VK_NULL_HANDLE) vkDestroyImageView(ctx.device, v, nullptr);
      }
      if (p.fb != VK_NULL_HANDLE) vkDestroyFramebuffer(ctx.device, p.fb, nullptr);
      if (p.rp_owned && p.rp != VK_NULL_HANDLE) vkDestroyRenderPass(ctx.device, p.rp, nullptr);
    }
    passes.clear();
  };
  // 成功路径用:把它们交给本槽位的退休栈。命令缓冲**不**在这里释放 ——
  // 它归槽位所有,下一轮 begin_frame 复用。
  auto retire_into_slot = [&]() {
    for (PassResources& p : passes) {
      for (VkImageView v : p.views) {
        if (v != VK_NULL_HANDLE) slot.retire.push_owned_image_view(v);
      }
      if (p.fb != VK_NULL_HANDLE) slot.retire.push_framebuffer(p.fb);
      if (p.rp_owned && p.rp != VK_NULL_HANDLE) slot.retire.push_owned_render_pass(p.rp);
    }
    passes.clear();
  };

  bool in_pass = false;
  // 当前命令缓冲里"已经绑定过顶点缓冲"的 binding 集合（每次 BindVertexBuffer 记下）。
  //
  // 为什么需要跟踪：规则 I 之后，fullscreenVS / l2SceneVS / uiOverlayVS / skyVS 的
  // gl_VertexIndex 是 **Location 0 的 uint 顶点属性**。Vulkan 规定
  //   「vertex shader 入口引用到的 binding 必须有绑定（可以为 VK_NULL_HANDLE 缓冲）」
  // （VUID-vkCmdDraw-None-04007）。旧代码里有调用方不绑任何顶点缓冲就画（GLSL 时代
  // gl_VertexIndex 是驱动内建，合法），现在会撞这条 VUID；而 SwiftShader 在
  // 顶点布局里有未绑定 binding 时会读到无效数据并**段错误**，
  // 上层只能看到 SEH 0xc0000005，完全看不出与顶点绑定有关。
  //
  // 对这类"只靠内建序号出图"的绘制，正确做法不是让它带着空 binding 去画，而是把
  // **兜底索引缓冲**（内容 0..N-1）补绑上去 —— 这样 shader 拿到的序号依然正确，
  // 且不依赖调用方记得绑一块自己根本不用的缓冲。
  std::set<std::uint32_t> bound_vertex_bindings;
  // 当前绑定的管线是否声明了顶点 binding 0（见 BindPipeline / Draw 分支）。
  bool current_pipeline_binds_location0 = false;
  // 本帧**真的绑定给 GPU 用过**的资源(去重)。
  //
  // 只收"翻译成功、真的发出了 vkCmdBind*"的那一条 —— 命令流里记了句柄但因
  // 类型不符被 fail_cmd 跳过的不算,否则会把没人读的页标成在途,L1 的页淘汰
  // 就被永久卡住。这两份表最终经由 out_stats 交给设备层做「在飞帧防护」
  // (标页在途)与「延迟销毁托管」(缓冲区票据)。
  auto record_live_resource = [&stats](const ResourceId& id, VkBuffer vkb) {
    if (id.valid() && id.page_id != ResourceId::kInvalidPage) {
      if (std::find(stats.pages.begin(), stats.pages.end(), id.page_id) == stats.pages.end()) {
        stats.pages.push_back(id.page_id);
      }
    }
    if (vkb != VK_NULL_HANDLE &&
        std::find(stats.buffers.begin(), stats.buffers.end(), vkb) == stats.buffers.end()) {
      stats.buffers.push_back(vkb);
    }
  };
  // 本帧是否渲染到**交换链图像**。决定提交时要不要等 image_available 信号量
  // (只有交换链路径才有 vkAcquireNextImageKHR 去 signal 它,见提交段注释)。
  bool swapchain_image_target = false;
  // 本帧是否已经有 pass 真正写过深度。
  //
  // 深度附件的"清/不清"与颜色**不同**:颜色不清时旧内容是上一 pass 留下的
  // 有效像素;而深度若本帧还没有任何 pass 写过,缓冲内容就是**未定义**的 ——
  // 此时 clear_depth=false 会让深度测试随机丢弃所有片元(实测覆盖率直接变 0)。
  // 所以首个带深度的 pass 必须强制 CLEAR,之后的 pass 才能按标志走 LOAD。
  bool depth_written_this_frame = false;
  // 当前 pass 是否挂了深度附件（供 EndPass 更新上面的标志）。
  bool current_pass_has_depth = false;
  // 当前 pass 的附件形状 + 有效性。BindPipeline 用它检查"这条管线能不能在这个
  // pass 里用"——不兼容的绑定会让 vkCmdDraw 被**静默丢弃**（见 BindPipeline 分支）。
  PassShape pass_shape{};
  bool pass_shape_valid = false;
  float viewport_w = 0.0f;
  float viewport_h = 0.0f;

  // 取"第 idx 条命令处**生效的**管线"——从 idx 往前扫最后一条 BindPipeline。
  //
  // 为什么不能用 list.bound_pipeline():那返回的是**录制结束时**的绑定,
  // 不是该条命令处的绑定。典型场景:先画天空(sampled_texture_slots=0)再画
  // 模型(slots=1),两条不同管线;回放 draw 到天空那段时若拿"结束时"的模型
  // 管线,layout/描述符集全错。pipeline_at(idx) 也不行——command_pipeline_
  // 只在 bind_pipeline 自己那一格回填,其余命令(含 BindSampledTexture)恒为
  // nullptr(见 vulkan_command.cpp append() 的 push_back(nullptr))。
  //
  // 与 begin_pass 里的**向后**扫描是对称做法:那里要"这次 pass 将用哪条管线",
  // 这里要"此刻已经用着哪条管线"。
  auto pipeline_before = [&cmds, &list](std::uint32_t idx) -> VulkanPipeline* {
    for (std::uint32_t j = idx; j-- > 0;) {
      if (cmds[j].op == CommandOp::BindPipeline) {
        return dynamic_cast<VulkanPipeline*>(list.pipeline_at(j));
      }
    }
    return nullptr;
  };

  for (std::size_t k = 0; k < cmds.size(); ++k) {
    const RecordedCommand& c = cmds[k];
    const std::uint32_t idx = static_cast<std::uint32_t>(k);
    switch (c.op) {
      case CommandOp::BeginPass: {
        if (in_pass) {
          s = fail_cmd(idx, "begin_pass", ": 上一个 pass 尚未 end_pass");
          break;
        }
        // pass_area 是 L1 在入流时解析过"0 = 整图"之后的值,可直接用作 renderArea。
        const std::uint32_t ax = c.pass_area[0];
        const std::uint32_t ay = c.pass_area[1];
        const std::uint32_t aw = c.pass_area[2];
        const std::uint32_t ah = c.pass_area[3];
        if (aw == 0 || ah == 0) {
          s = fail_cmd(idx, "begin_pass", ": render area 宽高为 0(该命令不是由 L1 录制的?)");
          break;
        }
        // 目标指针在 L1 的 last_pass_desc() 里只有最后一条;逐条回放需要按顺序
        // 重放,而 L1 只保留最后一条的 target。因此设备帧提交**要求**调用方
        // 为整帧指定同一个 target —— 这与 L3 渲染器的形状一致(一个 target 多 pass)。
        IRenderTarget* target = list.last_pass_desc().target;
        // 走 IFrameTargetImage 而不是 dynamic_cast<OffscreenTarget*>：
        // 交换链图像（pad 的主渲染路径）也实现了这个接口，离屏目标同样实现，
        // 两者对"提交一帧"完全等价，这里不需要任何平台/类型分支。
        auto* frame_img = dynamic_cast<IFrameTargetImage*>(target);
        if (frame_img == nullptr || frame_img->frame_color_image() == VK_NULL_HANDLE) {
          s = fail_cmd(idx, "begin_pass", ": 目标不提供可用的颜色附件图像");
          break;
        }
        const bool from_swapchain = frame_img->frame_from_swapchain();
        // 记到函数级:提交时要用它决定是否等 image_available(见提交段的注释)。
        swapchain_image_target = swapchain_image_target || from_swapchain;
        PassResources pr;
        PassShape shape;
        shape.color_format = vk_format_of(target->color_format());
        // 深度:只有当目标真的带深度附件时才挂。
        shape.has_depth = target->depth_attachment().valid;
        shape.depth_format = VK_FORMAT_D16_UNORM; // PROBE-D1
        shape.samples = target->samples() == 0 ? 1u : target->samples();
        shape.from_swapchain = from_swapchain;
        // clear 标志来自录制流的 f[5] / f[6]（见下方 clears 注释里的编码口径）。
        //
        // 这是"同帧多 pass 画同一 target"能正确的关键：L3 的 F-VX 一帧开三个 pass
        // （表面 → 内面 → 网格指示），只有第一个 clear，后两个必须 LOAD。
        // 不接这两个标志的话，第三个 pass 会把前两个 pass 画的积木整帧擦成清屏色。
        shape.clear_color = c.f[5] > 0.5f;
        current_pass_has_depth = shape.has_depth;
        pass_shape = shape;
        pass_shape_valid = true;
        // 深度:首个带深度附件的 pass 强制清（内容未定义，不清就没法做深度测试）；
        // 之后才真正按调用方的 clear_depth 标志决定 LOAD。
        if (shape.has_depth && !depth_written_this_frame) {
          shape.clear_depth = true;
        } else {
          shape.clear_depth = c.f[6] > 0.5f;
        }
        // 【关键一】render pass 必须与将要用它来画的管线**兼容**,否则 Vulkan 会
        // 静默丢弃 vkCmdDraw(不报错、不崩溃,只留一张干净的清屏色)。
        //
        // 【关键二】不能看"回放走到当前位置时绑过哪条管线"——录制顺序是
        // begin_pass → …… → bind_pipeline → draw → end_pass,begin_pass 时
        // 管线还没绑。所以这里**向后扫描**整帧命令流,取第一条 BindPipeline 的管线。
        VulkanPipeline* pass_pipeline = nullptr;
        for (std::size_t j = 0; j < cmds.size(); ++j) {
          if (cmds[j].op == CommandOp::BindPipeline) {
            pass_pipeline = dynamic_cast<VulkanPipeline*>(list.pipeline_at(j));
            break;
          }
        }
        std::string err;
        // 兼容性判断必须**逐项**比较附件形状：Vulkan 规定 render pass 的
        // attachment 格式/采样数/深度存在性都必须与 VkPipeline 创建时用的一致，
        // 否则 vkCmdDraw 被静默丢弃（不报错、只留清屏色）。
        // 早先只比了 has_depth —— 离屏 RGBA8 刚好能过，但交换链是 BGRA8，
        // 于是管线自带的 render pass 被误判为兼容，画面永远是黑的。
        bool pass_compatible = false;
        if (pass_pipeline != nullptr && pass_pipeline->vk_render_pass() != VK_NULL_HANDLE) {
          const AttachmentShape& ps = pass_pipeline->attachment_shape();
          // resolve 附件的"有无"由 samples > 1 决定,两侧必须取同一个口径。
          // 这里显式比一次,而不是靠下面 samples 相等"顺带"覆盖 —— 万一将来
          // 允许 samples>1 但关闭 resolve(某些实现会把颜色直接 resolve 到
          // 交换链),两者就不再等价。
          const bool ps_resolve = ps.samples > 1;
          const bool shape_resolve = shape.samples > 1;
          pass_compatible = ps.has_depth == shape.has_depth &&
                            ps.samples == shape.samples &&
                            ps_resolve == shape_resolve &&
                            ps.color_format == static_cast<Format>(target->color_format()) &&
                            vk_format_of(ps.color_format) == shape.color_format &&
                            // clear 标志必须参与比较：管线自带 pass 恒为 CLEAR，
                            // 而复用它的 pass 可能要求 LOAD（同帧第二个及以后的 pass）。
                            // 漏掉这两项 → "不清"被静默忽略 → F-VX 的网格指示 pass
                            // 会把前两个 pass 的积木整帧擦成清屏色。
                            // 见 resources/pipeline.h 的 AttachmentShape::clear_color 注释。
                            ps.clear_color == shape.clear_color &&
                            ps.clear_depth == shape.clear_depth;
        }
        if (pass_compatible) {
          pr.rp = pass_pipeline->vk_render_pass();
          pr.rp_owned = false;
        } else {
          pr.rp = create_pass(ctx.device, shape, &err);
          if (pr.rp == VK_NULL_HANDLE) {
            s = Status::InitFailed(err);
            break;
          }
        }
        // 颜色视图
        VkImageViewCreateInfo vci{};
        vci.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        vci.image = frame_img->frame_color_image();
        vci.viewType = VK_IMAGE_VIEW_TYPE_2D;
        vci.format = shape.color_format;
        vci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        VkImageView cv = VK_NULL_HANDLE;
        vr = vkCreateImageView(ctx.device, &vci, nullptr, &cv);
        if (vr != VK_SUCCESS) {
          s = Status::InitFailed(fmt_err("submit_device_frame: vkCreateImageView(color)", vr));
          break;
        }
        pr.views.push_back(cv);
        if (shape.has_depth) {
          // 深度图像由 OffscreenTarget 持有;这里按同尺寸重建一张视图。
          // 注意:OffscreenTarget 不暴露 depth_image(),只用 depth_attachment() 判断
          // 存在性;因此这里**在没有深度图像时不允许挂深度附件**。
          // L3 的 pass 默认不请求深度(clear_depth=false 且管线深度状态关闭),
          // 需要深度时由 OffscreenTarget::with_depth 提供(见 vulkan_target.cpp)。
          VkImage dimg = frame_img->frame_depth_image();
          if (dimg != VK_NULL_HANDLE) {
            VkImageViewCreateInfo dci = vci;
            dci.image = dimg;
            dci.format = shape.depth_format;
            dci.subresourceRange = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1};
            VkImageView dv = VK_NULL_HANDLE;
            vr = vkCreateImageView(ctx.device, &dci, nullptr, &dv);
            if (vr != VK_SUCCESS) {
              s = Status::InitFailed(fmt_err("submit_device_frame: vkCreateImageView(depth)", vr));
              break;
            }
            pr.views.push_back(dv);
          }
        }
        // MSAA resolve 视图。顺序必须与 create_pass 的附件下标严格一致:
        // [0]=color, [1]=depth(若有), 最后=resolve(若有)。
        if (shape.samples > 1) {
          VkImage rimg = frame_img->frame_resolve_image();
          if (rimg == VK_NULL_HANDLE) {
            s = Status::InitFailed(
                "submit_device_frame: 目标是 MSAA(samples=" + std::to_string(shape.samples) +
                ")但没有 resolve 图像");
            break;
          }
          VkImageViewCreateInfo rci = vci;
          rci.image = rimg;
          rci.format = shape.color_format;
          rci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
          VkImageView rv = VK_NULL_HANDLE;
          vr = vkCreateImageView(ctx.device, &rci, nullptr, &rv);
          if (vr != VK_SUCCESS) {
            s = Status::InitFailed(
                fmt_err("submit_device_frame: vkCreateImageView(resolve)", vr));
            break;
          }
          pr.views.push_back(rv);
        }
        VkFramebufferCreateInfo fci{};
        fci.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
        fci.renderPass = pr.rp;
        fci.attachmentCount = static_cast<std::uint32_t>(pr.views.size());
        fci.pAttachments = pr.views.data();
        const Extent2D ext = target->extent();
        fci.width = ext.width;
        fci.height = ext.height;
        fci.layers = 1;
        vr = vkCreateFramebuffer(ctx.device, &fci, nullptr, &pr.fb);
        if (vr != VK_SUCCESS) {
          s = Status::InitFailed(fmt_err("submit_device_frame: vkCreateFramebuffer", vr));
          break;
        }
        passes.push_back(std::move(pr));

        VkClearValue clears[3] = {};
        // L1 的 begin_pass 编码(以 vulkan_command.cpp 的写入顺序**为准**):
        //   f[0..3] = clear_color_rgba
        //   f[4]    = clear_depth_value
        //   f[5]    = clear_color ? 1 : 0
        //   f[6]    = clear_depth ? 1 : 0
        // 早先这里按"f[0]=clear_color 标志、f[1..4]=rgba"读,与录制端完全错位:
        // 清屏色被读成 (g, b, a, clear_depth_value),表现为蓝通道恒 255 ——
        // 而那正是 L3 一条 draw 都画不出时唯一能看见的东西,极易被误判成
        // "格式不对/剔除过激"。两端必须逐字对齐。
        clears[0].color = {{c.f[0], c.f[1], c.f[2], c.f[3]}};
        clears[1].depthStencil = {c.f[4], 0};
        VkRenderPassBeginInfo rbi{};
        rbi.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
        rbi.renderPass = passes.back().rp;
        rbi.framebuffer = passes.back().fb;
        rbi.renderArea = {{static_cast<int32_t>(ax), static_cast<int32_t>(ay)}, {aw, ah}};
        // clearValueCount 要覆盖到最大的附件下标。resolve 附件是 DONT_CARE,
        // 它的清屏值不被使用,但规范要求 pClearValues 至少有
        // max(attachment 下标 + 1) 个元素,所以 MSAA 时给 3。
        rbi.clearValueCount = shape.samples > 1 ? 3u : (shape.has_depth ? 2u : 1u);
        rbi.pClearValues = clears;
        vkCmdBeginRenderPass(cmd, &rbi, VK_SUBPASS_CONTENTS_INLINE);
        in_pass = true;
        ++stats.pass_count;
        // 默认视口/裁剪覆盖整个 render area(L1 也会设,这里给兜底)。
        VkViewport dvp{static_cast<float>(ax), static_cast<float>(ay), static_cast<float>(aw),
                       static_cast<float>(ah), 0.0f, 1.0f};
        vkCmdSetViewport(cmd, 0, 1, &dvp);
        VkRect2D dsc{{static_cast<int32_t>(ax), static_cast<int32_t>(ay)}, {aw, ah}};
        vkCmdSetScissor(cmd, 0, 1, &dsc);
        viewport_w = static_cast<float>(aw);
        viewport_h = static_cast<float>(ah);
        break;
      }
      case CommandOp::EndPass: {
        if (!in_pass) {
          s = fail_cmd(idx, "end_pass", ": 当前不在 pass 内");
          break;
        }
        vkCmdEndRenderPass(cmd);
        in_pass = false;
        pass_shape_valid = false;
        // 该 pass 已对深度附件做过 loadOp（CLEAR 或 LOAD）并 storeOp=STORE，
        // 从此本帧的深度内容就是"定义过的"了，后续 pass 可以安全地 LOAD。
        if (current_pass_has_depth) depth_written_this_frame = true;
        break;
      }
      case CommandOp::BindPipeline: {
        IPipeline* raw = list.pipeline_at(idx);
        auto* pipe = dynamic_cast<VulkanPipeline*>(raw);
        if (pipe == nullptr || !pipe->has_vk_pipeline()) {
          s = fail_cmd(idx, "bind_pipeline",
                       ": 管线不是本设备的 VulkanPipeline(是否用了纯软件态管线?)");
          break;
        }
        // 【致命坑·深度】管线自带的 VkRenderPass 必须和**当前 pass 实际用的**
        // render pass 在"有没有深度附件"这一项上一致,否则 vkCmdDraw 会被驱动
        // **静默丢弃**——不报错、不崩溃,只留一张干净的清屏色。OBJ 模型"深度错乱
        // /模型不见了"就是一个源。这里只比 has_depth:颜色格式/采样数由
        // create_pipeline 的 shape 决定,target 侧另有既有校验,不在这里重复。
        if (pass_shape_valid) {
          const backend::AttachmentShape& ps = pipe->attachment_shape();
          if (ps.has_depth != pass_shape.has_depth) {
            s = fail_cmd(idx, "bind_pipeline",
                         ps.has_depth
                             ? ": 管线带深度附件,但当前 pass 没有深度附件"
                             : ": 管线不带深度附件,但当前 pass 有深度附件");
            break;
          }
        }
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe->vk_pipeline());
        // 供 draw 判断是否需要补绑兜底索引缓冲（见 CommandOp::Draw 分支的说明）。
        current_pipeline_binds_location0 = pipe->vertex_binding_count() > 0;
        ++stats.pipeline_binds;
        break;
      }
      case CommandOp::BindVertexBuffer: {
        auto* buf = dynamic_cast<VulkanBuffer*>(list.buffer_at(c.resource));
        if (buf == nullptr || buf->vk_buffer() == VK_NULL_HANDLE) {
          s = fail_cmd(idx, "bind_vertex_buffer", ": 缓冲不是本设备的 VulkanBuffer");
          break;
        }
        record_live_resource(c.resource, buf->vk_buffer());
        // 64 位偏移以 off64 为准(见 RecordedCommand::off64 的注释)。
        const VkDeviceSize off = static_cast<VkDeviceSize>(c.off64);
        const VkBuffer vkb = buf->vk_buffer();
        vkCmdBindVertexBuffers(cmd, c.a, 1, &vkb, &off);
        bound_vertex_bindings.insert(c.a);
        break;
      }
      case CommandOp::BindIndexBuffer: {
        auto* buf = dynamic_cast<VulkanBuffer*>(list.buffer_at(c.resource));
        if (buf == nullptr || buf->vk_buffer() == VK_NULL_HANDLE) {
          s = fail_cmd(idx, "bind_index_buffer", ": 缓冲不是本设备的 VulkanBuffer");
          break;
        }
        record_live_resource(c.resource, buf->vk_buffer());
        vkCmdBindIndexBuffer(cmd, buf->vk_buffer(), static_cast<VkDeviceSize>(c.off64),
                             to_vk_index(static_cast<IndexFormat>(c.a)));
        break;
      }
      case CommandOp::Draw: {
        if (!in_pass) {
          s = fail_cmd(idx, "draw", ": 不在 pass 内");
          break;
        }
        // 规则 I：当前管线若声明了顶点 binding 0，而本次录制从没绑过它，
        // 就补绑兜底索引缓冲（内容 0..N-1）。
        //
        // 为什么必须有这一步：fullscreenVS/l2SceneVS/uiOverlayVS/skyVS 的
        // gl_VertexIndex 现在是 Location 0 的 uint 顶点属性，Vulkan 要求
        // 「入口引用到的 binding 必须有绑定」（VUID-vkCmdDraw-None-04007）。
        // 不补的话 SwiftShader 会读到无效顶点数据并**段错误**。
        // 对 sky 那条"只靠内建序号出图"的路径，绑 0,1,2 恰好就是它要的语义。
        if (bound_vertex_bindings.find(0) == bound_vertex_bindings.end() &&
            current_pipeline_binds_location0) {
          if (fallback_index_vb == VK_NULL_HANDLE) {
            s = fail_cmd(idx, "draw",
                         ": 管线需要顶点 binding 0 但调用方没绑，且设备没有兜底索引缓冲"
                         "（规则 I：gl_VertexIndex 是顶点属性，不能留空 binding 去画）");
            break;
          }
          const VkDeviceSize zero_off = 0;
          vkCmdBindVertexBuffers(cmd, 0, 1, &fallback_index_vb, &zero_off);
          bound_vertex_bindings.insert(0);
        }
        vkCmdDraw(cmd, c.a, c.b, c.c, 0);
        ++stats.draw_calls;
        stats.instances += c.b;
        break;
      }
      case CommandOp::DrawIndexed: {
        if (!in_pass) {
          s = fail_cmd(idx, "draw_indexed", ": 不在 pass 内");
          break;
        }
        // first_instance 存在 f[0]（见 vulkan_command.cpp 的 draw_indexed）。
        //
        // 【参数顺序】vkCmdDrawIndexed(cmd, indexCount, instanceCount, firstIndex,
        //                             vertexOffset, firstInstance) —— 共 6 个参数。
        // 曾经这里写成 (…, c.c, first_instance, 0)：把 first_instance 喂给了
        // **vertexOffset**，而真正的 firstInstance 恒为 0。后果是每个切片都
        // 画第 0 个实例（颜色全错），同时顶点索引整体偏移 len(first_instance)
        // —— 切片 k 的最后一个索引因此越界，它对应的那个三角形被整片丢弃。
        // 实测现象：灰色画布平面只剩一半（一个直角三角形），
        // 而几何、CPU 侧缓冲、索引切片全都正确，极难定位。
        const std::uint32_t first_instance = static_cast<std::uint32_t>(c.f[0]);
        const std::uint32_t vertex_offset = static_cast<std::uint32_t>(c.i);
        vkCmdDrawIndexed(cmd, c.a, c.b, c.c, vertex_offset, first_instance);
        ++stats.draw_calls;
        stats.instances += c.b;
        stats.indices += c.a * c.b;
        break;
      }
      case CommandOp::DrawInstanced: {
        if (!in_pass) {
          s = fail_cmd(idx, "draw_instanced", ": 不在 pass 内");
          break;
        }
        // L1 的 draw_instanced 把 first_instance 存在 f[0](见 vulkan_command.cpp)。
        const std::uint32_t first_instance = static_cast<std::uint32_t>(c.f[0]);
        vkCmdDraw(cmd, c.a, c.b, c.c, first_instance);
        ++stats.draw_calls;
        stats.instances += c.b;
        break;
      }
      case CommandOp::PushConstants: {
        IPipeline* raw = list.bound_pipeline();
        auto* pipe = dynamic_cast<VulkanPipeline*>(raw);
        if (pipe == nullptr || pipe->vk_pipeline_layout() == VK_NULL_HANDLE) {
          s = fail_cmd(idx, "push_constants", ": 未绑定本设备的 VulkanPipeline");
          break;
        }
        if (c.payload.size() != c.c) {
          s = fail_cmd(idx, "push_constants", ": payload 长度与 size 不一致");
          break;
        }
        vkCmdPushConstants(cmd, pipe->vk_pipeline_layout(),
                           static_cast<VkShaderStageFlags>(c.a), c.b, c.c, c.payload.data());
        break;
      }
      case CommandOp::SetViewport: {
        // L1 的 set_viewport 编码:f[0]=x, f[1]=y, f[2]=w, f[3]=h, f[4]=minD, f[5]=maxD。
        VkViewport vp{c.f[0], c.f[1], c.f[2], c.f[3], c.f[4], c.f[5]};
        vkCmdSetViewport(cmd, 0, 1, &vp);
        viewport_w = c.f[2];
        viewport_h = c.f[3];
        break;
      }
      case CommandOp::SetScissor: {
        // L1 的 set_scissor 编码:a=x, b=y, width, height(像素坐标原点左上,
        // 与 VkRect2D 的上边缘语义一致,直接使用)。
        VkRect2D r{{static_cast<int32_t>(c.a), static_cast<int32_t>(c.b)}, {c.width, c.height}};
        vkCmdSetScissor(cmd, 0, 1, &r);
        break;
      }
      case CommandOp::BindSampledTexture: {
        // 2026-11-11(回放补齐):这个 case **从来没有被实现过**。
        // 录制侧 bind_sampled_texture 一直会产出本 op(vulkan_command.cpp:792),
        // 但回放 switch 既没有它、也没有 default —— 命令被**静默吞掉**。
        // 结果:凡走 bind_sampled_texture 的管线,提交路径上从不重放
        // vkCmdBindDescriptorSets → 校验层报
        //   "VkPipeline ... statically uses descriptor set 0, but a descriptor
        //    was never bound" → 天空盒路径崩溃/黑屏。
        //
        // 这是 D8(fail-loud)的严重违反:加了新 CommandOp 却忘了回放,没人报错。
        // 所以下面同时补了 default 分支,让同类遗漏以后立刻炸出来。
        if (!in_pass) {
          s = fail_cmd(idx, "bind_sampled_texture", ": 不在 pass 内");
          break;
        }
        // 管线归属必须是**该条命令处**生效的管线,不是录制结束时的绑定。
        // 典型场景:先画天空(slots=0)再画模型(slots=1)是两条不同管线,
        // 用 bound_pipeline() 会拿到"最后那条",layout 与描述符集全错。
        VulkanPipeline* pipe = pipeline_before(idx);
        if (pipe == nullptr || !pipe->has_vk_pipeline()) {
          s = fail_cmd(idx, "bind_sampled_texture", ": 此前没有绑定本设备的 VulkanPipeline");
          break;
        }
        if (!pipe->has_descriptor_set()) {
          s = fail_cmd(idx, "bind_sampled_texture",
                       ": 该管线没有描述符集(sampled_texture_slots==0?),无法重放绑定");
          break;
        }
        // 录制侧把槽位存在 cmd.a(见 vulkan_command.cpp 的 record_sampled_binding)。
        // **命名槽位表(bind_sampled_texture_at)走的也是这条 op** —— 两种语义只有
        // 录制期的"binding 号 vs array 下标"校验不同,回放动作完全一样:
        // 描述符已在录制期写进该管线的 set,这里只需把整个 set 绑上。
        const VkDescriptorSet ds = pipe->vk_descriptor_set();
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe->vk_pipeline_layout(), 0,
                                1, &ds, 0, nullptr);
        break;
      }
      case CommandOp::BindSampledCube: {
        // 命名槽位表里的立方体贴图绑定:与下面 BindSampledTexture 的唯一区别在
        // **录制期**已经做完了(句柄必须是已登记的 cube、采样器必须能带
        // CUBE_COMPATIBLE 位 —— 见 vulkan_command.cpp 的 record_sampled_binding)。
        // 回放侧要做的仍然是"把该管线的描述符集绑上",因为描述符写入
        // (write_sampled_texture)在录制期就已完成,回放只负责让它生效。
        //
        // 单独列一条而不是落进 default:default 是硬失败,不列就一定会炸;
        // 列出来同时说明了"这条 op 是被有意支持的"。
        if (!in_pass) {
          s = fail_cmd(idx, "bind_sampled_cube", ": 不在 pass 内");
          break;
        }
        VulkanPipeline* pipe = pipeline_before(idx);
        if (pipe == nullptr || !pipe->has_vk_pipeline()) {
          s = fail_cmd(idx, "bind_sampled_cube", ": 此前没有绑定本设备的 VulkanPipeline");
          break;
        }
        if (!pipe->has_descriptor_set()) {
          s = fail_cmd(idx, "bind_sampled_cube",
                       ": 该管线没有描述符集(descriptorSlots 为空?),无法重放绑定");
          break;
        }
        const VkDescriptorSet cds = pipe->vk_descriptor_set();
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe->vk_pipeline_layout(), 0,
                                1, &cds, 0, nullptr);
        break;
      }
      default: {
        // D8:未知 op **硬失败**,绝不静默跳过。
        //
        // 之前这里没有 default,于是"录制侧产出了新 CommandOp、回放侧忘了实现"
        // 这类错误会完全无声 —— 天空盒黑屏一整天没人知道原因。
        // 有了这条,任何人新增 CommandOp 忘了回放,第一次提交就会拿到明确错误。
        s = fail_cmd(idx, "unknown_op",
                     ": 回放没有实现该 CommandOp(见 vulkan_command.h 的枚举)");
        break;
      }
    }
    if (!s.ok()) break;
  }

  if (s.ok()) {
    if (in_pass) s = Status::Invalid("submit_device_frame: 帧结束时仍有未 end_pass 的 pass");
    const VkResult er = vkEndCommandBuffer(cmd);
    if (er != VK_SUCCESS && s.ok()) {
      s = Status::InitFailed(fmt_err("submit_device_frame: vkEndCommandBuffer", er));
    }
  }

  if (!s.ok()) {
    // 失败:这一批**从未提交**,命令缓冲里的对象与命令都可立刻丢弃(D8 不提交半帧)。
    // 命令缓冲本身归槽位所有,这里只保证它回到"可复位"状态。
    destroy_now();
    (void)vkResetCommandBuffer(cmd, 0);
    return s;
  }

  // ---- 提交(异步)----
  //
  // 【改造前】这里同步 vkWaitForFences(1s),然后无条件 cleanup() 把 framebuffer /
  // imageView / renderPass 与命令缓冲全部销毁 —— 注释自认"等待必须保留,否则 UAF"。
  // 于是每帧 CPU 录完就干等 GPU,严格串行,这就是"最开始的设计没有多帧并行"。
  //
  // 【现在】提交时挂上本槽位的两个信号量,不等待:
  //   wait   : image_available(slot)  —— 由本帧的 vkAcquireNextImageKHR 信号化;
  //                                    交换链图在它信号前不可写(这正是 acquire 必须
  //                                    带信号量的原因;改造前 acquire 传的是 NULL)。
  //   signal : render_finished(slot)  —— present 会等它,GPU 画完展示端才可用这张图。
  //   fence  : in_flight(slot)        —— 只用来"第 N 帧后复用本槽"时定向等待,
  //                                    以及本槽的延迟销毁。
  // 帧内对象的销毁时机:retire_into_slot() 把对象压到本槽退休栈,由
  // VulkanSyncCore::begin_frame 在该槽 fence 信号之后销毁(见 vulkan_sync_core.cpp)。
  // 这就是"去掉同步等待"的前置条件 —— 没有它,删等待就是 use-after-free。
  {
    const VkPipelineStageFlags wait_stage = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    // 【只有交换链图才等 image_available】2026-11-11 修(VUID-vkQueueSubmit-pWaitSemaphores-03238)
    //
    // image_available 的唯一 signal 来源是 vkAcquireNextImageKHR,那一步只发生在
    // 交换链路径上(vulkan_swapchain.cpp 的 acquire_next_image)。目标若是
    // **离屏目标**(远端的 OffscreenTarget、CLI 出图、gtest 里的离屏渲染),
    // 根本没有 acquire 步骤 —— 此时若仍然无条件把 image_available 挂进
    // pWaitSemaphores,校验层直接报:
    //   "pWaitSemaphores[0] ... is waiting on semaphore ... that has no way to be signaled"
    // 而 GPU 侧会**永远等不到**,该槽 fence 永不 signal → 下一次 begin_frame 等满
    // 超时(实测:SteadyState.InstancedDrawDoesNotAllocateAfterWarmup 报
    // "等待槽位 0 的 fence 超时",随后一连串 vkDestroyBuffer/image/pipeline 在用
    // VUID)。这个信号量本来就是"等图像可用",离屏路径没有图像可等,就不该挂。
    const bool wait_for_acquire = swapchain_image_target && slot.image_available != VK_NULL_HANDLE;
    VkSubmitInfo si{};
    si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    si.commandBufferCount = 1;
    si.pCommandBuffers = &cmd;
    if (wait_for_acquire) {
      si.waitSemaphoreCount = 1;
      si.pWaitSemaphores = &slot.image_available;
      si.pWaitDstStageMask = &wait_stage;
    }
    // render_finished 的**唯一消费者**是交换链路径上的 vkQueuePresentKHR
    // (vulkan_swapchain.cpp 的 pWaitSemaphores)。离屏路径没有 present,没人 wait 它,
    // 于是它一旦被 signal 就**永远停留在 signaled 态**,下一次 submit 再 signal 就撞
    // VUID-vkQueueSubmit-pSignalSemaphores-00067:
    //   "is being signaled ... but it was previously signaled ... and has not since been waited on"
    // 所以:只有交换链图才 signal render_finished;离屏提交既不 wait 也不 signal 信号量,
    // 同步只靠 in_flight fence(它才是离屏路径真正的完成凭据,读回前由
    // wait_latest_frame 定向等待)。
    if (swapchain_image_target) {
      si.signalSemaphoreCount = 1;
      si.pSignalSemaphores = &slot.render_finished;
    }

    // fence 必须先复位再提交:submitted 的 fence 必须处于 unsignaled 状态。
    // (begin_frame 已经等到它 signaled,这里复位它,然后交给 vkQueueSubmit。)
    const VkResult rr = vkResetFences(ctx.device, 1, &slot.in_flight);
    if (rr != VK_SUCCESS) {
      destroy_now();
      return Status::InitFailed(fmt_err("submit_device_frame: vkResetFences", rr));
    }
    const VkResult sr = vkQueueSubmit(ctx.queue, 1, &si, slot.in_flight);
    if (sr != VK_SUCCESS) {
      destroy_now();
      return Status::DeviceLost(fmt_err("submit_device_frame: 提交", sr));
    }
  }

  // 对象交给槽位托管(提交已发出,不能再立刻销毁)。
  retire_into_slot();
  // 推进帧序号:下一帧换到槽 (i+1) % N。注意 submit 路径**不**复位 fence
  // (已在上面的提交前复位并绑定给本帧),所以 end_frame 传 nullptr。
  s = core->end_frame(VK_NULL_HANDLE);
  if (!s.ok()) return s;
  if (out_stats != nullptr) *out_stats = stats;
  return Status::Ok_();
}

}  // namespace magicblocks::backend
