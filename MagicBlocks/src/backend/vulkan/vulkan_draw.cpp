// MagicBlocks —— Vulkan 后端:离屏自检绘制实现
#include "backend/vulkan/vulkan_draw.h"

#include <array>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <vector>

#include "magicblocks/resources/shader_reflection.h"  // entry_point_name_for_symbol / make_vertex_layout
#include "magicblocks_shaders.h"

#include "backend/vulkan/vulkan_allocator.h"        // VulkanPagingAllocator(自检索引缓冲走页分配器)
#include "backend/vulkan/vulkan_pipeline.h"         // to_vk_vertex_format(反射格式 → VkFormat)
#include "backend/vulkan/vulkan_resource_common.h"  // to_vk_samples(MSAA 共用的唯一一份)
#include "backend/vulkan/vulkan_sync_core.h"        // submit_and_wait_directed(定向等待本次提交)
#include "backend/vulkan/vulkan_target.h"           // find_memory_type / VulkanContext(自检索引缓冲用)

namespace magicblocks::backend {

using namespace magicblocks::device;

namespace {

VkShaderModule make_module(VkDevice device, const std::uint32_t* code, std::size_t words,
                          const char* tag) {
  VkShaderModuleCreateInfo ci{};
  ci.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
  ci.codeSize = words * sizeof(std::uint32_t);
  ci.pCode = code;
  VkShaderModule m = VK_NULL_HANDLE;
  const VkResult r = vkCreateShaderModule(device, &ci, nullptr, &m);
  if (r != VK_SUCCESS) {
    // 失败必须落一行可定位的日志：校验层只会说"pCode 不合法"，
    // 而"哪一份、多长、首尾是什么"才是能直接指向根因的三样东西。
    std::fprintf(stderr,
                 "t=%lld [vk][selftest] vkCreateShaderModule(%s) 失败 vkResult=%d words=%zu codeSize=%zu\n"
                 "    head:",
                 static_cast<long long>(std::chrono::duration_cast<std::chrono::microseconds>(
                     std::chrono::steady_clock::now().time_since_epoch()).count()),
                 tag ? tag : "?", static_cast<int>(r), words,
                 static_cast<std::size_t>(ci.codeSize));
    for (std::size_t i = 0; i < 8 && i < words; ++i) std::fprintf(stderr, " %08X", code[i]);
    std::fprintf(stderr, "\n    tail:");
    for (std::size_t i = (words > 8 ? words - 8 : 0); i < words; ++i) {
      std::fprintf(stderr, " %08X", code[i]);
    }
    std::fprintf(stderr, "\n");
    return VK_NULL_HANDLE;
  }
  return m;
}

// 自检绘制用的「索引载体」顶点缓冲。
//
// 【为什么需要真数据：规则 I】
//
// `gl_VertexIndex` / `gl_InstanceIndex` 在 Slang 里**不能**落成 SV_VertexID /
// SV_InstanceID —— 那会带上 `OpCapability DrawParameters`，部分驱动直接拒收
// （`Unsupported capability 4427`）。唯一可行的载体是**顶点属性**，于是生成器把
// 这两个内建名原样注入成顶点输入：
//
//   location 0 = gl_VertexIndex  (VK_FORMAT_R32_UINT, offset 0)
//   location 1 = gl_InstanceIndex(VK_FORMAT_R32_UINT, offset 4)
//   binding 0, stride = 8
//
// shader 里既然声明了 Location 0/1，管线就**必须**声明它们，且 draw 时必须真的
// 绑一块缓冲。否则：
//   · 不声明 → 校验层报 "pVertexAttributeDescriptions does not have a Location 0,
//     but [VK_SHADER_STAGE_VERTEX_BIT] has [Input variable, Location 0, ...]"，
//     真机驱动按未定义行为处理，顶点序号可能全 0 → 四边形塌成零面积 → 静默全黑；
//   · 声明了却没绑 → VUID-vkCmdDraw-None-04007。
//
// 顶点坐标仍由 shader 用序号算出来（这是 GLSL 里 gl_VertexIndex 的原始用法），
// 所以载体里第 i 个顶点的 vertex_index **不是** i，而是 shader 的角点表下标。
//
// fullscreenVS / l2SceneVS 里是
//   kCorners[6] = {(-1,-1),(1,-1),(1,1),(-1,-1),(1,1),(-1,1)}
//   corner = kCorners[v.gl_VertexIndex]
// 即"左下、右下、右上"+"左下、右上、左上"两个三角形。这是 6 个角点的
// TRIANGLE_LIST 排布，所以载体里的顶点序号就是 **0,1,2,3,4,5**；
// 写成 0,1,2,0,1,2（4 角 strip 时代的产物）只会把第一个三角形画两遍，
// 四边形只剩一半，而且不报错 —— 只能靠 golden 差异发现。
constexpr std::uint32_t kSelftestQuadVertices = 6;
// 自检网格的实例数（shader 里是 4x4 = 16，见 fullscreen.vert / l2_scene.vert 的 kCols）。
constexpr std::uint32_t kSelftestInstances = 16;

// 载体元素布局：与反射契约逐字段一致（location 0 @0、location 1 @4，stride 8）。
//
// 【别把这块缓冲当成"索引缓冲"去理解】它名字里有 index，但它是**顶点缓冲**：
// 每 8 字节是一个顶点，前 4 字节是 gl_VertexIndex，后 4 字节是 gl_InstanceIndex。
// 历史坑：这里原来是 6 个裸 uint（stride 4），与契约的 stride 8 不符 —— 直接拿来
// 声明 binding 0 会让第 2 个顶点起全部错位，而且零报错。
struct SelftestIndexVertex {
  std::uint32_t vertex_index;
  std::uint32_t instance_index;  // 逐 (顶点, 实例) 递增：实例号不是 draw 参数能提供
};
static_assert(sizeof(SelftestIndexVertex) == 8,
              "载体必须逐字节等于反射契约的 stride 8，否则顶点从第 2 个起错位且零报错");

// 自检用的小块顶点缓冲。走 L1 分页分配器（G4「全仓零裸分配」：不许 vkAllocateMemory /
// vkMapMemory —— 那会让内存路径变成两条，页淘汰与在飞帧统计都漏掉它）。
// 返回 VkBuffer；page_id 由 out_page 带回，用完必须 release_image_page。
VkBuffer make_selftest_index_buffer(const VulkanContext& ctx, u64 frame_index,
                                    std::uint32_t* out_page) {
  constexpr std::uint32_t kNoPage = 0xFFFFFFFFu;
  *out_page = kNoPage;
  if (ctx.allocator == nullptr) return VK_NULL_HANDLE;

  // 顶点序号原样 0..5：shader 的 kCorners 是 6 角点 TRIANGLE_LIST 排布
  // （(-1,-1),(1,-1),(1,1) / (-1,-1),(1,1),(-1,1)），不是旧的 4 角 strip。
  // 曾经写成 {0,1,2,0,1,2}（4 角 strip 时代的产物），结果四边形只画出半个三角，
  // 且不报任何错 —— 只能靠 golden 差异发现。
  constexpr std::uint32_t kCornerIndices[kSelftestQuadVertices] = {0u, 1u, 2u, 3u, 4u, 5u};
  // 摊平载体：第 (i, n) 个元素 = { 角点序号[i], 实例号 }。
  // 实例号带上帧偏移（与原 firstInstance 语义一致：帧 1 从 1 起，实例 16 落到网格外）。
  SelftestIndexVertex verts[kSelftestQuadVertices * kSelftestInstances];
  for (std::uint32_t n = 0; n < kSelftestInstances; ++n) {
    for (std::uint32_t i = 0; i < kSelftestQuadVertices; ++i) {
      SelftestIndexVertex& v = verts[n * kSelftestQuadVertices + i];
      v.vertex_index = kCornerIndices[i];
      v.instance_index = n + static_cast<std::uint32_t>(frame_index & 1u);
    }
  }
  VkBufferCreateInfo bci{};
  bci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
  bci.size = sizeof(verts);
  bci.usage = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT;
  bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
  VkBuffer buf = VK_NULL_HANDLE;
  if (vkCreateBuffer(ctx.device, &bci, nullptr, &buf) != VK_SUCCESS) return VK_NULL_HANDLE;

  VkMemoryRequirements req{};
  vkGetBufferMemoryRequirements(ctx.device, buf, &req);
  VulkanPagingAllocator::ImagePageRequest page_req;
  page_req.size = req.size;
  page_req.alignment = req.alignment;
  page_req.memory_type_bits = req.memoryTypeBits;
  page_req.device_local = false;  // HOST_VISIBLE|COHERENT 且常驻映射
  // 【t52 t20】用途:顶点/索引缓冲的 CPU 侧直写副本 —— **真需要 CPU 访问**。
  page_req.purpose = "vertex";
  page_req.needs_cpu_access = true;
  auto page = ctx.allocator->allocate_image_page(page_req);
  if (!page.ok()) {
    vkDestroyBuffer(ctx.device, buf, nullptr);
    return VK_NULL_HANDLE;
  }
  const std::uint32_t page_id = page.value().page_id;
  const Status bind =
      ctx.allocator->bind_buffer_page(page_id, reinterpret_cast<std::uintptr_t>(buf));
  void* mapped = bind.ok() ? ctx.allocator->image_page_mapped_ptr(page_id) : nullptr;
  if (mapped == nullptr) {
    ctx.allocator->release_image_page(page_id);
    vkDestroyBuffer(ctx.device, buf, nullptr);
    return VK_NULL_HANDLE;
  }
  std::memcpy(mapped, verts, sizeof(verts));
  *out_page = page_id;
  return buf;
}

}  // namespace

Status draw_selftest_grid(const VulkanContext& ctx, OffscreenTarget* target, u64 frame_index,
                          SelftestShaders shaders_kind) {
  if (!target) return Status::Invalid("draw: target 为空");
  VkImage color = target->color_image();
  if (!color) return Status::Unsupported("draw: 目标无颜色附件");

  // 两套 shader 都是「6 顶点(两个三角形)unit quad + 16 实例」的形状,差别只在配色与清屏色。
  const bool l2 = (shaders_kind == SelftestShaders::L2Scene);
  const std::uint32_t* vs_code = l2 ? shaders::kL2SceneVS : shaders::kFullscreenVS;
  const std::size_t vs_bytes = l2 ? shaders::kL2SceneVSSize : shaders::kFullscreenVSSize;
  const std::uint32_t* fs_code = l2 ? shaders::kL2SceneFS : shaders::kFullscreenFS;
  const std::size_t fs_bytes = l2 ? shaders::kL2SceneFSSize : shaders::kFullscreenFSSize;

  VkShaderModule vs = make_module(ctx.device, vs_code, vs_bytes / sizeof(std::uint32_t),
                                  l2 ? "l2SceneVS" : "fullscreenVS");
  VkShaderModule fs = make_module(ctx.device, fs_code, fs_bytes / sizeof(std::uint32_t),
                                  l2 ? "l2SceneFS" : "fullscreenFS");
  if (!vs || !fs) {
    if (vs) vkDestroyShaderModule(ctx.device, vs, nullptr);
    if (fs) vkDestroyShaderModule(ctx.device, fs, nullptr);
    return Status::InitFailed("draw: 创建 shader module 失败");
  }

  // 渲染过程:颜色附件初值 CLEAR(黑色),末态 GENERAL 以便读回
  //
  // MSAA:采样数必须取自目标本身。这里曾经硬编码 VK_SAMPLE_COUNT_1_BIT,
  // 于是即使目标图像是 4 采样,render pass 仍按 1 采样描述 →
  // framebuffer 与 pass 的采样数不一致,完整校验层会报错、不报错时表现为
  // "根本没抗锯齿"。samples > 1 时再挂一张单采样 resolve 附件(见下)。
  const std::uint32_t samples = target->samples() == 0 ? 1u : target->samples();
  const VkSampleCountFlagBits vk_samples = to_vk_samples(samples);

  VkAttachmentDescription atts[2] = {};
  atts[0].format = to_vk_format(target->color_format());
  atts[0].samples = vk_samples;
  atts[0].loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
  atts[0].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
  atts[0].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
  atts[0].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
  atts[0].initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
  atts[0].finalLayout = VK_IMAGE_LAYOUT_GENERAL;

  const bool resolve = (samples > 1);
  if (resolve) {
    // 多重采样颜色 → 单采样 resolve 目标。resolve 结果就是"读回看到的那张图"。
    atts[1].format = to_vk_format(target->color_format());
    atts[1].samples = VK_SAMPLE_COUNT_1_BIT;
    atts[1].loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    atts[1].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    atts[1].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    atts[1].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    atts[1].initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    atts[1].finalLayout = VK_IMAGE_LAYOUT_GENERAL;  // 与单采样路径一致,读回约定不变
  }

  VkAttachmentReference ref{0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
  VkAttachmentReference resolve_ref{1, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
  VkSubpassDescription sub{};
  sub.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
  sub.colorAttachmentCount = 1;
  sub.pColorAttachments = &ref;
  sub.pResolveAttachments = resolve ? &resolve_ref : nullptr;

  VkRenderPassCreateInfo rpci{};
  rpci.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
  rpci.attachmentCount = resolve ? 2u : 1u;
  rpci.pAttachments = atts;
  rpci.subpassCount = 1;
  rpci.pSubpasses = &sub;
  VkRenderPass rp = VK_NULL_HANDLE;
  VkResult r = vkCreateRenderPass(ctx.device, &rpci, nullptr, &rp);
  if (r != VK_SUCCESS) {
    vkDestroyShaderModule(ctx.device, vs, nullptr);
    vkDestroyShaderModule(ctx.device, fs, nullptr);
    return Status::InitFailed(fmt_err("vkCreateRenderPass", r));
  }

  VkImageViewCreateInfo vci{};
  vci.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
  vci.image = color;
  vci.viewType = VK_IMAGE_VIEW_TYPE_2D;
  vci.format = to_vk_format(target->color_format());
  vci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
  VkImageView view = VK_NULL_HANDLE;
  r = vkCreateImageView(ctx.device, &vci, nullptr, &view);
  if (r != VK_SUCCESS) {
    vkDestroyRenderPass(ctx.device, rp, nullptr);
    vkDestroyShaderModule(ctx.device, vs, nullptr);
    vkDestroyShaderModule(ctx.device, fs, nullptr);
    return Status::InitFailed(fmt_err("vkCreateImageView", r));
  }

  const Extent2D ext = target->extent();

  // MSAA 的 resolve 目标视图(单采样颜色图像)。samples == 1 时保持 VK_NULL_HANDLE,
  // 下面的 framebuffer 就还是"只有一个附件"的老样子(逐字节不变的前提)。
  VkImageView resolve_view = VK_NULL_HANDLE;
  if (resolve) {
    VkImageViewCreateInfo rci = vci;
    rci.image = target->resolve_image();
    if (rci.image == VK_NULL_HANDLE) {
      vkDestroyImageView(ctx.device, view, nullptr);
      vkDestroyRenderPass(ctx.device, rp, nullptr);
      vkDestroyShaderModule(ctx.device, vs, nullptr);
      vkDestroyShaderModule(ctx.device, fs, nullptr);
      return Status::InitFailed("draw: 目标 samples>1 但没有 resolve 图像(OffscreenTarget::init 未建)");
    }
    r = vkCreateImageView(ctx.device, &rci, nullptr, &resolve_view);
    if (r != VK_SUCCESS) {
      vkDestroyImageView(ctx.device, view, nullptr);
      vkDestroyRenderPass(ctx.device, rp, nullptr);
      vkDestroyShaderModule(ctx.device, vs, nullptr);
      vkDestroyShaderModule(ctx.device, fs, nullptr);
      return Status::InitFailed(fmt_err("vkCreateImageView(resolve)", r));
    }
  }

  const VkImageView fb_views[2] = {view, resolve_view};
  VkFramebufferCreateInfo fci{};
  fci.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
  fci.renderPass = rp;
  fci.attachmentCount = resolve ? 2u : 1u;
  fci.pAttachments = fb_views;
  fci.width = ext.width;
  fci.height = ext.height;
  fci.layers = 1;
  VkFramebuffer fb = VK_NULL_HANDLE;
  r = vkCreateFramebuffer(ctx.device, &fci, nullptr, &fb);
  if (r != VK_SUCCESS) {
    if (resolve_view != VK_NULL_HANDLE) {
      vkDestroyImageView(ctx.device, resolve_view, nullptr);
    }
    vkDestroyImageView(ctx.device, view, nullptr);
    vkDestroyRenderPass(ctx.device, rp, nullptr);
    vkDestroyShaderModule(ctx.device, vs, nullptr);
    vkDestroyShaderModule(ctx.device, fs, nullptr);
    return Status::InitFailed(fmt_err("vkCreateFramebuffer", r));
  }

  // 管线:无顶点缓冲,4x4 色块靠 gl_InstanceIndex 驱动(不写"场景")
  VkPipelineShaderStageCreateInfo stages[2] = {};
  stages[0].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
  stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
  stages[0].module = vs;
  // pName 必须是 SPIR-V 里真实的 OpEntryPoint 名字。
  // Slang 多入口模块之后不再叫 "main"，而是按入口命名：
  //   screen 模块 fullscreenVS/fullscreenFS、screen 模块 l2SceneVS/l2SceneFS。
  // 传 "main" 会被校验层判 VUID-...-pName-00707 并导致建管线失败。
  //
  // 名字从反射表按 symbol 反查，不在两处各写一遍字面量：写错的后果是建管线
  // 失败后访问违例崩溃，而症状看起来像"渲染坏了"，极难归因。
  const char* vs_entry =
      resources::reflect::entry_point_name_for_symbol(l2 ? "kL2SceneVS" : "kFullscreenVS");
  const char* fs_entry =
      resources::reflect::entry_point_name_for_symbol(l2 ? "kL2SceneFS" : "kFullscreenFS");
  if (vs_entry == nullptr || fs_entry == nullptr) {
    return Status::Invalid("VulkanDraw::selftest: 反射表里查不到 screen 模块的入口名"
                           "（kFullscreenVS/kFullscreenFS 或 kL2SceneVS/kL2SceneFS 未登记）");
  }
  stages[0].pName = vs_entry;
  stages[1] = stages[0];
  stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
  stages[1].module = fs;
  stages[1].pName = fs_entry;

  // 顶点输入：按**反射契约**生成，不再留空。
  //
  // 【旧口径为什么不成立】这里原来写着「顶点输入故意留空，自检管线唯一的数据来源
  // 是真实顶点缓冲」。它错在把「我不需要额外属性」当成了「shader 没声明属性」：
  // 规则 I 之后 fullscreenVS / l2SceneVS **明确声明了** Location 0/1 两个 uint 输入，
  // 管线留空就会：
  //   · 校验层每次建管线都报 VK_ERROR（"does not have a Location 0, but ...
  //     has [Input variable, Location 0, v.gl_VertexIndex]"），长期没人读；
  //   · 驱动侧按未定义行为处理，顶点序号可能恒 0 → 四边形零面积 → 静默全黑。
  //
  // 现在按三元组从烘焙契约生成（location / format / offset / stride 全来自反射）。
  // 注意 `entry` 要的是 **OpEntryPoint 名**（"fullscreenVS"），不是 C++ 数组名
  // （"kFullscreenVS"）—— 上面的 vs_entry 已经按 symbol 反查过，这里直接复用。
  auto selftest_layout =
      resources::reflect::make_vertex_layout(resources::reflect::EntryKey{
          "screen", vs_entry, "vertex"});
  if (!selftest_layout.ok()) {
    vkDestroyFramebuffer(ctx.device, fb, nullptr);
    if (resolve_view != VK_NULL_HANDLE) vkDestroyImageView(ctx.device, resolve_view, nullptr);
    vkDestroyImageView(ctx.device, view, nullptr);
    vkDestroyRenderPass(ctx.device, rp, nullptr);
    vkDestroyShaderModule(ctx.device, vs, nullptr);
    vkDestroyShaderModule(ctx.device, fs, nullptr);
    return Status::Invalid("VulkanDraw::selftest: 顶点输入布局无法从反射契约生成（入口 screen/" +
                           std::string(vs_entry) + "/vertex）: " + selftest_layout.message());
  }
  std::vector<VkVertexInputBindingDescription> vi_bindings;
  std::vector<VkVertexInputAttributeDescription> vi_attrs;
  for (const auto& b : selftest_layout.value().bindings) {
    VkVertexInputBindingDescription vbd{};
    vbd.binding = b.binding;
    vbd.stride = b.stride;
    vbd.inputRate = b.instanced ? VK_VERTEX_INPUT_RATE_INSTANCE : VK_VERTEX_INPUT_RATE_VERTEX;
    vi_bindings.push_back(vbd);
  }
  for (const auto& a : selftest_layout.value().attributes) {
    VkVertexInputAttributeDescription vad{};
    vad.location = a.location;
    vad.binding = a.binding;
    vad.format = to_vk_vertex_format(a.format);
    vad.offset = a.offset;
    vi_attrs.push_back(vad);
  }
  VkPipelineVertexInputStateCreateInfo vi{};
  vi.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
  vi.vertexBindingDescriptionCount = static_cast<std::uint32_t>(vi_bindings.size());
  vi.pVertexBindingDescriptions = vi_bindings.empty() ? nullptr : vi_bindings.data();
  vi.vertexAttributeDescriptionCount = static_cast<std::uint32_t>(vi_attrs.size());
  vi.pVertexAttributeDescriptions = vi_attrs.empty() ? nullptr : vi_attrs.data();
  VkPipelineInputAssemblyStateCreateInfo ia{};
  ia.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
  // 拓扑必须与所用着色器的 gl_VertexIndex 约定一致:
  //   - fullscreen.vert:6 顶点 TRIANGLE_LIST 四边形(左下,右下,右上)+(左下,右上,左上)
  //   - l2_scene.vert  :同样的 6 顶点 TRIANGLE_LIST 排布
  // 这里曾硬编码 TRIANGLE_STRIP + 4 顶点 —— 对 fullscreen.vert 只会画出三角形
  // (0,1,2):四边形缺一半、实例 0 的标定点也落不进去,而且不报任何错。
  // 与 resources::PrimitiveType 的口径也一致:vulkan_pipeline.cpp 的
  // to_vk_topology 对非 LineList 一律给 TRIANGLE_LIST。
  ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
  VkViewport vp{0.f, 0.f, static_cast<float>(ext.width), static_cast<float>(ext.height), 0.f, 1.f};
  VkRect2D sc{{0, 0}, {ext.width, ext.height}};
  VkPipelineViewportStateCreateInfo vps{};
  vps.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
  vps.viewportCount = 1;
  vps.pViewports = &vp;
  vps.scissorCount = 1;
  vps.pScissors = &sc;
  VkPipelineRasterizationStateCreateInfo rs{};
  rs.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
  rs.polygonMode = VK_POLYGON_MODE_FILL;
  rs.cullMode = VK_CULL_MODE_NONE;
  rs.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
  rs.lineWidth = 1.f;
  VkPipelineMultisampleStateCreateInfo ms{};
  ms.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
  // 断点 A(本任务的核心):这里曾经硬编码 VK_SAMPLE_COUNT_1_BIT。
  // 必须与 render pass 附件的采样数一致,否则 vkCmdDraw 被静默丢弃
  // (不报错,只留清屏色)或被校验层判为 framebuffer 不匹配。
  ms.rasterizationSamples = vk_samples;
  ms.sampleShadingEnable = VK_FALSE;  // 不做 per-sample shading(性能);MSAA 不需要它
  ms.minSampleShading = 0.0f;
  VkPipelineColorBlendAttachmentState cba{};
  cba.colorWriteMask = 0xF;
  cba.blendEnable = VK_FALSE;
  VkPipelineColorBlendStateCreateInfo cb{};
  cb.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
  cb.attachmentCount = 1;
  cb.pAttachments = &cba;
  VkPipelineLayoutCreateInfo plci{};
  plci.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
  VkPipelineLayout layout = VK_NULL_HANDLE;
  r = vkCreatePipelineLayout(ctx.device, &plci, nullptr, &layout);
  if (r != VK_SUCCESS) {
    vkDestroyFramebuffer(ctx.device, fb, nullptr);
    if (resolve_view != VK_NULL_HANDLE) vkDestroyImageView(ctx.device, resolve_view, nullptr);
    vkDestroyImageView(ctx.device, view, nullptr);
    vkDestroyRenderPass(ctx.device, rp, nullptr);
    vkDestroyShaderModule(ctx.device, vs, nullptr);
    vkDestroyShaderModule(ctx.device, fs, nullptr);
    return Status::InitFailed(fmt_err("vkCreatePipelineLayout", r));
  }

  VkGraphicsPipelineCreateInfo pci{};
  pci.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
  pci.stageCount = 2;
  pci.pStages = stages;
  pci.pVertexInputState = &vi;
  pci.pInputAssemblyState = &ia;
  pci.pViewportState = &vps;
  pci.pRasterizationState = &rs;
  pci.pMultisampleState = &ms;
  pci.pColorBlendState = &cb;
  pci.layout = layout;
  pci.renderPass = rp;
  VkPipeline pipe = VK_NULL_HANDLE;
  r = vkCreateGraphicsPipelines(ctx.device, VK_NULL_HANDLE, 1, &pci, nullptr, &pipe);

  Status out = Status::Ok_();
  if (r != VK_SUCCESS) {
    out = Status::InitFailed(fmt_err("vkCreateGraphicsPipelines", r));
  } else {
    // 记录帧:清屏 → 绑索引缓冲 → 重建 Viewport → 16 个实例一次画完
    constexpr std::uint32_t kNoPage = 0xFFFFFFFFu;
    std::uint32_t vb_page = kNoPage;
    VkBuffer vb = make_selftest_index_buffer(ctx, frame_index, &vb_page);
    if (vb == VK_NULL_HANDLE) {
      out = Status::InitFailed("draw: 创建自检索引顶点缓冲失败");
    } else {
    VkCommandBufferAllocateInfo cai{};
    cai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    cai.commandPool = ctx.cmd_pool;
    cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cai.commandBufferCount = 1;
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    vkAllocateCommandBuffers(ctx.device, &cai, &cmd);
    VkCommandBufferBeginInfo bi{};
    bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer(cmd, &bi);
    VkClearValue clear{};
    if (l2) {
      // L2:深蓝清屏(0.05/0.08/0.20),与 L0 的纯黑逐像素可区分。
      clear.color = {{0.05f, 0.08f, 0.20f, 1.f}};
    } else {
      // L0:纯黑清屏。
      clear.color = {{0.f, 0.f, 0.f, 1.f}};
    }
    VkRenderPassBeginInfo rbi{};
    rbi.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
    rbi.renderPass = rp;
    rbi.framebuffer = fb;
    rbi.renderArea = sc;
    rbi.clearValueCount = 1;
    rbi.pClearValues = &clear;
    vkCmdBeginRenderPass(cmd, &rbi, VK_SUBPASS_CONTENTS_INLINE);
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
    // 绑定索引载体缓冲：管线声明了 binding 0 就必须真绑一块（VUID-vkCmdDraw-None-04007），
    // 否则驱动读到无效顶点数据 —— 画面静默全黑，一句话都不报。
    // stride 已由反射契约决定为 8，与 SelftestIndexVertex 逐字节一致。
    const VkDeviceSize vb_offset = 0;
    vkCmdBindVertexBuffers(cmd, 0, 1, &vb, &vb_offset);
    // 载体是 VERTEX-rate 单流：实例号必须来自载体本身，不能靠 firstInstance，
    // 也不能靠 instanceCount —— 顶点属性取址只按 vertexIndex 走。
    // 所以摊平成一次 draw(顶点数×实例数, 1, 0, 0)。
    vkCmdDraw(cmd, kSelftestQuadVertices * kSelftestInstances, 1, 0, 0);
    vkCmdEndRenderPass(cmd);
    vkEndCommandBuffer(cmd);

    VkSubmitInfo si{};
    si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    si.commandBufferCount = 1;
    si.pCommandBuffers = &cmd;
    // 【2026-11-11】原来是 vkQueueSubmit(…, VK_NULL_HANDLE) + vkQueueWaitIdle:
    // 一个 queue 级全停。这里要的其实只是"这本函数返回前 GPU 已经画完" ——
    // 因为紧随其后就要销毁 pipeline / framebuffer / view,并且调用方会立刻读回。
    // 改成"提交并定向等待这一次提交"(槽位 fence 或临时 fence),不碰队列全局状态。
    Status sub = submit_and_wait_directed(ctx, cmd, 1'000'000'000ull);    vkFreeCommandBuffers(ctx.device, ctx.cmd_pool, 1, &cmd);
    if (!sub.ok()) out = Status::InitFailed("draw 提交: " + sub.message);
    }

    // 缓冲必须等提交完成后再销毁（上面已定向等待），早于命令缓冲释放则悬垂。
    if (vb != VK_NULL_HANDLE) {
      vkDestroyBuffer(ctx.device, vb, nullptr);
      // 先销毁 buffer 再归还页：页里映射的内存由分配器统一管理，不能 vkFreeMemory。
      if (vb_page != kNoPage) ctx.allocator->release_image_page(vb_page);
    }
  }

  if (pipe) vkDestroyPipeline(ctx.device, pipe, nullptr);
  vkDestroyPipelineLayout(ctx.device, layout, nullptr);
  vkDestroyFramebuffer(ctx.device, fb, nullptr);
  if (resolve_view != VK_NULL_HANDLE) vkDestroyImageView(ctx.device, resolve_view, nullptr);
  vkDestroyImageView(ctx.device, view, nullptr);
  vkDestroyRenderPass(ctx.device, rp, nullptr);
  vkDestroyShaderModule(ctx.device, vs, nullptr);
  vkDestroyShaderModule(ctx.device, fs, nullptr);
  return out;
}

}  // namespace magicblocks::backend
