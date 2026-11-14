// 最小复现：只创建实例 + 设备，然后 vkCreateShaderModule 三次
// 1) fullscreenVS  2) fullscreenFS  3) uiOverlayVS
#include <vulkan/vulkan.h>
#include <cstdio>
#include <cstdint>
#include <vector>
#include "magicblocks_shaders.h"

static VKAPI_ATTR VkBool32 VKAPI_CALL cb(VkDebugUtilsMessageSeverityFlagBitsEXT sev,
                                         VkDebugUtilsMessageTypeFlagsEXT,
                                         const VkDebugUtilsMessengerCallbackDataEXT* d, void*) {
  const char* tag = (sev & VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT) ? "ERROR" : "OTHER";
  std::fprintf(stderr, "[%s] %s\n", tag, d->pMessage);
  return VK_FALSE;
}

int main() {
  VkApplicationInfo ai{}; ai.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
  ai.apiVersion = VK_API_VERSION_1_1;
  VkInstanceCreateInfo ici{}; ici.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
  ici.pApplicationInfo = &ai;
  const char* layers[] = {"VK_LAYER_KHRONOS_validation"};
  ici.enabledLayerCount = 1; ici.ppEnabledLayerNames = layers;
  const char* exts[] = {"VK_EXT_debug_utils"};
  ici.enabledExtensionCount = 1; ici.ppEnabledExtensionNames = exts;
  VkInstance inst = VK_NULL_HANDLE;
  VkResult r = vkCreateInstance(&ici, nullptr, &inst);
  std::fprintf(stderr, "vkCreateInstance r=%d\n", (int)r);
  if (r != VK_SUCCESS) return 1;

  auto pfnMsg = (PFN_vkCreateDebugUtilsMessengerEXT)vkGetInstanceProcAddr(inst, "vkCreateDebugUtilsMessengerEXT");
  VkDebugUtilsMessengerEXT msg{};
  if (pfnMsg) {
    VkDebugUtilsMessengerCreateInfoEXT mci{}; mci.sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT;
    mci.messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT;
    mci.messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT;
    mci.pfnUserCallback = cb;
    pfnMsg(inst, &mci, nullptr, &msg);
  }

  uint32_t n = 0; vkEnumeratePhysicalDevices(inst, &n, nullptr);
  std::vector<VkPhysicalDevice> pd(n); vkEnumeratePhysicalDevices(inst, &n, pd.data());
  if (n == 0) { std::fprintf(stderr, "no device\n"); return 1; }
  VkPhysicalDeviceProperties props{}; vkGetPhysicalDeviceProperties(pd[0], &props);
  std::fprintf(stderr, "device=%s\n", props.deviceName);

  float prio = 1.f;
  VkDeviceQueueCreateInfo qci{}; qci.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
  qci.queueFamilyIndex = 0; qci.queueCount = 1; qci.pQueuePriorities = &prio;
  VkDeviceCreateInfo dci{}; dci.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
  dci.queueCreateInfoCount = 1; dci.pQueueCreateInfos = &qci;
  VkDevice dev = VK_NULL_HANDLE;
  r = vkCreateDevice(pd[0], &dci, nullptr, &dev);
  std::fprintf(stderr, "vkCreateDevice r=%d\n", (int)r);
  if (r != VK_SUCCESS) return 1;

  struct T { const char* name; const std::uint32_t* code; std::size_t bytes; };
  const T mods[] = {
    {"fullscreenVS", magicblocks::shaders::kFullscreenVS, magicblocks::shaders::kFullscreenVSSize},
    {"fullscreenFS", magicblocks::shaders::kFullscreenFS, magicblocks::shaders::kFullscreenFSSize},
    {"uiOverlayVS",  magicblocks::shaders::kUiOverlayVS,  magicblocks::shaders::kUiOverlayVSSize},
    {"uiOverlayFS",  magicblocks::shaders::kUiOverlayFS,  magicblocks::shaders::kUiOverlayFSSize},
  };
  for (const auto& m : mods) {
    VkShaderModuleCreateInfo smci{}; smci.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
    smci.codeSize = m.bytes; smci.pCode = m.code;
    VkShaderModule mod = VK_NULL_HANDLE;
    std::fprintf(stderr, ">>> creating %s (%zu bytes, last=%08x)\n", m.name, m.bytes, m.code[m.bytes/4-1]);
    std::fflush(stderr);
    VkResult rr = vkCreateShaderModule(dev, &smci, nullptr, &mod);
    std::fprintf(stderr, "<<< %s r=%d\n\n", m.name, (int)rr);
    std::fflush(stderr);
    if (mod) vkDestroyShaderModule(dev, mod, nullptr);
  }
  vkDestroyDevice(dev, nullptr);
  vkDestroyInstance(inst, nullptr);
  std::fprintf(stderr, "done\n");
  return 0;
}