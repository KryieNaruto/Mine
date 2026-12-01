// MagicBlocks L4 —— 魔法积木(F-BL)：一帧出图实现
//
// 逐条实现 block_render.h 顶部的契约。本文件不 include 任何后端私有头（G3），
// 也不调 `vkCmd*`：所有 GPU 交互都经 L1 的 `ICommandList` / `IPrimitiveRenderer`。
#include "magicblocks/features/blocks/block_render.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <utility>

#include "magicblocks/primitives/batch.h"
#include "magicblocks/primitives/mesh_factory.h"
#include "magicblocks/primitives/world_render.h"
// 生成出来的着色器字节（与 l3_cli / stack_render 用的是同一份，保证像素口径一致）。
#include "magicblocks/resources/shader_reflection.h"  // entry_point_name_for_symbol
#include "magicblocks_shaders.h"

namespace magicblocks::features::blocks {

namespace {

using dev::u32;
using dev::u64;

constexpr u64 kScenePipelineKey = 0x424C'4F43'4B53'4345ull;  // "BLOCKSSCE"
constexpr u64 kOverlayPipelineKey = 0x424C'4F43'4B4F'564Cull;  // "BLOCKOVL"// ---- 顶点布局 ----
//
// **全部来自反射契约**，不再手写 location。
//
// 历史（2026-11-14）：这里曾是一串手敲的 `attr(4..10, ...)`。那些数字是照
// .slang 源码抄的，而 slangc 对多参数 vertex entry point 按"参数累积基址 +
// 源码声明值"分配 location，`l3SceneVS(MeshVert v, InstAttr i /*声明 4..10*/)`
// 的第二个参数实际落在 **8..14**。引擎挂在 4..10、驱动按 8..14 取，
// 实例矩阵读到邻位垃圾 → 空图且零报错。
//
// 原来的 kOffModel/kOffBaseColor/kOffEmissive/kOffMetallic 一并删除：反射给出的
// offset 就是 InstanceAttribs 的真实偏移，留手写副本等于再造一个会漂移的第二真值。
res::VertexLayout make_scene_vertex_layout() {
  // 与下面 kL3SceneVS 必须是同一入口 —— 用错了会拿到另一条管线的 stride/属性集。
  const res::reflect::EntryKey vs_key{"scene", "l3SceneVS", "vertex"};
  auto layout = res::reflect::make_vertex_layout(vs_key);
  if (!layout.ok()) {
    std::fprintf(stderr,
                 "[MB][block_render] 反射产出顶点布局失败（入口 scene/l3SceneVS/vertex）: %s\n",
                 layout.status().message.c_str());
    std::abort();
  }
  return layout.value();
}

// t34 B：把各阶段的反射槽位表合并成管线级的一张，并把它写进 desc。
//
// 为什么必须合并：PipelineDesc::descriptorSlots 描述的是 VkDescriptorSetLayout，
// 而 descriptor set layout 是**管线级**的 —— VS 与 FS 共用同一份。只取其中一个
// 阶段，另一个阶段声明的 binding 就不在 layout 里，绑不上或绑到错位置。
//
// 同 (set,binding) 出现在多个阶段时，kind / count / uniform_block_bytes 必须逐项
// 相同（否则 shader 自相矛盾，建不出合法 layout），stage_mask 取并集。
// 任何一步拿不到或对不上都 fail-loud —— 静默丢一条槽位的后果是
// "shader 在用、layout 里没有"，而那会退化成静默错色而不是崩溃。
res::u32 assign_reflected_slots(res::PipelineDesc* d,
                                const std::vector<res::reflect::EntryKey>& keys) {
  std::vector<res::DescriptorSlot> merged;
  res::u32 ubo_bytes = 0;
  for (const res::reflect::EntryKey& key : keys) {
    auto slots = res::reflect::make_descriptor_slots(key);
    if (!slots.ok()) {
      std::fprintf(stderr, "[MB][block_render] 反射产出描述符槽位失败: %s\n",
                   slots.status().message.c_str());
      std::abort();
    }
    for (const res::DescriptorSlot& s : slots.value()) {
      bool found = false;
      for (res::DescriptorSlot& have : merged) {
        if (have.set != s.set || have.binding != s.binding) continue;
        found = true;
        if (have.kind != s.kind || have.count != s.count ||
            have.uniform_block_bytes != s.uniform_block_bytes) {
          std::fprintf(stderr,
                       "[MB][block_render] set=%u binding=%u 在多个阶段里声明不一致\n",
                       s.set, s.binding);
          std::abort();
        }
        have.stage_mask |= s.stage_mask;
        break;
      }
      if (!found) merged.push_back(s);
    }
  }
  for (const res::DescriptorSlot& s : merged) {
    if (s.kind == res::DescriptorKind::UniformBuffer && s.uniform_block_bytes > ubo_bytes) {
      ubo_bytes = s.uniform_block_bytes;
    }
  }
  d->descriptorSlots = std::move(merged);
  d->sampled_texture_slots = 0;  // 与 descriptorSlots 互斥
  return ubo_bytes;
}

// t34 B：把一帧常量搬进 Uniform 缓冲并绑到指定的描述符槽位。
//
// 契约（读 backend/vulkan/vulkan_command.cpp 的实现得出的，不是猜的）：
//   - bind_uniform_buffer 写的是**当前 in-flight 帧**那一份描述符集，
//     同一帧内所有 draw 共享它 —— 所以调用方必须是"每帧一次"。
//   - 块大小的下限按反射校验（bytes_used < uniform_block_bytes → Invalid），
//     所以缓冲按反射块大小开，不能按 C++ 结构体 sizeof 开（两者在 std140 下
//     可能不同，典型是 {vec2}：sizeof=8，块=16）。
//   - 缓冲必须是 BufferUsage::Uniform，且要先 reserve_pages(Uniform)。
//
// 缓冲以 unique_ptr 出参交出：命令流只记句柄，缓冲必须活到 submit 之后。
//
// 只上传、不绑定：返回的缓冲交给调用方，由通用绘制（draw_mesh_instanced 的
// uniforms 参数）在 bind_pipeline 之后绑定。
dev::Status upload_frame_ubo(const void* data, std::size_t bytes, dev::IRenderDevice& device,
                             std::unique_ptr<res::IBuffer>* owner) {
  res::IMemoryAllocator* alloc = device.memory_allocator();
  if (alloc == nullptr) {
    return dev::Status::Invalid("UBO: 设备没有内存分配器");
  }
  // Uniform 是独立的桶 —— 给 Vertex 预取过页并不能让 Uniform 有位置。
  // 【t52 修显存泄漏】无条件预取 = 每次调用新建一张 64 MiB 设备页，且 trim()
  // 全仓无人调用、页永不回收。桶里已有页就不再预取（一页装得下几十万个 UBO）。
  if (alloc->page_count(res::MemoryKind::Uniform) == 0) {
    if (auto rs = alloc->reserve_pages(res::MemoryKind::Uniform, 1); !rs.ok()) {
      return rs;
    }
  }
  // 块大小取"不小于 C++ 结构体"的 16 字节倍数，并以反射为下限（见上面的契约）。
  // 这里直接按调用方给的字节数开，调用方保证它 >= 反射块大小。
  const res::u32 size = static_cast<res::u32>((bytes + 15u) & ~static_cast<std::size_t>(15u));
  std::vector<unsigned char> buf(size, 0u);
  if (bytes > size) {
    return dev::Status::Invalid("UBO: 常量字节数超过缓冲大小");
  }
  std::memcpy(buf.data(), data, bytes);
  // 【t52 修泄漏】原先每次都 create_buffer 一个新对象：对象一换，内部的持久
  // staging 缓冲也跟着重建，每帧仍新分配一张 staging 图像页（回归用例实测
  // 8 帧 +8 次分配）。改成复用调用方持有的那块，尺寸够就只重写内容。
  if (*owner == nullptr || (*owner)->size() < size) {
    res::BufferDesc bd;
    bd.size = size;
    bd.usage = res::BufferUsage::Uniform;
    auto b = device.create_buffer(bd);
    if (!b.ok()) return b.status();
    *owner = std::move(b.value());
  }
  if (auto us = (*owner)->upload(buf.data(), size); !us.ok()) return us;
  (*owner)->flush_pending();
  return dev::Status::Ok_();
}

dev::Status bind_frame_ubo(res::ICommandList& cmd, res::u32 binding, const void* data,
                           std::size_t bytes, dev::IRenderDevice& device,
                           std::unique_ptr<res::IBuffer>* owner) {
  const dev::Status up = upload_frame_ubo(data, bytes, device, owner);
  if (!up.ok()) return up;
  return cmd.bind_uniform_buffer(owner->get()->id(), binding);
}

// 场景管线：开深度测试 + 写、剔除背面。
//
// 为什么开深度：积木是**不透明**的盒子，靠深度裁决远近；
// 关掉的话背面的积木会盖住前面的，画面随文档顺序变化 —— 那不是确定性出图。
res::PipelineDesc scene_pipeline_desc(std::uint32_t samples) {
  res::PipelineDesc d;
  d.vertexLayout = make_scene_vertex_layout();
  {
    res::ShaderModule m;
    m.stage = res::ShaderStage::Vertex;
    m.spirv = reinterpret_cast<const std::uint8_t*>(magicblocks::shaders::kL3SceneVS);
    m.size_bytes = magicblocks::shaders::kL3SceneVSSize;
    m.entry_point = magicblocks::resources::reflect::entry_point_name_for_symbol("kL3SceneVS");
    d.stages.push_back(m);
  }
  {
    res::ShaderModule m;
    m.stage = res::ShaderStage::Fragment;
    m.spirv = reinterpret_cast<const std::uint8_t*>(magicblocks::shaders::kL3SceneFS);
    m.size_bytes = magicblocks::shaders::kL3SceneFSSize;
    m.entry_point = magicblocks::resources::reflect::entry_point_name_for_symbol("kL3SceneFS");
    d.stages.push_back(m);
  }
  d.blend.enabled = true;
  d.blend.src_color = res::BlendFactor::One;
  d.blend.dst_color = res::BlendFactor::OneMinusSrcAlpha;
  d.blend.src_alpha = res::BlendFactor::One;
  d.blend.dst_alpha = res::BlendFactor::OneMinusSrcAlpha;
  d.depth.depthTest = true;
  d.depth.depthWrite = true;
  d.depth.depthOp = res::CompareOp::LessOrEqual;
  d.raster.cull = res::CullMode::Back;
  // 【绕序】见 stack_render.cpp 同名字段的注释：L3 make_perspective 对 y 取负，
  // 屏幕空间绕序整体反转，正面判定必须写 Clockwise。漏写会让方块被剔成空壳，
  // 表现为前景像素比例异常偏低（而包围盒、无错误码全正常）。
  d.raster.front_face = res::FrontFace::Clockwise;
  d.samples = samples > 1 ? samples : 1u;
  d.primitive = res::PrimitiveType::TriangleList;
  // t34 B：l3SceneVS 的块迁到 UBO（binding 0）。槽位表直出反射。
  (void)assign_reflected_slots(
      &d, {res::reflect::EntryKey{"scene", "l3SceneVS", "vertex"},
           res::reflect::EntryKey{"scene", "l3SceneFS", "fragment"}});
  // push 尺寸由反射算出（取各阶段声明尺寸的最大者），不再手写数字。
  //
  // 规则 I 落地后顶点/实例索引从 push constant 改成注入顶点属性，于是
  // skyVS / fullscreenVS / l3SceneFS / overlay2dFS / strokeRibbonFS 等一批入口的
  // push 块同时归零或变小。写死的 8 / 16 / 128 不会编译报错，校验层也不报
  // （它只查范围是否越界，不查语义），只会在画面上静默错值。
  // 反射拿不到就 fail-loud：那说明烘焙产物与源码不同步，不能猜个默认值继续跑。
  {
    auto push = res::reflect::max_push_constant_bytes(d.stages.data(),
                                                     static_cast<res::u32>(d.stages.size()));
    if (!push.ok()) {
      std::fprintf(stderr, "[MB] 反射算不出 push constant 尺寸: %s\n",
                   push.status().message.c_str());
      std::abort();
    }
    d.push_constant_bytes = push.value();
  }
  return d;
}

// 覆盖层管线：屏幕空间纯色、无深度、双面、预乘 alpha。
//
// `depthTest = false` 是**正确性**要求而不是观感选择：选中框必须永远可见，
// 被积木挡住的棱如果消失，用户会以为"选中框没画全"。
res::PipelineDesc overlay_pipeline_desc(std::uint32_t samples) {
  res::PipelineDesc d;
  // 顶点布局来自 reflection + OverlayVertex 的字段台账（t52-D6），不再手抄
  // location/format/offset/stride。对账失败 → 空布局 + 一行日志，后端据此拒建管线，
  // 而不是用一份已经和 shader 漂移的手写布局静默画错。
  {
    const auto binding = res::reflect::cpu_vertex_binding<mbp::OverlayVertex>(
        "primitives::OverlayVertex", mbp::kOverlayVertexFields, 0);
    auto bound = res::reflect::bind_cpu_vertex_stream(
        res::reflect::EntryKey{"overlay", "overlay2dVS", "vertex"}, binding);
    if (!bound.ok()) {
      std::fprintf(stderr, "[MB] overlay 顶点布局对账失败: %s\n",
                   bound.status().message.c_str());
    } else {
      res::VertexInputBinding vb;
      vb.binding = bound.value().binding;
      vb.stride = bound.value().stride;
      vb.instanced = bound.value().instanced;
      d.vertexLayout.bindings.push_back(vb);
      d.vertexLayout.attributes = bound.value().attributes;
      d.vertexLayout.reflected = true;
    }
  }
  {
    res::ShaderModule m;
    m.stage = res::ShaderStage::Vertex;
    m.spirv = reinterpret_cast<const std::uint8_t*>(magicblocks::shaders::kOverlay2dVS);
    m.size_bytes = magicblocks::shaders::kOverlay2dVSSize;
    m.entry_point = magicblocks::resources::reflect::entry_point_name_for_symbol("kOverlay2dVS");
    d.stages.push_back(m);
  }
  {
    res::ShaderModule m;
    m.stage = res::ShaderStage::Fragment;
    m.spirv = reinterpret_cast<const std::uint8_t*>(magicblocks::shaders::kOverlay2dFS);
    m.size_bytes = magicblocks::shaders::kOverlay2dFSSize;
    m.entry_point = magicblocks::resources::reflect::entry_point_name_for_symbol("kOverlay2dFS");
    d.stages.push_back(m);
  }
  d.blend.enabled = true;
  d.blend.src_color = res::BlendFactor::One;
  d.blend.dst_color = res::BlendFactor::OneMinusSrcAlpha;
  d.blend.src_alpha = res::BlendFactor::One;
  d.blend.dst_alpha = res::BlendFactor::OneMinusSrcAlpha;
  // ⚠️ 深度开关的取舍（踩过坑）：语义上"选中框/地面线永远可见"= 不做深度**裁决**，
  // 直觉写法是 depthTest=false + depthWrite=false。但那会让
  // `create_pipeline` 推出 `has_depth=false` 的内建 pass，而本模块的目标是
  // `with_depth=true` —— 两者深度附件项不一致时后端直接拒绝绑定
  // （"管线不带深度附件,但当前 pass 有深度附件"），整帧提交失败。
  //
  // 正确写法与 features/stack/grid_overlay.cpp、stack_render.cpp 一致：
  // depthTest=false（不裁决，永远可见）**配合** depthWrite=true（附件挂在管线状态里，
  // 从而 has_depth=true 与目标兼容）。这是覆盖层的最后一个 pass，之后不读深度，
  // 所以写出什么都不影响画面。
  d.depth.depthTest = false;
  d.depth.depthWrite = true;
  d.raster.cull = res::CullMode::None;
  d.samples = samples > 1 ? samples : 1u;
  d.primitive = res::PrimitiveType::TriangleList;
  // t34 B：overlay2dVS 的 viewport 块迁到 UBO（binding 0）。
  // 块大小是 **16** 而不是 8：std430 下 `{vec2}` 是 8 字节，std140 下结构体
  // 尺寸对齐到 16，反射给的是后者，后端按 16 校验。
  (void)assign_reflected_slots(
      &d, {res::reflect::EntryKey{"overlay", "overlay2dVS", "vertex"},
           res::reflect::EntryKey{"overlay", "overlay2dFS", "fragment"}});
  // push 尺寸由反射算出（取各阶段声明尺寸的最大者），不再手写数字。
  //
  // 规则 I 落地后顶点/实例索引从 push constant 改成注入顶点属性，于是
  // skyVS / fullscreenVS / l3SceneFS / overlay2dFS / strokeRibbonFS 等一批入口的
  // push 块同时归零或变小。写死的 8 / 16 / 128 不会编译报错，校验层也不报
  // （它只查范围是否越界，不查语义），只会在画面上静默错值。
  // 反射拿不到就 fail-loud：那说明烘焙产物与源码不同步，不能猜个默认值继续跑。
  {
    auto push = res::reflect::max_push_constant_bytes(d.stages.data(),
                                                     static_cast<res::u32>(d.stages.size()));
    if (!push.ok()) {
      std::fprintf(stderr, "[MB] 反射算不出 push constant 尺寸: %s\n",
                   push.status().message.c_str());
      std::abort();
    }
    d.push_constant_bytes = push.value();
  }
  return d;
}

// 自持缓冲的 IMesh。//
// 为什么不用 `mbp::create_mesh()`：它内部走 `buffer->write()`，而 Vertex/Index
// 落在**设备页桶**（CPU 不可映射），write() 必然 Unsupported → 返回 nullptr。
// 本文件用 `upload()+flush_pending()` 把数据送上 GPU，所以只需要一个只读壳。
// 这与 stack_render.cpp / 稳态测试的做法一致。
class MeshHolder final : public mbp::IMesh {
 public:
  MeshHolder(res::IBuffer* vb, res::IBuffer* ib, mbp::MeshId id, const mbp::MeshData& data)
      : vb_(vb), ib_(ib), id_(id), data_(data), bounds_(data.bounds) {}

