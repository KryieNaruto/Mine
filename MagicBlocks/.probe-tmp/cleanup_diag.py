import re, sys, io
sys.stdout = io.TextIOWrapper(sys.stdout.buffer, encoding="utf-8", errors="replace")

# --- vulkan_pipeline.cpp: 删除 DIAG-B / DIAG-C 块 ---
p = r"E:\workspace\myspace\Mine\MagicBlocks\src\backend\vulkan\vulkan_pipeline.cpp"
t = open(p, encoding="utf-8").read()
start = t.find("    {\n      // [DIAG-B]")
end = t.find("    const VkResult r = vkCreateShaderModule(ctx_.device, &smci, nullptr, &mod);", start)
print("pipeline diag-b found:", start, end)
if start != -1 and end != -1:
    t = t[:start] + t[end:]
# DIAG-C 块
c_start = t.find("    static int g_call_seq = 0;")
c_end = t.find("    const VkResult r = vkCreateShaderModule(ctx_.device, &smci, nullptr, &mod);")
print("pipeline diag-c:", c_start, c_end)
if c_start != -1 and c_end != -1 and c_start < c_end:
    t = t[:c_start] + t[c_end:]
# 删除 DIAG-C 的返回打印
old = """    const VkResult r = vkCreateShaderModule(ctx_.device, &smci, nullptr, &mod);
    std::fprintf(stderr, "[DIAG-C] #%d -> r=%d mod=%p\\n", seq, static_cast<int>(r),
                 static_cast<const void*>(mod));
    std::fflush(stderr);
    if (r != VK_SUCCESS) return Status::InitFailed(fmt_err("vkCreateShaderModule", r));"""
new = """    const VkResult r = vkCreateShaderModule(ctx_.device, &smci, nullptr, &mod);
    if (r != VK_SUCCESS) return Status::InitFailed(fmt_err("vkCreateShaderModule", r));"""
if old in t:
    t = t.replace(old, new); print("removed diag-c return print")
open(p, "w", encoding="utf-8", newline="\n").write(t)
print("remaining DIAG in pipeline:", t.count("DIAG-"))

# --- vulkan_draw.cpp: 删除 DIAG-D ---
p2 = r"E:\workspace\myspace\Mine\MagicBlocks\src\backend\vulkan\vulkan_draw.cpp"
t = open(p2, encoding="utf-8").read()
old = """  std::fprintf(stderr, "[DIAG-D] draw.make_module words=%zu first=%08x last=%08x\\n",
               words, words ? code[0] : 0u, words ? code[words - 1] : 0u);
  std::fflush(stderr);
  const VkResult rr = vkCreateShaderModule(device, &ci, nullptr, &m);
  std::fprintf(stderr, "[DIAG-D] -> r=%d m=%p\\n", static_cast<int>(rr),
               static_cast<const void*>(m));
  std::fflush(stderr);
  if (rr != VK_SUCCESS) return VK_NULL_HANDLE;"""
new = """  if (vkCreateShaderModule(device, &ci, nullptr, &m) != VK_SUCCESS) return VK_NULL_HANDLE;"""
if old in t:
    t = t.replace(old, new); print("draw diag removed")
open(p2, "w", encoding="utf-8", newline="\n").write(t)
print("remaining DIAG in draw:", t.count("DIAG-"))