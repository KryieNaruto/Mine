// ????????????? Validation ? + BEST_PRACTICES + DebugUtils??
// ??????????????????"??? DebugUtils ????"?????
#include <vulkan/vulkan.h>
#include <cstdio>
#include <cstring>
#include <vector>
#include "magicblocks_shaders.h"

static VKAPI_ATTR VkBool32 VKAPI_CALL cb(VkDebugUtilsMessageSeverityFlagBitsEXT sev,
                                        VkDebugUtilsMessageTypeFlagsEXT,
                                        const VkDebugUtilsMessengerCallbackDataEXT* d, void*) {
  if ((sev & VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT) != 0)
    std::printf("[CB-ERR] %s\n", d && d->pMessage ? d->pMessage : "");
  else if ((sev & VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT) != 0)
    std::printf("[CB-WARN] %s\n", d && d->pMessage ? d->pMessage : "");
  std::fflush(stdout);
  return VK_FALSE;
}

int main() {
  VkApplicationInfo ai{VK_STRUCTURE_TYPE_APPLICATION_INFO};
  ai.apiVersion = VK_API_VERSION_1_1;   // ??????1.1??? 1.3
  const char* layers[] = {"VK_LAYER_KHRONOS_validation"};
  const char* exts[] = {"VK_EXT_debug_utils"};
  VkValidationFeatureEnableEXT en[] = {VK_VALIDATION_FEATURE_ENABLE_BEST_PRACTICES_EXT};
  VkValidationFeaturesEXT vf{VK_STRUCTURE_TYPE_VALIDATION_FEATURES_EXT};
  vf.enabledValidationFeatureCount = 1; vf.pEnabledValidationFeatures = en;
  VkInstanceCreateInfo ci{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
  ci.pApplicationInfo = &ai; ci.pNext = &vf;
  ci.enabledLayerCount = 1; ci.ppEnabledLayerNames = layers;
  ci.enabledExtensionCount = 1; ci.ppEnabledExtensionNames = exts;
  VkInstance inst = VK_NULL_HANDLE;
  VkResult r = vkCreateInstance(&ci, nullptr, &inst);
  std::printf("createInstance=%d\n", (int)r); std::fflush(stdout);
  if (r != VK_SUCCESS) return 1;
  auto mk = reinterpret_cast<PFN_vkCreateDebugUtilsMessengerEXT>(
      vkGetInstanceProcAddr(inst, "vkCreateDebugUtilsMessengerEXT"));
  VkDebugUtilsMessengerEXT msgr = VK_NULL_HANDLE;
  if (mk) {
    VkDebugUtilsMessengerCreateInfoEXT mci{VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT};
    mci.messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT |
                          VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT;
    mci.messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT |
                      VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT |
                      VK_DEBUG_UTILS_MESSAGE_TYPE_PERFORMANCE_BIT_EXT;
    mci.pfnUserCallback = &cb;
    std::printf("createMessenger=%d\n", (int)mk(inst, &mci, nullptr, &msgr)); std::fflush(stdout);
  }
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
  r = vkCreateDevice(phys, &dci, nullptr, &dev);
  std::printf("createDevice=%d\n", (int)r); std::fflush(stdout);
  if (r != VK_SUCCESS) return 1;
  VkShaderModuleCreateInfo smci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
  smci.codeSize = magicblocks::shaders::kUiOverlayVSSize;
  smci.pCode = magicblocks::shaders::kUiOverlayVS;
  VkShaderModule m = VK_NULL_HANDLE;
  std::printf(">>> createShaderModule\n"); std::fflush(stdout);
  r = vkCreateShaderModule(dev, &smci, nullptr, &m);
  std::printf("<<< createShaderModule r=%d m=%p\n", (int)r, (void*)m); std::fflush(stdout);
  std::printf("done\n");
  return 0;
}
