// 把全部含矩阵的入口 SPIR-V 落盘，供 spirv-dis 批量核对矩阵布局装饰。
#include <cstdio>

#include "magicblocks_shaders.h"

namespace S = magicblocks::shaders;

static void dump(const char* n, const std::uint32_t* p, std::size_t bytes) {
  char path[256];
  std::snprintf(path, sizeof(path), ".probe-tmp/entry_%s.spv", n);
  FILE* f = std::fopen(path, "wb");
  if (f == nullptr) {
    std::printf("open fail %s\n", path);
    return;
  }
  std::fwrite(p, 1, bytes, f);
  std::fclose(f);
  std::printf("%s %zu\n", n, bytes);
}

int main() {
  dump("l3SceneVS", S::kL3SceneVS, S::kL3SceneVSSize);
  dump("l3SceneTexturedVS", S::kL3SceneTexturedVS, S::kL3SceneTexturedVSSize);
  dump("pbrSceneVS", S::kPbrSceneVS, S::kPbrSceneVSSize);
  dump("pbrSceneFS", S::kPbrSceneFS, S::kPbrSceneFSSize);
  dump("skyFS", S::kSkyFS, S::kSkyFSSize);
  dump("cubeVS", S::kCubeVS, S::kCubeVSSize);
  dump("solidVS", S::kSolidVS, S::kSolidVSSize);
  return 0;
}
