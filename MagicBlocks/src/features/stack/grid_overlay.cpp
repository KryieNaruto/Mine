// MagicBlocks L4 —— 魔法叠叠乐：网格覆盖层实现
//
// 一律使用公共接口：建管线走 create_pipeline(desc)，收集走 IOverlay2D，
// 录制走 ICommandList 的标准序列。没有任何后端私有头。
#include "magicblocks/features/stack/grid_overlay.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "magicblocks/primitives/alloc.h"
#include "magicblocks/resources/command.h"
#include "magicblocks/resources/pipeline.h"
#include "magicblocks/resources/shader_reflection.h"  // entry_point_name_for_symbol
#include "magicblocks_shaders.h"

namespace magicblocks::features::stack {

namespace {

namespace mbp = primitives;
namespace res = resources;
namespace reflect = res::reflect;

// t34 B：overlay2dVS 的 viewport 常量迁到 UBO 后落在 set=0 / binding=0
// （overlay2dVS 在此之前没有任何描述符槽位，0 号不会被占用）。
constexpr res::u32 kOverlayUboBinding = 0;

std::uint8_t to_u8(float v) {
  if (!(v > 0.0f)) return 0;
  if (v >= 1.0f) return 255;
  return static_cast<std::uint8_t>(v * 255.0f + 0.5f);
}

// 覆盖层顶点布局：由 reflection（overlay2dVS 的顶点流）+ OverlayVertex 的字段
// 台账对账得出（t52-D6）。
//
// 历史：这里曾经手抄 location 0/1、format、offset 0/8、stride
// sizeof(OverlayVertex) —— 与 primitives/mesh.cpp、l3_cli、cube_demo 各抄一份，
// 四份互相独立。改 shader 的顶点输入时，四份里能对上的那几份静默继续工作，
// 对不上的那几份静默画错（Vulkan 只按 offset 取字节，不校验语义）。
//
// 现在：读反射、与 kOverlayVertexFields 逐字段对账。失败返回空布局 ——
// 调用方据此大声失败，而不是用一份手抄的布局建管线。
res::VertexLayout overlay_vertex_layout() {
  const auto binding =
      reflect::cpu_vertex_binding<mbp::OverlayVertex>("primitives::OverlayVertex",
                                                      mbp::kOverlayVertexFields, 0);
  auto bound = reflect::bind_cpu_vertex_stream(
      reflect::EntryKey{"overlay", "overlay2dVS", "vertex"}, binding);
  if (!bound.ok()) {
    std::fprintf(stderr, "[MagicBlocks] grid_overlay overlay_vertex_layout: %s\n",
                 bound.status().message.c_str());
    return res::VertexLayout{};
  }
  res::VertexLayout lay;
  res::VertexInputBinding vb;
  vb.binding = bound.value().binding;
  vb.stride = bound.value().stride;
  vb.instanced = bound.value().instanced;
  lay.bindings.push_back(vb);
  lay.attributes = bound.value().attributes;
  lay.reflected = true;
  return lay;
}

std::uint64_t fnv1a(const void* data, std::size_t n, std::uint64_t seed) {
  const auto* p = static_cast<const std::uint8_t*>(data);
  std::uint64_t h = seed;
  for (std::size_t i = 0; i < n; ++i) {
    h ^= static_cast<std::uint64_t>(p[i]);
    h *= 1099511628211ull;
  }
  return h;
}

class GridOverlay final : public IGridOverlay {
 public:
  StackStatus create_passes(IRenderDevice* device, std::uint32_t samples) override {
    if (device == nullptr) return StackStatus::Fail(StackCode::OutOfGrid, "create_passes: device 为空");
    device_ = device;

    res::PipelineDesc d;
    d.vertexLayout = overlay_vertex_layout();
    {
      res::ShaderModule m;
      m.stage = res::ShaderStage::Vertex;
      m.spirv = reinterpret_cast<const std::uint8_t*>(shaders::kOverlay2dVS);
      m.size_bytes = shaders::kOverlay2dVSSize;
      m.entry_point = resources::reflect::entry_point_name_for_symbol("kOverlay2dVS");
      d.stages.push_back(m);
    }
    {
      res::ShaderModule m;
      m.stage = res::ShaderStage::Fragment;
      m.spirv = reinterpret_cast<const std::uint8_t*>(shaders::kOverlay2dFS);
      m.size_bytes = shaders::kOverlay2dFSSize;
      m.entry_point = resources::reflect::entry_point_name_for_symbol("kOverlay2dFS");
      d.stages.push_back(m);
    }
    // 预乘 alpha（frag 里 outColor = vec4(rgb*a, a)），混合因子要配套。
    d.blend.enabled = true;
    d.blend.src_color = res::BlendFactor::One;
    d.blend.dst_color = res::BlendFactor::OneMinusSrcAlpha;
    d.blend.src_alpha = res::BlendFactor::One;
    d.blend.dst_alpha = res::BlendFactor::OneMinusSrcAlpha;
    // 覆盖层永远盖在积木之上：关深度测试、不写深度。
    // **不写 depthConstWrite**（D-VX-4′）。
    //
    // ⚠️ depthWrite **必须**是 true（2026-11-12 深度修复时踩到）。
    //
    // vulkan_render_device.cpp 的 create_pipeline 这样派生管线的附件形状：
    //   shape.has_depth = samples > 0 && (depthTest || depthWrite || depthConstWrite)
    // 三个开关全 false ⇒ 这条管线**内建 render pass 没有深度附件**。
    // 而它被录在一条 `with_depth = true` 的目标上（见 l3_cli/main.cpp:2637）——
    // 管线与 pass 的深度附件项不兼容，Vulkan 就把这条绘制命令**静默丢弃**：
    // 不报错、不崩溃，网格指示就是不出现（或整帧变清屏色）。
    //
    // 这里要的语义是"深度不裁决、也不改深度"，depthWrite=true 配合
    // depthTest=false 恰好表达这一点：不比较、但附件挂在管线状态里（写操作本身
    // 因为 pass 里这是最后一个 pass 且后续不读深度而无副作用）。
    // 同样的取舍见 features/stack/stack_render.cpp 的 inner_pipeline_desc。
    d.depth.depthTest = false;
    d.depth.depthWrite = true;
    d.raster.cull = res::CullMode::None;
    d.samples = samples > 1 ? samples : 1;
    d.primitive = res::PrimitiveType::TriangleList;
    // 【t34 B：viewport_size 从 push constant 迁到 UBO】
    // 块由 shader 的 `[[vk::binding(0,0)]] ConstantBuffer<overlay2dVSOverlayPush>`
    // 声明，槽位表直出反射（binding 号、块大小都不手写）。
    //
    // 注意块大小是 **16** 而不是 8：std430 下 `{vec2}` 是 8 字节（SPIR-V 里
    // 唯一成员 Offset 0），但 std140 下结构体尺寸要对齐到 16。
    // 反射的 uniform_block_bytes 是后者（16），后端的
    // `bytes_used < uniform_block_bytes` 按 16 校验 —— 按 8 开缓冲会被硬拒。
    // 前 8 字节有效、后 8 字节补 0。
    d.push_constant_bytes = 0;
    {
      auto slots = resources::reflect::make_descriptor_slots(
          resources::reflect::EntryKey{"overlay", "overlay2dVS", "vertex"});
      if (!slots.ok()) {
        return StackStatus::Fail(StackCode::OutOfGrid,
                                 "覆盖层反射取槽位失败: " + slots.status().message);
      }
      d.descriptorSlots = slots.take();
      const res::DescriptorSlot* ubo =
          res::find_descriptor_slot_in_set(d.descriptorSlots, 0, kOverlayUboBinding);
      if (ubo == nullptr || ubo->kind != res::DescriptorKind::UniformBuffer) {
        return StackStatus::Fail(StackCode::OutOfGrid,
                                 "覆盖层管线: 反射里 binding " +
                                     std::to_string(kOverlayUboBinding) +
                                     " 不是 uniform buffer 槽位");
      }
      ubo_bytes_ = ubo->uniform_block_bytes;
    }

    auto p = device->create_pipeline(d);
    if (!p.ok()) {
      return StackStatus::Fail(StackCode::OutOfGrid, "创建覆盖层管线失败: " + p.message());
    }
    pipeline_ = std::move(p).take();

    std::uint64_t h = 0x4F564C59ull;  // 'OVLY'
    h = fnv1a(&d.depth.depthTest, sizeof(d.depth.depthTest), h);
    h = fnv1a(&d.depth.depthWrite, sizeof(d.depth.depthWrite), h);
    h = fnv1a(&d.raster.cull, sizeof(d.raster.cull), h);
    h = fnv1a(&d.samples, sizeof(d.samples), h);
    h = fnv1a(&d.push_constant_bytes, sizeof(d.push_constant_bytes), h);
    hash_ = h;
    return StackStatus::Ok_();
  }

