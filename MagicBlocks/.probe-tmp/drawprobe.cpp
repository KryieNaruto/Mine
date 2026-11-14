// 探针：复刻 model_cli 的绘制路径，逐步打印中间事实，定位"空图"。
// 关键测量：
//   1. 网格顶点/索引缓冲 read() 回来的前几个顶点（判断 CPU 侧写入是否真的生效）
//   2. 索引缓冲前 12 个索引
//   3. view_proj 矩阵
//   4. 渲染结果的像素统计（非背景像素数）
#include <cmath>
#include <cstdio>
#include <cstring>
#include <memory>
#include <vector>

#include "backend/vulkan/vulkan_target.h"
#include "core/image_io.h"
#include "magicblocks/device/render_device.h"
#include "magicblocks/primitives/batch.h"
#include "magicblocks/primitives/camera.h"
#include "magicblocks/primitives/mesh_loader.h"
#include "magicblocks/primitives/model_catalog.h"
#include "magicblocks/primitives/types.h"
#include "magicblocks/resources/buffer.h"
#include "magicblocks/resources/command.h"
#include "magicblocks/resources/pipeline.h"
#include "magicblocks/resources/shader_reflection.h"
#include "magicblocks_shaders.h"

namespace dev = magicblocks::device;
namespace res = magicblocks::resources;
namespace mbp = magicblocks::primitives;

