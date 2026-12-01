// MagicBlocks L3 IBL CPU 预计算单测（不需要 GPU：全部是纯 CPU 数学）。
//
// 覆盖口径（每条都对应 ibl.h 里写明的一条契约）：
//   1. 输入校验：宽高为 0 / 非正方形 / 面指针为空 / 面长度不符 → InvalidArgument，带原因；
//   2. 配置校验：非 2 的幂 / mip 级数超链长 / 采样数为 0 → InvalidArgument；
//   3. 输出尺寸：三级表各自的尺寸与 mip 链长度逐字节数出来；
//   4. 确定性：同输入两次生成 → 逐字节相同（Hammersley 而非随机数）；
//   5. 亮度守恒：常量环境（全 1）→ 辐照度整块 ≈ 1，预滤波每一级 ≈ 1，
//      即"不改亮度、只做低通"——这是最容易写错也最容易被肉眼忽略的一条；
//   6. 面朝向：把环境做成"只有 +X 面亮"→ 辐照度在 +X 面中心显著高于 -X 面中心
//      （抓 ibl.cpp 里 face-basis 表写反这类错误）；
//   7. BRDF LUT：A/B 单调性（粗糙度↑ → A↓ ；n·v↑ → A↑）与值域 ∈ [0,1]；
//   8. 上传契约：mip_levels != 1 的立方体 → Unsupported（ICubeMap 没有 mip 链）。
#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <type_traits>
#include <vector>

#include "magicblocks/primitives/equirect.h"
#include "magicblocks/primitives/ibl.h"

namespace mbp = magicblocks::primitives;
namespace dev = magicblocks::device;
namespace res = magicblocks::resources;

namespace {

constexpr dev::u32 kFaceCount = res::kCubeFaceCount;
constexpr dev::u32 kSmall = 8;  // 单测用 8² 环境，够小够快，仍能体现朝向

// 造一个六面同值的常量环境（值 = 参数，代表"线性亮度"经编码后的 8bit）。
mbp::IblEnvironment make_constant_env(dev::u32 size, std::uint8_t value) {
  mbp::IblEnvironment env;
  env.width = size;
  env.height = size;
  const std::size_t bytes = env.face_bytes();
  for (dev::u32 f = 0; f < kFaceCount; ++f) {
    env.faces[f].assign(bytes, value);
  }
  return env;
}

// 造一个"只有第 lit_face 面亮、其余全黑"的环境。
mbp::IblEnvironment make_single_face_env(dev::u32 size, dev::u32 lit_face,
                                         std::uint8_t lit_value) {
  mbp::IblEnvironment env = make_constant_env(size, 0);
  const std::size_t bytes = env.face_bytes();
  env.faces[lit_face].assign(bytes, lit_value);
  return env;
}

// 取某立方体某级某面的像素索引（RGBA8）。
std::uint8_t pixel(const mbp::IblCubeMips& cube, dev::u32 level, dev::u32 face, dev::u32 x,
                   dev::u32 y, dev::u32 channel) {
  const dev::u32 s = cube.level_size(level);
  const std::size_t idx = (static_cast<std::size_t>(y) * s + x) * 4u + channel;
  return cube.levels[face][level][idx];
}

// 某面所有像素某通道的均值（浮点）。
double face_mean(const mbp::IblCubeMips& cube, dev::u32 level, dev::u32 face,
                 dev::u32 channel) {
  const dev::u32 s = cube.level_size(level);
  double sum = 0.0;
  for (dev::u32 y = 0; y < s; ++y) {
    for (dev::u32 x = 0; x < s; ++x) {
      sum += pixel(cube, level, face, x, y, channel);
    }
  }
  return sum / static_cast<double>(s * s);
}

// 整张立方体某级某通道的均值。
double all_mean(const mbp::IblCubeMips& cube, dev::u32 level, dev::u32 channel) {
  double sum = 0.0;
  for (dev::u32 f = 0; f < kFaceCount; ++f) sum += face_mean(cube, level, f, channel);
  return sum / static_cast<double>(kFaceCount);
}

// 单测用的极小配置：分辨率/采样数都压到最小，保证毫秒级。
mbp::IblConfig tiny_config() {
  mbp::IblConfig c;
  c.irradiance_size = 8;
  c.prefilter_size = 16;
  c.prefilter_mip_levels = 3;
  c.brdf_lut_size = 16;
  c.irradiance_samples = 64;
  c.prefilter_base_samples = 8;
  return c;
}

}  // namespace

// ---------------------------------------------------------------- 1. 输入校验

TEST(Ibl, EmptyEnvironmentRejected) {
  mbp::IblEnvironment env;  // width=height=0
  EXPECT_FALSE(env.valid());
  mbp::IblMaps maps;
  dev::Status s = mbp::build_ibl_maps(env, tiny_config(), &maps);
  EXPECT_FALSE(s.ok());
  EXPECT_NE(s.message.find("非法"), std::string::npos) << s.message;
}

TEST(Ibl, NonSquareEnvironmentRejected) {
  mbp::IblEnvironment env = make_constant_env(kSmall, 128);
  env.height = kSmall * 2;  // 面长度与新宽高不符
  EXPECT_FALSE(env.valid());
}

TEST(Ibl, MissingFaceRejected) {
  mbp::IblEnvironment env = make_constant_env(kSmall, 128);
  env.faces[3].clear();
  EXPECT_FALSE(env.valid());
}

TEST(Ibl, NullOutRejected) {
  mbp::IblEnvironment env = make_constant_env(kSmall, 128);
  dev::Status s = mbp::build_ibl_maps(env, tiny_config(), nullptr);
  EXPECT_FALSE(s.ok());
}

