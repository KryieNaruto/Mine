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

// 等距柱状浮点图的平均亮度（Rec.709，负值/NaN 按 0；每 17 个像素取 1）。
// 与 auto_exposure_for_equirect 同一采样口径；全黑/空指针返回 0。
float mean_luminance_for_equirect(const float* rgb, u32 width, u32 height);

// 等距柱状浮点图亮度的分位数（Rec.709，负值/NaN 按 0；每 17 个像素取 1）。
// percentile ∈ [0,1]（越界会夹取）。空指针/宽高为 0 → 0。
// 用于显示归一：按 p99 封顶曝光，避免亮部整片裁白。
float percentile_luminance_for_equirect(const float* rgb, u32 width, u32 height,
                                        float percentile);

// 自动曝光系数：按亮度均值标定，目标是 Reinhard 后平均亮度 ≈ 0.15。
// 解 mean*e/(1+mean*e)=0.15 ⇒ e = 0.15 / (0.85*mean) ≈ 0.176470588 / mean。
// 不用中位数：长尾场景(如室内)中位低、均值高，中位→0.5 会把亮部全推向饱和。
// 采样步长固定(每 17 个像素取 1)，结果对同一输入逐位确定。
// 全黑(mean<=0)回落到 1/峰值；峰值也 <=0 时返回 1（不产生 inf/NaN）。
// 亮度用 Rec.709：0.2126R + 0.7152G + 0.0722B；负值按 0。
// 返回值 clamp 到 [1e-6, 1e6]。
float auto_exposure_for_equirect(const float* rgb, u32 width, u32 height);

// 等距柱状线性 HDR(width*height*3,行优先,首行 = 顶部)→ 六面 RGBA8 环境。
//
// 采样:u 环绕、v 钳制、双线性;每面 face_size×face_size。
// 亮度:逐通道 t = max(x,0)*exposure,再走与 IBL 完全相同的
// encode_linear_to_rgba8(1/2.2 gamma + 上限钳制)。不做 Reinhard。
//
// exposure <= 0(含 NaN)解释为 **auto**：用 auto_exposure_for_equirect 按亮度
// 均值求系数。exposure > 0 时行为与以前完全一致(既有用例传 1.0,逐字节不变)。
// width,height == 0 / face_size 为 0 或奇数 / 指针为空 → Invalid。
// 纯 CPU,不读时钟,零 GPU 依赖。
Status equirect_to_environment(const float* rgb, u32 width, u32 height, u32 face_size,
                               float exposure, IblEnvironment* out);

}  // namespace magicblocks::primitives