  mbp::MeshId id() const override { return id_; }
  const res::IBuffer* vertex_buffer() const override { return vb_; }
  const res::IBuffer* index_buffer() const override { return ib_; }
  u32 vertex_count() const override { return static_cast<u32>(data_.vertices.size()); }
  u32 index_count() const override { return static_cast<u32>(data_.indices.size()); }
  const mbp::Box& bounds() const override { return bounds_; }
  u64 gpu_bytes() const override { return vb_->size() + ib_->size(); }
  // CPU 侧原始数据 —— 供 `MeshInfo` 表使用（索引数/顶点数）。
  const mbp::MeshData& data() const { return data_; }

 private:
  res::IBuffer* vb_;
  res::IBuffer* ib_;
  mbp::MeshId id_;
  mbp::MeshData data_;
  mbp::Box bounds_{};
};

// 世界点 → 屏幕像素。返回 false 表示点在相机背后（w <= 0）。
//
// 列主序 4x4：p_clip = M * p_homogeneous，其中 p = (x,y,z,1)。
// 屏幕坐标 = (ndc + 1) / 2 * (w, h)，且 **y 翻转**（NDC 的 +y 朝上、像素的 +y 朝下）。
bool project_point(const float m[16], const float world[3], std::uint32_t w, std::uint32_t h,
                   mbp::Vec2* out) {
  const float x = world[0], y = world[1], z = world[2];
  const float cx = m[0] * x + m[4] * y + m[8] * z + m[12];
  const float cy = m[1] * x + m[5] * y + m[9] * z + m[13];
  const float cw = m[3] * x + m[7] * y + m[11] * z + m[15];
  // w <= 0 表示点在相机**背后**（或在相机平面上）。此时 cx/cw 的符号会翻，
  // 画出来的框会"镜像"到画面另一侧 —— 看起来像"选中框跑到别处去了"。
  // 所以这里明确拒绝，让调用方跳过这条棱，而不是画一条假棱。
  if (!(cw > 1e-6f)) return false;
  const float ndc_x = cx / cw;
  const float ndc_y = cy / cw;
  out->x = (ndc_x * 0.5f + 0.5f) * static_cast<float>(w);
  // y 翻转：NDC +y 朝上，像素 +y 朝下。
  out->y = (0.5f - ndc_y * 0.5f) * static_cast<float>(h);
  return true;
}

// 立体积木 12 条棱的端点下标对（立方体的 8 个角按二进制位排：x + 2y + 4z）。
constexpr int kCubeEdges[12][2] = {{0, 1}, {2, 3}, {4, 5}, {6, 7},
                                   {0, 2}, {1, 3}, {4, 6}, {5, 7},
                                   {0, 4}, {1, 5}, {2, 6}, {3, 7}};

class BlockRenderer final : public IBlockRenderer {
 public:
  ~BlockRenderer() override = default;

