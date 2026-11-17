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
// 里一次性做完，本文件只声明适配入口 —— **不含任何手写数据**。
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
// ★ 2026-11-14：这张手写表**已经删掉了**。
//
//   它曾经是"(binding, stride) → 结构体名"的登记表 —— 只写名字不写数值，看起来
//   无害，但它的键是 stride，而 stride 正是"宽度算错了"时第一个变的量：宽度一错，
//   stride 就查不到，适配层于是 abort。也就是说"用来描述宽度的表的索引"依赖于
//   宽度本身，这是一条自指的环。
//
//   现在 cpu_struct 由**工具**在烘焙时写进生成头：工具手里有 CPU 结构体的字段
//   形状（mb_shader_tool.cpp 的 kCpuVertexStructs），逐字段对账之后把结构体名
//   连同真实宽度一起输出。消费侧只是转发，不再有任何一张表要维护。
//
//   所以本文件现在**一行手写数据都没有** —— 只声明适配入口。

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
