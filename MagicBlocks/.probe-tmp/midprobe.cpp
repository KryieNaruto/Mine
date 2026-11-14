// ? DebugUtils ? MESSAGE_ID_NAME ?????? messageIdNumber ????
// core ?? GPU-AV ? shader ?? message_id ???????????
#include <vulkan/vulkan.h>
#include <cstdio>
#include <vector>
#include "magicblocks_shaders.h"
static VKAPI_ATTR VkBool32 VKAPI_CALL cb(VkDebugUtilsMessageSeverityFlagBitsEXT sev,
    VkDebugUtilsMessageTypeFlagsEXT, const VkDebugUtilsMessengerCallbackDataEXT* d, void*) {
  if (!d) return VK_FALSE;
  if (d->pMessage && ((sev & VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT) || (sev & VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT))) {
    std::printf("[CB] messageIdNumber=%d messageIdName=%s\n  %s\n",
                d->messageIdNumber, d->pMessageIdName ? d->pMessageIdName : "(null)", d->pMessage);
  }
  std::fflush(stdout);
  return VK_FALSE;
}
int main() {
  VkApplicationInfo ai{VK_STRUCTURE_TYPE_APPLICATION_INFO}; ai.apiVersion = VK_API_VERSION_1_1;
  const char* layers[] = {"VK_LAYER_KHRONOS_validation"};
  const char* exts[] = {"VK_KHR_surface","VK_KHR_win32_surface","VK_EXT_debug_utils"};
  VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
  ici.pApplicationInfo = &ai; ici.enabledLayerCount = 1; ici.ppEnabledLayerNames = layers;
  ici.enabledExtensionCount = 3; ici.ppEnabledExtensionNames = exts;
  VkInstance inst = VK_NULL_HANDLE;
  if (vkCreateInstance(&ici, nullptr, &inst) != VK_SUCCESS) return 1;
  auto mk = reinterpret_cast<PFN_vkCreateDebugUtilsMessengerEXT>(vkGetInstanceProcAddr(inst,"vkCreateDebugUtilsMessengerEXT"));
  VkDebugUtilsMessengerCreateInfoEXT m{VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT};
  m.messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT;
  m.messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT; m.pfnUserCallback = &cb;
  VkDebugUtilsMessengerEXT g; if (mk) mk(inst, &m, nullptr, &g);
  unsigned n = 0; vkEnumeratePhysicalDevices(inst, &n, nullptr);
  std::vector<VkPhysicalDevice> pd(n); vkEnumeratePhysicalDevices(inst, &n, pd.data());
  VkPhysicalDevice phys = VK_NULL_HANDLE;
  for (auto p : pd) { VkPhysicalDeviceProperties pr{}; vkGetPhysicalDeviceProperties(p, &pr);
    std::printf("dev: %s type=%d driver=%u\n", pr.deviceName, (int)pr.deviceType, pr.driverVersion);
    if (pr.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU) phys = p; }
  float prio = 1.f; VkDeviceQueueCreateInfo q{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
  q.queueCount = 1; q.pQueuePriorities = &prio;
  VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
  dci.queueCreateInfoCount = 1; dci.pQueueCreateInfos = &q;
  VkDevice dev = VK_NULL_HANDLE;
  if (vkCreateDevice(phys, &dci, nullptr, &dev) != VK_SUCCESS) return 1;
  // ??????????????????????"???"? messageIdNumber?
  VkShaderModuleCreateInfo ci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
  ci.codeSize = magicblocks::shaders::kUiOverlayVSSize - 4;
  ci.pCode = magicblocks::shaders::kUiOverlayVS;
  VkShaderModule mm = VK_NULL_HANDLE;
  std::printf(">>> truncated ctrl\n"); std::fflush(stdout);
  std::printf("<<< r=%d\n", (int)vkCreateShaderModule(dev, &ci, nullptr, &mm)); std::fflush(stdout);
  std::printf("done\n");
  return 0;
}