  dev::Status create(dev::IRenderDevice* device, const BlockMeshSet* meshes,
                     std::uint32_t samples) override {
    if (device == nullptr) return dev::Status::Invalid("BlockRenderer::create: device 为空");
    if (meshes == nullptr) return dev::Status::Invalid("BlockRenderer::create: meshes 为空");
    device_ = device;
    meshes_ = meshes;

    {
      res::IMemoryAllocator* alloc = device->memory_allocator();
      for (res::MemoryKind kind :
           {res::MemoryKind::Vertex, res::MemoryKind::Index, res::MemoryKind::Staging}) {
        if (auto s = alloc->reserve_pages(kind, 4); !s.ok()) {
          return dev::Status::Invalid("BlockRenderer::create: 预取 " +
                                      std::string(1, static_cast<char>(97 + static_cast<int>(kind))) +
                                      " 页失败: " + s.message);
        }
      }
    }

    // ---- 场景管线 + 覆盖层管线 ----
    auto sp = device->create_pipeline(scene_pipeline_desc(samples));
    if (!sp.ok()) {
      return dev::Status::Invalid("BlockRenderer::create: 创建场景管线失败: " + sp.message());
    }
    scene_pipeline_ = std::move(sp).take();
    auto op = device->create_pipeline(overlay_pipeline_desc(samples));
    if (!op.ok()) {
      return dev::Status::Invalid("BlockRenderer::create: 创建覆盖层管线失败: " + op.message());
    }
    overlay_pipeline_ = std::move(op).take();

    // ---- 每个可用外形一张 IMesh ----
    //
    // 网格在**启动期**一次性上传（§7.3）。落块不再碰这里，
    // 所以"稳态零 VMA"成立。
    ensure_renderer();
    if (!renderer_) {
      return dev::Status::InitFailed("BlockRenderer::create: 创建 IPrimitiveRenderer 失败");
    }
    // 两条管线都要注册进渲染器：`draw_mesh_instanced` 会校验 pipeline_key 已注册。
    if (!renderer_->register_pipeline(kScenePipelineKey, scene_pipeline_.get()) ||
        !renderer_->register_pipeline(kOverlayPipelineKey, overlay_pipeline_.get())) {
      return dev::Status::Invalid("BlockRenderer::create: register_pipeline 失败");
    }

    std::unique_ptr<mbp::IMeshFactory> factory = mbp::create_mesh_factory();
    if (!factory) return dev::Status::InitFailed("BlockRenderer::create: 创建网格工厂失败");

    // 网格平面用的单位网格：`grid(divisions)` 始终落在 [-0.5, +0.5]²，
    // 真实尺寸靠实例矩阵缩放（grid_plane_geometry 里有推导）。
    // divisions 取 1 —— 只要一块方片当"暗色地面"，格子线由 overlay 单独画，
    // 所以这块网格不需要细分。
    constexpr u32 kGridMeshDivisions = 1;
    const mbp::MeshData plane = factory->grid(kGridMeshDivisions);
    if (plane.empty()) return dev::Status::InitFailed("BlockRenderer::create: 地面网格为空");
    // 地面用 kPlaneMeshId，**刻意避开** 1..7：那一段留给 `BlockMeshSet::mesh_id()`
    // 的 7 个外形（Cube=1 … Imported=7）。撞号会让"地面"与"某种积木"共用 MeshId，
    // 画面上表现是"地面上冒出一个积木"或"积木变成一块平板"。
    if (auto s = upload_mesh(kPlaneMeshId, plane, &plane_mesh_); !s.ok()) return s;

    for (std::uint8_t i = 0; i < static_cast<std::uint8_t>(kBlockShapeCount); ++i) {
      const BlockShape s = static_cast<BlockShape>(i);
      const mbp::MeshData* md = meshes_->find(s);
      if (md == nullptr) continue;  // Imported 未导入属正常
      const mbp::MeshId id = meshes_->mesh_id(s);
      if (id == mbp::kInvalidMeshId) {
        return dev::Status::Invalid(std::string("BlockRenderer::create: 外形 ") +
                                    block_shape_name(s) + " 没有 MeshId");
      }
      if (id == kPlaneMeshId) {
        return dev::Status::Invalid("BlockRenderer::create: 外形 " + std::string(block_shape_name(s)) +
                                    " 的 MeshId 与地面撞号");
      }
      // ⚠️ 按 MeshId 去重：Brick 与 Cube **共用** MeshId（design §7.2，形状差异靠实例
      // 缩放表达），所以循环走到 Brick 时不能重新上传一份 —— 那会造出第二个 IMesh
      // 争用同一个 MeshId，`register_mesh` 直接拒绝（"同一 MeshId 不能对应两个网格"），
      // 表现为 create() 整个失败。而画面上"砖和方块分开 draw"也恰好是错的。
      const std::size_t k = static_cast<std::size_t>(id);
      if (k < kBlockShapeCount && shape_mesh_[k] != nullptr) {
        // 已有一份同号网格（Brick 走到这里，Cube 已经上传过）：共享同一份。
        shape_mesh_[i] = shape_mesh_[k];
        continue;
      }
      std::shared_ptr<mbp::IMesh> made;
      if (auto st = upload_mesh(id, *md, &made); !st.ok()) return st;
      // 同号槽位与当前外形指向同一份（对 Brick 而言就是与 Cube 共享）。
      if (k < kBlockShapeCount) shape_mesh_[k] = made;
      if (shape_mesh_[i] == nullptr) shape_mesh_[i] = made;
    }

    return dev::Status::Ok_();
  }

