// MagicBlocks L3 SkyBox 单测：
//   1. HDR → 六面显示贴图 + 浮点 IBL 源，并能生成两张 IBL 表；
//   2. load() 选源规则：同名 .hdr 优先；
//   3. 找不到任何源时失败信息带期望的面文件路径。
#include <gtest/gtest.h>

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "magicblocks/primitives/sky_box.h"

namespace prim = magicblocks::primitives;
namespace res = magicblocks::resources;
namespace fs = std::filesystem;

namespace {

void append_str(std::vector<std::uint8_t>& out, const std::string& s) {
  out.insert(out.end(), s.begin(), s.end());
}

// 平坦 RGBE（无 RLE）：所有像素同一颜色。E=136 ⇒ 线性系数 1。
std::vector<std::uint8_t> flat_hdr_bytes(std::uint32_t w, std::uint32_t h, std::uint8_t r,
                                         std::uint8_t g, std::uint8_t b, std::uint8_t e) {
  std::vector<std::uint8_t> bytes;
  append_str(bytes, "#?RADIANCE\nFORMAT=32-bit_rle_rgbe\n\n-Y " + std::to_string(h) + " +X " +
                        std::to_string(w) + "\n");
  for (std::uint32_t i = 0; i < w * h; ++i) {
    bytes.push_back(r);
    bytes.push_back(g);
    bytes.push_back(b);
    bytes.push_back(e);
  }
  return bytes;
}

fs::path fresh_dir(const std::string& name) {
  const fs::path dir = fs::temp_directory_path() / name;
  std::error_code ec;
  fs::remove_all(dir, ec);
  fs::create_directories(dir, ec);
  return dir;
}

void write_file(const fs::path& path, const std::vector<std::uint8_t>& bytes) {
  std::ofstream os(path, std::ios::binary | std::ios::trunc);
  ASSERT_TRUE(os.is_open());
  os.write(reinterpret_cast<const char*>(bytes.data()),
           static_cast<std::streamsize>(bytes.size()));
}

}  // namespace

TEST(SkyBox, HdrBakesFacesAndKeepsFloatIblSource) {
  const fs::path dir = fresh_dir("mb_skybox_hdr");
  const fs::path hdr = dir / "room.hdr";
  write_file(hdr, flat_hdr_bytes(4, 2, 128, 64, 32, 128));  // e=128 ⇒ 线性 (0.5, 0.25, 0.125)

  auto r = prim::SkyBox::from_hdr_file(hdr.string(), 8);
  ASSERT_TRUE(r.ok()) << r.message();
  const prim::SkyBox& sky = r.value();
  EXPECT_TRUE(sky.from_hdr);
  EXPECT_EQ(sky.name, "room");
  EXPECT_EQ(sky.face_size(), 8u);
  ASSERT_TRUE(sky.env.is_hdr());
  EXPECT_EQ(sky.env.src_width, 4u);
  EXPECT_EQ(sky.env.src_height, 2u);

  // 显示面：均匀输入 → 每个像素同色；R>G>B（线性 0.5 / 0.25 / 0.125）。
  for (std::uint32_t f = 0; f < res::kCubeFaceCount; ++f) {
    const std::vector<std::uint8_t>& face = sky.env.faces[f];
    ASSERT_EQ(face.size(), 8u * 8u * 4u);
    const std::uint8_t r0 = face[0];
    const std::uint8_t g0 = face[1];
    const std::uint8_t b0 = face[2];
    EXPECT_GT(r0, g0);
    EXPECT_GT(g0, b0);
    for (std::size_t i = 0; i < face.size(); i += 4u) {
      EXPECT_EQ(face[i + 0], r0);
      EXPECT_EQ(face[i + 1], g0);
      EXPECT_EQ(face[i + 2], b0);
      EXPECT_EQ(face[i + 3], 255u);
    }
  }

  // IBL：两张环境表都能生成（常量环境用占位档配置即可）。
  prim::IblMaps maps;
  prim::SkyBox::BuildTimings timings;
  const auto s = sky.build_ibl(prim::kIblNeutralConfig, &maps, &timings);
  ASSERT_TRUE(s.ok()) << s.message;
  EXPECT_EQ(maps.irradiance.base_size, prim::kIblNeutralConfig.irradiance_size);
  EXPECT_EQ(maps.prefiltered.base_size, prim::kIblNeutralConfig.prefilter_size);
  EXPECT_GT(timings.irradiance_ms, 0.0);
  EXPECT_GT(timings.prefiltered_ms, 0.0);
  EXPECT_GT(maps.build_ms, 0.0);
}

// 亮天空的显示归一：p99 封顶后曝光必须小于 1，面像素不再整片裁到 255。
TEST(SkyBox, HdrDisplayExposureCappedByPercentile) {
  const fs::path dir = fresh_dir("mb_skybox_cap");
  const fs::path hdr = dir / "bright.hdr";
  // e=130 ⇒ 线性 2.0（E=128 是 0.5，每 +1 翻倍）。
  write_file(hdr, flat_hdr_bytes(4, 2, 128, 128, 128, 130));

  auto r = prim::SkyBox::from_hdr_file(hdr.string(), 8);
  ASSERT_TRUE(r.ok()) << r.message();
  const prim::SkyBox& sky = r.value();
  EXPECT_LT(sky.display_exposure, 0.6f) << "亮天空必须被 p99 封顶";
  EXPECT_GT(sky.display_exposure, 0.4f);
  const std::vector<std::uint8_t>& face = sky.env.faces[0];
  ASSERT_FALSE(face.empty());
  EXPECT_LE(face[0], 254) << "封顶后不应整片裁到 255";
}

TEST(SkyBox, LoadPrefersHdrNextToFaceFiles) {
  const fs::path dir = fresh_dir("mb_skybox_load");
  write_file(dir / "dusk.hdr", flat_hdr_bytes(2, 1, 128, 64, 32, 136));

  auto r = prim::SkyBox::load(dir.string(), "dusk", 8);
  ASSERT_TRUE(r.ok()) << r.message();
  EXPECT_TRUE(r.value().from_hdr);
  EXPECT_EQ(r.value().name, "dusk");
}

TEST(SkyBox, LoadFailureNamesExpectedFacePath) {
  const fs::path dir = fresh_dir("mb_skybox_missing");
  auto r = prim::SkyBox::load(dir.string(), "missing", 8);
  ASSERT_FALSE(r.ok());
  EXPECT_NE(r.message().find("missing_right.png"), std::string::npos) << r.message();
}