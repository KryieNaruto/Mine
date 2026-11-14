// 把内嵌的 kL3SceneVS SPIR-V 写到磁盘，供 spirv-dis 反汇编。
#include <cstdio>
#include <vector>

#include "magicblocks_shaders.h"

int main() {
  const unsigned char* p = reinterpret_cast<const unsigned char*>(magicblocks::shaders::kL3SceneVS);
  const size_t n = magicblocks::shaders::kL3SceneVSSize;
  FILE* f = std::fopen(".probe-tmp/l3scenevs.spv", "wb");
  std::fwrite(p, 1, n, f);
  std::fclose(f);
  printf("wrote %zu bytes\n", n);
  return 0;
}