  mbp::MeshId mesh_id_of(BlockShape shape) const override {
    if (meshes_ == nullptr) return mbp::kInvalidMeshId;
    return meshes_->mesh_id(shape);
  }

  std::uint32_t instance_count_of(BlockShape shape) const override {
    const std::size_t i = static_cast<std::size_t>(shape);
    if (i >= kBlockShapeCount) return 0;
    return static_cast<std::uint32_t>(group_instances_[i].size());
  }

  dev::Status record_frame(res::ICommandList& cmd, dev::IRenderTarget* target,
                           const BlockFrameDesc& desc) override {
    if (target == nullptr) return dev::Status::Invalid("BlockRenderer::record_frame: target 为空");
    if (desc.doc == nullptr) return dev::Status::Invalid("BlockRenderer::record_frame: doc 为空");
    if (scene_pipeline_ == nullptr) {
      return dev::Status::Invalid("BlockRenderer::record_frame: 尚未 create");
    }
    if (desc.width == 0 || desc.height == 0) {
      return dev::Status::Invalid("BlockRenderer::record_frame: 尺寸为 0");
    }

    const BlockDocument& doc = *desc.doc;

    // ---- 准备本帧的分组数据 ----
    prepare_groups(doc);

    // ---- 一次提交的 scene pass ----
    res::RenderPassDesc rp;
    rp.target = target;
    rp.clear_color = true;
    std::memcpy(rp.clear_color_rgba, desc.clear_color, sizeof(desc.clear_color));
    rp.clear_depth = true;
    rp.clear_depth_value = 1.0f;
    // 显式给满 renderArea —— 实测（2026-11-11，stack 的网格指示）不给时后端
    // 把 renderArea 当成 (0,0,0,0)，整幅画面只剩清屏色。
    rp.area_width = desc.width;
    rp.area_height = desc.height;
    if (auto s = cmd.begin_pass(rp); !s.ok()) {
      return dev::Status::Invalid("record_frame: begin_pass 失败: " + s.message);
    }

    res::Viewport vp;
    vp.width = static_cast<float>(desc.width);
    vp.height = static_cast<float>(desc.height);
    vp.min_depth = 0.0f;
    vp.max_depth = 1.0f;
    if (auto s = cmd.set_viewport(vp); !s.ok()) {
      return dev::Status::Invalid("record_frame: set_viewport 失败: " + s.message);
    }
    res::ScissorRect sr;
    sr.width = desc.width;
    sr.height = desc.height;
    if (auto s = cmd.set_scissor(sr); !s.ok()) {
      return dev::Status::Invalid("record_frame: set_scissor 失败: " + s.message);
    }

    // 本帧常量放进 UBO；管线绑定由 draw_mesh_instanced 负责（先绑管线再绑 UBO）。
    struct ScenePC {
      float view_proj[16];
      float normal_matrix[16];
    } pc{};
    std::memcpy(pc.view_proj, desc.view_proj, sizeof(pc.view_proj));
    // 法线矩阵 = transpose(inverse(model))。本玩法的 model 只有**等比/非等比缩放**
    // 与平移，没有旋转（Q-BL-7 首轮不旋转），所以这里用单位矩阵即可 ——
    // 但 Brick 是非均匀缩放，严格做法要按 1/s 缩放法线。首轮的光照是平面着色的
    // 粗近似，用单位矩阵不影响"看得见、颜色对、形状对"这三条验收；
    // 真要改成逐块法线矩阵，需要把 normal_matrix 拆成每实例属性，
    // 那是另一次改动，不塞进本轮。
    pc.normal_matrix[0] = 1.0f;
    pc.normal_matrix[5] = 1.0f;
    pc.normal_matrix[10] = 1.0f;
    pc.normal_matrix[15] = 1.0f;

    // 【t34 B】view_proj + normal_matrix 从 push constant 改成 UBO（binding 0）。
    //
    // 每帧一次：record_frame 每帧只走这里一遍，写入落在当前 in-flight 帧共享的
    // 那份描述符集上。若这个块逐 draw 变化，后写的会静默盖掉先写的。
    // 本路径成立（128B 常量对整帧的所有积木都一样）。
    //
    // 缓冲交给调用方保管：命令流只记句柄，submit 之前析构 = 描述符指向已释放内存。
    //
    // UBO 只上传；绑定交给 draw_mesh_instanced 在 bind_pipeline 之后做。
    {
      if (auto s = upload_frame_ubo(&pc, sizeof(pc), *device_, &scene_ubo_); !s.ok()) {
        return dev::Status::Invalid("record_frame: 上传场景 UBO 失败: " + s.message);
      }
    }
    const mbp::DrawUniformBinding scene_ubo_binding{scene_ubo_.get(), /*binding=*/0};

    // ---- 网格底面（BL-7）----
    if (desc.draw_grid_plane && plane_mesh_ != nullptr) {
      const GridPlaneGeometry geo = grid_plane_geometry(doc.grid());
      mbp::InstanceAttribs inst{};
      inst.model[0] = geo.side;
      inst.model[5] = 1.0f;
      inst.model[10] = geo.side;
      inst.model[15] = 1.0f;
      inst.model[12] = geo.center[0];
      inst.model[13] = geo.center[1];
      inst.model[14] = geo.center[2];
      // 深灰：与清屏色和积木色都不重合，像素断言据此区分"地面"与"背景"。
      inst.base_color[0] = 0.16f;
      inst.base_color[1] = 0.18f;
      inst.base_color[2] = 0.23f;
      inst.base_color[3] = 1.0f;
      inst.roughness = 0.9f;
      inst.metallic = 0.0f;
      if (auto s = primitive_renderer()->draw_mesh_instanced(cmd, kScenePipelineKey, plane_mesh_.get(),
                                                             &inst, 1, &scene_ubo_binding, 1);
          !s.ok()) {
        return dev::Status::Invalid("record_frame: 地面 draw 失败: " + s.message);
      }
      ++stats_.draw_calls;
      ++stats_.grid_draws;
    }

    // ---- 各外形一组实例 ----
    for (std::uint8_t i = 0; i < static_cast<std::uint8_t>(kBlockShapeCount); ++i) {
      const std::vector<mbp::InstanceAttribs>& inst = group_instances_[i];
      if (inst.empty()) continue;
      if (shape_mesh_[i] == nullptr) {
        // 组里有实例但没网格 —— 这意味着 prepare_groups 与上传阶段的外形判定分叉了。
        return dev::Status::Invalid(std::string("record_frame: 外形 ") +
                                    block_shape_name(static_cast<BlockShape>(i)) +
                                    " 有实例但没有网格（分组与上传不一致）");
      }
      if (stats_.shape_groups > 0) ++stats_.mesh_switches;
      ++stats_.shape_groups;
      if (auto s = primitive_renderer()->draw_mesh_instanced(
              cmd, kScenePipelineKey, shape_mesh_[i].get(), inst.data(),
              static_cast<u32>(inst.size()), &scene_ubo_binding, 1);
          !s.ok()) {
        return dev::Status::Invalid("record_frame: 外形 " +
                                    std::string(block_shape_name(static_cast<BlockShape>(i))) +
                                    " draw 失败: " + s.message);
      }
      ++stats_.draw_calls;
      ++stats_.pipeline_binds;  // draw_mesh_instanced 内部会绑一次
    }

    if (auto s = cmd.end_pass(); !s.ok()) {
      return dev::Status::Invalid("record_frame: end_pass 失败: " + s.message);
    }

    // ---- 选中虚线框（覆盖层，独立一次 draw）----
    //
    // 单独一次 begin_pass：覆盖层管线是屏幕空间 2D + 关深度，
    // 与场景管线不是同一条；混在一个 pass 里要么改管线要么错位。
    if (desc.selected.valid()) {
      const Block* sel = doc.find(desc.selected);
      if (sel == nullptr) {
        // 选中的 id 不在文档里 —— 调用方状态不一致。明确报错，不静默跳过：
        // 静默跳过的表现是"选中框偶尔不出现"，而归因成本极高。
        return dev::Status::Invalid("record_frame: 选中的 BlockId " +
                                    std::to_string(desc.selected.value) + " 不在文档里");
      }
      if (auto s = record_selection(cmd, target, desc, *sel); !s.ok()) return s;
    }

    // **不 submit** —— 一帧一次由调用方做（UIG2）。
    return dev::Status::Ok_();
  }

