// ??????????????? vkCreateShaderModule ???
// ?**?????**???????? context ?????????????
#include <vulkan/vulkan.h>
#include <cstdio>
#include <vector>
#include "magicblocks_shaders.h"
using namespace magicblocks::shaders;

static VkInstance g_inst;
static VkDevice g_dev;

static VkResult try_module(const char* tag, const std::uint32_t* code, std::size_t bytes) {
  VkShaderModuleCreateInfo ci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
  ci.codeSize = bytes; ci.pCode = code;
  VkShaderModule m = VK_NULL_HANDLE;
  std::printf(">> %s (bytes=%zu)\n", tag, bytes); std::fflush(stdout);
  VkResult r = vkCreateShaderModule(g_dev, &ci, nullptr, &m);
  std::printf("<< %s result=%d\n", tag, (int)r); std::fflush(stdout);
  if (m) vkDestroyShaderModule(g_dev, m, nullptr);
  return r;
}

int main() {
  VkApplicationInfo ai{VK_STRUCTURE_TYPE_APPLICATION_INFO};
  ai.apiVersion = VK_API_VERSION_1_3;
  VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
  ici.pApplicationInfo = &ai;
  if (vkCreateInstance(&ici, nullptr, &g_inst) != VK_SUCCESS) return 1;
  unsigned n = 0; vkEnumeratePhysicalDevices(g_inst, &n, nullptr);
  std::vector<VkPhysicalDevice> pd(n); vkEnumeratePhysicalDevices(g_inst, &n, pd.data());
  VkPhysicalDevice phys = VK_NULL_HANDLE;
  for (auto p : pd) { VkPhysicalDeviceProperties pr{}; vkGetPhysicalDeviceProperties(p, &pr);
    if (pr.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU) phys = p; }
  float prio = 1.f; VkDeviceQueueCreateInfo q{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
  q.queueCount = 1; q.pQueuePriorities = &prio;
  VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
  dci.queueCreateInfoCount = 1; dci.pQueueCreateInfos = &q;
  if (vkCreateDevice(phys, &dci, nullptr, &g_dev) != VK_SUCCESS) return 1;

  try_module("kUiOverlayVS", kUiOverlayVS, kUiOverlayVSSize);
  try_module("kUiOverlayFS", kUiOverlayFS, kUiOverlayFSSize);
  try_module("kFullscreenVS", kFullscreenVS, kFullscreenVSSize);
  try_module("kFullscreenFS", kFullscreenFS, kFullscreenFSSize);
  try_module("kOverlay2dVS", kOverlay2dVS, kOverlay2dVSSize);
  try_module("kOverlay2dFS", kOverlay2dFS, kOverlay2dFSSize);
  try_module("kSolidVS", kSolidVS, kSolidVSSize);
  try_module("kSolidFS", kSolidFS, kSolidFSSize);
  std::printf("done\n");
  return 0;
}
