// MagicBlocks L1 —— CPU 侧顶点结构体的**人为声明**（t52-D3 / D5 / D6）
//
// ============================ 这是什么 ============================
//
// 每个"往顶点流里送字节"的 C++ 结构体，在这里写一份自己的**字段台账**：
// 每个 location 叫什么、在结构体里的字节偏移、自己占多少字节、是不是归一化
// 压缩存储。这四件事**没有任何编译器或反射能替人决定**：
//
//   * 偏移 —— 只有 offsetof 是真值（编译器插的对齐填充你数不出来）；
//   * 宽度 —— 只有 sizeof(字段) 是真值（shader 说 float4，你存的是 RGBA8）；
//   * 归一化 —— 只有人知道"我把 float 压成了 unorm8"（名字看不出来）；
//   * 结构体对应哪条流 —— 只有人知道（overlay2dVS 与 strokeRibbonVS 的反射
//     长得一模一样，而 CPU 侧是两个不同结构体）。
//
// 反射负责另一半：这个入口要几个 location、每个 location 的 format 与存储宽度、
// 流是不是逐实例、反射算出的 stride 是多少。两半在
// `reflect::bind_cpu_vertex_stream()` 里逐字段对账，对不上就 Invalid。
//
// ============================ 为什么不是一张表 ============================
//
// 这里**不是** kCpuVertexStructs 那种"结构体名 → 字段宽度"的中央表。那种表有两个
// 致命毛病（t52-D5 就是它的账单）：
//
//   1) 它在 tools/ 里（构建工具进程），运行期代码读不到它 —— 于是 L3 的
//      mesh_vertex_layout() 只能再手抄一份 offset/format，两份必然分叉；
//   2) 它是"一个结构体一份宽度表"，而真相是"一个结构体一份**声明**"：结构体
//      自己说"我有哪些字段、偏移多少"，改结构体只改它自己的声明，不用去中央
//      表里找那一行。
//
// 所以本文件里每个结构体**自己**写一个 constexpr 数组，放在自己的头文件里
// （见 primitives/mesh.h 的 kVertexFields、primitives/overlay2d.h 的
// kOverlayVertexFields 等），本文件只提供**形状类型**与登记入口。
//
// 一个性质：这些数组全是 constexpr、指针稳定、entry 注册在静态初始化期完成，
// 所以运行期查表是 O(log n) 且不分配。

#pragma once

#include <cstddef>
#include <cstdint>

#include "magicblocks/resources/shader_reflection.h"

namespace magicblocks::resources::reflect {

// 声明一个字段（供各结构体在自己的头文件里写 constexpr 数组）。
//
// 用宏而不是聚合初始化，是为了让 offsetof 与 sizeof 不出现在调用点 —— 让"宽度
// 与偏移"只有一种写法，人工抄错的机会只有一次（写在结构体定义旁边）。
#define MB_VERTEX_FIELD(shader_name, Struct, member)                       \
  ::magicblocks::resources::reflect::CpuVertexField {                      \
    (shader_name),                                                         \
        static_cast<::magicblocks::device::u32>(offsetof(Struct, member)), \
        static_cast<::magicblocks::device::u32>(sizeof(((Struct*)nullptr)->member)), false \
  }

// 归一化压缩字段（shader 侧是 float4，CPU 侧存 RGBA8 这种）。
// **必须显式用这个宏**：bind_cpu_vertex_stream 不按名字或类型自动推断。
#define MB_VERTEX_FIELD_NORMALIZED(shader_name, Struct, member)            \
  ::magicblocks::resources::reflect::CpuVertexField {                      \
    (shader_name),                                                         \
        static_cast<::magicblocks::device::u32>(offsetof(Struct, member)), \
        static_cast<::magicblocks::device::u32>(sizeof(((Struct*)nullptr)->member)), true \
  }

// 顶层便利：取某个结构体的字段表长度（编译期）。
#define MB_VERTEX_FIELD_COUNT(array) \
  (static_cast<::magicblocks::device::u32>(sizeof(array) / sizeof((array)[0])))

// 一条流的 CPU 绑定，由结构体自己的 constexpr 字段表 + sizeof 拼出来。
//
// 这是**唯一**该被调用的方式：手写 CpuVertexBinding{...} 又要抄一遍 field_count
// 与 stride，那份抄写迟早会与结构体漂移。用这个函数，stride 恒 = sizeof(Struct)，
// field_count 恒 = 表的长度。
template <typename Struct, std::size_t N>
constexpr CpuVertexBinding cpu_vertex_binding(const char* cpu_struct, const CpuVertexField (&fields)[N],
                                              int binding = -1) {
  CpuVertexBinding b;
  b.cpu_struct = cpu_struct;
  b.binding = binding;
  b.fields = fields;
  b.field_count = static_cast<::magicblocks::device::u32>(N);
  b.stride = static_cast<::magicblocks::device::u32>(sizeof(Struct));
  return b;
}

// 单流入口的布局：一条 CPU 绑定 + 一个入口三元组 → VertexLayout。
//
// 存在的理由：六处绕开反射的布局（以及测试里十几处自造管线）原来都在重复
// 同一段样板 —— 造 binding、push_back 一个 VertexInputBinding、逐条 push_back
// 属性、最后忘了置 reflected。这段样板本身不是错，但它把"手抄数字"和
// "合法写法"混在一起，没人能一眼看出哪一行是事实、哪一行是复述。
//
// 现在只有这一种写法；失败返回空布局（reflected 保持 false），调用方据此
// fail-loud —— 绝不返回"差不多能用"的半成品。
inline device::Result<VertexLayout> single_stream_layout(const EntryKey& key,
                                                         const CpuVertexBinding& cpu) {
  auto bound = bind_cpu_vertex_stream(key, cpu);
  if (!bound.ok()) return bound.status();
  VertexLayout layout;
  VertexInputBinding vb;
  vb.binding = bound.value().binding;
  vb.stride = bound.value().stride;
  vb.instanced = bound.value().instanced;
  layout.bindings.push_back(vb);
  layout.attributes = bound.value().attributes;
  layout.reflected = true;
  return layout;
}

}  // namespace magicblocks::resources::reflect
