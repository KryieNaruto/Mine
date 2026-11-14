// ????????**??** UI pass ? Vulkan ??????????????
// ????????? ?? ??????"??"??? vkCreateShaderModule ?????
#include <vulkan/vulkan.h>
#include <cstdio>
#include <vector>
#include "magicblocks_shaders.h"

static VKAPI_ATTR VkBool32 VKAPI_CALL cb(VkDebugUtilsMessageSeverityFlagBitsEXT sev,
                                        VkDebugUtilsMessageTypeFlagsEXT,
                                        const VkDebugUtilsMessengerCallbackDataEXT* d, void*) {
  if (d && d->pMessage && ((sev & VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT) ||
                           (sev & VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT)))
    std::printf("[CB] %s\n", d->pMessage);
  std::fflush(stdout);
  return VK_FALSE;
}

int main() {
  VkApplicationInfo ai{VK_STRUCTURE_TYPE_APPLICATION_INFO};
  ai.apiVersion = VK_API_VERSION_1_1;
  const char* layers[] = {"VK_LAYER_KHRONOS_validation"};
  const char* exts[] = {"VK_KHR_surface", "VK_KHR_win32_surface", "VK_EXT_debug_utils"};
  VkInstanceCreateInfo ci{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
  ci.pApplicationInfo = &ai;
  ci.enabledLayerCount = 1; ci.ppEnabledLayerNames = layers;
  ci.enabledExtensionCount = 3; ci.ppEnabledExtensionNames = exts;
  VkInstance inst = VK_NULL_HANDLE;
  if (vkCreateInstance(&ci, nullptr, &inst) != VK_SUCCESS) return 1;
  auto mk = reinterpret_cast<PFN_vkCreateDebugUtilsMessengerEXT>(
      vkGetInstanceProcAddr(inst, "vkCreateDebugUtilsMessengerEXT"));
  VkDebugUtilsMessengerCreateInfoEXT mci{VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT};
  mci.messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT;
  mci.messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT;
  mci.pfnUserCallback = &cb;
  VkDebugUtilsMessengerEXT msgr = VK_NULL_HANDLE;
  if (mk) mk(inst, &mci, nullptr, &msgr);

  unsigned n = 0; vkEnumeratePhysicalDevices(inst, &n, nullptr);
  std::vector<VkPhysicalDevice> pd(n); vkEnumeratePhysicalDevices(inst, &n, pd.data());
  VkPhysicalDevice phys = VK_NULL_HANDLE;
  for (auto p : pd) { VkPhysicalDeviceProperties pr{}; vkGetPhysicalDeviceProperties(p, &pr);
    if (pr.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU) phys = p; }
  float prio = 1.f; VkDeviceQueueCreateInfo q{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
  q.queueCount = 1; q.pQueuePriorities = &prio;
  VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
  dci.queueCreateInfoCount = 1; dci.pQueueCreateInfos = &q;
  VkDevice dev = VK_NULL_HANDLE;
  if (vkCreateDevice(phys, &dci, nullptr, &dev) != VK_SUCCESS) return 1;

  // === ?? UI pass ? Vulkan ???????? vulkan_ui_overlay.cpp?===
  VkDescriptorSetLayoutBinding b{}; b.binding = 0;
  b.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER; b.descriptorCount = 1;
  b.stageFlags = VK_SHADER_STAGE_VERTEX_BIT;
  VkDescriptorSetLayoutCreateInfo l{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
  l.bindingCount = 1; l.pBindings = &b;
  VkDescriptorSetLayout sl = VK_NULL_HANDLE;
  std::printf("dsl=%d\n", (int)vkCreateDescriptorSetLayout(dev, &l, nullptr, &sl));
  VkDescriptorPoolSize ps{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1};
  VkDescriptorPoolCreateInfo dp{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
  dp.maxSets = 1; dp.poolSizeCount = 1; dp.pPoolSizes = &ps;
  VkDescriptorPool pool = VK_NULL_HANDLE;
  std::printf("pool=%d\n", (int)vkCreateDescriptorPool(dev, &dp, nullptr, &pool));
  VkDescriptorSetAllocateInfo dai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
  dai.descriptorPool = pool; dai.descriptorSetCount = 1; dai.pSetLayouts = &sl;
  VkDescriptorSet ds = VK_NULL_HANDLE;
  std::printf("set=%d\n", (int)vkAllocateDescriptorSets(dev, &dai, &ds));
  VkPushConstantRange pcr{};
  pcr.stageFlags = VK_SHADER_STAGE_VERTEX_BIT; pcr.offset = 0; pcr.size = 8;
  VkPipelineLayoutCreateInfo pl{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
  pl.setLayoutCount = 1; pl.pSetLayouts = &sl;
  pl.pushConstantRangeCount = 1; pl.pPushConstantRanges = &pcr;
  VkPipelineLayout layout = VK_NULL_HANDLE;
  std::printf("layout=%d\n", (int)vkCreatePipelineLayout(dev, &pl, nullptr, &layout));
  VkAttachmentDescription att{};
  att.format = VK_FORMAT_R8G8B8A8_UNORM; att.samples = VK_SAMPLE_COUNT_1_BIT;
  att.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD; att.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
  att.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
  att.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
  att.initialLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
  att.finalLayout = VK_IMAGE_LAYOUT_GENERAL;
  VkAttachmentReference ref{0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
  VkSubpassDescription sub{};
  sub.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
  sub.colorAttachmentCount = 1; sub.pColorAttachments = &ref;
  VkSubpassDependency dep{};
  dep.srcSubpass = VK_SUBPASS_EXTERNAL; dep.dstSubpass = 0;
  dep.srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
  dep.dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
  dep.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
  dep.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_READ_BIT;
  VkRenderPassCreateInfo rp{VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO};
  rp.attachmentCount = 1; rp.pAttachments = &att;
  rp.subpassCount = 1; rp.pSubpasses = &sub;
  rp.dependencyCount = 1; rp.pDependencies = &dep;
  VkRenderPass pass = VK_NULL_HANDLE;
  std::printf("pass=%d\n", (int)vkCreateRenderPass(dev, &rp, nullptr, &pass));
  std::printf(">>> createShaderModule(VS)\n"); std::fflush(stdout);
  VkShaderModuleCreateInfo smci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
  smci.codeSize = magicblocks::shaders::kUiOverlayVSSize;
  smci.pCode = magicblocks::shaders::kUiOverlayVS;
  VkShaderModule m = VK_NULL_HANDLE;
  std::printf("<<< r=%d\n", (int)vkCreateShaderModule(dev, &smci, nullptr, &m));
  std::printf("done\n");
  return 0;
}

