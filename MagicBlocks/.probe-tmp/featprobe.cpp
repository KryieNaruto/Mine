// ?????? SwiftShader ? vkCreateShaderModule ????? spirv-val ???
// ???????VkDevice ???? features / ??? pNext?
#include <vulkan/vulkan.h>
#include <cstdio>
#include <cstring>
#include <vector>
#include "magicblocks_shaders.h"

static VkDevice make_dev(VkPhysicalDevice phys, bool with_features) {
  float prio = 1.f; VkDeviceQueueCreateInfo q{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
  q.queueCount = 1; q.pQueuePriorities = &prio;
  VkPhysicalDeviceFeatures feat{};
  feat.fillModeNonSolid = VK_TRUE;
  feat.depthClamp = VK_TRUE;
  feat.samplerAnisotropy = VK_TRUE;
  VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
  dci.queueCreateInfoCount = 1; dci.pQueueCreateInfos = &q;
  if (with_features) dci.pEnabledFeatures = &feat;
  VkDevice d = VK_NULL_HANDLE;
  if (vkCreateDevice(phys, &dci, nullptr, &d) != VK_SUCCESS) return VK_NULL_HANDLE;
  return d;
}

static void try_mod(VkDevice dev, const char* tag, const std::uint32_t* code, std::size_t bytes) {
  VkShaderModuleCreateInfo ci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
  ci.codeSize = bytes; ci.pCode = code;
  VkShaderModule m = VK_NULL_HANDLE;
  std::printf(">> %s bytes=%zu\n", tag, bytes); std::fflush(stdout);
  VkResult r = vkCreateShaderModule(dev, &ci, nullptr, &m);
  std::printf("<< %s r=%d m=%p\n", tag, (int)r, (void*)m); std::fflush(stdout);
  if (m) vkDestroyShaderModule(dev, m, nullptr);
}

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
  for (int variant = 0; variant < 2; ++variant) {
    VkDevice dev = make_dev(phys, variant != 0);
    if (!dev) { std::printf("variant %d: no device\n", variant); continue; }
    std::printf("=== variant %d (features=%d) ===\n", variant, variant);
    try_mod(dev, "kUiOverlayVS", magicblocks::shaders::kUiOverlayVS, magicblocks::shaders::kUiOverlayVSSize);
    if (variant == 1) {
      // ????? codeSize ??? 4 ???????????"??"???
      try_mod(dev, "VS size-4", magicblocks::shaders::kUiOverlayVS, magicblocks::shaders::kUiOverlayVSSize - 4);
      try_mod(dev, "VS size-16", magicblocks::shaders::kUiOverlayVS, magicblocks::shaders::kUiOverlayVSSize - 16);
    }
    vkDestroyDevice(dev, nullptr);
  }
  std::printf("done\n");
  return 0;
}