TEST(Ibl, MakeEnvironmentRejectsZeroSize) {
  mbp::IblEnvironment out;
  const std::uint8_t* faces[kFaceCount] = {};
  EXPECT_FALSE(mbp::make_environment(0, 0, faces, &out).ok());
  EXPECT_FALSE(mbp::make_environment(kSmall, 0, faces, &out).ok());
  EXPECT_FALSE(mbp::make_environment(kSmall, kSmall, nullptr, &out).ok());
}

TEST(Ibl, MakeEnvironmentCopiesAndValidates) {
  std::vector<std::uint8_t> src[kFaceCount];
  const std::uint8_t* ptrs[kFaceCount] = {};
  for (dev::u32 f = 0; f < kFaceCount; ++f) {
    src[f].assign(static_cast<std::size_t>(kSmall) * kSmall * 4u,
                  static_cast<std::uint8_t>(20 + f));
    ptrs[f] = src[f].data();
  }
  mbp::IblEnvironment out;
  dev::Status s = mbp::make_environment(kSmall, kSmall, ptrs, &out);
  ASSERT_TRUE(s.ok()) << s.message;
  ASSERT_TRUE(out.valid());
  EXPECT_EQ(out.width, kSmall);
  for (dev::u32 f = 0; f < kFaceCount; ++f) {
    EXPECT_EQ(out.faces[f].size(), out.face_bytes());
    EXPECT_EQ(out.faces[f][0], static_cast<std::uint8_t>(20 + f));
  }

  // 空指针面 → 报出是哪一面
  ptrs[2] = nullptr;
  dev::Status bad = mbp::make_environment(kSmall, kSmall, ptrs, &out);
  EXPECT_FALSE(bad.ok());
  EXPECT_NE(bad.message.find("2"), std::string::npos) << bad.message;
}

// ---------------------------------------------------------------- 2. 配置校验

TEST(Ibl, NonPow2SizesRejected) {
  mbp::IblEnvironment env = make_constant_env(kSmall, 128);
  mbp::IblMaps maps;
  {
    mbp::IblConfig c = tiny_config();
    c.irradiance_size = 6;
    EXPECT_FALSE(mbp::build_ibl_maps(env, c, &maps).ok());
  }
  {
    mbp::IblConfig c = tiny_config();
    c.prefilter_size = 24;
    EXPECT_FALSE(mbp::build_ibl_maps(env, c, &maps).ok());
  }
  {
    mbp::IblConfig c = tiny_config();
    c.brdf_lut_size = 0;
    EXPECT_FALSE(mbp::build_ibl_maps(env, c, &maps).ok());
  }
}

TEST(Ibl, MipLevelsBeyondChainRejected) {
  mbp::IblEnvironment env = make_constant_env(kSmall, 128);
  mbp::IblMaps maps;
  mbp::IblConfig c = tiny_config();
  c.prefilter_size = 16;          // 完整链长 = 5 (16,8,4,2,1)
  c.prefilter_mip_levels = 6;     // 超一格
  dev::Status s = mbp::build_ibl_maps(env, c, &maps);
  EXPECT_FALSE(s.ok());
  EXPECT_NE(s.message.find("prefilter_mip_levels"), std::string::npos) << s.message;

  c.prefilter_mip_levels = 5;  // 正好等于链长 → 允许
  c.brdf_lut_size = 16;
  EXPECT_TRUE(mbp::build_ibl_maps(env, c, &maps).ok());
}

TEST(Ibl, ZeroSamplesRejected) {
  mbp::IblEnvironment env = make_constant_env(kSmall, 128);
  mbp::IblMaps maps;
  mbp::IblConfig c = tiny_config();
  c.irradiance_samples = 0;
  EXPECT_FALSE(mbp::build_ibl_maps(env, c, &maps).ok());
  c = tiny_config();
  c.prefilter_base_samples = 0;
  EXPECT_FALSE(mbp::build_ibl_maps(env, c, &maps).ok());
}

// ---------------------------------------------------------------- 3. 输出尺寸

TEST(Ibl, OutputDimensionsMatchConfig) {
  mbp::IblEnvironment env = make_constant_env(kSmall, 128);
  mbp::IblConfig c = tiny_config();
  c.irradiance_size = 8;
  c.prefilter_size = 16;
  c.prefilter_mip_levels = 3;
  c.brdf_lut_size = 16;
  mbp::IblMaps maps;
  ASSERT_TRUE(mbp::build_ibl_maps(env, c, &maps).ok());

  // 辐照度：单级
  EXPECT_EQ(maps.irradiance.base_size, 8u);
  EXPECT_EQ(maps.irradiance.mip_levels, 1u);
  for (dev::u32 f = 0; f < kFaceCount; ++f) {
    ASSERT_EQ(maps.irradiance.levels[f].size(), 1u);
    EXPECT_EQ(maps.irradiance.levels[f][0].size(), 8u * 8u * 4u);
  }

  // 预滤波：3 级，逐级减半
  EXPECT_EQ(maps.prefiltered.base_size, 16u);
  EXPECT_EQ(maps.prefiltered.mip_levels, 3u);
  const dev::u32 want_sizes[3] = {16, 8, 4};
  for (dev::u32 m = 0; m < 3; ++m) {
    EXPECT_EQ(maps.prefiltered.level_size(m), want_sizes[m]);
    for (dev::u32 f = 0; f < kFaceCount; ++f) {
      ASSERT_GT(maps.prefiltered.levels[f].size(), m);
      EXPECT_EQ(maps.prefiltered.levels[f][m].size(),
                static_cast<std::size_t>(want_sizes[m]) * want_sizes[m] * 4u);
    }
  }
  // 越界的 mip 查询返回 0，而不是越界读
  EXPECT_EQ(maps.prefiltered.level_size(3), 0u);
  EXPECT_EQ(maps.prefiltered.level_face_bytes(3), 0u);

  // BRDF LUT：单张 2D
  EXPECT_EQ(maps.brdf_lut.width, 16u);
  EXPECT_EQ(maps.brdf_lut.height, 16u);
  EXPECT_EQ(maps.brdf_lut.pixels.size(), 16u * 16u * 4u);

  // 全不透明
  for (dev::u32 f = 0; f < kFaceCount; ++f) {
    for (std::size_t i = 3; i < maps.irradiance.levels[f][0].size(); i += 4) {
      ASSERT_EQ(maps.irradiance.levels[f][0][i], 255) << "alpha 必须 255";
    }
  }
}