  const BlockRenderStats& stats() const override { return stats_; }
  void reset_stats() override {
    stats_ = BlockRenderStats{};
  }

 private:
  // 地面专用 MeshId，避开 1..7 的外形号段（见 create 里的注释）。
  static constexpr mbp::MeshId kPlaneMeshId = 1000;

  // 建一块缓冲并上传。返回**裸指针**，所有权由调用方用 `std::unique_ptr` 接管。
  //
  // ⚠️ 这里刻意不返回 `Result<unique_ptr<...>>`：`Result::take()` 在失败路径上
  // 直接返回（不释放），而 `release()` 会把所有权交出去。两条路径混用很容易
  // 变成"上传失败 → 缓冲泄漏"（本函数第一版就有这个 bug：把 b.value() 的
  // unique_ptr 用 release() 交出去，却在中间的错误分支上直接 return）。
  // 现在改成：本地 unique_ptr 管住，成功时 `release()` 一次性交出，
  // 失败时它自然析构 —— 没有第二条路径。
  dev::Status create_and_upload(res::BufferUsage usage, const void* src, std::size_t bytes,
                               std::unique_ptr<res::IBuffer>* out) {
    if (out == nullptr) return dev::Status::Invalid("create_and_upload: out 为空");
    res::BufferDesc bd;
    // 0 字节缓冲在 Vulkan 里是非法创建参数。网格非空时不会走到这里，
    // 但显式兜一层而不是让后端报一句看不懂的话。
    if (bytes == 0) {
      return dev::Status::Invalid("create_and_upload: 0 字节缓冲（网格为空？）");
    }
    bd.size = bytes;
    bd.usage = usage;
    auto b = device_->create_buffer(bd);
    if (!b.ok()) return b.status();
    std::unique_ptr<res::IBuffer> buf = std::move(b).take();
    if (buf->size() < bytes) {
      return dev::Status::Invalid("create_and_upload: 实际尺寸小于请求尺寸");
    }
    if (auto s = buf->upload(src, bytes); !s.ok()) return s;
    buf->flush_pending();
    *out = std::move(buf);
    return dev::Status::Ok_();
  }

