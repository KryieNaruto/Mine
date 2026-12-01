// MagicBlocks L3 primitives —— 等距柱状(equirectangular)HDR → 立方体六面
//
// ============================================================================
// 它是什么 / 为什么在 L3
// ============================================================================
//
// 天空盒的来源从"六张 PNG 面"扩展到"一张 .hdr 等距柱状全景"。转换是纯 CPU
// 的采样 + 编码,与 IBL 预计算同属"与环境贴图有关、与场景无关"的原语,所以
// 住在 L3 primitives。它**不碰 GPU**(零 Vk*),输出就是 create_cube_map_from_pixels
// 直接吃的 IblEnvironment。
//
// ============================================================================
// 坐标约定(Filament / glTF,与引擎的 cube 面朝向同源)
// ============================================================================
//
//   u = 0.5 + atan2(dir.x, -dir.z) / (2π)   // 0 = 接缝,0.5 = 正对 -Z
//   v = 0.5 - asin(dir.y) / π               // 0 = 顶,1 = 底
//
// 输入 HDR 的首行是图像顶部,与 v 的"0 = 顶"一致,不做上下翻转。
#pragma once

#include "magicblocks/device/result.h"
#include "magicblocks/device/types.h"
#include "magicblocks/primitives/ibl.h"

namespace magicblocks::primitives {

using device::Status;
using device::u32;

// 方向(单位向量)→ 等距柱状 uv,u 环绕、v 钳制由调用方负责。
void direction_to_equirect_uv(const float dir[3], float* u, float* v);

// 等距柱状线性 HDR(width*height*3,行优先,首行 = 顶部)→ 六面 RGBA8 环境。
//
// 采样:u 环绕、v 钳制、双线性;每面 face_size×face_size。
// 亮度:逐通道 t = max(x,0)*exposure, y = t/(1+t)(Reinhard),再走与 IBL 完全
// 相同的 encode_linear_to_rgba8(1/2.2 gamma + 上限钳制)。
//
// exposure <= 0 / width,height == 0 / face_size 为 0 或奇数 / 指针为空 → Invalid。
// 纯 CPU,不读时钟,零 GPU 依赖。
Status equirect_to_environment(const float* rgb, u32 width, u32 height, u32 face_size,
                               float exposure, IblEnvironment* out);

}  // namespace magicblocks::primitives