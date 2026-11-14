p = r"E:\workspace\myspace\Mine\MagicBlocks\src\backend\vulkan\vulkan_pipeline.cpp"
t = open(p, encoding="utf-8").read()
anchor = "    const VkResult r = vkCreateShaderModule(ctx_.device, &smci, nullptr, &mod);"
assert t.count(anchor) == 1
diag = """    std::fprintf(stderr,
                 "[DIAG-C] sType=%d codeSize=%llu pCode=%p stage=%d devicesz=%zu\\n",
                 static_cast<int>(smci.sType),
                 static_cast<unsigned long long>(smci.codeSize),
                 static_cast<const void*>(smci.pCode),
                 static_cast<int>(m.stage), sizeof(void*));
    std::fflush(stderr);
    const VkResult r = vkCreateShaderModule(ctx_.device, &smci, nullptr, &mod);"""
t = t.replace(anchor, diag)
open(p, "w", encoding="utf-8", newline="\n").write(t)
print("patched diag-c")