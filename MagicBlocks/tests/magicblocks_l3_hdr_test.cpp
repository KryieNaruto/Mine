// MagicBlocks L3 HDR(Radiance RGBE)解码单测。
//
// 全部用例都用进程内构造的字节,不读磁盘资产、不联网:
//   1. FlatEncoding   —— 3x2 平坦 RGBE(含 e==0 的黑色像素),断言宽高与浮点值;
//   2. RleEncoding    —— 16x4 新式 RLE(其中一行是整行游程),逐像素对账;
//   3. RejectsGarbage —— 非 #? 开头 / FORMAT 不是 rgbe / 缺分辨率行 / 像素截断;
//   4. RealFile       —— 仅当 MB_HDR_SAMPLE 指向的文件存在时才跑,否则 skip。
#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

#include "magicblocks/resources/hdr_image.h"

namespace res = magicblocks::resources;

namespace {

using Bytes = std::vector<std::uint8_t>;
using Pixel = std::array<std::uint8_t, 4>;  // R,G,B,E

void append(Bytes& out, const std::string& s) {
  out.insert(out.end(), s.begin(), s.end());
}

void append_pixel(Bytes& out, std::uint8_t r, std::uint8_t g, std::uint8_t b,
                  std::uint8_t e) {
  out.push_back(r);
  out.push_back(g);
  out.push_back(b);
  out.push_back(e);
}

// 与解码器同一条 RGBE→float 公式(测试侧的独立复算)。
float linear(std::uint8_t c, std::uint8_t e) {
  if (e == 0) return 0.0f;
  return static_cast<float>(c) * std::ldexp(1.0f, static_cast<int>(e) - (128 + 8));
}

// 相对 1e-6 的断言(绝对项兜住 expected==0)。
void expect_rel(float actual, float expected) {
  EXPECT_NEAR(actual, expected, std::fabs(expected) * 1e-6f + 1e-6f);
}

}  // namespace

TEST(Hdr, FlatEncoding) {
  Bytes file;
  append(file, "#?RADIANCE\n");
  append(file, "GAMMA=1.0\n");  // 头部其它行应被忽略
  append(file, "FORMAT=32-bit_rle_rgbe\n");
  append(file, "\n");
  append(file, "-Y 2 +X 3\n");
  // 行 0(图像顶部)
  append_pixel(file, 128, 64, 32, 136);    // f = 2^0 = 1
  append_pixel(file, 0, 0, 0, 0);          // e == 0 → 黑
  append_pixel(file, 255, 128, 64, 137);   // f = 2^1 = 2
  // 行 1
  append_pixel(file, 10, 20, 30, 130);     // f = 2^-6
  append_pixel(file, 1, 2, 3, 136);        // f = 1
  append_pixel(file, 200, 100, 50, 140);   // f = 2^4 = 16
  const Pixel wanted[2][3] = {
      {{128, 64, 32, 136}, {0, 0, 0, 0}, {255, 128, 64, 137}},
      {{10, 20, 30, 130}, {1, 2, 3, 136}, {200, 100, 50, 140}},
  };

  const auto r = res::decode_radiance_hdr(file.data(), file.size());
  ASSERT_TRUE(r.ok()) << r.message();
  const res::HdrImage& img = r.value();
  ASSERT_EQ(img.width, 3u);
  ASSERT_EQ(img.height, 2u);
  ASSERT_EQ(img.rgb.size(), 3u * 2u * 3u);

  auto at = [&](std::uint32_t x, std::uint32_t y, std::uint32_t ch) {
    return img.rgb[(static_cast<std::size_t>(y) * img.width + x) * 3u + ch];
  };
  for (std::uint32_t y = 0; y < 2u; ++y) {
    for (std::uint32_t x = 0; x < 3u; ++x) {
      const Pixel& p = wanted[y][x];
      for (std::uint32_t ch = 0; ch < 3u; ++ch) {
        expect_rel(at(x, y, ch), linear(p[ch], p[3]));
      }
    }
  }
  // 显式钉住 e==0 的黑色像素与行序(首行=顶部)。
  EXPECT_FLOAT_EQ(at(1, 0, 0), 0.0f);
  EXPECT_FLOAT_EQ(at(1, 0, 1), 0.0f);
  EXPECT_FLOAT_EQ(at(1, 0, 2), 0.0f);
  expect_rel(at(0, 0, 0), 128.0f);
  expect_rel(at(2, 0, 0), 510.0f);
  expect_rel(at(0, 1, 0), 10.0f / 64.0f);
}

