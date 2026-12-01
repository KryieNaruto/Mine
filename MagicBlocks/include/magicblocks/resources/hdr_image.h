// MagicBlocks L3 resources —— Radiance HDR(.hdr / RGBE)解码
//
// 契约:
//   - 输入是**整份文件字节**(或磁盘路径),输出线性 RGB float;
//   - rgb 布局 width*height*3,行优先,**第一行是图像顶部**;宽高为 0 或
//     超出上限一律拒绝,不返回半张图;
//   - 失败携带机器可判的 StatusCode 与带位置的人类可读 message。
//
// 只认 Radiance RGBE 的两种典型编码:
//   1. 新式 RLE 扫描线(0x02 0x02 hi lo,hi<<8|lo == width);
//   2. 旧式 RLE(1,1,1,count 表示前一个像素重复 count<<shift 次)与逐像素平坦编码。
// 头部里 GAMMA / EXPOSURE / 注释行一律忽略;FORMAT 必须是 32-bit_rle_rgbe。
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "magicblocks/device/result.h"
#include "magicblocks/device/types.h"

namespace magicblocks::resources {

using device::Result;
using device::Status;
using device::u32;
using u8 = std::uint8_t;

struct HdrImage {
  u32 width = 0;
  u32 height = 0;
  std::vector<float> rgb;  // width*height*3,线性 RGB,行优先,首行为图像顶部
};

// 从内存解码。data 为空 / size 为 0 / 头部或像素数据非法 → InvalidArgument。
Result<HdrImage> decode_radiance_hdr(const u8* data, std::size_t size);

// 读文件后转调 decode_radiance_hdr;打不开或读失败 → IoError。
Result<HdrImage> load_radiance_hdr(const std::string& path);

}  // namespace magicblocks::resources