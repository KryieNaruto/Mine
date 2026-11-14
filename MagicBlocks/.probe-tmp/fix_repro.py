p = r"E:\workspace\myspace\Mine\MagicBlocks\.probe-tmp\repro\repro.cpp"
t = open(p, encoding="utf-8").read()
for a,b in (("VkInstanceCreateInfo ici{VK_INSTANCE_CREATE_INFO};","VkInstanceCreateInfo ici{}; ici.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;"),
            ("VkDeviceQueueCreateInfo qci{VK_DEVICE_QUEUE_CREATE_INFO};","VkDeviceQueueCreateInfo qci{}; qci.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;"),
            ("VkDeviceCreateInfo dci{VK_DEVICE_CREATE_INFO};","VkDeviceCreateInfo dci{}; dci.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;"),
            ("VkShaderModuleCreateInfo smci{VK_SHADER_MODULE_CREATE_INFO};","VkShaderModuleCreateInfo smci{}; smci.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;"),
            ("VkApplicationInfo ai{VK_STRUCTURE_TYPE_APPLICATION_INFO};","VkApplicationInfo ai{}; ai.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;"),
            ("VkDebugUtilsMessengerCreateInfoEXT mci{VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT};","VkDebugUtilsMessengerCreateInfoEXT mci{}; mci.sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT;")):
    t = t.replace(a,b)
open(p,"w",encoding="utf-8",newline="\n").write(t)
print("ok")