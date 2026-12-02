// MagicBlocks L3 primitives —— 天空盒：一次调用拿到「显示立方体 + IBL 输入」
//
// 之前这段逻辑散在 SceneRenderer 里（HDR 解码、等距柱状烘焙、六面 PNG 读取），
// 每加一种天空盒来源就要复制一遍分支。收成一个值类型之后：
//   - SkyBox::load(dir, base) 是唯一选源入口：同名 .hdr 优先，否则六面 PNG；
//   - env.faces   = 六面 RGBA8 显示贴图（SkyPass 直接采样）；
//   - env.hdr_rgb = HDR 的浮点辐射度源（IBL 积分用它，保住 8bit 装不下的高频）；
//   - build_ibl() = 辐照度 + 预滤波两张环境相关表（BRDF LUT 与环境无关，不在此）。
//
// 纯 CPU、零 Vk*；GPU 上传由调用方（SceneRenderer）负责，失败语义仍是「失败即报错」。
#pragma once

#include <string>

#include "magicblocks/device/result.h"
#include "magicblocks/primitives/ibl.h"

namespace magicblocks::primitives {

using device::Result;
using device::Status;
using device::u32;

struct SkyBox {
  std::string name;    // 场景名（不含扩展名）
  std::string source;  // 实际读取的路径（HDR 文件或面文件目录）
  bool from_hdr = false;
  // 显示曝光：按同一场景六面 PNG（作者意图的 LDR）的平均亮度 / HDR 平均亮度标定。
  // 没有六面 PNG（或 HDR 全黑）时为 1.0。只用于显示立方体，不影响 IBL 浮点源。
  float display_exposure = 1.0f;
  IblEnvironment env;  // faces=显示贴图；hdr_rgb=IBL 浮点源（仅 HDR 时非空）

  u32 face_size() const { return env.width; }

  // HDR 等距柱状单图 → 六面显示贴图 + IBL 浮点源。
  // face_size 是显示立方体的面尺寸（默认 512，与打包的六面 PNG 同档）。
  static Result<SkyBox> from_hdr_file(const std::string& hdr_path, u32 face_size = 512);

  // 六面 PNG（<dir>/<base>_{right,left,top,bottom,front,back}.png）→ 显示贴图；
  // IBL 输入就是这六面本身（8bit，无浮点源）。
  static Result<SkyBox> from_face_pngs(const std::string& dir, const std::string& base);

  // 唯一选源入口：<dir>/<base>.hdr 存在则走 HDR，否则六面 PNG。
  static Result<SkyBox> load(const std::string& dir, const std::string& base,
                             u32 face_size = 512);

  // 两段耗时，仅用于日志（不参与任何像素判定）。
  struct BuildTimings {
    double irradiance_ms = 0.0;
    double prefiltered_ms = 0.0;
  };

  // 生成两张环境相关表。timings 非空时写入分段耗时。
  Status build_ibl(const IblConfig& config, IblMaps* out,
                   BuildTimings* timings = nullptr) const;
};

}  // namespace magicblocks::primitives