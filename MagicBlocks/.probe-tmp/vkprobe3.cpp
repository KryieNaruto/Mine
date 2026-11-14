// ????????????SwiftShader?????? desciptor set layout + pool?
// ????????? Validation ????????"??? spirv-val"???
#include <vulkan/vulkan.h>
#include <cstdio>
#include <vector>
int main() {
  VkApplicationInfo ai{VK_STRUCTURE_TYPE_APPLICATION_INFO};
  ai.apiVersion = VK_API_VERSION_1_3;
  VkInstanceCreateInfo ci{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
  ci.pApplicationInfo = &ai;
  VkInstance inst = VK_NULL_HANDLE;
  if (vkCreateInstance(&ci, nullptr, &inst) != VK_SUCCESS) return 1;
  unsigned n = 0;
  vkEnumeratePhysicalDevices(inst, &n, nullptr);
  std::vector<VkPhysicalDevice> pd(n);
  vkEnumeratePhysicalDevices(inst, &n, pd.data());
  VkPhysicalDevice dev = VK_NULL_HANDLE;
  for (auto p : pd) { VkPhysicalDeviceProperties pr{}; vkGetPhysicalDeviceProperties(p, &pr);
    if (pr.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU) dev = p; }
  if (!dev) { std::printf("no cpu device\n"); return 1; }
  float prio = 1.f; VkDeviceQueueCreateInfo q{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
  q.queueCount = 1; q.pQueuePriorities = &prio;
  VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
  dci.queueCreateInfoCount = 1; dci.pQueueCreateInfos = &q;
  VkDevice d = VK_NULL_HANDLE;
  std::printf("A before vkCreateDevice\n"); std::fflush(stdout);
  VkResult r = vkCreateDevice(dev, &dci, nullptr, &d);
  std::printf("A vkCreateDevice=%d\n", (int)r); std::fflush(stdout);
  if (r != VK_SUCCESS) return 1;
  VkDescriptorSetLayoutBinding b{}; b.binding = 0; b.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
  b.descriptorCount = 1; b.stageFlags = VK_SHADER_STAGE_VERTEX_BIT;
  VkDescriptorSetLayoutCreateInfo l{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
  l.bindingCount = 1; l.pBindings = &b;
  VkDescriptorSetLayout sl = VK_NULL_HANDLE;
  std::printf("B before vkCreateDescriptorSetLayout\n"); std::fflush(stdout);
  r = vkCreateDescriptorSetLayout(d, &l, nullptr, &sl);
  std::printf("B vkCreateDescriptorSetLayout=%d\n", (int)r); std::fflush(stdout);
  return 0;
}