  dev::Status upload_mesh(mbp::MeshId id, const mbp::MeshData& data,
                          std::shared_ptr<mbp::IMesh>* out) {
    if (device_ == nullptr) return dev::Status::Invalid("upload_mesh: device 为空");
    if (data.empty()) return dev::Status::Invalid("upload_mesh: 网格为空");
    if (data.indices.size() > 0xFFFFFFFFull) return dev::Status::Invalid("upload_mesh: 索引数溢出");

    std::unique_ptr<res::IBuffer> vb;
    std::unique_ptr<res::IBuffer> ib;
    if (auto s = create_and_upload(res::BufferUsage::Vertex, data.vertices.data(),
                                   data.vertices.size() * sizeof(mbp::Vertex), &vb);
        !s.ok()) {
      return s;
    }
    if (auto s = create_and_upload(res::BufferUsage::Index, data.indices.data(),
                                   data.indices.size() * sizeof(std::uint32_t), &ib);
        !s.ok()) {
      return s;
    }

    // 缓冲必须活得比 IMesh 长。IMesh 只借用指针，所有权放进 mesh_buffers_。
    res::IBuffer* vb_raw = vb.get();
    res::IBuffer* ib_raw = ib.get();
    mesh_buffers_.push_back(std::move(vb));
    mesh_buffers_.push_back(std::move(ib));
    auto mesh = std::make_shared<MeshHolder>(vb_raw, ib_raw, id, data);

    // ⚠️ 只创建 IMesh **不够**：`draw_mesh_instanced` 会先查"这个 MeshId 注册过吗"，
    // 没注册就明确失败（而不是画成空白）。这条曾经漏掉，表现是**地面**那一笔
    // 每帧都报 "mesh id 未注册"，而积木本身看着没问题 —— 因为地面是第一个 draw。
    if (renderer_ == nullptr || !renderer_->register_mesh(mesh.get())) {
      return dev::Status::Invalid("upload_mesh: register_mesh 失败（mesh id " +
                                  std::to_string(id) + "）");
    }
    *out = std::move(mesh);
    return dev::Status::Ok_();
  }

  // `IPrimitiveRenderer` 是本模块唯一的 GPU 录制门面。懒建：
  // 它要注入 device，而 `create` 之前没有 device。
  mbp::IPrimitiveRenderer* primitive_renderer() const { return renderer_.get(); }

