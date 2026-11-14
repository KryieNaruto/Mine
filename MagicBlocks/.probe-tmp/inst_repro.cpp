// 最小复现：用 L0/L1 直接渲染 N 个实例的立方体，验证实例步进(data rate)是否正确。
//
// 背景：StackRender.BothPassesRenderOnDepthTarget 里 12 格柱子被画成了
// "以屏幕中心下方为顶点、向下展开的扇形"，而 1 格、2 格都正常。所有 CPU 侧
// 数据与 SPIR-V 都已逐项核对正确，所以要么是实例步进在 GPU 侧失效，要么是
// 实例缓冲设备侧内容不对。本程序把变量降到最少：
//   - 同一个立方体 mesh、同一条 l3SceneVS/FS 管线
//   - 实例矩阵由命令行给：same = N 份相同平移，grid = 正常布局
//   - 直接 memcpy 到 Vertex 用途缓冲后 upload，走和 stack_render 一样的路径
#include <cstdio>
#include <cstring>
#include <memory>
#include <vector>

#include "magicblocks/backend/device.h"
#include "magicblocks/features/stack/stack_render.h"
#include "magicblocks/primitives/batch.h"
#include "magicblocks/primitives/camera.h"
#include "magicblocks/primitives/mesh_factory.h"
#include "magicblocks/resources/resources.h"
#include "magicblocks/shaders/generated/magicblocks_shader_reflection.h"

int main(int argc, char** argv) {
  const int n = argc > 1 ? std::atoi(argv[1]) : 4;
  const char* mode = argc > 2 ? argv[2] : "grid";
  std::printf("[repro] n=%d mode=%s\n", n, mode);
  return 0;
}