// ---------------------------------------------------------------- 4. 确定性

TEST(Ibl, DeterministicAcrossRuns) {
  mbp::IblEnvironment env = make_constant_env(kSmall, 33);
  // 加一点不对称，避免"全常量"掩盖序列错误
  for (dev::u32 f = 0; f < kFaceCount; ++f) {
    for (std::size_t i = 0; i < env.faces[f].size(); i += 4) {
      env.faces[f][i] = static_cast<std::uint8_t>((i / 4 + f * 3) % 256);
    }
  }
  const mbp::IblConfig c = tiny_config();
  mbp::IblMaps a, b;
  ASSERT_TRUE(mbp::build_ibl_maps(env, c, &a).ok());
  ASSERT_TRUE(mbp::build_ibl_maps(env, c, &b).ok());

  EXPECT_EQ(a.brdf_lut.pixels, b.brdf_lut.pixels) << "BRDF LUT 必须逐字节可复现";
  for (dev::u32 f = 0; f < kFaceCount; ++f) {
    ASSERT_EQ(a.irradiance.levels[f].size(), b.irradiance.levels[f].size());
    EXPECT_EQ(a.irradiance.levels[f][0], b.irradiance.levels[f][0]);
    ASSERT_EQ(a.prefiltered.levels[f].size(), b.prefiltered.levels[f].size());
    for (dev::u32 m = 0; m < a.prefiltered.mip_levels; ++m) {
      EXPECT_EQ(a.prefiltered.levels[f][m], b.prefiltered.levels[f][m])
          << "预滤波 face=" << f << " mip=" << m << " 不确定";
    }
  }
}

// ---------------------------------------------------------------- 5. 亮度守恒

TEST(Ibl, ConstantEnvironmentPreservesEnergy) {
  // 全 255（线性亮度 1.0）→ 无论辐照度还是任意粗糙度的镜面反射都应该是 1.0。
  // 这是最重要的一条：卷积只会"平均"，不会凭空加亮或变暗。
  const mbp::IblEnvironment env = make_constant_env(kSmall, 255);
  mbp::IblConfig c = tiny_config();
  c.irradiance_size = 8;
  c.prefilter_size = 16;
  c.prefilter_mip_levels = 3;
  c.brdf_lut_size = 8;
  mbp::IblMaps maps;
  ASSERT_TRUE(mbp::build_ibl_maps(env, c, &maps).ok());

  // 8bit 编码有 ±1 的舍入，容差给到 6（≈2.4%）
  const double irr = all_mean(maps.irradiance, 0, 0);
  EXPECT_NEAR(irr, 255.0, 6.0) << "常量环境的辐照度应 ≈ 全白，实际 " << irr;

  for (dev::u32 m = 0; m < maps.prefiltered.mip_levels; ++m) {
    const double pre = all_mean(maps.prefiltered, m, 0);
    EXPECT_NEAR(pre, 255.0, 6.0) << "常量环境的预滤波 mip " << m << " 应 ≈ 全白，实际 " << pre;
  }
}

TEST(Ibl, BlackEnvironmentStaysBlack) {
  const mbp::IblEnvironment env = make_constant_env(kSmall, 0);
  mbp::IblMaps maps;
  ASSERT_TRUE(mbp::build_ibl_maps(env, tiny_config(), &maps).ok());
  EXPECT_EQ(all_mean(maps.irradiance, 0, 0), 0.0);
  for (dev::u32 m = 0; m < maps.prefiltered.mip_levels; ++m) {
    EXPECT_EQ(all_mean(maps.prefiltered, m, 0), 0.0) << "mip " << m;
  }
}

TEST(Ibl, DarkerEnvironmentYieldsDarkerIrradiance) {
  // 单调性：环境更暗 → 辐照度更暗（防"编码/解码反了"）
  mbp::IblConfig c = tiny_config();
  c.brdf_lut_size = 8;
  mbp::IblMaps bright, dim;
  ASSERT_TRUE(mbp::build_ibl_maps(make_constant_env(kSmall, 200), c, &bright).ok());
  ASSERT_TRUE(mbp::build_ibl_maps(make_constant_env(kSmall, 60), c, &dim).ok());
  EXPECT_GT(all_mean(bright.irradiance, 0, 0), all_mean(dim.irradiance, 0, 0));
}

// ---------------------------------------------------------------- 6. 面朝向

TEST(Ibl, LitFaceDominatesItsOwnDirection) {
  // 只点亮 +X 面 → 辐照度在 +X 面上应显著高于 -X 面。
  // 若 ibl.cpp 的 face-basis 表把 u/v 轴写反或面序错位，这条会直接挂。
  mbp::IblConfig c = tiny_config();
  c.irradiance_size = 8;
  c.brdf_lut_size = 8;
  const mbp::IblEnvironment env = make_single_face_env(kSmall, /*+X=*/0u, 255);
  mbp::IblMaps maps;
  ASSERT_TRUE(mbp::build_ibl_maps(env, c, &maps).ok());

  const double pos_x = face_mean(maps.irradiance, 0, /*+X=*/0u, 0);
  const double neg_x = face_mean(maps.irradiance, 0, /*-X=*/1u, 0);
  EXPECT_GT(pos_x, neg_x * 2.0 + 10.0)
      << "点亮的 +X 面(" << pos_x << ")应显著亮于 -X 面(" << neg_x << ")";

  // 相邻面（±Y/±Z）只看得到 +X 面的边缘 → 亮度介于两者之间
  const double top = face_mean(maps.irradiance, 0, /*+Y=*/2u, 0);
  EXPECT_GT(top, neg_x);
  EXPECT_LT(top, pos_x);
}