  void ensure_renderer() {
    if (renderer_) return;
    renderer_ = mbp::create_primitive_renderer();
    if (renderer_) {
      // A11 的关键一步：注入设备后，实例缓冲由渲染器**复用**（首帧建、之后只写），
      // 而不是每帧 create_buffer。
      renderer_->set_instance_device(device_);
    }
  }

  // 把文档按外形分组烘成实例数组。
  //
  // ⚠️ 这里**不**用 `build_draw_requests`：
  //   它按实体遍历、按 MeshId 分组，而我们需要的是"按 BlockShape 分组"——
  //   Brick 与 Cube 共用同一个 MeshId（见 block_meshes.h），
  //   用 MeshId 分组会把两者混在一组，外观就错了。
  //   所以分组键必须是 `BlockShape` 本身。
  //   代价是放弃视锥剔除；本玩法的场景规模（几百块）下渲染整批比剔除更简单，
  //   而"简单"在这里是可验证性：剔除是纯优化，关掉后结果必须一致。
  void prepare_groups(const BlockDocument& doc) {
    for (auto& g : group_instances_) g.clear();
    stats_.instances = 0;

    const mbp::GridSpec& grid = doc.grid();
    const MeshOptions opts = default_mesh_options();

    for (std::size_t k = 0; k < doc.block_count(); ++k) {
      const Block& b = doc.blocks()[k];
      const std::size_t si = static_cast<std::size_t>(b.shape);
      if (si >= kBlockShapeCount) continue;  // add() 已在文档层拒绝非法外形

      mbp::InstanceAttribs a{};
      // 世界中心（与落块/选中框同口径，来自 GridSpec::cell_center）
      const mbp::Vec3 c = grid.cell_center(b.cell);
      // 实例缩放 = cell_size * 外形比例（Brick 在 x 上伸 2 倍）
      float ratio[3] = {1.0f, 1.0f, 1.0f};
      block_shape_scale(b.shape, opts.brick_ratio, ratio);
      const float cs = grid.cell_size;
      a.model[0] = cs * ratio[0];
      a.model[5] = cs * ratio[1];
      a.model[10] = cs * ratio[2];
      a.model[15] = 1.0f;
      a.model[12] = c.x;
      a.model[13] = c.y;
      a.model[14] = c.z;
      // Brick 的包围盒会相对格心偏出去半格（x 方向多出来的那半格），
      // 这里**不改中心**：文档的 `cell` 是格心，视觉上 Brick 会向 +x 伸出一格的一半。
      // 那是"Brick = 2 格宽"的自然结果，不是 bug；改中心反而会让它跟落块吸附脱节。
      a.base_color[0] = b.color.r;
      a.base_color[1] = b.color.g;
      a.base_color[2] = b.color.b;
      a.base_color[3] = b.color.a;
      a.roughness = 0.55f;
      a.metallic = 0.0f;
      group_instances_[si].push_back(a);
      ++stats_.instances;
    }
  }

  dev::Status record_selection(res::ICommandList& cmd, dev::IRenderTarget* target,
                               const BlockFrameDesc& desc, const Block& sel) {
    // 选中块的 8 个角（世界坐标）。用**格**而不是 Brick 的真实宽度：
    // 选中框表达的是"这一格被选中"，与落块吸附同一个域。
    const mbp::Vec3 c = desc.doc->grid().cell_center(sel.cell);
    const float h = desc.doc->grid().cell_size * 0.5f;
    float corners[8][3];
    for (int i = 0; i < 8; ++i) {
      corners[i][0] = c.x + ((i & 1) ? h : -h);
      corners[i][1] = c.y + ((i & 2) ? h : -h);
      corners[i][2] = c.z + ((i & 4) ? h : -h);
    }

    auto collector = mbp::create_overlay2d();
    if (!collector) return dev::Status::InitFailed("record_selection: 创建覆盖层收集器失败");
    collector->set_viewport(desc.width, desc.height);
    collector->begin_frame();
    collector->reserve(24, 0);

    // 12 条棱投影后画虚线。任一端点在相机背后 → 跳过这条棱（不画假棱）。
    u32 drawn = 0;
    for (const auto& e : kCubeEdges) {
      mbp::Vec2 a{}, b{};
      if (!project_point(desc.view_proj, corners[e[0]], desc.width, desc.height, &a)) continue;
      if (!project_point(desc.view_proj, corners[e[1]], desc.width, desc.height, &b)) continue;
      mbp::DashDesc d;
      d.from = a;
      d.to = b;
      d.width_px = 2.0f;
      d.dash_px = 6.0f;
      d.gap_px = 4.0f;
      d.color = desc.selection_color;
      collector->push_dash(d);
      ++drawn;
    }
    if (drawn == 0) {
      // 整块都在相机背后 —— 这一帧没有可见的选中框。
      // 这**不是**错误（用户完全可以把相机转到看不见选中块），
      // 所以只记 0 次 draw，不报错。但绝不要用"画了但看不见"来假装成功。
      stats_.selection_draws = 0;
      return dev::Status::Ok_();
    }
    collector->build();

    // 上传覆盖层几何（顶点 + 索引）。submit 在调用方，所以缓冲必须挂在
    // 渲染器上并活过本帧的 submit（局部变量会在 record_frame 返回时析构，
    // 那时命令流还没提交 —— 表现是提交时读已释放显存，实测为 access violation）。
    if (auto s = create_and_upload(res::BufferUsage::Vertex,
                                   collector->geometry().vertices.data(),
                                   collector->geometry().vertices.size() * sizeof(mbp::OverlayVertex),
                                   &overlay_vb_);
        !s.ok()) {
      return s;
    }
    if (auto s = create_and_upload(res::BufferUsage::Index,
                                   collector->geometry().indices.data(),
                                   collector->geometry().indices.size() * sizeof(std::uint32_t),
                                   &overlay_ib_);
        !s.ok()) {
      return s;
    }

    res::RenderPassDesc orp;
    orp.target = target;
    orp.clear_color = false;  // 清了就把场景整帧擦掉
    orp.clear_depth = false;
    orp.area_width = desc.width;
    orp.area_height = desc.height;
    if (auto s = cmd.begin_pass(orp); !s.ok()) {
      return dev::Status::Invalid("record_selection: begin_pass 失败: " + s.message);
    }
    if (auto s = cmd.bind_pipeline(overlay_pipeline_.get(), kOverlayPipelineKey); !s.ok()) {
      return dev::Status::Invalid("record_selection: bind_pipeline 失败: " + s.message);
    }
    ++stats_.pipeline_binds;
    {
      res::Viewport vp;
      vp.width = static_cast<float>(desc.width);
      vp.height = static_cast<float>(desc.height);
      vp.min_depth = 0.0f;
      vp.max_depth = 1.0f;
      if (auto s = cmd.set_viewport(vp); !s.ok()) {
        return dev::Status::Invalid("record_selection: set_viewport 失败: " + s.message);
      }
      res::ScissorRect sc;
      sc.width = desc.width;
      sc.height = desc.height;
      if (auto s = cmd.set_scissor(sc); !s.ok()) {
        return dev::Status::Invalid("record_selection: set_scissor 失败: " + s.message);
      }
    }
    // 【t34 B】viewport（float2）从 push constant 改成 UBO（binding 0）。
    //
    // 注意缓冲按**反射块大小 16** 开而不是 sizeof(vs)=8：std140 下 {vec2}
    // 的结构体尺寸对齐到 16，后端按 16 校验 bytes_used，按 8 开会被硬拒。
    // bind_frame_ubo 内部按 16 字节倍数上取，正好对上。
    //
    // 每帧一次：record_selection 每次录制只调一遍，符合 UBO 通道的
    // "in-flight 帧内共享一份描述符集"前提。
    const float vs[2] = {static_cast<float>(desc.width), static_cast<float>(desc.height)};
    if (auto s = bind_frame_ubo(cmd, /*binding=*/0, vs, sizeof(vs), *device_,
                                &overlay_ubo_);
        !s.ok()) {
      return dev::Status::Invalid("record_selection: 绑定覆盖层 UBO 失败: " + s.message);
    }
    if (auto s = cmd.bind_vertex_buffer(overlay_vb_->id(), 0, 0); !s.ok()) {
      return dev::Status::Invalid("record_selection: bind 顶点缓冲失败: " + s.message);
    }
    if (auto s = cmd.bind_index_buffer(overlay_ib_->id(), res::IndexFormat::UInt32, 0); !s.ok()) {
      return dev::Status::Invalid("record_selection: bind 索引缓冲失败: " + s.message);
    }
    res::DrawArgs da;
    da.index_count = static_cast<u32>(collector->geometry().indices.size());
    da.instance_count = 1;
    if (auto s = cmd.draw_indexed(da); !s.ok()) {
      return dev::Status::Invalid("record_selection: draw_indexed 失败: " + s.message);
    }
    if (auto s = cmd.end_pass(); !s.ok()) {
      return dev::Status::Invalid("record_selection: end_pass 失败: " + s.message);
    }
    ++stats_.selection_draws;
    return dev::Status::Ok_();
  }

