// ???????????? vkCreateShaderModule ?**????**???????
// SPIR-V ???????????? vk_swiftshader.dll / ? json????????
// ???"???? 1.1 ???? + ? + ?????"????? 22 ???
#include <vulkan/vulkan.h>
#include <cstdio>
#include <vector>
#include "magicblocks_shaders.h"
using namespace magicblocks::shaders;

static VkDevice dev;
static VKAPI_ATTR VkBool32 VKAPI_CALL cb(VkDebugUtilsMessageSeverityFlagBitsEXT sev,
    VkDebugUtilsMessageTypeFlagsEXT, const VkDebugUtilsMessengerCallbackDataEXT* d, void*) {
  if (d && d->pMessage && (sev & VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT))
    std::printf("[CB-ERR] %s\n", d->pMessage), std::fflush(stdout);
  return VK_FALSE;
}
static void T(const char* tag, const std::uint32_t* c, std::size_t bytes) {
  VkShaderModuleCreateInfo ci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
  ci.codeSize = bytes; ci.pCode = c;
  VkShaderModule m = VK_NULL_HANDLE;
  VkResult r = vkCreateShaderModule(dev, &ci, nullptr, &m);
  std::printf("%-22s %5zuB -> %d\n", tag, bytes, (int)r); std::fflush(stdout);
  if (m) vkDestroyShaderModule(dev, m, nullptr);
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
  if (mk) { VkDebugUtilsMessengerCreateInfoEXT m{VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT};
    m.messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT;
    m.messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT; m.pfnUserCallback = &cb;
    VkDebugUtilsMessengerEXT g; mk(inst, &m, nullptr, &g); }
  unsigned n = 0; vkEnumeratePhysicalDevices(inst, &n, nullptr);
  std::vector<VkPhysicalDevice> pd(n); vkEnumeratePhysicalDevices(inst, &n, pd.data());
  VkPhysicalDevice phys = VK_NULL_HANDLE;
  for (auto p : pd) { VkPhysicalDeviceProperties pr{}; vkGetPhysicalDeviceProperties(p, &pr);
    if (pr.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU) phys = p; }
  float prio = 1.f; VkDeviceQueueCreateInfo q{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
  q.queueCount = 1; q.pQueuePriorities = &prio;
  VkPhysicalDeviceVulkan11Features f11{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES};
  VkPhysicalDeviceVulkan12Features f12{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
  f12.pNext = nullptr; f11.pNext = &f12;
  VkPhysicalDeviceFeatures2 f2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2}; f2.pNext = &f11;
  vkGetPhysicalDeviceFeatures2(phys, &f2);
  f12.descriptorBindingStorageBufferUpdateAfterBind = VK_FALSE;
  VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
  dci.queueCreateInfoCount = 1; dci.pQueueCreateInfos = &q; dci.pNext = &f2;
  if (vkCreateDevice(phys, &dci, nullptr, &dev) != VK_SUCCESS) { std::printf("no dev\n"); return 1; }
  T("kUiOverlayVS", kUiOverlayVS, kUiOverlayVSSize);
  T("kUiOverlayFS", kUiOverlayFS, kUiOverlayFSSize);
  T("kOverlay2dVS", kOverlay2dVS, kOverlay2dVSSize);
  T("kOverlay2dFS", kOverlay2dFS, kOverlay2dFSSize);
  T("kFullscreenVS", kFullscreenVS, kFullscreenVSSize);
  T("kFullscreenFS", kFullscreenFS, kFullscreenFSSize);
  T("kSolidVS", kSolidVS, kSolidVSSize);
  T("kSolidFS", kSolidFS, kSolidFSSize);
  T("kStrokeRibbonVS", kStrokeRibbonVS, kStrokeRibbonVSSize);
  T("kStrokeRibbonFS", kStrokeRibbonFS, kStrokeRibbonFSSize);
  T("kL2SceneVS", kL2SceneVS, kL2SceneVSSize);
  T("kL2SceneFS", kL2SceneFS, kL2SceneFSSize);
  T("kPixelRegressionVS", kPixelRegressionVS, kPixelRegressionVSSize);
  T("kPixelRegressionFS", kPixelRegressionFS, kPixelRegressionFSSize);
  T("kStrokeRibbonVS", kStrokeRibbonVS, kStrokeRibbonVSSize);
  T("kStrokeRibbonFS", kStrokeRibbonFS, kStrokeRibbonFSSize);
  T("kL2SceneVS", kL2SceneVS, kL2SceneVSSize);
  T("kL2SceneFS", kL2SceneFS, kL2SceneFSSize);
  T("kPixelRegressionVS", kPixelRegressionVS, kPixelRegressionVSSize);
  T("kPixelRegressionFS", kPixelRegressionFS, kPixelRegressionFSSize);
  T("kL3SceneVS", kL3SceneVS, kL3SceneVSSize);
  T("kL3SceneFS", kL3SceneFS, kL3SceneFSSize);
  T("kL3SceneTexturedVS", kL3SceneTexturedVS, kL3SceneTexturedVSSize);
  T("kL3SceneTexturedFS", kL3SceneTexturedFS, kL3SceneTexturedFSSize);
  T("kPbrSceneVS", kPbrSceneVS, kPbrSceneVSSize);
  T("kPbrSceneFS", kPbrSceneFS, kPbrSceneFSSize);
  T("kSkyVS", kSkyVS, kSkyVSSize);
  T("kSkyFS", kSkyFS, kSkyFSSize);
  T("kCubeVS", kCubeVS, kCubeVSSize);
  T("kCubeFS", kCubeFS, kCubeFSSize);
  T("kUiOverlayVS truncated-4", kUiOverlayVS, kUiOverlayVSSize - 4);
  std::printf("done\n");
  return 0;
}