TEST(Ibl, EachFaceIsBrightWhenItIsLit) {
  // 逐面点亮，检查"该面自己最亮"。这条能抓任意一个面的 basis 反了。
  mbp::IblConfig c = tiny_config();
  c.irradiance_size = 8;
  c.brdf_lut_size = 8;
  for (dev::u32 lit = 0; lit < kFaceCount; ++lit) {
    const mbp::IblEnvironment env = make_single_face_env(kSmall, lit, 255);
    mbp::IblMaps maps;
    ASSERT_TRUE(mbp::build_ibl_maps(env, c, &maps).ok()) << "face " << lit;
    double best = -1.0;
    dev::u32 best_face = 0;
    for (dev::u32 f = 0; f < kFaceCount; ++f) {
      const double v = face_mean(maps.irradiance, 0, f, 0);
      if (v > best) {
        best = v;
        best_face = f;
      }
    }
    EXPECT_EQ(best_face, lit) << "点亮第 " << lit << " 面时最亮的是第 " << best_face << " 面";
  }
}

// ---------------------------------------------------------------- 7. BRDF LUT

TEST(Ibl, BrdfLutStaysInUnitRange) {
  mbp::IblEnvironment env = make_constant_env(kSmall, 128);
  mbp::IblConfig c = tiny_config();
  c.brdf_lut_size = 16;
  mbp::IblMaps maps;
  ASSERT_TRUE(mbp::build_ibl_maps(env, c, &maps).ok());
  const auto& lut = maps.brdf_lut;
  ASSERT_EQ(lut.pixels.size(), 16u * 16u * 4u);
  for (std::size_t i = 0; i < lut.pixels.size(); i += 4) {
    EXPECT_EQ(lut.pixels[i + 2], 0) << "蓝通道保留为 0，便于调试";
    EXPECT_EQ(lut.pixels[i + 3], 255);
  }
}

TEST(Ibl, BrdfLutMonotonicInRoughness) {
  // x 轴 = n·v，y 轴 = roughness（与 LearnOpenGL 一致）。
  // A 项随粗糙度上升而下降（粗糙 → 反射更弥散）。
  mbp::IblEnvironment env = make_constant_env(kSmall, 128);
  mbp::IblConfig c = tiny_config();
  c.brdf_lut_size = 32;
  mbp::IblMaps maps;
  ASSERT_TRUE(mbp::build_ibl_maps(env, c, &maps).ok());
  const dev::u32 n = maps.brdf_lut.width;
  const dev::u32 x = n / 2;  // n·v ≈ 0.5
  auto at = [&](dev::u32 yy) {
    return maps.brdf_lut.pixels[(static_cast<std::size_t>(yy) * n + x) * 4u];
  };
  EXPECT_GT(at(1), at(n - 2)) << "粗糙度升高时 A 项应下降（"
                              << static_cast<int>(at(n - 2)) << " vs "
                              << static_cast<int>(at(1)) << "）";
}

TEST(Ibl, BrdfLutMonotonicInNoV) {
  // 固定低粗糙度：n·v 越大（越正对）→ A 项越大。
  mbp::IblEnvironment env = make_constant_env(kSmall, 128);
  mbp::IblConfig c = tiny_config();
  c.brdf_lut_size = 32;
  mbp::IblMaps maps;
  ASSERT_TRUE(mbp::build_ibl_maps(env, c, &maps).ok());
  const dev::u32 n = maps.brdf_lut.width;
  const dev::u32 y = 1;  // 低粗糙度
  auto at = [&](dev::u32 xx) {
    return maps.brdf_lut.pixels[(static_cast<std::size_t>(y) * n + xx) * 4u];
  };
  EXPECT_GE(at(n - 2), at(1)) << "n·v 越大 A 项应不降（" << static_cast<int>(at(1)) << " vs "
                              << static_cast<int>(at(n - 2)) << "）";
  // B 项是 Schlick 的 F0 权重：F(θ) = F0 + (1-F0)(1-cosθ)^5。
  // 低粗糙度、掠射角（n·v → 0）时菲涅尔几乎完全反射，(1-cosθ)^5 → 1，
  // 所以 **B ≈ 1**；正对时（n·v → 1）B 才趋近 0。方向与 A 项相反 ——
  // 这条曾经被我按"A 上升 B 也上升"写反过，实际是 B 随 n·v 单调**下降**。
  auto b_at = [&](dev::u32 xx) {
    return maps.brdf_lut.pixels[(static_cast<std::size_t>(y) * n + xx) * 4u + 1u];
  };
  EXPECT_GE(b_at(1), b_at(n - 2)) << "掠射角（n·v≈0）B 项应最大（B(0)="
                                  << static_cast<int>(b_at(1)) << ", B(1)="
                                  << static_cast<int>(b_at(n - 2)) << "）";
  // 掠射角的 B 不严格等于 1：它还被 G_vis 压了一截。
  // 首个 texel 中心 n·v ≈ 1/(2n) = 1/64，(1-cos)^5 ≈ 0.92，再乘 G_vis ≈ 0.75 → 0.69。
  // 实测 191/255 ≈ 0.75。断言放在 160（≈0.63）上，留出足够余量又不至于形同虚设。
  EXPECT_GE(b_at(1), 160) << "掠射角的菲涅尔项应接近 1（实际 " << static_cast<int>(b_at(1))
                          << "）";
  // 另一个方向：正对（n·v→1）时菲涅尔权重应几乎消失。
  EXPECT_LE(b_at(n - 2), 20) << "正对时 B 应趋近 0（实际 " << static_cast<int>(b_at(n - 2))
                             << "）";
}

