// ?????????????? Validation ????????
#include <vulkan/vulkan.h>
#include <cstdio>
int main() {
  VkApplicationInfo ai{VK_STRUCTURE_TYPE_APPLICATION_INFO};
  ai.apiVersion = VK_API_VERSION_1_3;
  VkInstanceCreateInfo ci{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
  ci.pApplicationInfo = &ai;
  VkInstance inst = VK_NULL_HANDLE;
  if (vkCreateInstance(&ci, nullptr, &inst) != VK_SUCCESS) { std::printf("no instance\n"); return 1; }
  unsigned n = 0;
  vkEnumerateInstanceLayerProperties(&n, nullptr);
  VkLayerProperties* lp = new VkLayerProperties[n ? n : 1];
  vkEnumerateInstanceLayerProperties(&n, lp);
  for (unsigned i = 0; i < n; ++i) std::printf("layer: %s\n", lp[i].layerName);
  unsigned e = 0;
  vkEnumerateInstanceExtensionProperties(nullptr, &e, nullptr);
  VkExtensionProperties* ep = new VkExtensionProperties[e ? e : 1];
  vkEnumerateInstanceExtensionProperties(nullptr, &e, ep);
  for (unsigned i = 0; i < e; ++i) std::printf("ext: %s\n", ep[i].extensionName);
  delete[] lp; delete[] ep;
  return 0;
}
