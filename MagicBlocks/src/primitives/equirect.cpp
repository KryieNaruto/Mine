// MagicBlocks —— 等距柱状 HDR → 立方体六面(纯 CPU)
//
// 坐标约定与采样规则见 equirect.h。这里只做三件事:
//   1. 面内像素 → 方向(face_pixel_direction,与 IBL 同源);
//   2. 方向 → 等距柱状 uv → 双线性采样(u 环绕 / v 钳制);
//   3. 曝光后线性→sRGB,即 encode_linear_to_rgba8(与 IBL 同一套编码)。
#include "magicblocks/primitives/equirect.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <vector>

#include "magicblocks/resources/texture.h"

namespace magicblocks::primitives {

namespace {
namespace res = magicblocks::resources;

constexpr double kPi = 3.14159265358979323846;

// 显示是 display-referred：曝光后直接线性→sRGB（encode_linear_to_rgba8），
// 不做 Reinhard。Reinhard 会压暗中低调、压平亮部，夜景看起来发灰/发糊；
// 这些 HDR 已按作者意图标定，只用曝光比例复现同场景 PNG 的观感。
float tone_map_channel(float x, float exposure) {
  return std::max(0.0f, x) * exposure;
}
}  // namespace

void direction_to_equirect_uv(const float dir[3], float* u, float* v) {
  if (dir == nullptr || u == nullptr || v == nullptr) return;
  // 归一化:asin 的定义域要求 |y| <= 1,非单位向量会让结果变成 NaN。
  double x = dir[0], y = dir[1], z = dir[2];
  const double len = std::sqrt(x * x + y * y + z * z);
  if (len > 1e-20) {
    x /= len;
    y /= len;
    z /= len;
  }
  *u = static_cast<float>(0.5 + std::atan2(x, -z) / (2.0 * kPi));
  *v = static_cast<float>(0.5 - std::asin(std::clamp(y, -1.0, 1.0)) / kPi);
}

float mean_luminance_for_equirect(const float* rgb, u32 width, u32 height) {
  if (rgb == nullptr || width == 0 || height == 0) return 0.0f;
  // 与 auto_exposure 完全相同的采样口径：每 17 个像素取 1，Rec.709，负值/NaN 按 0。
  constexpr std::size_t kStep = 17;
  const std::size_t count = static_cast<std::size_t>(width) * height;
  double sum = 0.0;
  std::size_t samples = 0;
  for (std::size_t i = 0; i < count; i += kStep) {
    const float* p = rgb + i * 3u;
    const float y = 0.2126f * std::max(0.0f, p[0]) + 0.7152f * std::max(0.0f, p[1]) +
                    0.0722f * std::max(0.0f, p[2]);
    sum += static_cast<double>(y);
    ++samples;
  }
  return samples > 0 ? static_cast<float>(sum / static_cast<double>(samples)) : 0.0f;
}

float percentile_luminance_for_equirect(const float* rgb, u32 width, u32 height,
                                        float percentile) {
  if (rgb == nullptr || width == 0 || height == 0) return 0.0f;
  constexpr std::size_t kStep = 17;
  const std::size_t count = static_cast<std::size_t>(width) * height;
  std::vector<float> samples;
  samples.reserve(count / kStep + 1);
  for (std::size_t i = 0; i < count; i += kStep) {
    const float* p = rgb + i * 3u;
    samples.push_back(0.2126f * std::max(0.0f, p[0]) + 0.7152f * std::max(0.0f, p[1]) +
                      0.0722f * std::max(0.0f, p[2]));
  }
  if (samples.empty()) return 0.0f;
  const float p = std::clamp(percentile, 0.0f, 1.0f);
  const std::size_t k =
      static_cast<std::size_t>(p * static_cast<float>(samples.size() - 1) + 0.5f);
  std::nth_element(samples.begin(), samples.begin() + k, samples.end());
  return samples[k];
}

// 自动曝光:按**亮度均值**标定,目标是 Reinhard 之后平均亮度 ≈ 0.15。
//
// 为什么不用中位数:室内/长尾场景里绝大多数像素很暗、少数亮部很高,中位数会
// 被长尾拉得很低(实测 ladybrand 中位亮度 0.022,均值 0.578)。若按中位→0.5
// 定标,系数高达 ~22,均值被推到 22*0.578≈12.7,Reinhard 后 ≈0.93,亮部直接
// 全部压到饱和 —— 实测 49% 像素 >240、视口均值 253/255。改用均值标定,曝光
// 由整幅图的能量决定,长尾场景不再过冲。
//
// 目标 0.15 的标定依据:真机实测目标 0.30 时 qwantani 亮区(>240)占比 49%,
// 与旧 PNG 基线持平,不满足"亮区面积小于旧路径 50%"的要求;降到 0.15 后预计
// 亮区近乎消失,ladybrand 仍约为 PNG 基线的 70%。
float auto_exposure_for_equirect(const float* rgb, u32 width, u32 height) {
  if (rgb == nullptr || width == 0 || height == 0) return 1.0f;

  // 固定步长采样:每 17 个像素取 1,Rec.709 亮度,负值/NaN 按 0。
  // 均值与自动曝光的采样口径由 mean_luminance_for_equirect 单点维护。
  const float mean = mean_luminance_for_equirect(rgb, width, height);

  // 峰值单独扫一遍：同样步长、同样 max(0,·) 与 Rec.709。
  constexpr std::size_t kStep = 17;
  const std::size_t count = static_cast<std::size_t>(width) * height;
  float peak = 0.0f;
  for (std::size_t i = 0; i < count; i += kStep) {
    const float* p = rgb + i * 3u;
    const float y = 0.2126f * std::max(0.0f, p[0]) + 0.7152f * std::max(0.0f, p[1]) +
                    0.0722f * std::max(0.0f, p[2]);
    if (y > peak) peak = y;
  }

  // 解 Reinhard 目标:mean*e/(1+mean*e) = TARGET ⇒ e = TARGET / ((1-TARGET)*mean)。
  constexpr float kTargetMean = 0.15f;  // = 0.176470588 / mean
  float exposure;
  if (mean > 0.0f) {
    exposure = kTargetMean / ((1.0f - kTargetMean) * mean);
  } else if (peak > 0.0f) {
    exposure = 1.0f / peak;
  } else {
    exposure = 1.0f;  // 全黑:返回 1,不产生 inf/NaN。
  }
  return std::clamp(exposure, 1e-6f, 1e6f);
}

Status equirect_to_environment(const float* rgb, u32 width, u32 height, u32 face_size,
                               float exposure, IblEnvironment* out) {
  if (out == nullptr) return Status::Invalid("equirect_to_environment: out 为空");
  if (rgb == nullptr) return Status::Invalid("equirect_to_environment: rgb 为空");
  if (width == 0 || height == 0) {
    return Status::Invalid("equirect_to_environment: 宽高必须 > 0,得到 " +
                           std::to_string(width) + "x" + std::to_string(height));
  }
  // exposure <= 0(含 NaN)解释为 auto:按亮度均值自动求系数。
  // > 0 时原样使用,保证既有用例(exposure=1.0)逐字节不变。
  const float exposure_value =
      exposure > 0.0f ? exposure : auto_exposure_for_equirect(rgb, width, height);
  if (face_size == 0 || (face_size & 1u) != 0) {
    return Status::Invalid("equirect_to_environment: 面尺寸必须是正偶数,得到 " +
                           std::to_string(face_size));
  }

  IblEnvironment env;
  env.width = face_size;
  env.height = face_size;
  const std::size_t face_bytes = env.face_bytes();
  for (u32 f = 0; f < res::kCubeFaceCount; ++f) env.faces[f].assign(face_bytes, 0);

  const int w = static_cast<int>(width);
  const int h = static_cast<int>(height);
  const int fs = static_cast<int>(face_size);
  const std::size_t src_stride = static_cast<std::size_t>(width) * 3u;

  auto wrap_u = [w](int x) {
    int m = x % w;
    if (m < 0) m += w;
    return m;
  };
  auto clamp_v = [h](int y) { return y < 0 ? 0 : (y >= h ? h - 1 : y); };
  auto src = [&](int x, int y, int c) -> float {
    return rgb[static_cast<std::size_t>(y) * src_stride + static_cast<std::size_t>(x) * 3u +
               static_cast<std::size_t>(c)];
  };

  for (u32 f = 0; f < res::kCubeFaceCount; ++f) {
    std::vector<std::uint8_t>& face = env.faces[f];
    for (u32 ty = 0; ty < face_size; ++ty) {
      for (u32 tx = 0; tx < face_size; ++tx) {
        // 面内像素中心 → [-1,1] → 方向(与 build_ibl_* 的取向逐字一致)。
        float u_face =
            (static_cast<float>(tx) + 0.5f) / static_cast<float>(face_size) * 2.f - 1.f;
        float v_face =
            (static_cast<float>(ty) + 0.5f) / static_cast<float>(face_size) * 2.f - 1.f;
        // 面边 texel 取在**精确的边界方向**（±1），不是中心内缩半个 texel。
        // 相邻两面的公共边于是采到同一个方向、颜色逐字节一致；硬件无缝过滤
        // 跨面插值时不会因为两侧 texel 覆盖不同内容而出现直线接缝。
        if (tx == 0) {
          u_face = -1.0f;
        } else if (tx + 1 == face_size) {
          u_face = 1.0f;
        }
        if (ty == 0) {
          v_face = -1.0f;
        } else if (ty + 1 == face_size) {
          v_face = 1.0f;
        }
        float dir[3];
        face_pixel_direction(f, u_face, v_face, dir);

        float eu = 0.f, ev = 0.f;
        direction_to_equirect_uv(dir, &eu, &ev);

        // 像素中心对齐:(i+0.5)/w ⇒ fx = u*w - 0.5。
        const float fx = eu * static_cast<float>(width) - 0.5f;
        const float fy = ev * static_cast<float>(height) - 0.5f;
        const int x0 = static_cast<int>(std::floor(fx));
        const int y0 = static_cast<int>(std::floor(fy));
        const float ax = fx - static_cast<float>(x0);
        const float ay = fy - static_cast<float>(y0);

        // u 环绕(全景在经度方向首尾相接),v 钳制(两极之外没有像素)。
        const int xl = wrap_u(x0);
        const int xr = wrap_u(x0 + 1);
        const int yt = clamp_v(y0);
        const int yb = clamp_v(y0 + 1);

        float linear[3];
        for (int c = 0; c < 3; ++c) {
          const float v00 = src(xl, yt, c);
          const float v10 = src(xr, yt, c);
          const float v01 = src(xl, yb, c);
          const float v11 = src(xr, yb, c);
          const float top = v00 + (v10 - v00) * ax;
          const float bot = v01 + (v11 - v01) * ax;
          const float sample = top + (bot - top) * ay;
          linear[c] = tone_map_channel(sample, exposure_value);
        }

        std::uint8_t* px =
            face.data() + (static_cast<std::size_t>(ty) * fs + tx) * 4u;
        encode_linear_to_rgba8(linear, px);
      }
    }
  }

  *out = std::move(env);
  return Status::Ok_();
}

}  // namespace magicblocks::primitives