  IPipeline* pipeline() const override { return pipeline_.get(); }
  std::uint64_t pipeline_hash() const override { return hash_; }

  void set_style(const GridOverlayStyle& style) override { style_ = style; }
  const GridOverlayStyle& style() const override { return style_; }

  StackStatus collect(mbp::IOverlay2D& overlay, const GridSpec& grid,
                      const GridProjector& proj, const StackOverlayDesc& desc) override {
    stats_ = StackOverlayStats{};

    // ---- ③ 光标格（先收，覆盖在上，但绘制顺序由 push 顺序决定）----
    // 实际绘制顺序：① 网格线 → ② 锁定层 → ③ 光标。因为都是半透明混合，
    // 顺序会改变最终颜色，所以顺序本身是契约的一部分。

    // ---- ① 底层网格线：在 active_layer 的**顶面**铺一层细网格 ----
    if (desc.draw_grid_lines) {
      const float y_top = grid.origin[1] + (static_cast<float>(desc.active_layer) + 1.0f) * grid.cell_size;
      const int n = grid.half_extent;
      const float x0 = grid.origin[0] - static_cast<float>(n) * grid.cell_size;
      const float x1 = grid.origin[0] + static_cast<float>(n) * grid.cell_size;
      const float z0 = grid.origin[2] - static_cast<float>(n) * grid.cell_size;
      const float z1 = grid.origin[2] + static_cast<float>(n) * grid.cell_size;

      // 沿 x 方向的线（固定 z），共 2n+1 条
      for (int i = 0; i <= 2 * n; ++i) {
        const float z = z0 + static_cast<float>(i) * grid.cell_size;
        float ax = 0.0f, ay = 0.0f, bx = 0.0f, by = 0.0f;
        const float pa[3] = {x0, y_top, z};
        const float pb[3] = {x1, y_top, z};
        if (!proj.project(pa, &ax, &ay) || !proj.project(pb, &bx, &by)) continue;
        mbp::LineDesc ln;
        ln.from = {ax, ay};
        ln.to = {bx, by};
        ln.width_px = style_.grid_line_px;
        ln.color = style_.grid_line;
        overlay.push_line(ln);
        ++stats_.line_count;
      }
      // 沿 z 方向的线（固定 x）
      for (int i = 0; i <= 2 * n; ++i) {
        const float x = x0 + static_cast<float>(i) * grid.cell_size;
        float ax = 0.0f, ay = 0.0f, bx = 0.0f, by = 0.0f;
        const float pa[3] = {x, y_top, z0};
        const float pb[3] = {x, y_top, z1};
        if (!proj.project(pa, &ax, &ay) || !proj.project(pb, &bx, &by)) continue;
        mbp::LineDesc ln;
        ln.from = {ax, ay};
        ln.to = {bx, by};
        ln.width_px = style_.grid_line_px;
        ln.color = style_.grid_line;
        overlay.push_line(ln);
        ++stats_.line_count;
      }
    }

    // ---- ② 锁定层高亮：把整层铺一个半透明色板 + 描边 ----
    if (desc.draw_locked_layer) {
      const float y_top = grid.origin[1] + (static_cast<float>(desc.active_layer) + 1.0f) * grid.cell_size;
      const int n = grid.half_extent;
      const float x0 = grid.origin[0] - static_cast<float>(n) * grid.cell_size;
      const float x1 = grid.origin[0] + static_cast<float>(n) * grid.cell_size;
      const float z0 = grid.origin[2] - static_cast<float>(n) * grid.cell_size;
      const float z1 = grid.origin[2] + static_cast<float>(n) * grid.cell_size;

      std::vector<float> xs, ys;
      const float corners[4][3] = {{x0, y_top, z0}, {x1, y_top, z0}, {x1, y_top, z1}, {x0, y_top, z1}};
      bool all_ok = true;
      for (int i = 0; i < 4; ++i) {
        float px = 0.0f, py = 0.0f;
        if (!proj.project(corners[i], &px, &py)) {
          all_ok = false;
          break;
        }
        xs.push_back(px);
        ys.push_back(py);
      }
      if (all_ok) {
        mbp::RectDesc r;
        r.min = {*std::min_element(xs.begin(), xs.end()), *std::min_element(ys.begin(), ys.end())};
        r.max = {*std::max_element(xs.begin(), xs.end()), *std::max_element(ys.begin(), ys.end())};
        r.color = style_.locked_fill;
        r.border_px = 0.0f;
        overlay.push_rect(r);
        ++stats_.rect_count;

        mbp::RectDesc edge = r;
        edge.color = style_.locked_edge;
        edge.border_px = style_.locked_edge_px;
        overlay.push_rect(edge);
        ++stats_.rect_count;
      }
    }

    // ---- ③ 光标格 ----
    if (desc.has_cursor) {
      float corners[4][3];
      cell_top_quad(grid, desc.cursor, corners);
      float px[4] = {0.0f, 0.0f, 0.0f, 0.0f};
      float py[4] = {0.0f, 0.0f, 0.0f, 0.0f};
      bool ok = true;
      for (int i = 0; i < 4; ++i) {
        if (!proj.project(corners[i], &px[i], &py[i])) {
          ok = false;
          break;
        }
      }
      if (ok) {
        mbp::RectDesc r;
        r.min = {*std::min_element(px, px + 4), *std::min_element(py, py + 4)};
        r.max = {*std::max_element(px, px + 4), *std::max_element(py, py + 4)};
        r.color = style_.cursor_fill;
        r.border_px = 0.0f;
        overlay.push_rect(r);
        ++stats_.rect_count;

        mbp::RectDesc edge = r;
        edge.color = style_.cursor_edge;
        edge.border_px = style_.cursor_edge_px;
        overlay.push_rect(edge);
        ++stats_.rect_count;
      }
    }

    // 光标格中心再点一个十字，让"在哪一格"在小尺寸下也一眼可辨。
    if (desc.has_cursor) {
      float corners[4][3];
      cell_top_quad(grid, desc.cursor, corners);
      float cx3 = 0.0f, cy3 = 0.0f, cz3 = 0.0f;
      for (int i = 0; i < 4; ++i) {
        cx3 += corners[i][0];
        cy3 += corners[i][1];
        cz3 += corners[i][2];
      }
      cx3 *= 0.25f;
      cy3 *= 0.25f;
      cz3 *= 0.25f;
      float px = 0.0f, py = 0.0f;
      {
        const float c3[3] = {cx3, cy3, cz3};
        if (proj.project(c3, &px, &py)) {
          const float r_px = 5.0f;
          mbp::LineDesc h;
          h.from = {px - r_px, py};
          h.to = {px + r_px, py};
          h.width_px = style_.cursor_edge_px;
          h.color = style_.cursor_edge;
          overlay.push_line(h);
          mbp::LineDesc v;
          v.from = {px, py - r_px};
          v.to = {px, py + r_px};
          v.width_px = style_.cursor_edge_px;
          v.color = style_.cursor_edge;
          overlay.push_line(v);
          stats_.line_count += 2;
        }
      }
    }

    return StackStatus::Ok_();
  }