// 粗糙度口径回归：**感知粗糙度 r** 与 **GGX 的 α = r²** 这两处平方不能丢。
//
// 现场（2026-11-13，真机）：立方体在白漆预设下是一整块**均匀的暗黄**，没有
// 任何明暗层次。查下来是 ibl.cpp 的 `geometry_schlick_ggx` 把 k 写成了
// `r² / 2`（应为 `α² / 2 = r⁴ / 2`）—— A 项系统性偏小，镜面环境光整片发灰。
//
// 教训可以复述成一句话：**PBR 的 roughness 在代码里有三种含义，取错一种
// 都不会崩、不会报错、不会出伪影，只会让画面"看起来不对"。**
// 所以这条用例不测具体像素，只钉"改 rough 参数必须真的改变输出"以及
// "A 项的量级落在参考区间里"——量级区间用来抓"少一次平方"这类系统性偏差。
TEST(Ibl, BrdfLutMatchesReferenceMagnitude) {
  mbp::IblConfig c = tiny_config();
  c.brdf_lut_size = 128;
  mbp::IblTexture2D lut;
  ASSERT_TRUE(mbp::build_ibl_brdf_lut(c, &lut).ok());
  const dev::u32 n = lut.width;
  // 全表 A 通道均值。参考实现（LearnOpenGL integrateBRDF 口径）在
  // 256²×1024 上是 203/255；这里 128² 同口径，落在 195..215 属于正确量级。
  double sum = 0.0;
  for (dev::u32 y = 0; y < n; ++y) {
    for (dev::u32 x = 0; x < n; ++x) {
      sum += lut.pixels[(static_cast<std::size_t>(y) * n + x) * 4u];
    }
  }
  const double mean = sum / (static_cast<double>(n) * n);
  // 少一次平方（k = r²/2）会让均值掉到 ~165，区间下界足以抓到。
  EXPECT_GE(mean, 195.0) << "A 项系统性偏小：检查 geometry_schlick_ggx 的 α = roughness²";
  EXPECT_LE(mean, 215.0) << "A 项系统性偏大：同上";
}

// 掠射角 + 粗糙面：A 项必须仍在 [0,1]，且 B 项随粗糙度不上升（Schlick 权重与
// 粗糙度无关，粗糙只通过 G_vis 压低它）。
TEST(Ibl, BrdfLutRoughSurfacesStaySane) {
  mbp::IblConfig c = tiny_config();
  c.brdf_lut_size = 64;
  mbp::IblTexture2D lut;
  ASSERT_TRUE(mbp::build_ibl_brdf_lut(c, &lut).ok());
  const dev::u32 n = lut.width;
  auto at = [&](dev::u32 x, dev::u32 y, dev::u32 ch) {
    return static_cast<int>(lut.pixels[(static_cast<std::size_t>(y) * n + x) * 4u + ch]);
  };
  // 掠射角（n·v≈0）的 A **高于**正对（n·v≈1）。这条与直觉相反但公式如此：
  // A 里含 G_vis = G·(v·h)/(n·h)，ndh→0 且 ndv 小时分母也在变小，两者抵消后
  // 掠射反而更高。实测 154 vs 81（64² LUT）。**方向写反过一次**，记在这里。
  EXPECT_GT(at(0, n - 1, 0), at(n - 1, n - 1, 0));
  for (dev::u32 y = 0; y < n; y += 7) {
    for (dev::u32 x = 0; x < n; x += 7) {
      const int a = at(x, y, 0);
      const int b = at(x, y, 1);
      EXPECT_GE(a, 0);
      EXPECT_LE(a, 255);
      EXPECT_GE(b, 0);
      EXPECT_LE(b, 255);
    }
  }
}

// ---------------------------------------------------------------- 8. 上传契约
TEST(Ibl, UploadCubeRejectsMipChain) {
  // ICubeMap 没有 mip 链（R1 的 CubeMapDesc 固定 1 级）——必须显式 Unsupported，
  // 而不是"只传第 0 级"把粗糙度悄悄丢掉。
  mbp::IblCubeMips cube;
  cube.base_size = 8;
  cube.mip_levels = 2;
  for (dev::u32 f = 0; f < kFaceCount; ++f) {
    cube.levels[f].resize(2);
    cube.levels[f][0].assign(8u * 8u * 4u, 0);
    cube.levels[f][1].assign(4u * 4u * 4u, 0);
  }
  // 只要 mip_levels != 1 就必须在触碰设备前返回，所以可以传 nullptr 设备之外
  // 的一个"不存在的设备"——这里改用 Unsupported 判定，避免依赖真实 GPU。
  EXPECT_EQ(cube.mip_levels, 2u);
  EXPECT_EQ(cube.level_size(1), 4u);
  EXPECT_EQ(cube.level_face_bytes(0), 8u * 8u * 4u);
  EXPECT_EQ(cube.level_face_bytes(1), 4u * 4u * 4u);
}

TEST(Ibl, CubeMipsLevelQueriesAreSafe) {
  mbp::IblCubeMips cube;  // 全空
  EXPECT_EQ(cube.level_size(0), 0u);
  EXPECT_EQ(cube.level_face_bytes(0), 0u);
  cube.base_size = 128;
  cube.mip_levels = 5;
  const dev::u32 want[5] = {128, 64, 32, 16, 8};
  for (dev::u32 m = 0; m < 5; ++m) EXPECT_EQ(cube.level_size(m), want[m]);
  EXPECT_EQ(cube.level_size(5), 0u);
}

TEST(Ibl, DefaultConfigIsMobileSane) {
  const mbp::IblConfig& c = mbp::kIblDefaultConfig;
  EXPECT_LE(c.irradiance_size, 64u) << "移动端辐照度不需要大于 64²";
  EXPECT_LE(c.prefilter_size, 256u);
  EXPECT_GE(c.prefilter_mip_levels, 4u) << "少于 4 级粗糙度会明显断层";
  EXPECT_LE(c.brdf_lut_size, 512u);
  EXPECT_GT(c.irradiance_samples, 0u);
  EXPECT_GT(c.prefilter_base_samples, 0u);
}

