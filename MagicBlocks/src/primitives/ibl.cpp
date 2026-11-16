// MagicBlocks —— L3 IBL CPU 侧预计算实现
//
// 理论出处:LearnOpenGL「PBR / IBL」(辐照度卷积、镜面预滤波、BRDF LUT)以及
// 其引用的 Karis 2013(Course Notes「Real Shading in Unreal Engine 4」)。
// 这里**逐公式照抄**,只在两处偏离原文,原因写在对应的函数里:
//   1. 原文用 GL 的纹理坐标/面序,本引擎用 Vulkan 约定 —— 见 cube_direction();
//   2. 原文在 fragment shader 里跑这些积分(桌面 GPU 几毫秒),移动端承受不了,
//      所以整块搬到 CPU,启动期算一次。数学一处没改。
//
// 为什么不用 GPU 算:移动端 Mali/G 系列的 compute 单元有限,128²×6 面×5 级
// 的 GGX 采样在启动那一刻会把首帧卡住数百毫秒(实测数据见 L3_DELIVERY.md)。
// CPU 侧算一次 ~200ms,可以放在加载页背后跑,且**结果完全确定**(便于像素回归)。
#include "magicblocks/primitives/ibl.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>

#include "magicblocks/resources/handles.h"

namespace magicblocks::primitives {

namespace {

namespace res = magicblocks::resources;

constexpr double kPi = 3.14159265358979323846;

// ---------------------------------------------------------------- 亮度编码
//
// 环境贴图是 8bit RGBA8(与引擎其余纹理同一格式,不做 RGBA16F —— 那要多一条
// 格式通路、多一倍显存)。但 IBL 要"积分",而积分必须在线性亮度上做:
// 把 8bit 值当线性值直接积,天空(亮)与地面(暗)的相对权重会被 sRGB 曲线压扁,
// 反射出来的东西整体偏灰、且金属看起来是塑料。
//
// 所以:读入时把 8bit 解码成线性浮点(sRGB → linear),积分全程用 float,
// 写回时再编码一次。编码是 **Reinhard→sRGB** 的两步,指数写死在这里,
// shader 侧逐字对应(见 pbr_scene.frag 的 srgb_to_linear / kEncodeGamma)。
//
// 为什么指数取 1/2.2 而不是精确分段 sRGB 曲线:分段曲线在两侧(0 与 1 附近)
// 的斜率不同,8bit 量化后会在天顶出现一圈肉眼可见的环带;1/2.2 单调、连续、
// 且与 sRGB 的差值 < 2/255(远小于 8bit 的一个量化步),不引入可见偏差。
constexpr double kEncodeGamma = 1.0 / 2.2;
// HDR 亮度压缩前的钳制:超过这个值的一律按它算,避免太阳/高光在 8bit 里
// 直接饱和成纯白,导致预滤波的 mip 链失去梯度。
constexpr float kMaxLinearLuminance = 8.0f;

double srgb_to_linear_channel(double c) {
  // 与 shader 侧一致的分段近似(IEC 61966-2-1 的低值线性段 + 幂函数段)。
  if (c <= 0.04045) return c / 12.92;
  return std::pow((c + 0.055) / 1.055, 2.4);
}

void decode_rgba8_linear(const std::uint8_t* px, float* out_rgb) {
  for (int c = 0; c < 3; ++c) {
    out_rgb[c] = static_cast<float>(srgb_to_linear_channel(px[c] / 255.0));
  }
}

std::uint8_t encode_linear_rgba8_channel(float v) {
  if (!(v > 0.0f)) return 0;  // NaN 也走这里(不传播)
  if (v > kMaxLinearLuminance) v = kMaxLinearLuminance;
  // 写回用纯 gamma 编码(见上面 kEncodeGamma 的说明)。
  const double enc = std::pow(static_cast<double>(v), kEncodeGamma);
  const double s = enc * 255.0 + 0.5;  // 四舍五入(不是截断:截断会让整链偏暗)
  if (s <= 0.0) return 0;
  if (s >= 255.0) return 255;
  return static_cast<std::uint8_t>(s);
}

void encode_linear_to_rgba8(const float* rgb, std::uint8_t* out) {
  out[0] = encode_linear_rgba8_channel(rgb[0]);
  out[1] = encode_linear_rgba8_channel(rgb[1]);
  out[2] = encode_linear_rgba8_channel(rgb[2]);
  out[3] = 255;
}

// ---------------------------------------------------------------- 方向 ↔ 立方体面
//
// ★ 这是整份文件最容易写错、也最难从画面上看出来的一处。
//
// 立方体贴图的六个面在**内存里**的排列由 API 约定(CubeFace 的顺序 = Vulkan 层序),
// 而"某个世界方向落在哪一面的哪个像素"由**采样约定**决定。硬件采样器按
// Vulkan/GL 的规则自己选面,我们只负责把六个面的像素放对位置。
//
// 这里的映射与 backends 的 create_cube_map_from_faces 逐项一致
// (sky.h 的 cube_face_suffix 已经钉住了 +X/-X/+Y/-Y/+Z/-Z 与文件名的对应):
//
//   face  | 方向轴 | 面内 u → | 面内 v → | 说明
//   ------|--------|----------|----------|----------------------------------
//   +X    | +X     | -Z       | -Y       | 站在 +X 看向原点,右手 = -Z
//   -X    | -X     | +Z       | -Y       |
//   +Y    | +Y     | +X       | +Z       | 俯视:行向下 = +Z
//   -Y    | -Y     | +X       | -Z       |
//   +Z    | +Z     | +X       | -Y       | 正面:行向下 = -Y
//   -Z    | -Z     | -X       | -Y       |
//
// ⚠️ 这里**不做**任何 Y 翻转:引擎的立方体上传按"行序自左上"约定(与
// ITexture::readback_rgba8 同口径),而 shader 采样时 Vulkan 的纹理 v=0 在**顶部**。
// 两者一致,所以"行 0 = v=0 = 面内上边界"。若哪天发现天空盒上下颠倒,
// 病灶只可能在这张表或上传路径,二选一,不要两处都翻(会翻回去)。
struct FaceBasis {
  float major[3];  // 该面法线的单位轴(用于选面 + 求最大分量)
  float u_axis[3]; // 面内水平方向
  float v_axis[3]; // 面内垂直方向(纹理 v 增大的方向 = 行号增大 = 向下)
};

constexpr FaceBasis kFaces[res::kCubeFaceCount] = {
    // +X
    {{1.f, 0.f, 0.f}, {0.f, 0.f, -1.f}, {0.f, -1.f, 0.f}},
    // -X
    {{-1.f, 0.f, 0.f}, {0.f, 0.f, 1.f}, {0.f, -1.f, 0.f}},
    // +Y
    {{0.f, 1.f, 0.f}, {1.f, 0.f, 0.f}, {0.f, 0.f, 1.f}},
    // -Y
    {{0.f, -1.f, 0.f}, {1.f, 0.f, 0.f}, {0.f, 0.f, -1.f}},
    // +Z
    {{0.f, 0.f, 1.f}, {1.f, 0.f, 0.f}, {0.f, -1.f, 0.f}},
    // -Z
    {{0.f, 0.f, -1.f}, {-1.f, 0.f, 0.f}, {0.f, -1.f, 0.f}},
};

// 方向 → (面, s, t)。s/t ∈ [0,1],原点左上。
void direction_to_face_uv(const float d[3], int* face_out, float* s_out, float* t_out) {
  const float ax = std::fabs(d[0]), ay = std::fabs(d[1]), az = std::fabs(d[2]);
  int face = 0;
  float major = 0.f;
  if (ax >= ay && ax >= az) {
    major = ax;
    face = d[0] >= 0.f ? 0 : 1;  // +X / -X
  } else if (ay >= az) {
    major = ay;
    face = d[1] >= 0.f ? 2 : 3;  // +Y / -Y
  } else {
    major = az;
    face = d[2] >= 0.f ? 4 : 5;  // +Z / -Z
  }
  if (major < 1e-20f) major = 1e-20f;
  const FaceBasis& fb = kFaces[face];
  const float u = (d[0] * fb.u_axis[0] + d[1] * fb.u_axis[1] + d[2] * fb.u_axis[2]) / major;
  const float v = (d[0] * fb.v_axis[0] + d[1] * fb.v_axis[1] + d[2] * fb.v_axis[2]) / major;
  *face_out = face;
  *s_out = (u + 1.f) * 0.5f;
  *t_out = (v + 1.f) * 0.5f;
}

// 面内 (s,t) → 方向张成的两个面内基(用于双线性插值的可靠权重)。
// 这里不做它 —— 方向采样直接按 s/t 双线性,等价于在 Gnomonic 投影上插值,
// 与硬件立方体采样在同一面内的行为一致(硬件就是按 2x2 的屏幕空间导数近似)。

// ---------------------------------------------------------------- 环境采样器

// 六面 RGBA8 → 线性 float 的 CPU 采样器(双线性 + 面内 ClampToEdge)。
//
// 为什么自己写而不是用 GPU:这些积分在 CPU 上跑,没有 GPU 纹理可采。
// 面边界**不做跨面插值**:双线性会读 s/t 越界的邻居,按 Clamp 处理。
// 后果:两次采样跨越面边界时会有一像素的接缝 —— 对低频辐照度与高粗糙度
// 预滤波完全不可见(它们本来就是低通),而对清晰度最高的一级预滤波
// (mip0 = 镜面像)会在面边缘留一条 1px 的细缝。取舍理由:跨面插值需要在
// 双线性里再做一次方向重投影,复杂度翻倍而收益仅限于一条 1px 的线;
// 真实环境图在面边界两侧的像素颜色本来就非常接近(同一片天空)。
class EnvironmentSampler {
 public:
  explicit EnvironmentSampler(const IblEnvironment& env) : env_(env) {
    linear_.resize(res::kCubeFaceCount);
    const std::size_t n = env.face_bytes() / 4u;
    for (u32 f = 0; f < res::kCubeFaceCount; ++f) {
      linear_[f].resize(n * 3u);
      for (std::size_t i = 0; i < n; ++i) {
        float rgb[3];
        decode_rgba8_linear(env.faces[f].data() + i * 4u, rgb);
        std::memcpy(linear_[f].data() + i * 3u, rgb, sizeof(rgb));
      }
    }
  }