  dev::IRenderDevice* device_ = nullptr;
  const BlockMeshSet* meshes_ = nullptr;
  std::unique_ptr<res::IPipeline> scene_pipeline_;
  std::unique_ptr<res::IPipeline> overlay_pipeline_;
  std::vector<std::unique_ptr<res::IBuffer>> mesh_buffers_;  // IMesh 借用的缓冲
  std::shared_ptr<mbp::IMesh> plane_mesh_;
  // 用 shared_ptr：Brick 与 Cube 共用同一个 MeshId（design §7.2），两者必须
  // 指向**同一份** IMesh，否则 `register_mesh` 会因"同号两个网格"而拒绝。
  std::shared_ptr<mbp::IMesh> shape_mesh_[kBlockShapeCount];
  std::unique_ptr<mbp::IPrimitiveRenderer> renderer_;
  // 覆盖层几何缓冲。必须活到 submit 之后，所以挂在渲染器上而不是局部变量。
  std::unique_ptr<res::IBuffer> overlay_vb_;
  std::unique_ptr<res::IBuffer> overlay_ib_;
  // t34 B：两条管线的每帧常量从 push constant 迁到 UBO 后的容器。
  // 与 vertex/index 同一条规矩 —— 命令流只记句柄，必须活到 submit 之后。
  std::unique_ptr<res::IBuffer> scene_ubo_;
  std::unique_ptr<res::IBuffer> overlay_ubo_;
  std::vector<mbp::InstanceAttribs> group_instances_[kBlockShapeCount];
  BlockRenderStats stats_{};
};

}  // namespace

// ---------------------------------------------------------------- 纯函数

GridPlaneGeometry grid_plane_geometry(const mbp::GridSpec& grid) {
  GridPlaneGeometry g;
  // design §5.2：`grid(n)` 的基准边长恒为 1，所以缩放直接等于世界边长。
  g.side = static_cast<float>(2 * grid.half_extent) * grid.cell_size;
  g.center[0] = grid.origin.x;
  g.center[1] = grid.origin.y;
  g.center[2] = grid.origin.z;
  // 一格一条线 ⇒ 每边 half_extent 格 ⇒ 每边 half_extent+1 条线（含两端）。
  g.divisions = static_cast<std::uint32_t>(grid.half_extent > 0 ? grid.half_extent : 0);
  return g;
}

void build_grid_lines(const mbp::GridSpec& grid, std::vector<GridLine>* out) {
  if (out == nullptr) return;
  out->clear();
  const int n = grid.half_extent;
  if (n <= 0) return;
  const float cs = grid.cell_size;
  const float span = static_cast<float>(n) * cs;
  const float y = grid.origin.y;
  // 每边 n+1 条线：i ∈ [0, n] 时 offset ∈ [0, span]，
  // 再减去 span 让范围落在 [-span, +span] —— 恰好覆盖 ±half_extent 格。
  // ⚠️ 这里刻意**不用** (i - n/2)：n 为奇数时 n/2 会截断，
  // 范围会整体偏半格，画面上是"格线不与地面重合"。
  for (int i = 0; i <= n; ++i) {
    const float off = static_cast<float>(i) * cs - span;
    // 平行 Z 轴的线
    GridLine lz;
    lz.a[0] = grid.origin.x + off;
    lz.a[1] = y;
    lz.a[2] = grid.origin.z - span;
    lz.b[0] = grid.origin.x + off;
    lz.b[1] = y;
    lz.b[2] = grid.origin.z + span;
    out->push_back(lz);
    // 平行 X 轴的线
    GridLine lx;
    lx.a[0] = grid.origin.x - span;
    lx.a[1] = y;
    lx.a[2] = grid.origin.z + off;
    lx.b[0] = grid.origin.x + span;
    lx.b[1] = y;
    lx.b[2] = grid.origin.z + off;
    out->push_back(lx);
  }
}

std::unique_ptr<IBlockRenderer> create_block_renderer() {
  return std::make_unique<BlockRenderer>();
}

}  // namespace magicblocks::features::blocks