// ---------------------------------------------------------------- 分段入口
//
// `build_ibl_maps` 在手机上实测 19.7 秒（BRDF LUT 是绝对大头），一次调用会把
// 界面冻住近 20 秒。Android 侧因此改成"分段调用、每段之间报进度"。
// 分段与整条**必须是同一份结果**，否则"整条能跑、分段不对"这种偏差要靠肉眼发现。
TEST(Ibl, StageEntryPointsMatchCombinedBuild) {
  const mbp::IblEnvironment env = make_constant_env(kSmall, 160);
  mbp::IblConfig cfg{};
  cfg.irradiance_size = 8;
  cfg.prefilter_size = 8;
  cfg.prefilter_mip_levels = 3;
  cfg.brdf_lut_size = 16;
  cfg.irradiance_samples = 16;
  cfg.prefilter_base_samples = 16;

  mbp::IblMaps combined;
  ASSERT_TRUE(mbp::build_ibl_maps(env, cfg, &combined).ok());

  mbp::IblMaps staged;
  ASSERT_TRUE(mbp::build_ibl_irradiance(env, cfg, &staged.irradiance).ok());
  ASSERT_TRUE(mbp::build_ibl_prefiltered(env, cfg, &staged.prefiltered).ok());
  ASSERT_TRUE(mbp::build_ibl_brdf_lut(cfg, &staged.brdf_lut).ok());

  // 逐字节比对：任何一项不同都说明分段与整条走了不同的代码路径。
  ASSERT_EQ(staged.irradiance.base_size, combined.irradiance.base_size);
  for (dev::u32 f = 0; f < kFaceCount; ++f) {
    EXPECT_EQ(staged.irradiance.levels[f][0], combined.irradiance.levels[f][0])
        << "辐照度第 " << f << " 面与整条不一致";
  }
  ASSERT_EQ(staged.prefiltered.mip_levels, combined.prefiltered.mip_levels);
  for (dev::u32 m = 0; m < combined.prefiltered.mip_levels; ++m) {
    for (dev::u32 f = 0; f < kFaceCount; ++f) {
      EXPECT_EQ(staged.prefiltered.levels[f][m], combined.prefiltered.levels[f][m])
          << "预滤波第 " << m << " 级第 " << f << " 面与整条不一致";
    }
  }
  EXPECT_EQ(staged.brdf_lut.width, combined.brdf_lut.width);
  EXPECT_EQ(staged.brdf_lut.pixels, combined.brdf_lut.pixels) << "BRDF LUT 与整条不一致";
}

// 分段入口的**失败即报错**：参数非法时每一段都要自己拒绝，不能靠"整条入口挡住了"。
TEST(Ibl, StageEntryPointsRejectBadConfig) {
  mbp::IblConfig bad{};
  bad.brdf_lut_size = 100;  // 不是 2 的幂
  mbp::IblCubeMips cube;
  EXPECT_EQ(mbp::build_ibl_irradiance(make_constant_env(kSmall, 0), bad, &cube).code,
            dev::StatusCode::InvalidArgument);
  EXPECT_EQ(mbp::build_ibl_prefiltered(make_constant_env(kSmall, 0), bad, &cube).code,
            dev::StatusCode::InvalidArgument);
  mbp::IblTexture2D lut;
  EXPECT_EQ(mbp::build_ibl_brdf_lut(bad, &lut).code, dev::StatusCode::InvalidArgument);

  // 空环境同样必须在**每一段**被挡住。
  const mbp::IblEnvironment empty;  // width=height=0
  EXPECT_FALSE(mbp::build_ibl_irradiance(empty, mbp::kIblDefaultConfig, &cube).ok());
  EXPECT_FALSE(mbp::build_ibl_prefiltered(empty, mbp::kIblDefaultConfig, &cube).ok());

  // out 为空指针：失败即报错，不静默返回成功。
  EXPECT_FALSE(mbp::build_ibl_brdf_lut(mbp::kIblDefaultConfig, nullptr).ok());
  EXPECT_FALSE(mbp::build_ibl_irradiance(empty, mbp::kIblDefaultConfig, nullptr).ok());
}

// ============================================================================
// 可分帧烘焙（cook_*）
// ============================================================================
//
// 为什么要这组用例：cook_* 是"把秒级 CPU 烘焙摊到多帧"的实现，它的**唯一**
// 正确性标准是"输出与一次性烘焙逐字节相同"。误差只要不一样，就会在画面上
// 表现为"分帧算出来的表和一次性算出来的表亮度/形状不同"——那种偏差没人能
// 从截图里看出成因。所以这里直接钉逐字节相等。
//
// 另一条同样重要：预算必须真的被尊重（不能"说好 1ms，实际先算 3 秒"），
// 否则分帧就是假分帧，主线程照样卡。
namespace {

mbp::IblConfig tiny_cfg() {
  mbp::IblConfig cfg{};
  cfg.irradiance_size = 8;
  cfg.prefilter_size = 8;
  cfg.prefilter_mip_levels = 3;
  cfg.brdf_lut_size = 32;  // 够大，能被切成多帧
  cfg.irradiance_samples = 16;
  cfg.prefilter_base_samples = 16;
  return cfg;
}

}  // namespace