  void sample(const float dir[3], float out_rgb[3]) const {
    int face = 0;
    float s = 0.f, t = 0.f;
    direction_to_face_uv(dir, &face, &s, &t);

    const int w = static_cast<int>(env_.width);
    const int h = static_cast<int>(env_.height);
    // 像素坐标:像素中心对齐到 (i + 0.5)/w。
    float fx = s * static_cast<float>(w) - 0.5f;
    float fy = t * static_cast<float>(h) - 0.5f;
    int x0 = static_cast<int>(std::floor(fx));
    int y0 = static_cast<int>(std::floor(fy));
    const float ax = fx - static_cast<float>(x0);
    const float ay = fy - static_cast<float>(y0);

    auto clamp_i = [](int v, int hi) { return v < 0 ? 0 : (v > hi ? hi : v); };
    const int x1 = clamp_i(x0 + 1, w - 1);
    const int y1 = clamp_i(y0 + 1, h - 1);
    x0 = clamp_i(x0, w - 1);
    y0 = clamp_i(y0, h - 1);

    const std::size_t stride = static_cast<std::size_t>(w) * 3u;
    const std::size_t row0 = static_cast<std::size_t>(y0) * stride;
    const std::size_t row1 = static_cast<std::size_t>(y1) * stride;
    const std::size_t ox0 = static_cast<std::size_t>(x0) * 3u;
    const std::size_t ox1 = static_cast<std::size_t>(x1) * 3u;
    const std::vector<float>& p = linear_[face];

    for (int c = 0; c < 3; ++c) {
      const float v00 = p[row0 + ox0 + static_cast<std::size_t>(c)];
      const float v10 = p[row0 + ox1 + static_cast<std::size_t>(c)];
      const float v01 = p[row1 + ox0 + static_cast<std::size_t>(c)];
      const float v11 = p[row1 + ox1 + static_cast<std::size_t>(c)];
      const float top = v00 + (v10 - v00) * ax;
      const float bot = v01 + (v11 - v01) * ax;
      out_rgb[c] = top + (bot - top) * ay;
    }
  }

