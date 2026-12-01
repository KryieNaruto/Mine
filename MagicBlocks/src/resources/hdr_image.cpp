// MagicBlocks L3 resources —— Radiance HDR(RGBE)解码实现
//
// 契约与用法见 resources/hdr_image.h。本文件只做解码:
//   * 不碰设备、不分配 GPU 内存(G3:这里零 Vk*);
//   * 不读时钟、不用随机数(同样的字节两次解码结果逐位相同);
//   * 任何截断/越界都返回 Invalid,message 带扫描线与文件偏移。
//
// 编码判定顺序(每个扫描线独立判定,顺序不能换):
//   1. 新式 RLE:0x02 0x02 hi lo 且 hi<<8|lo == width;
//   2. 旧式 RLE:本行首 4 字节为 1,1,1,e;
//   3. 平坦:逐像素 4 字节。
// 先判新式再判 1,1,1,e,是因为小图(width<8)不可能是新式 RLE;
// 而 1,1,1,e 在旧式里是游程记号,不能当成平坦像素读。
#include "magicblocks/resources/hdr_image.h"

#include <cctype>
#include <cmath>
#include <cstring>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

namespace magicblocks::resources {

using device::u64;

namespace {

// 上限保护:防止恶意/损坏文件靠一个巨大的宽高把内存打爆。
constexpr u64 kMaxPixels = 16384ull * 8192ull;

struct Cursor {
  const u8* data = nullptr;
  std::size_t size = 0;
  std::size_t pos = 0;
};

// 读一行(不含行尾 \n,兼容 \r\n)。到 EOF 返回 false。
bool read_line(Cursor& c, std::string& out) {
  if (c.pos >= c.size) return false;
  const std::size_t start = c.pos;
  while (c.pos < c.size && c.data[c.pos] != '\n') ++c.pos;
  std::size_t end = c.pos;
  if (c.pos < c.size) ++c.pos;  // 跳过多出来的 \n
  if (end > start && c.data[end - 1] == '\r') --end;
  out.assign(reinterpret_cast<const char*>(c.data + start), end - start);
  return true;
}

std::string trim(const std::string& s) {
  std::size_t b = 0;
  std::size_t e = s.size();
  while (b < e && std::isspace(static_cast<unsigned char>(s[b]))) ++b;
  while (e > b && std::isspace(static_cast<unsigned char>(s[e - 1]))) --e;
  return s.substr(b, e - b);
}

bool parse_u32(const std::string& s, u32& out) {
  if (s.empty()) return false;
  u64 v = 0;
  for (char ch : s) {
    if (ch < '0' || ch > '9') return false;
    v = v * 10 + static_cast<u64>(ch - '0');
    if (v > 0xffffffffull) return false;
  }
  out = static_cast<u32>(v);
  return true;
}

std::string at_pos(std::size_t pos) { return "偏移 " + std::to_string(pos); }

// 解一条扫描线,输出 width 个 RGBe 像素(每像素连续 4 字节)。
bool read_scanline(Cursor& c, u32 width, std::vector<u8>& px, std::string& err) {
  const std::size_t need = static_cast<std::size_t>(width) * 4u;
  px.assign(need, 0);
  const std::size_t remain = c.size - c.pos;

  // 1) 新式 RLE。width<8 / width>32767 的扫描线不可能是这种编码。
  if (width >= 8 && width <= 32767 && remain >= 4 && c.data[c.pos] == 2 &&
      c.data[c.pos + 1] == 2 &&
      ((static_cast<u32>(c.data[c.pos + 2]) << 8) | c.data[c.pos + 3]) == width) {
    c.pos += 4;
    std::vector<u8> plane(width);
    for (u32 ch = 0; ch < 4; ++ch) {
      u32 x = 0;
      while (x < width) {
        if (c.pos >= c.size) {
          err = "新式 RLE 通道 " + std::to_string(ch) + " 在" + at_pos(c.pos) + "处截断";
          return false;
        }
        const u8 count = c.data[c.pos++];
        if (count > 128) {
          const u32 run = static_cast<u32>(count) - 128u;
          if (c.pos >= c.size) {
            err = "新式 RLE 游程值在" + at_pos(c.pos) + "处截断";
            return false;
          }
          const u8 val = c.data[c.pos++];
          if (x + run > width) {
            err = "新式 RLE 游程越界(通道 " + std::to_string(ch) + ")";
            return false;
          }
          for (u32 k = 0; k < run; ++k) plane[x + k] = val;
          x += run;
        } else {
          if (count == 0) {
            err = "新式 RLE 字面量长度为 0(" + at_pos(c.pos) + ")";
            return false;
          }
          if (static_cast<std::size_t>(count) > c.size - c.pos ||
              x + static_cast<u32>(count) > width) {
            err = "新式 RLE 字面量越界/截断(通道 " + std::to_string(ch) + ")";
            return false;
          }
          std::memcpy(plane.data() + x, c.data + c.pos, count);
          c.pos += count;
          x += count;
        }
      }
      for (u32 i = 0; i < width; ++i) px[static_cast<std::size_t>(i) * 4u + ch] = plane[i];
    }
    return true;
  }

  // 2) 旧式 RLE:游程记号 (1,1,1,count) 重复**前一个**像素 count<<shift 次。
  if (remain >= 4 && c.data[c.pos] == 1 && c.data[c.pos + 1] == 1 &&
      c.data[c.pos + 2] == 1) {
    u32 x = 0;
    u32 shift = 0;
    while (x < width) {
      if (c.size - c.pos < 4) {
        err = "旧式 RLE 像素在" + at_pos(c.pos) + "处截断";
        return false;
      }
      const u8 r = c.data[c.pos + 0];
      const u8 g = c.data[c.pos + 1];
      const u8 b = c.data[c.pos + 2];
      const u8 e = c.data[c.pos + 3];
      c.pos += 4;
      if (r == 1 && g == 1 && b == 1) {
        if (x == 0) {
          err = "旧式 RLE 游程出现在行首(没有可重复的前一个像素)";
          return false;
        }
        const u64 run = static_cast<u64>(e) << shift;
        if (run == 0 || run > static_cast<u64>(width - x)) {
          err = "旧式 RLE 游程长度非法(" + at_pos(c.pos) + ")";
          return false;
        }
        for (u64 k = 0; k < run; ++k) {
          const std::size_t src = static_cast<std::size_t>(x - 1) * 4u;
          const std::size_t dst = static_cast<std::size_t>(x) * 4u;
          px[dst + 0] = px[src + 0];
          px[dst + 1] = px[src + 1];
          px[dst + 2] = px[src + 2];
          px[dst + 3] = px[src + 3];
          ++x;
        }
        shift += 8;
        if (shift > 24) {
          err = "旧式 RLE 移位溢出(" + at_pos(c.pos) + ")";
          return false;
        }
      } else {
        const std::size_t dst = static_cast<std::size_t>(x) * 4u;
        px[dst + 0] = r;
        px[dst + 1] = g;
        px[dst + 2] = b;
        px[dst + 3] = e;
        ++x;
        shift = 0;
      }
    }
    return true;
  }

  // 3) 平坦:width 个连续 RGBe 像素。
  if (remain < need) {
    err = "平坦扫描线数据截断(需要 " + std::to_string(need) + " 字节,剩余 " +
          std::to_string(remain) + ")";
    return false;
  }
  std::memcpy(px.data(), c.data + c.pos, need);
  c.pos += need;
  return true;
}

}  // namespace

Result<HdrImage> decode_radiance_hdr(const u8* data, std::size_t size) {
  if (data == nullptr || size == 0) {
    return Status::Invalid("Radiance HDR: 输入为空");
  }

  Cursor c{data, size, 0};
  std::string line;
  if (!read_line(c, line)) {
    return Status::Invalid("Radiance HDR: 文件为空,缺少 #? 标识行");
  }
  if (line != "#?RADIANCE" && line != "#?RGBE") {
    return Status::Invalid("Radiance HDR: 首行必须是 #?RADIANCE 或 #?RGBE,实际为 \"" + line +
                           "\"");
  }

  // 头部:直到空行为止。GAMMA/EXPOSURE/注释等一律忽略,FORMAT 必须出现且为 RGBE。
  bool format_ok = false;
  for (;;) {
    if (!read_line(c, line)) {
      return Status::Invalid("Radiance HDR: 头部未以空行结束(" + at_pos(c.pos) + ")");
    }
    if (line.empty()) break;
    if (line.rfind("FORMAT=", 0) == 0) {
      const std::string fmt = trim(line.substr(7));
      if (fmt != "32-bit_rle_rgbe") {
        return Status::Invalid("Radiance HDR: 不支持的 FORMAT=\"" + fmt +
                               "\"(只支持 32-bit_rle_rgbe)");
      }
      format_ok = true;
    }
  }
  if (!format_ok) {
    return Status::Invalid("Radiance HDR: 头部缺少 FORMAT=32-bit_rle_rgbe");
  }

  // 分辨率行:仅接受 "-Y H +X W" 与 "+Y H -X W" 两种常规顺序。
  if (!read_line(c, line)) {
    return Status::Invalid("Radiance HDR: 缺少分辨率行");
  }
  line = trim(line);
  std::vector<std::string> tok;
  for (std::size_t i = 0; i < line.size();) {
    while (i < line.size() && std::isspace(static_cast<unsigned char>(line[i]))) ++i;
    const std::size_t b = i;
    while (i < line.size() && !std::isspace(static_cast<unsigned char>(line[i]))) ++i;
    if (i > b) tok.push_back(line.substr(b, i - b));
  }
  if (tok.size() != 4) {
    return Status::Invalid("Radiance HDR: 分辨率行格式非法(\"" + line + "\")");
  }
  const bool y_neg = tok[0] == "-Y";
  const bool y_pos = tok[0] == "+Y";
  const bool x_pos = tok[2] == "+X";
  const bool x_neg = tok[2] == "-X";
  if (!((y_neg && x_pos) || (y_pos && x_neg))) {
    return Status::Invalid("Radiance HDR: 不支持的分辨率方向 \"" + tok[0] + " " + tok[1] +
                           " " + tok[2] + " " + tok[3] +
                           "\"(只接受 -Y H +X W 或 +Y H -X W)");
  }
  u32 width = 0;
  u32 height = 0;
  if (!parse_u32(tok[3], width) || !parse_u32(tok[1], height) || width == 0 || height == 0) {
    return Status::Invalid("Radiance HDR: 宽高非法(\"" + line + "\")");
  }
  const u64 pixels = static_cast<u64>(width) * height;
  if (pixels > kMaxPixels) {
    return Status::Invalid("Radiance HDR: 尺寸 " + std::to_string(width) + "x" +
                           std::to_string(height) + " 超过上限 " + std::to_string(kMaxPixels));
  }

  HdrImage image;
  image.width = width;
  image.height = height;
  image.rgb.assign(static_cast<std::size_t>(pixels) * 3u, 0.0f);

  std::vector<u8> px;
  for (u32 s = 0; s < height; ++s) {
    std::string err;
    if (!read_scanline(c, width, px, err)) {
      return Status::Invalid("Radiance HDR: 扫描线 " + std::to_string(s) + " " + err);
    }
    // +Y 表示扫描线从底部开始,-X 表示像素从右边开始;统一翻成"首行=顶部、首列=左边"。
    const u32 dy = y_pos ? (height - 1u - s) : s;
    for (u32 x = 0; x < width; ++x) {
      const u32 dx = x_neg ? (width - 1u - x) : x;
      const u8* p = &px[static_cast<std::size_t>(x) * 4u];
      const std::size_t o = (static_cast<std::size_t>(dy) * width + dx) * 3u;
      if (p[3] == 0) {
        image.rgb[o + 0] = 0.0f;
        image.rgb[o + 1] = 0.0f;
        image.rgb[o + 2] = 0.0f;
      } else {
        const float f = std::ldexp(1.0f, static_cast<int>(p[3]) - (128 + 8));
        image.rgb[o + 0] = static_cast<float>(p[0]) * f;
        image.rgb[o + 1] = static_cast<float>(p[1]) * f;
        image.rgb[o + 2] = static_cast<float>(p[2]) * f;
      }
    }
  }
  return image;
}

Result<HdrImage> load_radiance_hdr(const std::string& path) {
  std::ifstream in(path, std::ios::binary);
  if (!in) {
    return Status::Io("Radiance HDR: 无法打开文件 \"" + path + "\"");
  }
  std::vector<u8> bytes((std::istreambuf_iterator<char>(in)),
                        std::istreambuf_iterator<char>());
  if (in.bad()) {
    return Status::Io("Radiance HDR: 读取文件失败 \"" + path + "\"");
  }
  return decode_radiance_hdr(bytes.empty() ? nullptr : bytes.data(), bytes.size());
}

}  // namespace magicblocks::resources