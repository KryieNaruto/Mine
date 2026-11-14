p = r"E:\workspace\myspace\Mine\MagicBlocks\src\backend\vulkan\vulkan_ui_overlay.cpp"
t = open(p, encoding="utf-8").read()
old = """  std::fprintf(stderr, "[DIAG-E] ui.make_module words=%zu first=%08x last=%08x\\n",
               words, words ? code[0] : 0u, words ? code[words - 1] : 0u);"""
new = """  std::fprintf(stderr, "[DIAG-E] ui.make_module words=%zu code=%p first=%08x last=%08x\\n",
               words, static_cast<const void*>(code),
               words ? code[0] : 0u, words ? code[words - 1] : 0u);
  {
    std::size_t last38 = 0;
    for (std::size_t k = 0; k < words; ++k) {
      if (code[k] == 0x00010038u) last38 = k;
    }
    std::fprintf(stderr, "[DIAG-E]   last OpFunctionEnd at idx=%zu (words-1=%zu)\\n",
                 last38, words - 1);
    std::fprintf(stderr, "[DIAG-E]   code[idx462]=%08x code[idx468]=%08x code[idx473]=%08x\\n",
                 words > 462 ? code[462] : 0u, words > 468 ? code[468] : 0u,
                 words > 473 ? code[473] : 0u);
    std::fflush(stderr);
  }"""
assert t.count(old) == 1
t = t.replace(old, new)
open(p, "w", encoding="utf-8", newline="\n").write(t)
print("ok")