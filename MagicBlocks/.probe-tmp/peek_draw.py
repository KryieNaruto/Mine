import re
# --- vulkan_draw.cpp:23-31 ---
p1 = r"E:\workspace\myspace\Mine\MagicBlocks\src\backend\vulkan\vulkan_draw.cpp"
t = open(p1, encoding="utf-8").read()
i = t.find("VkShaderModule make_module(VkDevice device")
print("draw idx", i)
print(t[i-200:i+600])