  StackStatus record(ICommandList& cmd, const mbp::OverlayGeometry& geo, std::uint32_t width,
                     std::uint32_t height, OverlayBuffers* out_buffers) override {
    stats_.vertex_count = static_cast<std::uint32_t>(geo.vertices.size());
    stats_.index_count = static_cast<std::uint32_t>(geo.indices.size());
    if (geo.vertices.empty() || geo.indices.empty()) {
      // 没东西画 → 不 draw。draw_calls 保持 0（drew=false），因为"空帧也画一次"
      // 是纯粹浪费，且会让"覆盖层是否真的画了"这个观测失去意义。
      return StackStatus::Fail(StackCode::EmptyStroke, "record: 覆盖层几何为空");
    }
    if (pipeline_ == nullptr) {
      return StackStatus::Fail(StackCode::OutOfGrid, "record: 尚未 create_passes");
    }
    if (device_ == nullptr) {
      return StackStatus::Fail(StackCode::OutOfGrid, "record: 没有设备");
    }

    // 顶点缓冲
    res::BufferDesc vbd;
    vbd.size = geo.vertices.size() * sizeof(mbp::OverlayVertex);
    vbd.usage = res::BufferUsage::Vertex;
    auto vb = device_->create_buffer(vbd);
    if (!vb.ok()) {
      return StackStatus::Fail(StackCode::OutOfGrid, "创建覆盖层顶点缓冲失败: " + vb.message());
    }
    std::unique_ptr<res::IBuffer> vown = std::move(vb).take();
    res::IBuffer* vbuf = vown.get();
    if (!vbuf->upload(geo.vertices.data(), vbd.size).ok()) {
      return StackStatus::Fail(StackCode::OutOfGrid, "上传覆盖层顶点失败");
    }
    vbuf->flush_pending();

    res::BufferDesc ibd;
    ibd.size = geo.indices.size() * sizeof(std::uint32_t);
    ibd.usage = res::BufferUsage::Index;
    auto ib = device_->create_buffer(ibd);
    if (!ib.ok()) {
      return StackStatus::Fail(StackCode::OutOfGrid, "创建覆盖层索引缓冲失败: " + ib.message());
    }
    std::unique_ptr<res::IBuffer> iown = std::move(ib).take();
    res::IBuffer* ibuf = iown.get();
    if (!ibuf->upload(geo.indices.data(), ibd.size).ok()) {
      return StackStatus::Fail(StackCode::OutOfGrid, "上传覆盖层索引失败");
    }
    ibuf->flush_pending();

    if (auto s = cmd.bind_pipeline(pipeline_.get(), hash_); !s.ok()) {
      return StackStatus::Fail(StackCode::OutOfGrid, "bind 覆盖层管线失败: " + s.message);
    }
    res::Viewport vp;
    vp.width = static_cast<float>(width);
    vp.height = static_cast<float>(height);
    vp.min_depth = 0.0f;
    vp.max_depth = 1.0f;
    if (auto s = cmd.set_viewport(vp); !s.ok()) {
      return StackStatus::Fail(StackCode::OutOfGrid, "set_viewport 失败: " + s.message);
    }
    res::ScissorRect sr;
    sr.width = width;
    sr.height = height;
    if (auto s = cmd.set_scissor(sr); !s.ok()) {
      return StackStatus::Fail(StackCode::OutOfGrid, "set_scissor 失败: " + s.message);
    }

    struct OverlayPush {
      float viewport[2];
    } pc{};
    pc.viewport[0] = static_cast<float>(width);
    pc.viewport[1] = static_cast<float>(height);

    // 【t34 B】八个字节的 viewport 从 push constant 改成 UBO。
    //
    // 每帧一次：record() 每帧只被调用一次（对应一次覆盖层 draw），
    // 写入落在当前 in-flight 帧共享的那份描述符集上 —— 逐 draw 变化会被
    // 静默覆盖，所以这个前提必须成立。这里成立。
    //
    // 缓冲按反射的块大小（16）开，只写前 8 字节，后 8 字节由 vector 初始化补 0。
    // 不能让 upload 只给 8 字节而缓冲是 16：后端按 bytes_used=buf->size() 写描述符，
    // 那 8 字节会是不确定的旧内存。
    {
      res::IMemoryAllocator* alloc = device_->memory_allocator();
      if (alloc == nullptr) {
        return StackStatus::Fail(StackCode::OutOfGrid, "覆盖层 UBO: 设备没有内存分配器");
      }
      // Uniform 是独立的桶，与 Vertex/Index 分开预取。
      if (auto rs = alloc->reserve_pages(res::MemoryKind::Uniform, 1); !rs.ok()) {
        return StackStatus::Fail(StackCode::OutOfGrid,
                                 "覆盖层 UBO: 预取 Uniform 页失败: " + rs.message);
      }
      std::vector<unsigned char> bytes(ubo_bytes_, 0u);
      if (sizeof(pc) > ubo_bytes_) {
        return StackStatus::Fail(StackCode::OutOfGrid,
                                 "覆盖层 UBO: 块大小 " + std::to_string(ubo_bytes_) +
                                     " 装不下 " + std::to_string(sizeof(pc)) + " 字节常量");
      }
      std::memcpy(bytes.data(), &pc, sizeof(pc));
      res::BufferDesc ubd;
      ubd.size = static_cast<res::u32>(ubo_bytes_);
      ubd.usage = res::BufferUsage::Uniform;
      auto ub = device_->create_buffer(ubd);
      if (!ub.ok()) {
        return StackStatus::Fail(StackCode::OutOfGrid, "创建覆盖层 UBO 失败: " + ub.message());
      }
      if (auto us = ub.value()->upload(bytes.data(), ubd.size); !us.ok()) {
        return StackStatus::Fail(StackCode::OutOfGrid, "上传覆盖层 UBO 失败: " + us.message);
      }
      ub.value()->flush_pending();
      if (auto s = cmd.bind_uniform_buffer(ub.value()->id(), kOverlayUboBinding); !s.ok()) {
        return StackStatus::Fail(StackCode::OutOfGrid, "绑定覆盖层 UBO 失败: " + s.message);
      }
      // 命令流只记句柄：缓冲必须活到 submit 之后，交给调用方保管。
      if (out_buffers != nullptr) out_buffers->uniform = ub.take();
    }

    if (auto s = cmd.bind_vertex_buffer(vbuf->id(), 0, 0); !s.ok()) {
      return StackStatus::Fail(StackCode::OutOfGrid, "bind 覆盖层顶点缓冲失败: " + s.message);
    }
    if (auto s = cmd.bind_index_buffer(ibuf->id(), res::IndexFormat::UInt32, 0); !s.ok()) {
      return StackStatus::Fail(StackCode::OutOfGrid, "bind 覆盖层索引缓冲失败: " + s.message);
    }

    res::DrawArgs da;
    da.index_count = static_cast<std::uint32_t>(geo.indices.size());
    da.instance_count = 1;
    if (auto s = cmd.draw_indexed(da); !s.ok()) {
      return StackStatus::Fail(StackCode::OutOfGrid, "覆盖层 draw_indexed 失败: " + s.message);
    }
    ++stats_.draw_calls;
    stats_.drew = true;
    // 缓冲交给调用方：命令流只记句柄，缓冲必须活到 submit 之后。
    if (out_buffers != nullptr) {
      out_buffers->vertex = std::move(vown);
      out_buffers->index = std::move(iown);
    }
    return StackStatus::Ok_();
  }

