// MagicBlocks L3 —— 网格实现
#include "magicblocks/primitives/mesh.h"

#include <cstdio>
#include <cstring>

#include "magicblocks/resources/pipeline.h"

namespace magicblocks::primitives {

// 把一个入口 + 一份 CPU 结构体声明对账成 VertexLayout。
//
// 这是 t52-D6 的**唯一**出布局的方式：反射说几个 location 就是几个、每个什么
// 格式、每条流是不是逐实例；offset/宽度/归一化取 kVertexFields 的声明。
// 失败时返回空布局 —— 调用方据此大声失败（打日志 + 返回空），绝不用一份
// "差不多能用" 的手抄布局顶上去。
VertexLayout mesh_vertex_layout() {
  reflect::CpuVertexBinding binding;
  binding.cpu_struct = "primitives::Vertex";
  // 显式写 binding 0：l3SceneVS 有两条流（0 = 逐顶点、1 = 逐实例），
  // 而 mesh 只负责**逐顶点**那条 —— 实例流由渲染器自己绑 InstanceAttribs。
  //
  // 这里用**单流**版本的 bind_cpu_vertex_stream 而不是 streams 版本：后者要求
  // "一个入口的全部流各绑一份"，而 mesh 这个 API 的契约就是只描述顶点流
  // （binding 1 的 stride 来自 InstanceAttribs，见 batch.h，由渲染器绑定）。
  // 用 streams 版本会得到"绑定 1 没有 CPU 形状"——那是**渲染器**该回答的问题，
  // 不该逼 mesh 去替它声明。
  binding.binding = 0;
  binding.fields = kVertexFields;
  binding.field_count = kVertexFieldCount;
  binding.stride = kVertexStride;

  auto bound = reflect::bind_cpu_vertex_stream(
      reflect::EntryKey{"scene", "l3SceneVS", "vertex"}, binding);
  if (!bound.ok()) {
    std::fprintf(stderr, "[MagicBlocks] mesh_vertex_layout: %s\n",
                 bound.status().message.c_str());
    return VertexLayout{};
  }

  VertexLayout layout;
  resources::VertexInputBinding vb;
  vb.binding = bound.value().binding;
  vb.stride = bound.value().stride;
  vb.instanced = bound.value().instanced;
  layout.bindings.push_back(vb);
  layout.attributes = bound.value().attributes;
  layout.reflected = true;
  return layout;
}

namespace {

class MeshImpl final : public IMesh {
 public:
  MeshImpl(resources::IBuffer* vb, resources::IBuffer* ib, MeshId id, const MeshData& data)
      : vertex_buffer_(vb),
        index_buffer_(ib),
        id_(id),
        vertex_count_(static_cast<u32>(data.vertices.size())),
        index_count_(static_cast<u32>(data.indices.size())),
        bounds_(data.bounds) {}

  MeshId id() const override { return id_; }
  const resources::IBuffer* vertex_buffer() const override { return vertex_buffer_; }
  const resources::IBuffer* index_buffer() const override { return index_buffer_; }
  u32 vertex_count() const override { return vertex_count_; }
  u32 index_count() const override { return index_count_; }
  const Box& bounds() const override { return bounds_; }

  u64 gpu_bytes() const override {
    u64 bytes = 0;
    if (vertex_buffer_ != nullptr) bytes += vertex_buffer_->size();
    if (index_buffer_ != nullptr) bytes += index_buffer_->size();
    return bytes;
  }

 private:
  resources::IBuffer* vertex_buffer_ = nullptr;
  resources::IBuffer* index_buffer_ = nullptr;
  MeshId id_ = kInvalidMeshId;
  u32 vertex_count_ = 0;
  u32 index_count_ = 0;
  Box bounds_{};
};

}  // namespace

std::unique_ptr<IMesh> create_mesh(resources::IBuffer* vertex_buffer,
                                   resources::IBuffer* index_buffer, MeshId id,
                                   const MeshData& data) {
  if (vertex_buffer == nullptr || index_buffer == nullptr) return nullptr;
  if (data.empty()) return nullptr;

  // 上传：write 是 L1 的 CPU→GPU 路径（内部可能走 staging）。
  // 尺寸不匹配说明调用方给的缓冲和 MeshData 对不上，宁可失败也不静默截断。
  const u64 vbytes = static_cast<u64>(data.vertices.size()) * sizeof(Vertex);
  const u64 ibytes = static_cast<u64>(data.indices.size()) * sizeof(std::uint32_t);
  if (vertex_buffer->size() < vbytes || index_buffer->size() < ibytes) return nullptr;

  if (!vertex_buffer->write(data.vertices.data(), 0, vbytes).ok()) return nullptr;
  if (!index_buffer->write(data.indices.data(), 0, ibytes).ok()) return nullptr;

  return std::make_unique<MeshImpl>(vertex_buffer, index_buffer, id, data);
}

}  // namespace magicblocks::primitives
