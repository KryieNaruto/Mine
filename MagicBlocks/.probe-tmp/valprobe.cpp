// ????????? Validation ?????????
// ?????pCode ????**????**?????? Validation ????
// ????????????:????????? debug info???????
#include <vulkan/vulkan.h>
#include <cstdio>
#include <vector>
#include "magicblocks_shaders.h"

int main() {
  VkApplicationInfo ai{VK_STRUCTURE_TYPE_APPLICATION_INFO};
  ai.apiVersion = VK_API_VERSION_1_3;
  VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
  ici.pApplicationInfo = &ai;
  VkInstance inst = VK_NULL_HANDLE;
  if (vkCreateInstance(&ici, nullptr, &inst) != VK_SUCCESS) return 1;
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

  // (1) ???????????????
  {
    VkShaderModuleCreateInfo ci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    ci.codeSize = magicblocks::shaders::kUiOverlayVSSize;
    ci.pCode = magicblocks::shaders::kUiOverlayVS;
    VkShaderModule m = VK_NULL_HANDLE;
    std::printf("A real uiOverlayVS -> %d\n", (int)vkCreateShaderModule(dev, &ci, nullptr, &m));
    std::fflush(stdout);
    if (m) vkDestroyShaderModule(dev, m, nullptr);
  }
  // (2) ???? 4 ????? Validation ? Missing OpFunctionEnd??????
  {
    VkShaderModuleCreateInfo ci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    ci.codeSize = magicblocks::shaders::kUiOverlayVSSize - 4;
    ci.pCode = magicblocks::shaders::kUiOverlayVS;
    VkShaderModule m = VK_NULL_HANDLE;
    std::printf("B truncated uiOverlayVS -> %d\n", (int)vkCreateShaderModule(dev, &ci, nullptr, &m));
    std::fflush(stdout);
    if (m) vkDestroyShaderModule(dev, m, nullptr);
  }
  // (3) ??? SPIR-V????????
  {
    static const std::uint32_t junk[8] = {0,0,0,0,0,0,0,0};
    VkShaderModuleCreateInfo ci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    ci.codeSize = sizeof(junk); ci.pCode = junk;
    VkShaderModule m = VK_NULL_HANDLE;
    std::printf("C junk -> %d\n", (int)vkCreateShaderModule(dev, &ci, nullptr, &m));
    std::fflush(stdout);
    if (m) vkDestroyShaderModule(dev, m, nullptr);
  }
  std::printf("done\n");
  return 0;
}
