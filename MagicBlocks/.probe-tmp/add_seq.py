p = r"E:\workspace\myspace\Mine\MagicBlocks\src\backend\vulkan\vulkan_pipeline.cpp"
t = open(p, encoding="utf-8").read()
old = """    std::fprintf(stderr,
                 "[DIAG-C] sType=%d codeSize=%llu pCode=%p stage=%d devicesz=%zu\\n","""
new = """    static int g_call_seq = 0;
    const int seq = ++g_call_seq;
    std::fprintf(stderr, "[DIAG-C] #%d\\n", seq);
    std::fprintf(stderr,
                 "[DIAG-C] sType=%d codeSize=%llu pCode=%p stage=%d devicesz=%zu\\n","""
assert t.count(old) == 1
t = t.replace(old, new)
old2 = """    const VkResult r = vkCreateShaderModule(ctx_.device, &smci, nullptr, &mod);
    if (r != VK_SUCCESS) return Status::InitFailed(fmt_err("vkCreateShaderModule", r));"""
new2 = """    const VkResult r = vkCreateShaderModule(ctx_.device, &smci, nullptr, &mod);
    std::fprintf(stderr, "[DIAG-C] #%d -> r=%d mod=%p\\n", seq, static_cast<int>(r),
                 static_cast<const void*>(mod));
    std::fflush(stderr);
    if (r != VK_SUCCESS) return Status::InitFailed(fmt_err("vkCreateShaderModule", r));"""
assert t.count(old2) == 1
t = t.replace(old2, new2)
open(p, "w", encoding="utf-8", newline="\n").write(t)
print("ok")