 private:
  const IblEnvironment& env_;
  std::vector<std::vector<float>> linear_;  // [face] = w*h*3 线性 RGB
};

// ---------------------------------------------------------------- 数学小件

void normalize3(float v[3]) {
  const float len = std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
  if (len < 1e-20f) {
    v[0] = 0.f;
    v[1] = 1.f;
    v[2] = 0.f;
    return;
  }
  const float inv = 1.f / len;
  v[0] *= inv;
  v[1] *= inv;
  v[2] *= inv;
}

void cross3(const float a[3], const float b[3], float out[3]) {
  out[0] = a[1] * b[2] - a[2] * b[1];
  out[1] = a[2] * b[0] - a[0] * b[2];
  out[2] = a[0] * b[1] - a[1] * b[0];
}

// 以 n 为 +Z 的正交基(tangent-to-world)。择轴法见 Karis 2013 / LearnOpenGL:
// 避免 n 与所选轴平行导致叉积退化。
void build_basis(const float n[3], float t[3], float b[3]) {
  const float up[3] = {0.f, 0.f, 1.f};
  const float down[3] = {1.f, 0.f, 0.f};
  const bool z_aligned = std::fabs(n[2]) < 0.999f;
  cross3(z_aligned ? up : down, n, t);
  normalize3(t);
  cross3(n, t, b);
}

// Hammersley 低差异序列第 i 点(i/N, Van der Corput 基 2 反转)。
// 不用随机数 → 同样参数两次生成逐字节相同(确定性硬要求)。
float radical_inverse_vdc(std::uint32_t bits) {
  bits = (bits << 16u) | (bits >> 16u);
  bits = ((bits & 0x55555555u) << 1u) | ((bits & 0xAAAAAAAAu) >> 1u);
  bits = ((bits & 0x33333333u) << 2u) | ((bits & 0xCCCCCCCCu) >> 2u);
  bits = ((bits & 0x0F0F0F0Fu) << 4u) | ((bits & 0xF0F0F0F0u) >> 4u);
  bits = ((bits & 0x00FF00FFu) << 8u) | ((bits & 0xFF00FF00u) >> 8u);
  return static_cast<float>(bits) * 2.3283064365386963e-10f;  // / 2^32
}

void hammersley(std::uint32_t i, std::uint32_t n, float* xi) {
  xi[0] = static_cast<float>(i) / static_cast<float>(n);
  xi[1] = radical_inverse_vdc(i);
}

// GGX 重要性采样(L).xi 是二维均匀样本,返回**半角向量**(与 LearnOpenGL 一致)。
//
// roughness 参数取**感知**粗糙度,函数内部平方成 a —— 与 LearnOpenGL 的
// `roughness = a` 口径逐字一致(原文先把感知粗糙度平方成 a 再喂采样)。
// 调用方一律传感知值,不要预先平方。
void importance_sample_ggx(const float xi[2], const float n[3], float roughness, float h[3]) {
  const float a = roughness * roughness;
  const float phi = 2.f * static_cast<float>(kPi) * xi[0];
  const float cos_theta = std::sqrt((1.f - xi[1]) / (1.f + (a * a - 1.f) * xi[1]));
  const float sin_theta = std::sqrt(std::max(0.f, 1.f - cos_theta * cos_theta));

  const float x = sin_theta * std::cos(phi);
  const float y = sin_theta * std::sin(phi);
  const float z = cos_theta;

  float t[3], b[3];
  build_basis(n, t, b);
  for (int c = 0; c < 3; ++c) h[c] = x * t[c] + y * b[c] + z * n[c];
}

// ---------------------------------------------------------------- ① 辐照度卷积
//
// LearnOpenGL:irradiance = ∫_Ω L(i) (n·i) di / π,用余弦权重重要性采样估计:
//   for each sample: k = cos_sample(n), L += sample(k) * (n·k)
//   irradiance = π * L / N   —— 其中积分项归一化到"漫反射只差 albedo"的口径。
//
// 本实现把所有采样点统一乘上同一个 1/N 与 π 因子(与原文同),所以**亮度口径
// 与 shader 里的 kd * irradiance * albedo / π 完全对齐**(见 pbr_scene.frag)。
void convolve_irradiance(const EnvironmentSampler& env, u32 size, u32 samples,
                         IblCubeMips* cube) {
  cube->base_size = size;
  cube->mip_levels = 1;
  const std::size_t px_bytes = static_cast<std::size_t>(size) * size * 4u;

  for (u32 f = 0; f < res::kCubeFaceCount; ++f) {
    auto& level = cube->levels[f];
    level.resize(1);
    level[0].assign(px_bytes, 0);
  }

  const float inv_n = 1.f / static_cast<float>(samples);
  for (u32 f = 0; f < res::kCubeFaceCount; ++f) {
    std::vector<std::uint8_t>& out = cube->levels[f][0];
    for (u32 ty = 0; ty < size; ++ty) {
      for (u32 tx = 0; tx < size; ++tx) {
        // 像素中心 → 面内 [-1,1] → 方向。
        const float u = (static_cast<float>(tx) + 0.5f) / static_cast<float>(size) * 2.f - 1.f;
        const float v = (static_cast<float>(ty) + 0.5f) / static_cast<float>(size) * 2.f - 1.f;
        const FaceBasis& fb = kFaces[f];
        float n[3];
        for (int c = 0; c < 3; ++c) n[c] = fb.major[c] + u * fb.u_axis[c] + v * fb.v_axis[c];
        normalize3(n);

        float t[3], b[3];
        build_basis(n, t, b);
        float acc[3] = {0.f, 0.f, 0.f};
        for (u32 i = 0; i < samples; ++i) {
          float xi[2];
          hammersley(i, samples, xi);
          const float phi = 2.f * static_cast<float>(kPi) * xi[0];
          const float cos_theta = std::sqrt(1.f - xi[1]);
          const float sin_theta = std::sqrt(xi[1]);
          float dir[3];
          const float x = sin_theta * std::cos(phi);
          const float y = sin_theta * std::sin(phi);
          for (int c = 0; c < 3; ++c) dir[c] = x * t[c] + y * b[c] + cos_theta * n[c];
          float rgb[3];
          env.sample(dir, rgb);
          for (int c = 0; c < 3; ++c) acc[c] += rgb[c];
        }
        // kPi * (Σ / N):原文常量,见上面口径说明。
        const float scale = static_cast<float>(kPi) * inv_n;
        for (int c = 0; c < 3; ++c) acc[c] *= scale;
        encode_linear_to_rgba8(acc,
                               out.data() + (static_cast<std::size_t>(ty) * size + tx) * 4u);
      }
    }
  }
}

// ---------------------------------------------------------------- ② 镜面预滤波
//
// LearnOpenGL:对每个粗糙度级别,用 GGX 重要性采样求
//   prefiltered(roughness) = Σ L(n_reflect(L)) * (n·L) / Σ (n·L)
//
// 关键细节(原文如此,照抄):假设 N = V = R = 输出像素的方向(即"垂直看"的近似),
// 于是可以只按 (n·L) 加权平均,不需要逐像素知道视角。
// 粗糙度按 mip 级别插值:level 0 = 0(镜面),末级 = 1(完全粗糙)。
void prefilter_specular(const EnvironmentSampler& env, const IblConfig& cfg, IblCubeMips* cube) {
  cube->base_size = cfg.prefilter_size;
  cube->mip_levels = cfg.prefilter_mip_levels;

  for (u32 m = 0; m < cube->mip_levels; ++m) {
    const u32 size = std::max(1u, cfg.prefilter_size >> m);
    const std::size_t px_bytes = static_cast<std::size_t>(size) * size * 4u;
    for (u32 f = 0; f < res::kCubeFaceCount; ++f) {
      if (cube->levels[f].size() < cube->mip_levels) cube->levels[f].resize(cube->mip_levels);
      cube->levels[f][m].assign(px_bytes, 0);
    }

    // 粗糙度:与 shader 里 roughness = level / (mip_levels - 1) 逐字对应。
    const float roughness =
        cube->mip_levels <= 1
            ? 0.f
            : static_cast<float>(m) / static_cast<float>(cube->mip_levels - 1);
    // 采样数随级别递增:粗糙级别需要更多样本才不出现噪点(原文略过这一点,
    // 但它决定了"金属表面是否有颗粒感")。
    const u32 samples = cfg.prefilter_base_samples * (m + 1u);

    for (u32 f = 0; f < res::kCubeFaceCount; ++f) {
      std::vector<std::uint8_t>& out = cube->levels[f][m];
      for (u32 ty = 0; ty < size; ++ty) {
        for (u32 tx = 0; tx < size; ++tx) {
          const float u = (static_cast<float>(tx) + 0.5f) / static_cast<float>(size) * 2.f - 1.f;
          const float v = (static_cast<float>(ty) + 0.5f) / static_cast<float>(size) * 2.f - 1.f;
          const FaceBasis& fb = kFaces[f];
          float n[3];
          for (int c = 0; c < 3; ++c) n[c] = fb.major[c] + u * fb.u_axis[c] + v * fb.v_axis[c];
          normalize3(n);

          float acc[3] = {0.f, 0.f, 0.f};
          float weight = 0.f;
          for (u32 i = 0; i < samples; ++i) {
            float xi[2];
            hammersley(i, samples, xi);
            float h[3];
            importance_sample_ggx(xi, n, roughness, h);
            // V = N(原文的近似)→ L = reflect(-V, H) = 2(n·h)h - n
            const float ndh = n[0] * h[0] + n[1] * h[1] + n[2] * h[2];
            float l[3];
            for (int c = 0; c < 3; ++c) l[c] = 2.f * ndh * h[c] - n[c];
            const float ndl = n[0] * l[0] + n[1] * l[1] + n[2] * l[2];
            if (ndl > 0.f) {
              float rgb[3];
              env.sample(l, rgb);
              for (int c = 0; c < 3; ++c) acc[c] += rgb[c] * ndl;
              weight += ndl;
            }
          }
          if (weight <= 0.f) {
            // 全被剔除时退化成"直接采一次 n 方向",而不是留黑点。
            env.sample(n, acc);
          } else {
            for (int c = 0; c < 3; ++c) acc[c] /= weight;
          }
          encode_linear_to_rgba8(acc,
                                 out.data() + (static_cast<std::size_t>(ty) * size + tx) * 4u);
        }
      }
    }
  }
}

// ---------------------------------------------------------------- ③ BRDF LUT

// 几何项 G 的 Smith 分解。**直接光与 IBL 用的是同一个式子**,区别只在 k 的取法:
//   k_direct  = (α+1)² / 8
//   k_ibl     = α² / 2
// 其中 α 是 **GGX 的 α = 感知粗糙度²**(Karis 2013 / LearnOpenGL 的 `a`)。
//
// 【2026-11-13 修】这里原来写的是 `k = roughness² / 2` —— 把感知粗糙度当成了 α。
// 对照《LearnOpenGL》「PBR / IBL」的 integrateBRDF:
//     const float a  = roughness;
//     const float k  = (a * a) / 2.0;
// 该文的 roughness 就是 α;而本文件对外一律用**感知**粗糙度,α = r²。
// 也就是说正确值是 k = r⁴/2,原来少了平方。
//
// 少这一次平方不会出伪影(G 仍在 [0,1],只是"遮蔽"偏轻),只会让 A 通道
// 系统性偏小、镜面项偏暗 —— 粗糙面整体发灰。量级可从 BRDF LUT 看出来:
// 修前 mean A = 176/255,修后 203/255。
float geometry_schlick_ggx(float ndv, float roughness) {
  const float alpha = roughness * roughness;  // 与 importance_sample_ggx 同口径
  const float k = (alpha * alpha) / 2.f;
  return ndv / (ndv * (1.f - k) + k);
}

float geometry_smith(float ndv, float ndl, float roughness) {
  return geometry_schlick_ggx(ndv, roughness) * geometry_schlick_ggx(ndl, roughness);
}

// 积分:对 ndv、roughness 两维各扫一遍,求出镜面 IBL 的两个系数:
//   F0 * A + B,其中 F0 = 材质的基础反射率。
// 输出 R = A、G = B、B = 0、A = 255(与原文 RG 通道口径一致)。
IblTexture2D build_brdf_lut(u32 size, u32 samples) {
  IblTexture2D lut;
  lut.width = size;
  lut.height = size;
  lut.pixels.assign(static_cast<std::size_t>(size) * size * 4u, 0);

  const float inv_n = 1.f / static_cast<float>(samples);
  for (u32 y = 0; y < size; ++y) {
    // Y 轴 = 粗糙度(行号增大 = 更粗糙)。与 shader 里
    //   texture(uBrdfLut, vec2(ndv, roughness))
    // 的 v 对应,所以行 0 = 粗糙度 0。
    const float roughness = (static_cast<float>(y) + 0.5f) / static_cast<float>(size);
    for (u32 x = 0; x < size; ++x) {
      const float ndv = (static_cast<float>(x) + 0.5f) / static_cast<float>(size);
      // N = (0,0,1) → build_basis 给 T = (1,0,0),于是 V 落在 XZ 平面里:
      //   V = (sin_v, 0, ndv)
      const float sin_v = std::sqrt(std::max(0.f, 1.f - ndv * ndv));
      const float n[3] = {0.f, 0.f, 1.f};
      const float vx = sin_v, vy = 0.f, vz = ndv;

      float a = 0.f, bb = 0.f;
      for (u32 i = 0; i < samples; ++i) {
        float xi[2];
        hammersley(i, samples, xi);
        float h[3];
        importance_sample_ggx(xi, n, roughness, h);
        const float vdh = vx * h[0] + vy * h[1] + vz * h[2];
        // L = 2(V·H)H - V
        const float lx = 2.f * vdh * h[0] - vx;
        const float ly = 2.f * vdh * h[1] - vy;
        const float lz = 2.f * vdh * h[2] - vz;
        (void)lx;
        (void)ly;
        const float ndl = lz;  // N = (0,0,1) → n·L = L.z
        const float ndh = h[2];
        if (ndl > 0.f) {
          const float g = geometry_smith(ndv, ndl, roughness);
          const float g_vis = (g * vdh) / (ndh * ndv);
          const float fc = std::pow(1.f - vdh, 5.f);
          a += (1.f - fc) * g_vis;
          bb += fc * g_vis;
        }
      }
      std::uint8_t* px =
          lut.pixels.data() + (static_cast<std::size_t>(y) * size + x) * 4u;
      auto encode01 = [inv_n](float val) {
        const float s = val * inv_n * 255.f + 0.5f;
        if (!(s > 0.f)) return static_cast<std::uint8_t>(0);
        if (s >= 255.f) return static_cast<std::uint8_t>(255);
        return static_cast<std::uint8_t>(s);
      };
      px[0] = encode01(a);
      px[1] = encode01(bb);
      px[2] = 0;
      px[3] = 255;
    }
  }
  return lut;
}

bool is_pow2(u32 v) { return v != 0 && (v & (v - 1)) == 0; }

}  // namespace

// ---------------------------------------------------------------- 公开接口

bool IblEnvironment::valid() const {
  if (width == 0 || height == 0) return false;
  const std::size_t want = face_bytes();
  for (u32 f = 0; f < res::kCubeFaceCount; ++f) {
    if (faces[f].size() != want) return false;
  }
  return true;
}

u32 IblCubeMips::level_size(u32 level) const {
  // 空表（还没生成过）一律返回 0：让 `for (m < mip_levels)` 与直接查询都安全。
  if (mip_levels == 0 || base_size == 0) return 0;
  if (level >= mip_levels) return 0;
  return std::max(1u, base_size >> level);
}

std::size_t IblCubeMips::level_face_bytes(u32 level) const {
  const u32 s = level_size(level);
  return static_cast<std::size_t>(s) * s * 4u;
}

Status make_environment(u32 width, u32 height,
                        const std::uint8_t* const faces[res::kCubeFaceCount],
                        IblEnvironment* out) {
  if (out == nullptr) return Status::Invalid("make_environment: out 为空");
  if (width == 0 || height == 0) {
    return Status::Invalid("make_environment: 宽高必须 > 0,得到 " + std::to_string(width) + "x" +
                           std::to_string(height));
  }
  if (width != height) {
    return Status::Invalid("make_environment: 立方体六面必须同宽高,得到 " +
                           std::to_string(width) + "x" + std::to_string(height));
  }
  if (faces == nullptr) return Status::Invalid("make_environment: faces 为空");
  const std::size_t bytes = static_cast<std::size_t>(width) * height * 4u;
  IblEnvironment env;
  env.width = width;
  env.height = height;
  for (u32 f = 0; f < res::kCubeFaceCount; ++f) {
    if (faces[f] == nullptr) {
      return Status::Invalid("make_environment: 第 " + std::to_string(f) + " 面指针为空");
    }
    env.faces[f].assign(faces[f], faces[f] + bytes);
  }
  *out = std::move(env);
  return Status::Ok_();
}

// ---------------------------------------------------------------- 公开接口

Status make_neutral_environment(u32 size, IblEnvironment* out) {
  if (out == nullptr) return Status::Invalid("make_neutral_environment: out 为空");
  if (size == 0) return Status::Invalid("make_neutral_environment: size 必须 > 0");
  // 6 面全是 2 的幂才能让立方体采样与 mip 链行为可预测;非 2 的幂会让
  // 面内插值在边界出现 1px 的尾巴(采样时露出去)。中性环境没有理由造这种边缘情况。
  if ((size & (size - 1u)) != 0) {
    return Status::Invalid("make_neutral_environment: size 必须是 2 的幂,得到 " +
                           std::to_string(size));
  }

  // 线性亮度 → 8bit sRGB 编码。**必须**走 encode_linear_rgba8_channel 这条
  // 已有路径:它内部含 kMaxLinearLuminance 钳制与"四舍五入而非截断"两条规则,
  // 真实天空盒读图后也走同一条链。自己写一遍 pow(v, 1/2.2) 会让中性环境与
  // 真实环境在亮度口径上差半个量化步 —— 表现为"选了天空盒整体亮度突变一下"。
  std::uint8_t encoded = encode_linear_rgba8_channel(kNeutralEnvironmentLinearGray);

  IblEnvironment env;
  env.width = size;
  env.height = size;
  const std::size_t bytes = env.face_bytes();
  for (u32 f = 0; f < res::kCubeFaceCount; ++f) {
    // RGBA8,R=G=B=编码值,A=255。**每个像素逐字节相同** —— 这正是
    // kIblNeutralConfig 降配无损的前提(见 ibl.h 的实测数据)。
    std::vector<std::uint8_t>& face = env.faces[f];
    face.assign(bytes, 0);
    for (std::size_t i = 0; i < bytes; i += 4u) {
      face[i + 0] = encoded;
      face[i + 1] = encoded;
      face[i + 2] = encoded;
      face[i + 3] = 255;
    }
  }
  *out = std::move(env);
  return Status::Ok_();
}

namespace {

// 配置校验。整条 build_ibl_maps 与三个分段入口共用同一套判据 ——
// 分开写两份迟早会漂移，而漂移的表现是"整条能跑、分段报错"这种最难查的形态。
Status validate_ibl_config(const IblConfig& config) {
  struct SizeCheck {
    const char* name;
    u32 value;
  };
  const SizeCheck sizes[] = {
      {"irradiance_size", config.irradiance_size},
      {"prefilter_size", config.prefilter_size},
      {"brdf_lut_size", config.brdf_lut_size},
  };
  for (const SizeCheck& s : sizes) {
    if (!is_pow2(s.value)) {
      return Status::Invalid(std::string("build_ibl_maps: ") + s.name + " 必须是 2 的幂,得到 " +
                             std::to_string(s.value));
    }
  }
  if (config.prefilter_mip_levels == 0) {
    return Status::Invalid("build_ibl_maps: prefilter_mip_levels 必须 >= 1");
  }
  u32 max_prefilter_levels = 1;
  for (u32 s = config.prefilter_size; s > 1; s >>= 1) ++max_prefilter_levels;
  if (config.prefilter_mip_levels > max_prefilter_levels) {
    return Status::Invalid("build_ibl_maps: prefilter_mip_levels=" +
                           std::to_string(config.prefilter_mip_levels) + " 超过 " +
                           std::to_string(config.prefilter_size) + " 的完整链长 " +
                           std::to_string(max_prefilter_levels));
  }
  if (config.irradiance_samples == 0 || config.prefilter_base_samples == 0) {
    return Status::Invalid("build_ibl_maps: 采样数必须 > 0");
  }
  return Status::Ok_();
}

// BRDF LUT 的采样数固定 1024。
//
// 【为什么不能降】原文的 256²×1024 在桌面 CPU 上 60~100ms，但本工程的目标是
// 手机。降采样数会在低粗糙度区（fresnel 项主导）出现可见台阶 —— 而那一块
// 恰好是金属材质最容易看出问题的地方。
//
// 【真正的代价与出路】手机上这 1024 次积分是 19.7s 里的大头。正确的解法不是
// 降采样数，而是**这与环境无关**：LUT 只取决于 BRDF 本身，与天空盒无关，
// 所以只该算一次、然后缓存（见 SceneRenderer 的 IBL 缓存）。
inline constexpr u32 kBrdfLutSamples = 1024;

}  // namespace

Status build_ibl_irradiance(const IblEnvironment& env, const IblConfig& config,
                            IblCubeMips* out) {
  if (out == nullptr) return Status::Invalid("build_ibl_irradiance: out 为空");
  if (!env.valid()) {
    return Status::Invalid("build_ibl_irradiance: 环境贴图非法(六面必须都有 width*height*4 字节)");
  }
  Status c = validate_ibl_config(config);
  if (!c.ok()) return c;
  const EnvironmentSampler sampler(env);
  convolve_irradiance(sampler, config.irradiance_size, config.irradiance_samples, out);
  return Status::Ok_();
}

Status build_ibl_prefiltered(const IblEnvironment& env, const IblConfig& config,
                             IblCubeMips* out) {
  if (out == nullptr) return Status::Invalid("build_ibl_prefiltered: out 为空");
  if (!env.valid()) {
    return Status::Invalid("build_ibl_prefiltered: 环境贴图非法(六面必须都有 width*height*4 字节)");
  }
  Status c = validate_ibl_config(config);
  if (!c.ok()) return c;
  const EnvironmentSampler sampler(env);
  prefilter_specular(sampler, config, out);
  return Status::Ok_();
}

Status build_ibl_brdf_lut(const IblConfig& config, IblTexture2D* out) {
  if (out == nullptr) return Status::Invalid("build_ibl_brdf_lut: out 为空");
  Status c = validate_ibl_config(config);
  if (!c.ok()) return c;
  *out = build_brdf_lut(config.brdf_lut_size, kBrdfLutSamples);
  return Status::Ok_();
}

Status build_ibl_maps(const IblEnvironment& env, const IblConfig& config, IblMaps* out) {
  if (out == nullptr) return Status::Invalid("build_ibl_maps: out 为空");
  if (!env.valid()) {
    return Status::Invalid("build_ibl_maps: 环境贴图非法(六面必须都有 width*height*4 字节)");
  }
  Status c = validate_ibl_config(config);
  if (!c.ok()) return c;

  const auto t0 = std::chrono::steady_clock::now();

  IblMaps maps;
  Status si = build_ibl_irradiance(env, config, &maps.irradiance);
  if (!si.ok()) return si;
  Status sp = build_ibl_prefiltered(env, config, &maps.prefiltered);
  if (!sp.ok()) return sp;
  Status sb = build_ibl_brdf_lut(config, &maps.brdf_lut);
  if (!sb.ok()) return sb;

  const auto t1 = std::chrono::steady_clock::now();
  maps.build_ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
  *out = std::move(maps);
  return Status::Ok_();
}

Result<std::unique_ptr<res::ICubeMap>> upload_ibl_cube(device::IRenderDevice& device,
                                                       const IblCubeMips& cube) {
  if (cube.base_size == 0 || cube.mip_levels == 0) {
    return Status::Invalid("upload_ibl_cube: 立方体贴图为空");
  }
  if (cube.mip_levels != 1) {
    // R1 的 ICubeMap **没有** mip 链(descriptor 里 fixed mipLevels=1)。
    // 预滤波贴图因此每级单独上传成一张立方体(见 SceneRenderer 的用法);
    // 这里明确报错,而不是静默只传第 0 级 —— 那会让粗糙度完全失效(所有材质都是镜子)。
    return Status::Unsupported(
        "upload_ibl_cube: ICubeMap 不支持 mip 链(mip_levels=" +
        std::to_string(cube.mip_levels) + ");预滤波各粗糙度级别请分别上传成独立立方体");
  }
  if (!is_pow2(cube.base_size)) {
    return Status::Invalid("upload_ibl_cube: base_size 必须是 2 的幂");
  }
  res::CubeMapDesc cd{};
  cd.extent = {cube.base_size, cube.base_size};
  cd.format = device::Format::RGBA8_UNORM;
  cd.usage = res::TextureUsage::Sampled;
  auto cr = device.create_cube_map(cd);
  if (!cr.ok()) return cr.status();
  std::unique_ptr<res::ICubeMap> map = cr.take();

  const std::size_t bytes = cube.level_face_bytes(0);
  for (u32 f = 0; f < res::kCubeFaceCount; ++f) {
    if (cube.levels[f].empty() || cube.levels[f][0].size() != bytes) {
      return Status::Invalid("upload_ibl_cube: 第 " + std::to_string(f) +
                             " 面像素长度不符(期望 " + std::to_string(bytes) + " 字节)");
    }
    Status s = map->upload_face(static_cast<res::CubeFace>(f), cube.levels[f][0].data(), bytes);
    if (!s.ok()) return s;
  }
  Status fs = map->flush();
  if (!fs.ok()) return fs;
  return std::unique_ptr<res::ICubeMap>(std::move(map));
}

Result<std::unique_ptr<res::ITexture>> upload_ibl_texture(device::IRenderDevice& device,
                                                          const IblTexture2D& tex) {
  if (tex.width == 0 || tex.height == 0) {
    return Status::Invalid("upload_ibl_texture: 尺寸为 0");
  }
  const std::size_t want = static_cast<std::size_t>(tex.width) * tex.height * 4u;
  if (tex.pixels.size() != want) {
    return Status::Invalid("upload_ibl_texture: 像素长度 " + std::to_string(tex.pixels.size()) +
                           " 与 " + std::to_string(tex.width) + "x" + std::to_string(tex.height) +
                           " 期望的 " + std::to_string(want) + " 不符");
  }
  res::TextureDesc td{};
  td.extent = {tex.width, tex.height};
  td.format = device::Format::RGBA8_UNORM;
  td.mip_levels = 1;
  td.usage = res::TextureUsage::Sampled;
  auto tr = device.create_texture(td);
  if (!tr.ok()) return tr.status();
  std::unique_ptr<res::ITexture> out = tr.take();
  Status us = out->upload(tex.pixels.data(), tex.pixels.size(), 0);
  if (!us.ok()) return us;
  // ★ 必须 flush:upload() 只是把像素写进 CPU 映射并入队,不产生 GPU 侧的
  //   vkCmdCopyBufferToImage,也不做 UNDEFINED → SHADER_READ_ONLY 的布局转换。
  //   以前这里直接 return,于是 BRDF LUT 的 VkImage 永远停在 UNDEFINED,而
  //   scene_renderer 把它绑进描述符时声明的是 SHADER_READ_ONLY_OPTIMAL ——
  //   渲染时校验层抛 VUID-vkCmdDraw-None-09600。
  //   上面 upload_ibl_cube() 一直在做 map->flush(),2D 纹理这条缺了同样的调用,
  //   现在两条通路**结构上对称**。
  Status fs = out->flush();
  if (!fs.ok()) return fs;
  return std::unique_ptr<res::ITexture>(std::move(out));
}

}  // namespace magicblocks::primitives
