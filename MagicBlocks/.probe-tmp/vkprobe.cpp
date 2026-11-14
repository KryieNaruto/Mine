// ???????????? + ??? Validation ????????
#include <vulkan/vulkan.h>
#include <cstdio>
#include <cstring>
#include <vector>
int main() {
  VkApplicationInfo ai{VK_STRUCTURE_TYPE_APPLICATION_INFO};
  ai.apiVersion = VK_API_VERSION_1_3;
  // ????????? BEST_PRACTICES + DEBUG_UTILS?Validation ?? loader ??????
  VkValidationFeatureEnableEXT en[] = {VK_VALIDATION_FEATURE_ENABLE_BEST_PRACTICES_EXT};
  VkValidationFeaturesEXT vf{VK_STRUCTURE_TYPE_VALIDATION_FEATURES_EXT};
  vf.enabledValidationFeatureCount = 1; vf.pEnabledValidationFeatures = en;
  VkInstanceCreateInfo ci{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
  ci.pApplicationInfo = &ai; ci.pNext = &vf;
  VkInstance inst = VK_NULL_HANDLE;
  VkResult r = vkCreateInstance(&ci, nullptr, &inst);
  std::printf("vkCreateInstance=%d\n", (int)r);
  if (r != VK_SUCCESS) return 1;
  unsigned n = 0;
  vkEnumeratePhysicalDevices(inst, &n, nullptr);
  std::vector<VkPhysicalDevice> pd(n);
  vkEnumeratePhysicalDevices(inst, &n, pd.data());
  for (unsigned i = 0; i < n; ++i) {
    VkPhysicalDeviceProperties p{};
    vkGetPhysicalDeviceProperties(pd[i], &p);
    const unsigned best1 = p.limits.maxPushConstantsSize;
    std::printf("dev[%u] name=%s pushConst=%u\n", i, p.deviceName, best1);
  }
  return 0;
}