  const StackOverlayStats& stats() const override { return stats_; }
  void reset_stats() override { stats_ = StackOverlayStats{}; }

 private:
  IRenderDevice* device_ = nullptr;
  std::unique_ptr<res::IPipeline> pipeline_;
  std::uint64_t hash_ = 0;
  GridOverlayStyle style_{};
  // t34 B：viewport 块的字节数，建管线时从反射记下（std140 下是 16，不是 8）。
  std::uint64_t ubo_bytes_ = 0;
  StackOverlayStats stats_{};
};

}  // namespace

bool GridProjector::project(const float world[3], float* out_x, float* out_y) const {
  const float* m = view_proj;
  const float x = world[0], y = world[1], z = world[2];
  // 列主序乘法
  const float cx = m[0] * x + m[4] * y + m[8] * z + m[12];
  const float cy = m[1] * x + m[5] * y + m[9] * z + m[13];
  const float cw = m[3] * x + m[7] * y + m[11] * z + m[15];
  if (!(cw > 1e-6f)) return false;  // 点在相机背后
  const float ndc_x = cx / cw;
  const float ndc_y = cy / cw;
  if (out_x) *out_x = (ndc_x * 0.5f + 0.5f) * static_cast<float>(width);
  if (out_y) *out_y = (1.0f - (ndc_y * 0.5f + 0.5f)) * static_cast<float>(height);
  return true;
}

void cell_top_quad(const GridSpec& grid, const Cell& cell, float out_corners[4][3]) {
  const float cs = grid.cell_size;
  const float x0 = grid.origin[0] + static_cast<float>(cell.x) * cs;
  const float x1 = x0 + cs;
  const float z0 = grid.origin[2] + static_cast<float>(cell.z) * cs;
  const float z1 = z0 + cs;
  const float y = grid.origin[1] + (static_cast<float>(cell.y) + 1.0f) * cs;
  out_corners[0][0] = x0; out_corners[0][1] = y; out_corners[0][2] = z0;
  out_corners[1][0] = x1; out_corners[1][1] = y; out_corners[1][2] = z0;
  out_corners[2][0] = x1; out_corners[2][1] = y; out_corners[2][2] = z1;
  out_corners[3][0] = x0; out_corners[3][1] = y; out_corners[3][2] = z1;
}

std::unique_ptr<IGridOverlay> create_grid_overlay() {
  return std::make_unique<GridOverlay>();
}

}  // namespace magicblocks::features::stack
