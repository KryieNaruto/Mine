// MagicBlocks L3 —— 网格（spec §2 第 1 步"定能力"、§13 里程碑 M2 第 9 项）
//
// 职责：给"画一个东西"提供几何。L3 只负责**程序化生成**与**持有 GPU 缓冲**，
// 不负责变换（那是 TransformComp + 实例属性的事）也不负责材质。
//
// 为什么 L3 自带 VertexFormat 而不复用 L1 的：
//   L1 的 VertexLayout 是**管线输入描述**（bindings/attributes/locations），
//   带着"这个管线要什么"的语义；而 MeshData 是**数据本身**（紧凑的字节块）。
//   混用会让人误以为 MeshData 里的顶点布局可以随便改 —— 其实 L3 图元生成的
//   顶点布局必须和 shader_library 里 kStandardPbr 的管线布局严格一致，
//   否则是运行期静默错位。所以这里把"数据"和"管线要什么"分成两个类型，
//   由 mesh_vertex_layout() 显式桥接，改一边就必须回头核对另一边。
#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

#include "magicblocks/primitives/types.h"
#include "magicblocks/resources/buffer.h"
#include "magicblocks/resources/cpu_vertex_structs.h"
#include "magicblocks/resources/pipeline.h"
#include "magicblocks/resources/shader_reflection.h"

namespace magicblocks::primitives {

using device::u32;
using device::u64;
using resources::IBuffer;
using resources::VertexLayout;
namespace reflect = resources::reflect;

// 网格句柄 —— MeshId / kInvalidMeshId 定义在 types.h（合批排序键也要用，
// 放在 types.h 才能让 batch.h 不必依赖 mesh.h，保持二者解耦）。

// ---------------------------------------------------------------- 顶点格式
//
// 顶点布局的**两半**（t52-D3，用户裁定：顶点来自 slang 反射，顶点组装是 CPU 侧
// 人为用 lambda 组装的，**没有固定 48B**）：
//
//   ① shader 要什么 —— 反射作品，见 shaders/generated/magicblocks_shader_reflection.h
//      里 l3SceneVS 的顶点流：location 0..3，格式 Float3/Float3/UByte4Norm/Float2，
//      反射算出的存储偏移 0/16/32/36。
//   ② CPU 怎么送 —— 人写，见下面的 kVertexFields：每个字段叫什么、offsetof 多少、
//      自己占几字节、是不是归一化压缩。
//
// 两半在 reflect::bind_cpu_vertex_stream() 里逐字段对账。**stride 不是常量**：
// 它是 ② 自己算出来的（或显式写在 kVertexBinding 里），所以结构体长大一点
// 小一点都合法，只要和 shader 那半对得上。
//
// 为什么结构体保留 _pad0/_pad1/_pad2：
//   让 position/normal 各落在 16B 边界上（驱动一次 128-bit load 取完一个属性）。
//   这是**性能取舍，不是契约** —— 去掉 padding 后 stride 变成 36，只要 shader
//   那半（反射）跟着变，整套仍然成立。曾经这里有一条
//   `static_assert(sizeof(Vertex) == 48)` 把取舍钉成了全局契约，t52-D3 已删：
//   48 只是这一版的产物，它不是"顶点就该 48 字节"的理由。
struct Vertex {
  float position[3] = {0.0f, 0.0f, 0.0f};
  float _pad0 = 0.0f;
  float normal[3] = {0.0f, 1.0f, 0.0f};
  float _pad1 = 0.0f;
  std::uint8_t color[4] = {255, 255, 255, 255};  // RGBA8 归一化
  float uv[2] = {0.0f, 0.0f};
  float _pad2 = 0.0f;
};
static_assert(alignof(Vertex) == 4, "Vertex 保持 4 字节对齐,避免 std::vector 过度对齐");

// primitives::Vertex 的字段台账（②）。
//
// 名字列**只用于对账与报错**：它必须与反射里该 location 的输入名一致，这样
// "字段序 ↔ location 序"多了一道独立校验。运行期顶点喂数据**不看名字**
// （见 pipeline.h VertexAttribute::name 的禁令），所以 -obfuscate 编译形态下
// 名字没了也不影响渲染 —— 只影响构建期对账能不能做，而构建期不 obfuscate。
//
// ★ 关于 color 为什么用普通 MB_VERTEX_FIELD 而不是 NORMALIZED 版本：
//
//   归一化压缩（shader 语义上 float4、CPU 存 RGBA8）这件事**已经在构建期
//   落进反射产物了**：mb_shader_tool 拿 CPU 结构体的真实字段宽度对账之后，
//   生成头里 inColor 那一行是 `{"inColor", 2, 37, 32, 4, 0}` —— format=37
//   (R8G8B8A8_UNORM)、size=4。也就是说"这条属性实际是 4 字节"已经是一条
//   反射事实，不再是需要运行期再声明一次的猜测。
//
//   所以这里声明 4B 就与反射**逐字节相等**，normalized 标记反而会多余
//   （bind_cpu_vertex_stream 会明确拒绝"标了 normalized 但两边宽度一致"的自相
//   矛盾声明）。normalized 仍然有用 —— 但只留给"反射说 16B、CPU 存 4B"那种
//   生成期没能压缩的形态；本项目当前的反射产物里一条都没有。
inline constexpr reflect::CpuVertexField kVertexFields[] = {
    MB_VERTEX_FIELD("inPosition", Vertex, position),
    MB_VERTEX_FIELD("inNormal", Vertex, normal),
    MB_VERTEX_FIELD("inColor", Vertex, color),
    MB_VERTEX_FIELD("inUv", Vertex, uv),
};
inline constexpr u32 kVertexFieldCount = MB_VERTEX_FIELD_COUNT(kVertexFields);

// 每顶点字节数 —— 由字段台账自己算，不再是一个手抄的常量。
//
// 用 sizeof 而不是 Σ(字段)：padding 也是顶点的一部分（漏掉它 stride 会偏小，
// GPU 从第二个顶点起每个字段都读在错位的字节上，而 Vulkan 一声不响）。
inline constexpr u32 kVertexStride = static_cast<u32>(sizeof(Vertex));

// L3 标准顶点布局 —— 由 reflection + kVertexFields 对账得出，**不是手抄**。
//
// 历史：这个函数曾经把 location/format/offset/stride 全部手写一遍，于是它和
// 反射、和结构体声明是三份互相独立的真相（t52-D6）。现在它只是
// `reflect::bind_cpu_vertex_streams({"scene","l3SceneVS","vertex"}, …)` 的
// 便捷封装 —— 反射说几个 location 就是几个，字段偏移取 offsetof，对不上就
// 返回空布局（调用方据此大声失败，而不是静默用一份错的布局建管线）。
//
// binding 1 留给 **实例属性**（step rate = instance），
// 它的 stride 就是 InstanceAttribs（见 batch.h），由渲染器绑定，不在 mesh 里。
VertexLayout mesh_vertex_layout();

// ---------------------------------------------------------------- 数据 / 接口

// CPU 侧网格数据。图元生成器产出它，IMeshFactory 负责上传成 IMesh。
struct MeshData {
  std::vector<Vertex> vertices;
  std::vector<std::uint32_t> indices;
  Box bounds = {};  // 局部空间 AABB，供拾取与视锥剔除

