// MagicBlocks SDK —— 反射契约的**数据源适配层**（声明）
//
// ============================ 这个文件为什么存在 ============================
//
// 反射数据只有**一个**权威来源：构建期由 mb_shader_tool 用 slang 反射 + SPIR-V
// 对账产出的
//
//     shaders/generated/magicblocks_shader_reflection.h
//
// 但那份头是"产物视角"的字段（`VertexAttribute{name,location,vk_format,offset,
// size}`、`Entry{source,symbol,entry,stage,streams,...}`），而 L1 消费侧认的是
// `magicblocks::resources::reflect` 的公开值类型。适配在 shader_reflection.cpp
// 里一次性做完，本文件只声明两个入口和一个语义键表。
//
// ============================ 为什么删掉了手写表 ============================
//
// 之前这里是 700 行、手写全部 location/offset/format 的 `shader_reflection_table.h`，
// 与生成头**并存**，而 L1 消费的是手写那份。
//
// 2026-11-14 的真实事故：slangc 对多参数 vertex entry point 会按"参数累积基址
// + 源码声明值"改写 location，于是产物里 InstAttr 落在 8..14，而手写表还写着
// 4..10。引擎按手写表建管线、shader 按产物取值 —— 实例属性全部错位，模型矩阵
// 四列全是垃圾，所有顶点被投影到屏幕外，**画面全空且零报错**。
//
// 更糟的是当时 27 个 ShaderReflection.* 用例全绿：它们断言的是手写表内部自洽
// （"location 从 0 连续"），而不是"手写表 == 产物"。**测错了对象的绿灯比红灯危险。**
//
// 所以手写表被**整份删除**，不是保留在旁边 —— "一份已知错误的表"留给下一个人
// 就是埋雷。现在数值只有生成头一处，改 shader 就必然改契约。
//
// ============================ 纪律 ============================
//   * 本文件与 shader_reflection.cpp 都不分配 GPU 内存、不碰设备；
//   * 不读时钟、不用随机数（命令回放/像素回归依赖确定性）；
//   * 映射不出来一律返回明确 Status，绝不返回"差不多能用"的默认值。
#pragma once

#include <cstdint>

#include "magicblocks/resources/shader_reflection.h"

namespace magicblocks::resources::reflect {
namespace detail {

// ---------------------------------------------------------------- cpu_struct 语义键
//
// 生成头给不出这个：slang 只看得到 shader 里声明了什么类型，看不到"这份数据在
// CPU 侧是哪个 struct"。而 L1 要拿它做逐字节对账（validate_vertex_layout），
// 所以必须由人登记。
//
// ★ 键是 (binding, stride)：同一个 binding 号在不同流形里指向不同结构体，
//   stride 是区分它们最直接的量（48B 的 Vertex 与 36B 的 cube Vertex 不是同一个
//   类型；24B overlay 与 32B stroke 也各自不同）。
//
// ★ 这份表是**唯一**允许手写的地方，且只写"名字"，不写任何数值。
//   数值一律来自生成头。登记漏了不会静默 —— 适配层遇到未登记的 (binding,stride)
//   直接失败。
struct CpuStructBinding {
  std::uint32_t binding;
  std::uint32_t stride;
  const char* name;
};

inline constexpr CpuStructBinding kCpuStructs[] = {
    {0, 48, "primitives::Vertex"},
    {1, 112, "primitives::InstanceAttribs"},
    {0, 36, "android::scene_renderer::Vertex"},
    {0, 24, "primitives::OverlayVertex"},
    {0, 32, "primitives::StrokeVertex"},
    {0, 28, "sky_cli::DebugVertex"},
    {0, 8, "pixel_regression::NdcVertex"},
    // 规则 I 的索引流：CPU 侧没有结构体，数据就是一块 uint32 数组。
    {0, 16, "uint32_t"},
    {0, 12, "uint32_t"},
    {0, 4, "uint32_t"},
};

// 按 (binding, stride) 找 cpu_struct。找不到返回 nullptr，适配层据此报错。
const char* CpuStructName(std::uint32_t binding, std::uint32_t stride);

// ---------------------------------------------------------------- 适配结果
//
// 把生成头摊平成 `const ShaderEntrySpec*` 数组，供 find_entry / entry_at 使用。
// 首次调用时构建一次，之后只读 —— 生成头是常量，所以这份缓存与它恒等，
// 不存在"两份数据各自漂移"的问题。
//
// 返回的指针与条目数保持稳定（内部 reserve 过），可直接取地址长期持有。
const ShaderEntrySpec* AdaptedEntries();
std::uint32_t AdaptedEntryCount();

}  // namespace detail
}  // namespace magicblocks::resources::reflect