static res::PipelineDesc scene_pipeline_desc(int msaa, const std::vector<std::uint8_t>& vs_bytes) {
  res::PipelineDesc d;
  const res::reflect::EntryKey vs_key{"scene", "l3SceneVS", "vertex"};
  auto layout = res::reflect::make_vertex_layout(vs_key);
  if (!layout.ok()) {
    printf("FAIL layout: %s\n", layout.status().message.c_str());
    std::abort();
  }
  d.vertexLayout = layout.value();
  {
    res::ShaderModule m;
    m.stage = res::ShaderStage::Vertex;
    m.spirv = vs_bytes.empty()
                  ? reinterpret_cast<const std::uint8_t*>(magicblocks::shaders::kL3SceneVS)
                  : vs_bytes.data();
    m.size_bytes = vs_bytes.empty() ? magicblocks::shaders::kL3SceneVSSize : vs_bytes.size();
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
  d.blend.enabled = false;
  d.depth.depthTest = true;
  d.depth.depthWrite = true;
  d.raster.cull = res::CullMode::None;
  d.samples = static_cast<res::u32>(msaa > 1 ? msaa : 1);
  d.primitive = res::PrimitiveType::TriangleList;
  auto push = res::reflect::max_push_constant_bytes(d.stages.data(),
                                                    static_cast<res::u32>(d.stages.size()));
  if (!push.ok()) std::abort();
  d.push_constant_bytes = push.value();
  return d;
}

int main(int argc, char** argv) {
  const char* path = argc > 1 ? argv[1] : "assets/res/models/bunny.obj";
  const char* name = argc > 2 ? argv[2] : "bunny";
  const int w = 320, h = 240;
  const bool use_identity = (argc > 3 && std::strcmp(argv[3], "--identity") == 0);
  const bool use_transpose = (argc > 3 && std::strcmp(argv[3], "--transpose") == 0);
  const bool use_colmajor_vs = (argc > 3 && std::strcmp(argv[3], "--colmajor-vs") == 0);
  std::vector<std::uint8_t> vs_override;
  if (use_colmajor_vs) {
    FILE* f = std::fopen(".probe-tmp/l3SceneVS_rowmajor.spv", "rb");
    if (f == nullptr) { printf("无法打开 colmajor spv\n"); return 1; }
    std::fseek(f, 0, SEEK_END);
    const long n = std::ftell(f);
    std::fseek(f, 0, SEEK_SET);
    vs_override.resize((size_t)n);
    std::fread(vs_override.data(), 1, (size_t)n, f);
    std::fclose(f);
    printf("using ColMajor l3SceneVS (%ld bytes)\n", n);
  }

  dev::DeviceDesc dd;
  dd.app_name = "drawprobe";
  dd.require_software_rasterizer = true;
  auto dev_r = dev::create_render_device(dd);
  if (!dev_r.ok()) { printf("no device: %s\n", dev_r.message().c_str()); return 1; }
  dev::IRenderDevice* device = dev_r.value().get();
  {
    res::IMemoryAllocator* alloc = device->memory_allocator();
    if (alloc == nullptr) { printf("no allocator\n"); return 1; }
    for (res::MemoryKind k :
         {res::MemoryKind::Vertex, res::MemoryKind::Index, res::MemoryKind::Staging}) {
      if (auto s = alloc->reserve_pages(k, 4); !s.ok()) {
        printf("reserve fail: %s\n", s.message.c_str());
        return 1;
      }
    }
  }

  dev::TargetDesc td;
  td.kind = dev::TargetDesc::Kind::Offscreen;
  td.extent = {static_cast<dev::u32>(w), static_cast<dev::u32>(h)};
  td.with_depth = true;
  td.format = dev::Format::RGBA8_UNORM;
  auto tgt = device->create_offscreen_target(td);
  if (!tgt.ok()) { printf("target fail: %s\n", tgt.message().c_str()); return 1; }

  mbp::ModelNormalize norm;
  norm.enabled = true;
  norm.target_diagonal = 1.0f;
  auto model = mbp::load_and_upload_model(*device, path, name, norm);
  if (!model.ok()) { printf("load fail: %s\n", model.message().c_str()); return 1; }
  const mbp::IMesh* mesh = model.value()->mesh();
  printf("mesh: vertices=%u indices=%u\n", mesh->vertex_count(), mesh->index_count());
  {
    const mbp::Box& b = mesh->bounds();
    const mbp::Vec3 c = b.center();
    printf("bounds: empty=%d radius=%f center=(%f,%f,%f) min=(%f,%f,%f) max=(%f,%f,%f)\n",
           (int)b.empty, b.radius(), c.x, c.y, c.z, b.min.x, b.min.y, b.min.z, b.max.x,
           b.max.y, b.max.z);
  }

  // ---- 回读顶点缓冲前 3 个顶点（pos 3 float / pad / nrm 3 / pad / RGBA8 / uv2+pad）
  const res::IBuffer* vb = mesh->vertex_buffer();
  const res::IBuffer* ib = mesh->index_buffer();
  printf("vb size=%llu ib size=%llu\n", (unsigned long long)vb->size(),
         (unsigned long long)ib->size());
  std::vector<std::uint8_t> vraw(sizeof(mbp::Vertex) * 3, 0);
  if (vb->read(vraw.data(), 0, vraw.size()).ok()) {
    for (int i = 0; i < 3; ++i) {
      const auto* base = vraw.data() + i * sizeof(mbp::Vertex);
      const float* px = reinterpret_cast<const float*>(base + 0);
      const float* nx = reinterpret_cast<const float*>(base + 16);
      const std::uint8_t* cr = base + 32;
      const float* ux = reinterpret_cast<const float*>(base + 36);
      printf("  v[%d] pos=(%f,%f,%f) nrm=(%f,%f,%f) col=(%u,%u,%u,%u) uv=(%f,%f)\n", i, px[0],
             px[1], px[2], nx[0], nx[1], nx[2], cr[0], cr[1], cr[2], cr[3], ux[0], ux[1]);
    }
  } else {
    printf("  vb read FAILED\n");
  }
  std::uint32_t idx[12] = {0};
  if (ib->read(idx, 0, sizeof(idx)).ok()) {
    printf("  idx[0..11] =");
    for (int i = 0; i < 12; ++i) printf(" %u", idx[i]);
    printf("\n");
  } else {
    printf("  ib read FAILED\n");
  }

  // ---- 相机（与 model_cli 同口径）
  const float half_size = mesh->bounds().empty ? 0.5f : mesh->bounds().radius();
  const float safe_half = half_size > 1e-6f ? half_size : 0.5f;
  mbp::CameraDesc cd;
  cd.kind = mbp::ProjectionKind::Perspective;
  cd.fov_y_degrees = 45.0f;
  cd.near_plane = 0.05f;
  cd.far_plane = 100.0f;
  cd.viewport = {static_cast<mbp::u32>(w), static_cast<mbp::u32>(h)};
  auto camera = mbp::create_camera();
  camera->set_desc(cd);
  const float half_fov_tan = std::tan(45.0f * 0.5f * 3.14159265358979323846f / 180.0f);
  const float dist = (safe_half / half_fov_tan) * 1.15f;
  mbp::CameraPose pose;
  pose.position = {dist * 0.45f, dist * 0.32f, dist * 1.0f};
  pose.target = {0.0f, 0.0f, 0.0f};
  pose.up = {0.0f, 1.0f, 0.0f};
  camera->set_pose(pose);
  printf("dist=%f\n", dist);
  printf("view_proj:");
  for (int i = 0; i < 16; ++i) printf(" %g", camera->view_proj_matrix().m[i]);
  printf("\n");

  // ---- 实例
  std::vector<mbp::InstanceAttribs> instances(1);
  mbp::InstanceAttribs& inst = instances[0];
  for (int i = 0; i < 16; ++i) inst.model[i] = 0.0f;
  inst.model[0] = inst.model[5] = inst.model[10] = inst.model[15] = 1.0f;
  inst.base_color[0] = 0.85f; inst.base_color[1] = 0.72f; inst.base_color[2] = 0.35f;
  inst.base_color[3] = 1.0f;
  inst.emissive[0] = inst.emissive[1] = inst.emissive[2] = 0.0f;
  inst.roughness = 0.6f; inst.metallic = 0.0f;
  res::BufferDesc ibd;
  ibd.size = sizeof(mbp::InstanceAttribs);
  ibd.usage = res::BufferUsage::Vertex;
  auto inst_buf = device->create_buffer(ibd);
  inst_buf.value()->upload(instances.data(), sizeof(mbp::InstanceAttribs));
  inst_buf.value()->flush_pending();

  auto pl = device->create_pipeline(scene_pipeline_desc(1, vs_override));
  if (!pl.ok()) { printf("pipeline fail: %s\n", pl.message().c_str()); return 1; }
  auto cmd = device->create_command_list();

  res::RenderPassDesc rp;
  rp.target = tgt.value().get();
  rp.clear_color = true;
  rp.clear_color_rgba[0] = 0.06f; rp.clear_color_rgba[1] = 0.07f;
  rp.clear_color_rgba[2] = 0.10f; rp.clear_color_rgba[3] = 1.0f;
  rp.clear_depth = true;
  rp.clear_depth_value = 1.0f;
  cmd.value()->begin_pass(rp);
  res::Viewport vp;
  vp.width = (float)w; vp.height = (float)h;
  vp.min_depth = 0.0f; vp.max_depth = 1.0f;
  cmd.value()->set_viewport(vp);
  res::ScissorRect sr;
  sr.width = (res::u32)w; sr.height = (res::u32)h;
  cmd.value()->set_scissor(sr);
  cmd.value()->bind_pipeline(pl.value().get(), pl.value()->hash());

  struct ScenePC { float view_proj[16]; float normal_matrix[16]; } pc{};
  std::memcpy(pc.view_proj, camera->view_proj_matrix().m, sizeof(float) * 16);
  // 实验开关：--identity 把 view_proj 换成单位矩阵。
  // 模型归一化后包围盒半径 0.5，落在 NDC 里就是屏幕中央一小块 ——
  // 这时如果能看到形状，说明顶点流进来了、问题在矩阵；看不到说明顶点没进来。
  if (use_identity) {
    for (int i = 0; i < 16; ++i) pc.view_proj[i] = 0.0f;
    pc.view_proj[0] = pc.view_proj[5] = pc.view_proj[10] = pc.view_proj[15] = 1.0f;
    printf("using identity view_proj\n");
  }
  // 实验开关：--transpose 把 view_proj 转置后再推。
  // 用来判定 shader 侧 mul(v, M) 与列主序存储之间的方向约定是否反了。
  if (use_transpose) {
    float t[16];
    for (int c = 0; c < 4; ++c) {
      for (int r = 0; r < 4; ++r) t[c * 4 + r] = pc.view_proj[r * 4 + c];
    }
    std::memcpy(pc.view_proj, t, sizeof(t));
    printf("using transposed view_proj\n");
  }
  pc.normal_matrix[0] = pc.normal_matrix[5] = pc.normal_matrix[10] = pc.normal_matrix[15] = 1.0f;
  cmd.value()->push_constants(cmd.value()->push_constant_stage_mask(), 0, sizeof(pc), &pc);

  cmd.value()->bind_vertex_buffer(vb->id(), 0, 0);
  cmd.value()->bind_vertex_buffer(inst_buf.value()->id(), 1, 0);
  cmd.value()->bind_index_buffer(ib->id(), res::IndexFormat::UInt32, 0);
  res::DrawArgs da;
  da.index_count = mesh->index_count();
  da.instance_count = 1;
  cmd.value()->draw_indexed(da);
  cmd.value()->end_pass();
  device->submit_command_list(*cmd.value());

  std::vector<std::uint8_t> rgba((size_t)w * h * 4, 0);
  tgt.value()->readback_rgba8(rgba.data(), rgba.size());
  // 清屏色 0.06/0.07/0.10 → RGBA8 实际落到 15/18/26（不是 15/17/25，
  // 写错这个数会让"全屏都是几何"这种假结论出现 —— 这正是上一轮踩过的坑）。
  const std::uint8_t bg[3] = {rgba[0], rgba[1], rgba[2]};
  printf("clear color as read back = %u,%u,%u\n", bg[0], bg[1], bg[2]);
  int nonbg = 0;
  for (int i = 0; i < w * h; ++i) {
    const std::uint8_t* p = rgba.data() + i * 4;
    if (p[0] != bg[0] || p[1] != bg[1] || p[2] != bg[2]) ++nonbg;
  }
  printf("non-background pixels = %d / %d\n", nonbg, w * h);
  // 顺手落盘，便于直接看图。
  magicblocks::ImageRgba8 img;
  img.width = (std::uint32_t)w;
  img.height = (std::uint32_t)h;
  img.pixels = rgba;
  std::string err;
  const char* out = use_colmajor_vs ? ".probe-tmp/drawprobe_colmajor.png" : use_identity ? ".probe-tmp/drawprobe_identity.png"
                     : use_transpose ? ".probe-tmp/drawprobe_transpose.png"
                                     : ".probe-tmp/drawprobe.png";
  if (magicblocks::write_png_rgba8(out, img, &err)) printf("wrote %s\n", out);
  else printf("write png failed: %s\n", err.c_str());
  return 0;
}