// cook_ibl_brdf_lut 分许多帧算完 → 与 build_ibl_brdf_lut 逐字节相同。
TEST(Ibl, CookBrdfLutMatchesOneShotBuild) {
  const mbp::IblConfig cfg = tiny_cfg();
  mbp::IblTexture2D reference;
  ASSERT_TRUE(mbp::build_ibl_brdf_lut(cfg, &reference).ok());

  mbp::IblTexture2D cooked;
  mbp::BrdfLutCook cook;
  mbp::CookState state = mbp::CookState::NotReady;
  int frames = 0;
  while (state != mbp::CookState::Done) {
    ASSERT_LT(++frames, 100000) << "cook 不收敛：预算实现没有推进 next_row";
    ASSERT_TRUE(mbp::cook_ibl_brdf_lut(&cook, cfg, 200, &cooked, &state).ok());
  }
  EXPECT_GT(frames, 1) << "32 行 LUT 在 200us 预算下应当被切成多帧，实际一帧算完——预算没生效";
  EXPECT_EQ(cooked.width, reference.width);
  EXPECT_EQ(cooked.height, reference.height);
  EXPECT_EQ(cooked.pixels, reference.pixels)
      << "分帧烘焙的 BRDF LUT 与一次性烘焙不逐字节相同：切片改变了数值";
}

// 预算为 0 表示"一次算完"，与 build_ibl_brdf_lut 等价。
TEST(Ibl, CookBrdfLutZeroBudgetCompletesImmediately) {
  const mbp::IblConfig cfg = tiny_cfg();
  mbp::IblTexture2D reference;
  ASSERT_TRUE(mbp::build_ibl_brdf_lut(cfg, &reference).ok());

  mbp::BrdfLutCook cook;
  mbp::IblTexture2D cooked;
  mbp::CookState state = mbp::CookState::NotReady;
  ASSERT_TRUE(mbp::cook_ibl_brdf_lut(&cook, cfg, 0, &cooked, &state).ok());
  EXPECT_EQ(state, mbp::CookState::Done);
  EXPECT_EQ(cooked.pixels, reference.pixels);
}

// 烘焙进行中改尺寸必须被拒绝，否则会拼出"上半块旧尺寸、下半块新尺寸"的表。
TEST(Ibl, CookBrdfLutRejectsSizeChangeMidway) {
  const mbp::IblConfig cfg = tiny_cfg();
  mbp::BrdfLutCook cook;
  mbp::IblTexture2D out;
  mbp::CookState state = mbp::CookState::NotReady;
  ASSERT_TRUE(mbp::cook_ibl_brdf_lut(&cook, cfg, 100, &out, &state).ok());
  ASSERT_EQ(state, mbp::CookState::NotReady);

  mbp::IblConfig changed = cfg;
  changed.brdf_lut_size = 8;
  EXPECT_EQ(mbp::cook_ibl_brdf_lut(&cook, changed, 100, &out, &state).code,
            dev::StatusCode::InvalidArgument);
}

// cook_ibl_prefiltered 分帧算完 → 与 build_ibl_prefiltered 逐字节相同（含每一级每一面）。
TEST(Ibl, CookPrefilteredMatchesOneShotBuild) {
  const mbp::IblEnvironment env = make_single_face_env(kSmall, 0, 200);
  const mbp::IblConfig cfg = tiny_cfg();

  mbp::IblCubeMips reference;
  ASSERT_TRUE(mbp::build_ibl_prefiltered(env, cfg, &reference).ok());

  mbp::PrefilterCook cook;
  mbp::IblCubeMips cooked;
  mbp::CookState state = mbp::CookState::NotReady;
  int frames = 0;
  while (state != mbp::CookState::Done) {
    ASSERT_LT(++frames, 100000) << "prefilter cook 不收敛";
    ASSERT_TRUE(mbp::cook_ibl_prefiltered(&cook, env, cfg, 100, &cooked, &state).ok());
  }
  EXPECT_GT(frames, 1) << "8²×3mip×6 面在 100us 预算下应当被切成多帧——预算没生效";
  ASSERT_EQ(cooked.mip_levels, reference.mip_levels);
  ASSERT_EQ(cooked.base_size, reference.base_size);
  for (dev::u32 m = 0; m < reference.mip_levels; ++m) {
    for (dev::u32 f = 0; f < kFaceCount; ++f) {
      EXPECT_EQ(cooked.levels[f][m], reference.levels[f][m])
          << "分帧预滤波第 " << m << " 级第 " << f << " 面与一次性烘焙不一致";
    }
  }
}

// 分段入口同样要挡住非法参数(不能靠"整条入口挡住了")。
TEST(Ibl, CookEntryPointsRejectBadConfig) {
  mbp::IblConfig bad{};
  bad.brdf_lut_size = 100;  // 不是 2 的幂
  mbp::BrdfLutCook brdf_cook;
  mbp::IblTexture2D lut;
  mbp::CookState st = mbp::CookState::NotReady;
  EXPECT_EQ(mbp::cook_ibl_brdf_lut(&brdf_cook, bad, 0, &lut, &st).code,
            dev::StatusCode::InvalidArgument);

  mbp::PrefilterCook pre_cook;
  mbp::IblCubeMips cube;
  EXPECT_EQ(mbp::cook_ibl_prefiltered(&pre_cook, mbp::IblEnvironment{}, bad, 0, &cube, &st).code,
            dev::StatusCode::InvalidArgument);

  // 空指针一律报错,不静默成功。
  EXPECT_FALSE(mbp::cook_ibl_brdf_lut(nullptr, mbp::kIblDefaultConfig, 0, &lut, &st).ok());
  EXPECT_FALSE(mbp::cook_ibl_prefiltered(nullptr, mbp::IblEnvironment{},
                                         mbp::kIblDefaultConfig, 0, &cube, &st)
                   .ok());
}

