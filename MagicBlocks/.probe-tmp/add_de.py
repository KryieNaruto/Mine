targets = [
 (r"E:\workspace\myspace\Mine\MagicBlocks\src\backend\vulkan\vulkan_draw.cpp",
  """VkShaderModule make_module(VkDevice device, const std::uint32_t* code, std::size_t words) {
  VkShaderModuleCreateInfo ci{};
  ci.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
  ci.codeSize = words * sizeof(std::uint32_t);
  ci.pCode = code;
  VkShaderModule m = VK_NULL_HANDLE;
  if (vkCreateShaderModule(device, &ci, nullptr, &m) != VK_SUCCESS) return VK_NULL_HANDLE;
  return m;
}""",
  """VkShaderModule make_module(VkDevice device, const std::uint32_t* code, std::size_t words) {
  VkShaderModuleCreateInfo ci{};
  ci.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
  ci.codeSize = words * sizeof(std::uint32_t);
  ci.pCode = code;
  VkShaderModule m = VK_NULL_HANDLE;
  std::fprintf(stderr, "[DIAG-D] draw.make_module words=%zu first=%08x last=%08x\\n",
               words, words ? code[0] : 0u, words ? code[words - 1] : 0u);
  std::fflush(stderr);
  const VkResult rr = vkCreateShaderModule(device, &ci, nullptr, &m);
  std::fprintf(stderr, "[DIAG-D] -> r=%d m=%p\\n", static_cast<int>(rr),
               static_cast<const void*>(m));
  std::fflush(stderr);
  if (rr != VK_SUCCESS) return VK_NULL_HANDLE;
  return m;
}"""),
 (r"E:\workspace\myspace\Mine\MagicBlocks\src\backend\vulkan\vulkan_ui_overlay.cpp",
  "  if (vkCreateShaderModule(dev, &ci, nullptr, &m) != VK_SUCCESS) return VK_NULL_HANDLE;",
  """  std::fprintf(stderr, "[DIAG-E] ui.make_module words=%zu first=%08x last=%08x\\n",
               words, words ? code[0] : 0u, words ? code[words - 1] : 0u);
  std::fflush(stderr);
  const VkResult rr = vkCreateShaderModule(dev, &ci, nullptr, &m);
  std::fprintf(stderr, "[DIAG-E] -> r=%d m=%p\\n", static_cast<int>(rr),
               static_cast<const void*>(m));
  std::fflush(stderr);
  if (rr != VK_SUCCESS) return VK_NULL_HANDLE;"""),
]
for p, old, new in targets:
    t = open(p, encoding="utf-8").read()
    c = t.count(old)
    print(p, "count=", c)
    if c != 1:
        print("  SKIP"); continue
    t = t.replace(old, new)
    if "#include <cstdio>" not in t:
        t = t.replace("#include <cstring>", "#include <cstdio>\n#include <cstring>", 1)
        if "#include <cstdio>" not in t:
            t = t.replace("#include <cstring>", "#include <cstdio>\n#include <cstring>", 1)
    open(p, "w", encoding="utf-8", newline="\n").write(t)
    print("  patched")