// MagicBlocks —— SkyBox：HDR/六面 PNG → 显示立方体 + IBL 输入（纯 CPU）
#include "magicblocks/primitives/sky_box.h"

#include <chrono>
#include <filesystem>
#include <utility>
#include <vector>

#include "core/image_io.h"
#include "magicblocks/primitives/equirect.h"
#include "magicblocks/primitives/sky.h"
#include "magicblocks/resources/hdr_image.h"

namespace magicblocks::primitives {

namespace res = magicblocks::resources;
namespace fs = std::filesystem;

namespace {
std::string file_stem(const std::string& path) { return fs::path(path).stem().string(); }
}  // namespace

Result<SkyBox> SkyBox::from_hdr_file(const std::string& hdr_path, u32 face_size) {
  auto img = res::load_radiance_hdr(hdr_path);
  if (!img.ok()) {
    return Status::Io("SkyBox: 读 HDR 失败: " + hdr_path + "（" + img.message() + "）");
  }
  const res::HdrImage& hdr = img.value();

  IblEnvironment env;
  // 显示用六面：等距柱状 → face_size² RGBA8（Reinhard + 1/2.2 gamma）。
  // exposure 传 0 = 自动，与 IBL 浮点源用同一个按亮度均值标定的系数。
  if (auto s = equirect_to_environment(hdr.rgb.data(), hdr.width, hdr.height, face_size, 0.0f,
                                       &env);
      !s.ok()) {
    return Status::Invalid("SkyBox: HDR → 六面失败: " + hdr_path + "（" + s.message + "）");
  }
  // IBL 用浮点源：六面 RGBA8 只负责显示；积分走原始辐射度才能保住 8bit 装不下的
  // 小太阳/高频高光。
  if (auto s = set_hdr_source(&env, hdr.width, hdr.height, hdr.rgb.data()); !s.ok()) {
    return Status::Invalid("SkyBox: HDR 浮点源失败: " + hdr_path + "（" + s.message + "）");
  }

  SkyBox box;
  box.name = file_stem(hdr_path);
  box.source = hdr_path;
  box.from_hdr = true;
  box.env = std::move(env);
  return box;
}

Result<SkyBox> SkyBox::from_face_pngs(const std::string& dir, const std::string& base) {
  std::vector<std::uint8_t> pixels[res::kCubeFaceCount];
  u32 w = 0;
  u32 h = 0;
  const CubeFacePaths paths{dir, base};
  for (u32 f = 0; f < res::kCubeFaceCount; ++f) {
    const std::string path = paths.path(static_cast<res::CubeFace>(f));
    magicblocks::ImageRgba8 img;
    std::string read_err;
    if (!magicblocks::read_png_rgba8(path, &img, &read_err)) {
      return Status::Io("SkyBox: 读图失败: " + path + "（" + read_err + "）");
    }
    if (f == 0) {
      w = img.width;
      h = img.height;
    } else if (img.width != w || img.height != h) {
      return Status::Invalid("SkyBox: 六面尺寸不一致（第 " + std::to_string(f) + " 面是 " +
                             std::to_string(img.width) + "x" + std::to_string(img.height) +
                             "，第 0 面是 " + std::to_string(w) + "x" + std::to_string(h) +
                             "）");
    }
    pixels[f] = std::move(img.pixels);
  }
  const std::uint8_t* ptrs[res::kCubeFaceCount];
  for (u32 f = 0; f < res::kCubeFaceCount; ++f) ptrs[f] = pixels[f].data();

  IblEnvironment env;
  if (auto s = make_environment(w, h, ptrs, &env); !s.ok()) {
    return Status::Invalid("SkyBox: " + s.message);
  }

  SkyBox box;
  box.name = base;
  box.source = dir + "/" + base;
  box.from_hdr = false;
  box.env = std::move(env);
  return box;
}

Result<SkyBox> SkyBox::load(const std::string& dir, const std::string& base, u32 face_size) {
  if (base.empty()) return Status::Invalid("SkyBox::load: 场景名为空");
  std::error_code ec;
  const std::string hdr_path = dir + "/" + base + ".hdr";
  if (fs::is_regular_file(hdr_path, ec)) {
    auto box = from_hdr_file(hdr_path, face_size);
    if (box.ok()) box.value().name = base;
    return box;
  }
  return from_face_pngs(dir, base);
}

Status SkyBox::build_ibl(const IblConfig& config, IblMaps* out, BuildTimings* timings) const {
  if (out == nullptr) return Status::Invalid("SkyBox::build_ibl: out 为空");
  if (env.width == 0 || env.height == 0) {
    return Status::Invalid("SkyBox::build_ibl: 环境为空");
  }
  const auto t0 = std::chrono::steady_clock::now();
  if (auto s = build_ibl_irradiance(env, config, &out->irradiance); !s.ok()) return s;
  const auto t1 = std::chrono::steady_clock::now();
  if (auto s = build_ibl_prefiltered(env, config, &out->prefiltered); !s.ok()) return s;
  const auto t2 = std::chrono::steady_clock::now();
  out->build_ms = std::chrono::duration<double, std::milli>(t2 - t0).count();
  if (timings != nullptr) {
    timings->irradiance_ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
    timings->prefiltered_ms = std::chrono::duration<double, std::milli>(t2 - t1).count();
  }
  return Status::Ok_();
}

}  // namespace magicblocks::primitives