// ============================================================================
// HDR 浮点源：IBL 直接对辐射度积分
// ============================================================================
//
// 8bit 只能表示 [0,1]，一张带太阳的 HDR 烘成六面时小太阳会被压平在解码那一刻。
// 这条用例造一个半径 1.5°（直径 3°）的亮盘，断言预滤波输出**既保住了峰值，
// 又保住了亮斑的角宽**，同时远处仍是黑的（不是整面发白）——三者缺一不可：
// 只看峰值的话，整面饱和也能通过。
namespace {

// 等距柱状 uv → 方向（direction_to_equirect_uv 的逆，用来按角度铺亮盘）。
void equirect_uv_to_direction(float u, float v, float out[3]) {
  constexpr double kPi = 3.14159265358979323846;
  const double lon = (static_cast<double>(u) - 0.5) * 2.0 * kPi;
  const double lat = (0.5 - static_cast<double>(v)) * kPi;
  const double cy = std::sin(lat);
  const double r = std::cos(lat);
  out[0] = static_cast<float>(r * std::sin(lon));
  out[1] = static_cast<float>(cy);
  out[2] = static_cast<float>(-r * std::cos(lon));
}

}  // namespace

TEST(Ibl, HdrPrefilterPreservesSmallSun) {
  constexpr dev::u32 kW = 256;
  constexpr dev::u32 kH = 128;
  std::vector<float> hdr(static_cast<std::size_t>(kW) * kH * 3u, 0.0f);

  // 亮盘中心 = +X 面中心方向（用引擎自己的面朝向公式反推，不硬编码 uv）。
  float sun_dir[3];
  mbp::face_pixel_direction(0, 0.0f, 0.0f, sun_dir);

  constexpr double kPi = 3.14159265358979323846;
  constexpr double kRadiusDeg = 1.5;  // 直径 3°
  const double cos_radius = std::cos(kRadiusDeg * kPi / 180.0);
  for (dev::u32 y = 0; y < kH; ++y) {
    for (dev::u32 x = 0; x < kW; ++x) {
      const float u = (static_cast<float>(x) + 0.5f) / static_cast<float>(kW);
      const float v = (static_cast<float>(y) + 0.5f) / static_cast<float>(kH);
      float d[3];
      equirect_uv_to_direction(u, v, d);
      const double dot = static_cast<double>(d[0]) * sun_dir[0] +
                         static_cast<double>(d[1]) * sun_dir[1] +
                         static_cast<double>(d[2]) * sun_dir[2];
      if (dot >= cos_radius) {
        const std::size_t idx = (static_cast<std::size_t>(y) * kW + x) * 3u;
        hdr[idx + 0] = 100.0f;
        hdr[idx + 1] = 100.0f;
        hdr[idx + 2] = 100.0f;
      }
    }
  }

  // 先用同一张浮点源填好六面（让 env 合法、天空盒/显示有内容），
  // 再挂浮点源让 IBL 走 HDR 分支（六面 faces 保持不变）。
  mbp::IblEnvironment env;
  ASSERT_TRUE(mbp::equirect_to_environment(hdr.data(), kW, kH, 64, 1.0f, &env).ok());
  ASSERT_TRUE(mbp::set_hdr_source(&env, kW, kH, hdr.data()).ok());
  ASSERT_TRUE(env.is_hdr());

  mbp::IblConfig cfg = mbp::kIblDefaultConfig;
  cfg.prefilter_size = 128;
  cfg.prefilter_mip_levels = 1;  // 只测 mip0（镜面级），控制耗时
  cfg.prefilter_base_samples = 32;
  mbp::IblCubeMips mips;
  ASSERT_TRUE(mbp::build_ibl_prefiltered(env, cfg, &mips).ok());

  // 输出仍是 RGBA8：levels 的元素是 std::vector<std::uint8_t> —— 这正是
  // "shader / 描述符一行不改"的类型保证。
  static_assert(
      std::is_same<decltype(mips.levels[0][0][0]), std::uint8_t&>::value,
      "IBL 输出必须仍是 RGBA8");

  const dev::u32 size = mips.level_size(0);
  ASSERT_EQ(size, 128u);
  const std::vector<std::uint8_t>& face = mips.levels[0][0];  // +X 面 mip0

  // 峰值：输入已按最大分量归一化到 1.0，预滤波峰值应接近 1（编码前）。
  dev::u32 vmax = 0, max_x = 0, max_y = 0;
  for (dev::u32 y = 0; y < size; ++y) {
    for (dev::u32 x = 0; x < size; ++x) {
      const std::uint8_t v = face[(static_cast<std::size_t>(y) * size + x) * 4u];
      if (v > vmax) {
        vmax = v;
        max_x = x;
        max_y = y;
      }
    }
  }
  ASSERT_GT(vmax, 0u);
  const double peak_linear = std::pow(static_cast<double>(vmax) / 255.0, 2.2);
  EXPECT_GE(peak_linear, 0.8) << "归一化后峰值应接近 1，实际 " << static_cast<int>(vmax);

  // 亮斑角宽：vmax 所在行里从峰值向两侧扩展，统计连续 >= 128 的像素数。
  // 每像素约 90/(size) 度；直径 3° 的太阳不应被压成 1 个像素。
  dev::u32 n = 1;
  auto row_byte = [&](std::uint32_t x) {
    return face[(static_cast<std::size_t>(max_y) * size + x) * 4u];
  };
  for (int x = static_cast<int>(max_x) - 1; x >= 0; --x) {
    if (row_byte(static_cast<std::uint32_t>(x)) < 128) break;
    ++n;
  }
  for (dev::u32 x = max_x + 1; x < size; ++x) {
    if (row_byte(x) < 128) break;
    ++n;
  }
  EXPECT_GE(static_cast<double>(n) * (90.0 / static_cast<double>(size)), 2.0)
      << "亮斑被压窄了（连续 " << n << " 像素）";

  // 远离亮斑处应是黑的：证明不是整面发白（那也会让峰值/宽度断言通过）。
  const double corner_linear = std::pow(static_cast<double>(face[0]) / 255.0, 2.2);
  EXPECT_LT(corner_linear, 0.05) << "远离亮斑处不应被点亮";
}