TEST(Hdr, RleEncoding) {
  constexpr std::uint32_t kW = 16;
  constexpr std::uint32_t kH = 4;

  // 意图像素(行优先):第 1 行整行同一像素,用来覆盖新式 RLE 的重复游程;
  // 其余行用字面量,覆盖 count<=128 的分支。
  std::vector<Pixel> wanted(kW * kH);
  for (std::uint32_t y = 0; y < kH; ++y) {
    for (std::uint32_t x = 0; x < kW; ++x) {
      Pixel& p = wanted[static_cast<std::size_t>(y) * kW + x];
      if (y == 1) {
        p = {5, 10, 15, 137};  // f = 2 → (10, 20, 30)
      } else {
        p = {static_cast<std::uint8_t>(x), static_cast<std::uint8_t>(16 - x),
             static_cast<std::uint8_t>(2 * x), 136};
      }
    }
  }

  Bytes file;
  append(file, "#?RGBE\n");
  append(file, "FORMAT=32-bit_rle_rgbe\n\n");
  append(file, "-Y 4 +X 16\n");
  for (std::uint32_t y = 0; y < kH; ++y) {
    // 新式 RLE 头:0x02 0x02 hi lo,hi<<8|lo == width。
    file.push_back(2);
    file.push_back(2);
    file.push_back(static_cast<std::uint8_t>((kW >> 8) & 0xff));
    file.push_back(static_cast<std::uint8_t>(kW & 0xff));
    for (std::uint32_t ch = 0; ch < 4; ++ch) {
      if (y == 1) {
        file.push_back(static_cast<std::uint8_t>(128 + kW));  // 游程
        file.push_back(wanted[static_cast<std::size_t>(y) * kW][ch]);
      } else {
        file.push_back(static_cast<std::uint8_t>(kW));  // 字面量
        for (std::uint32_t x = 0; x < kW; ++x) {
          file.push_back(wanted[static_cast<std::size_t>(y) * kW + x][ch]);
        }
      }
    }
  }

  const auto r = res::decode_radiance_hdr(file.data(), file.size());
  ASSERT_TRUE(r.ok()) << r.message();
  const res::HdrImage& img = r.value();
  ASSERT_EQ(img.width, kW);
  ASSERT_EQ(img.height, kH);
  ASSERT_EQ(img.rgb.size(), static_cast<std::size_t>(kW) * kH * 3u);

  for (std::uint32_t y = 0; y < kH; ++y) {
    for (std::uint32_t x = 0; x < kW; ++x) {
      const Pixel& p = wanted[static_cast<std::size_t>(y) * kW + x];
      const std::size_t base = (static_cast<std::size_t>(y) * kW + x) * 3u;
      for (std::uint32_t ch = 0; ch < 3u; ++ch) {
        expect_rel(img.rgb[base + ch], linear(p[ch], p[3]));
      }
    }
  }
  // 游程行:整行必须是同一个值。
  for (std::uint32_t x = 0; x < kW; ++x) {
    const std::size_t base = (static_cast<std::size_t>(1) * kW + x) * 3u;
    expect_rel(img.rgb[base + 0], 10.0f);
    expect_rel(img.rgb[base + 1], 20.0f);
    expect_rel(img.rgb[base + 2], 30.0f);
  }
}

TEST(Hdr, RejectsGarbage) {
  // 非 #? 开头。
  {
    Bytes bad{'h', 'e', 'l', 'l', 'o', '\n'};
    const auto r = res::decode_radiance_hdr(bad.data(), bad.size());
    EXPECT_FALSE(r.ok());
    EXPECT_FALSE(r.message().empty());
  }
  // FORMAT 不是 32-bit_rle_rgbe。
  {
    Bytes bad;
    append(bad, "#?RADIANCE\nFORMAT=32-bit_rle_xyze\n\n-Y 1 +X 1\n");
    const auto r = res::decode_radiance_hdr(bad.data(), bad.size());
    EXPECT_FALSE(r.ok());
    EXPECT_FALSE(r.message().empty());
  }
  // 缺分辨率行。
  {
    Bytes bad;
    append(bad, "#?RADIANCE\nFORMAT=32-bit_rle_rgbe\n\n");
    const auto r = res::decode_radiance_hdr(bad.data(), bad.size());
    EXPECT_FALSE(r.ok());
    EXPECT_FALSE(r.message().empty());
  }
  // 像素数据截断:声明 4 个像素,只给 2 个。
  {
    Bytes bad;
    append(bad, "#?RADIANCE\nFORMAT=32-bit_rle_rgbe\n\n-Y 1 +X 4\n");
    append_pixel(bad, 10, 20, 30, 136);
    append_pixel(bad, 40, 50, 60, 136);
    const auto r = res::decode_radiance_hdr(bad.data(), bad.size());
    EXPECT_FALSE(r.ok());
    EXPECT_FALSE(r.message().empty());
  }
  // 尺寸为 0。
  {
    Bytes bad;
    append(bad, "#?RADIANCE\nFORMAT=32-bit_rle_rgbe\n\n-Y 0 +X 0\n");
    const auto r = res::decode_radiance_hdr(bad.data(), bad.size());
    EXPECT_FALSE(r.ok());
  }
}

TEST(Hdr, RealFileSampleIfAvailable) {
  const char* path = std::getenv("MB_HDR_SAMPLE");
  if (path == nullptr || *path == '\0') {
    GTEST_SKIP() << "未设置 MB_HDR_SAMPLE";
  }
  {
    std::ifstream probe(path, std::ios::binary);
    if (!probe) {
      GTEST_SKIP() << "MB_HDR_SAMPLE 指向的文件不存在: " << path;
    }
  }

  const auto r = res::load_radiance_hdr(path);
  ASSERT_TRUE(r.ok()) << r.message();
  const res::HdrImage& img = r.value();
  ASSERT_GT(img.width, 0u);
  ASSERT_GT(img.height, 0u);
  ASSERT_EQ(img.rgb.size(), static_cast<std::size_t>(img.width) * img.height * 3u);

  float max_value = 0.0f;
  for (float v : img.rgb) {
    max_value = std::max(max_value, v);
  }
  EXPECT_GT(max_value, 1.0f) << "HDR 样本的最大线性亮度应超过 1.0";
  std::cout << "[hdr] " << path << " max=" << max_value << " size=" << img.width << "x"
            << img.height << std::endl;
}