p = r"E:\workspace\myspace\Mine\MagicBlocks\src\backend\vulkan\vulkan_pipeline.cpp"
t = open(p, encoding="utf-8").read()
anchor = """    VkShaderModule mod = VK_NULL_HANDLE;
    const VkResult r = vkCreateShaderModule(ctx_.device, &smci, nullptr, &mod);
    if (r != VK_SUCCESS) return Status::InitFailed(fmt_err("vkCreateShaderModule", r));"""
assert t.count(anchor) == 1, t.count(anchor)
diag = """    VkShaderModule mod = VK_NULL_HANDLE;
    {
      // [DIAG-B] 把真正送进 vkCreateShaderModule 的每个字打出来(前 8 + 后 8 + 校验和)
      const std::uint32_t* w = reinterpret_cast<const std::uint32_t*>(m.spirv);
      const std::size_t n = m.size_bytes / 4;
      std::uint64_t sum = 1469598103934665603ull;
      for (std::size_t q = 0; q < n; ++q) { sum ^= w[q]; sum *= 1099511628211ull; }
      std::fprintf(stderr,
                   "[DIAG-B] entry=%s bytes=%zu words=%zu fnv=%016llx magic=%08x last=%08x\\n",
                   m.entry_point ? m.entry_point : "<null>", m.size_bytes, n,
                   static_cast<unsigned long long>(sum), n ? w[0] : 0u, n ? w[n - 1] : 0u);
      std::fprintf(stderr, "[DIAG-B]   head:");
      for (std::size_t q = 0; q < (n < 8 ? n : 8); ++q) std::fprintf(stderr, " %08x", w[q]);
      std::fprintf(stderr, "\\n[DIAG-B]   tail:");
      for (std::size_t q = (n > 8 ? n - 8 : 0); q < n; ++q) std::fprintf(stderr, " %08x", w[q]);
      std::fprintf(stderr, "\\n");
      std::fflush(stderr);
    }
    const VkResult r = vkCreateShaderModule(ctx_.device, &smci, nullptr, &mod);
    if (r != VK_SUCCESS) return Status::InitFailed(fmt_err("vkCreateShaderModule", r));"""
t = t.replace(anchor, diag)
open(p, "w", encoding="utf-8", newline="\n").write(t)
print("patched build_graphics")