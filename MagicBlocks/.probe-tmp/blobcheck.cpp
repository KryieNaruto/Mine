// ?????? kUiOverlayVS / kUiOverlayFS ?????????????????
// ?????? + WordCount ??????????"???????"???
#include <vulkan/vulkan.h>
#include <cstdio>
#include <vector>
#include "magicblocks_shaders.h"

static bool check_words(const char* tag, const std::uint32_t* w, std::size_t n) {
  std::printf("[%s] bytes=%zu words=%zu\n", tag, n * 4, n);
  std::printf("  head:");
  for (std::size_t i = 0; i < 8 && i < n; ++i) std::printf(" %08X", w[i]);
  std::printf("\n  tail:");
  for (std::size_t i = (n > 8 ? n - 8 : 0); i < n; ++i) std::printf(" %08X", w[i]);
  std::printf("\n");
  if (n < 5) { std::printf("  !! too short\n"); return false; }
  // WordCount ??? offset 5 ??????? WordCount ????????????????
  std::size_t off = 5;
  unsigned steps = 0;
  while (off < n) {
    const std::uint32_t wc = w[off] >> 16;
    if (wc == 0) { std::printf("  !! WordCount==0 at word %zu\n", off); return false; }
    off += wc;
    ++steps;
  }
  std::printf("  chain: steps=%u end=%zu %s\n", steps, off, off == n ? "OK" : "OVERRUN");
  const std::uint32_t magic = w[0] >> 16;
  std::printf("  magic=0x%04X version=%u.%u entries_declared_bound_size=%u\n", magic,
              (w[1] >> 16) & 0xFF, (w[1] >> 8) & 0xFF, w[3]);
  return off == n;
}

int main() {
  const std::uint32_t* vs = magicblocks::shaders::kUiOverlayVS;
  const std::size_t vn = magicblocks::shaders::kUiOverlayVSSize / sizeof(std::uint32_t);
  const std::uint32_t* fs = magicblocks::shaders::kUiOverlayFS;
  const std::size_t fn = magicblocks::shaders::kUiOverlayFSSize / sizeof(std::uint32_t);
  std::printf("VSSize(const)=%zu FSSize(const)=%zu\n", (size_t)magicblocks::shaders::kUiOverlayVSSize,
              (size_t)magicblocks::shaders::kUiOverlayFSSize);
  if (!check_words("kUiOverlayVS", vs, vn)) return 1;
  if (!check_words("kUiOverlayFS", fs, fn)) return 1;
  // ??? spirv-dis / spirv-val ???
  FILE* f = std::fopen(".probe-tmp/ui_vs.spv", "wb"); std::fwrite(vs, 4, vn, f); std::fclose(f);
  f = std::fopen(".probe-tmp/ui_fs.spv", "wb"); std::fwrite(fs, 4, fn, f); std::fclose(f);
  std::printf("wrote .probe-tmp/ui_vs.spv / ui_fs.spv\n");
  return 0;
}