  bool empty() const { return vertices.empty() || indices.empty(); }
  void clear() {
    vertices.clear();
    indices.clear();
    bounds = Box{};
  }
};

// GPU 侧网格。不可变（L3 图元都是静态几何）。
//
// 为什么不可变：
//   合批器按 MeshId 排序并假设"同一 MeshId 的几何在整帧内一致"。
//   可变网格得为每次修改分配新 MeshId，否则排序键失效。L3 场景里
//   没有变形需求，保持不可变更简单也更省。
class IMesh {
 public:
  IMesh() = default;
  IMesh(const IMesh&) = delete;
  IMesh& operator=(const IMesh&) = delete;
  virtual ~IMesh() = default;

  virtual MeshId id() const = 0;

  virtual const IBuffer* vertex_buffer() const = 0;
  virtual const IBuffer* index_buffer() const = 0;

  virtual u32 vertex_count() const = 0;
  virtual u32 index_count() const = 0;
  // 索引类型固定在 32 位，避免 16 位索引在 >65535 顶点网格上的切换分支。
  // 保留这个虚函数是为了将来支持 u16 压缩时不必改调用方。
  virtual bool indices_are_u32() const { return true; }

  virtual const Box& bounds() const = 0;

  // 网格在 GPU 上占的字节数（诊断 / 预算用）。
  virtual u64 gpu_bytes() const = 0;
};

// 创建 IMesh：上传 MeshData 到 device 无关的 staging→GPU 路径。
// device 参数用不透明指针避免 L3 头直接暴露 L1 的 IRenderDevice 具体实现细节。
// 注意：这个函数**不做**同步等待；需要立即可见请调用方在帧首 flush。
std::unique_ptr<IMesh> create_mesh(resources::IBuffer* vertex_buffer,
                                   resources::IBuffer* index_buffer, MeshId id,
                                   const MeshData& data);

}  // namespace magicblocks::primitives
