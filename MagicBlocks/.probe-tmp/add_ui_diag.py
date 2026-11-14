import io, re, sys
p = r"E:\workspace\myspace\Mine\MagicBlocks\src\backend\vulkan\vulkan_ui_overlay.cpp"
t = open(p, encoding="utf-8").read()
anchor = "  VkPipelineShaderStageCreateInfo stages[2] = {};"
assert t.count(anchor) == 1, t.count(anchor)
diag = '''  {
    std::uint32_t nw = 0;
    for (std::size_t k = 5; k + 2 < shaders::kUiOverlayVSSize / 4;) {
      std::uint32_t op = shaders::kUiOverlayVS[k] & 0xFFFFu;
      std::uint32_t wc = shaders::kUiOverlayVS[k] >> 16;
      if (wc == 0) break;
      if (op == 71 && shaders::kUiOverlayVS[k + 2] == 24) ++nw;
      k += wc;
    }
    std::fprintf(stderr, "[DIAG-UI] vs=%zuB words=%zu NonWritable=%u first=0x%08x last=0x%08x\\n",
                 shaders::kUiOverlayVSSize, shaders::kUiOverlayVSSize / 4, nw,
                 shaders::kUiOverlayVS[0],
                 shaders::kUiOverlayVS[shaders::kUiOverlayVSSize / 4 - 1]);
    std::fflush(stderr);
  }
'''
t = t.replace(anchor, diag + anchor)
open(p, "w", encoding="utf-8", newline="\n").write(t)
print("patched")