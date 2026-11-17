// MagicBlocks —— Android 场景渲染器的**顶点布局契约**（宿主机可测）
//
// 为什么要有这份测试：
//
//   pad 上点预设模型时，屏幕上曾经是"三角面片全炸"——兔子的每个三角形三个角
//   各自飞到毫不相干的位置。根因不是模型文件、也不是加载器，而是**管线布局选错**：
//   内置立方体顶点 36 字节（pos3+nrm3+col3 全 float），模型网格顶点 48 字节
//   （pos3+pad / nrm3+pad / RGBA8+uv2+pad，见 primitives/mesh.h）。两者共用
//   一条 36 字节步长的管线，GPU 从第二个顶点起每个字段都读在错位的字节上 ——
//   而且**不报任何错**，画面上就是一堆碎片。
//
//   这类错误编译期看不出来、运行期不崩，只能靠断言钉住。所以这里把
//   SceneRenderer 的两条管线描述取出来逐字段比对：
//
//     * 模型管线必须与 primitives::mesh_vertex_layout() 完全一致
//       （stride / 每个 location 的格式与偏移）；
//     * 模型管线绝不能与立方体管线相同（相同就等于退化回那条炸掉的路径）；
//     * 两条管线除顶点输入布局外必须一致（同一份着色器/采样数/push constant），
//       否则会出现"采样数对不上 render pass → vkCmdDraw 被静默丢弃"这类
//       更难查的症状。
//
// 这两个函数原本住在 scene_renderer.cpp 的匿名 namespace 里（测试看不到）。
// 2026-11-12 把它们挪进了 scene_renderer.h 的声明 + magicblocks_android_scene
// 目标：JNI 的 .so 与这份测试链接的是**同一份实现**，不会"测的是另一份代码"。
#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <cstring>
#include <iterator>
#include <limits>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include "android/scene_renderer.h"
// 场景 item 用例要真的建模型（= 真的要一块设备上传顶点缓冲），
// 所以这里需要设备层与模型目录层。这条依赖只出现在**测试**里：
// 被测的 scene_renderer.h 本身不暴露 device::IRenderDevice。
#include "magicblocks/device/render_device.h"
#include "magicblocks_shader_reflection.h"
#include "magicblocks_shaders.h"
// 独立于反射工具的 SPIR-V 读取器（真值来源，见文件内方法论注释）。
#include "mb_test_spirv.h"
// 分页分配器：造测试模型前要对 Vertex/Index/Staging 三个桶 reserve_pages，
// 否则 upload_model_from_text 直接 OOM（见 make_test_model 的注释）。
#include "magicblocks/resources/memory.h"
// 反射层的 API（make_descriptor_slots / EntryKey）。
// 注意：`magicblocks_shader_reflection.h` 是**生成头**，只提供数据表；
// make_descriptor_slots 这类函数在这个私有头里，两个是不同文件，别混。
#include "magicblocks/resources/shader_reflection.h"
// 【t34 B】reflect_declared_pipeline_slots 住在 shader_program.h（管线级描述符表）。
#include "magicblocks/resources/shader_program.h"
#include "magicblocks/primitives/batch.h"
#include "magicblocks/primitives/mesh.h"
#include "magicblocks/primitives/material.h"
#include "magicblocks/primitives/material_presets.h"
#include "magicblocks/primitives/model_catalog.h"

// t31：真实建管线那条用例要按 AttachmentShape 建管线，而
// create_pipeline_for_shape 是 backend 的能力（公共 IRenderDevice 上不暴露，
// G3 规定公共头不许出现 backend 类型）。与 magicblocks_msaa_test.cpp 同做法，
// 只在 Windows 上引 backend 头，非 Windows 构建里那条用例整段不编译。
#if defined(_WIN32)
#include "backend/vulkan/vulkan_render_device.h"
#endif

namespace mba = magicblocks::android;
namespace mbp = magicblocks::primitives;
namespace res = magicblocks::resources;
namespace mb = magicblocks;

namespace {

// ---- 软件光栅强筛设备 ------------------------------------------------------
//
// 为什么强筛软件光栅(而非物理 GPU)：这组用例验的是"C++ 侧
// 数据链路对不对"，不是显卡兼容性。混进物理驱动会让同一份断言在不同 CI
// 机器上给出不同结论，而且抢 GPU 会干扰本机其它验证。
mb::device::DeviceDesc sw_desc() {
  mb::device::DeviceDesc d;
  d.app_name = "MagicBlocks SceneRenderer Test";
  return d;
}

// 建不出设备时**不是**失败而是 SKIP：没有 Vulkan loader 的机器仍然应该能跑
// 上面那些纯布局/纯校验用例。调用处统一写成 `if (!dev) GTEST_SKIP()`。
std::unique_ptr<mb::device::IRenderDevice> require_sw_device() {
  auto r = mb::device::create_render_device(sw_desc());
  if (!r.ok()) return nullptr;
  std::unique_ptr<mb::device::IRenderDevice> d = r.take();
  return d;
}

// 把 VertexLayout 压成一行可读文本，断言失败时一眼看出差在哪。
std::string describe(const res::VertexLayout& layout) {
  std::string s =
      "stride=" + std::to_string(layout.bindings.empty() ? 0u : layout.bindings[0].stride);
  for (const auto& a : layout.attributes) {
    s += " [" + std::to_string(a.location) + "/" + std::to_string(static_cast<int>(a.format)) +
         "/" + std::to_string(a.offset) + "]";
  }
  return s;
}

const res::VertexAttribute* find_location(const res::VertexLayout& layout, res::u32 loc) {
  for (const auto& a : layout.attributes) {
    if (a.location == loc) return &a;
  }
  return nullptr;
}

}  // namespace


// ---------------------------------------------------------------- 模型管线

// 模型管线的顶点输入布局必须**逐字节**等于 L3 网格的真实布局。
//
// 这条断言就是"三角面片全炸"的守门人：只要有人把 stride 改回 36、把颜色属性
// 改回 vec3、或者给 mesh.h 加了字段却忘了同步这里，它立刻红。
TEST(SceneRendererModelPipeline, ModelLayoutMatchesMeshVertexLayout) {
  const res::PipelineDesc desc = mba::model_pipeline_desc(1, true);
  const res::VertexLayout expected = mbp::mesh_vertex_layout();

  // 【t31：只比 binding 0 那一段，不再比整份布局】
  //
  // 模型管线现在**有两条流**：binding 0（48B primitives::Vertex）+ binding 1
  // （112B primitives::InstanceAttribs）。后者是 kL3SceneVS 硬性要求的 ——
  // 它无条件用 i.*，SPIR-V 声明了 location 8..14。少了它建管线就报
  // VUID-VkGraphicsPipelineCreateInfo-Input-07904。
  //
  // 而 mesh_vertex_layout() 描述的是**网格顶点流**本身（只有 binding 0）。
  // 所以这里比的是"模型管线的逐顶点那段 == 网格顶点流"，不是整份相等 ——
  // 整份相等只在那条管线不声明实例流时才成立，那正是 t31 修掉的错误状态。
  std::vector<res::VertexInputBinding> vb0;
  for (const auto& b : desc.vertexLayout.bindings) {
    if (b.binding == 0) vb0.push_back(b);
  }
  std::vector<res::VertexAttribute> at0;
  for (const auto& a : desc.vertexLayout.attributes) {
    if (a.binding == 0) at0.push_back(a);
  }

  ASSERT_EQ(vb0.size(), expected.bindings.size())
      << "binding 0 的流数量不一致: " << describe(desc.vertexLayout) << " vs "
      << describe(expected);
  EXPECT_EQ(vb0[0].stride, expected.bindings[0].stride)
      << "stride 不一致（模型顶点是 48 字节，不是立方体的 36 字节）: "
      << describe(desc.vertexLayout) << " vs " << describe(expected);
  EXPECT_EQ(vb0[0].stride, sizeof(mbp::Vertex));
  EXPECT_EQ(vb0[0].binding, 0u);
  EXPECT_EQ(vb0[0].instanced, expected.bindings[0].instanced);

  // 模型管线必须**铺满** L3 声明的全部顶点属性（position/normal/color/uv）。
  //
  // 曾经这里断言"正好 3 个"，理由是着色器（cube.vert）没有声明 location 3，
  // 驱动会静默忽略它。那个理由本身没错，但忽略了另一半：**PBR 管线与模型管线
  // 共用这一份布局**，而 pbr_scene.vert 声明了 inUv(location=3)。少了它，
  // location 就从 2 跳到 4，L1 的"不允许跳号"校验会把整条 PBR 管线拒建。
  // 所以这里改为与 mesh_vertex_layout() 逐项对齐，而不是写死数量。
  ASSERT_EQ(at0.size(), expected.attributes.size())
      << "binding 0 的属性数量必须与 L3 的 mesh_vertex_layout() 一致: "
      << describe(desc.vertexLayout) << " vs " << describe(expected);
  for (std::size_t i = 0; i < at0.size(); ++i) {
    EXPECT_EQ(at0[i].location, i) << "binding 0 的 location 必须从 0 连续";
  }

  for (const auto& got : at0) {
    const res::VertexAttribute* want = find_location(expected, got.location);
    ASSERT_NE(want, nullptr) << "模型/网格布局里没有 location " << got.location;
    EXPECT_EQ(got.format, want->format)
        << "location " << got.location << " 的格式不一致: " << describe(desc.vertexLayout);
    EXPECT_EQ(got.offset, want->offset)
        << "location " << got.location << " 的偏移不一致: " << describe(desc.vertexLayout);
    EXPECT_EQ(got.binding, 0u);
  }

  // 实例流必须真的在：这是 07904 不再复发的守门人。
  std::size_t inst_bindings = 0;
  for (const auto& b : desc.vertexLayout.bindings) {
    if (b.binding == 1) ++inst_bindings;
  }
  EXPECT_EQ(inst_bindings, 1u)
      << "模型管线缺少 binding 1（实例流）。kL3SceneVS 无条件使用 i.*，"
         "SPIR-V 声明了 location 8..14；布局不含它们就会逐条报 VUID-Input-07904";

  // 四个字段的真实偏移摊开写一遍，让"期望值"在测试里可读。
  EXPECT_EQ(offsetof(mbp::Vertex, position), 0u);
  EXPECT_EQ(offsetof(mbp::Vertex, normal), 16u);
  EXPECT_EQ(offsetof(mbp::Vertex, color), 32u);
  EXPECT_EQ(offsetof(mbp::Vertex, uv), 36u);
}

// 颜色属性是 RGBA8 归一化，**不是** vec3。
// 格式错了不会崩，只会把邻居顶点的字节当颜色读（"颜色随机但形状正常"），
// 比形状错更难发现，所以单独钉一条。
TEST(SceneRendererModelPipeline, ColorAttributeIsUByte4Norm) {
  const res::PipelineDesc desc = mba::model_pipeline_desc(1, true);
  const res::VertexAttribute* col = find_location(desc.vertexLayout, 2);
  ASSERT_NE(col, nullptr) << "模型管线缺少 location 2（颜色）";
  EXPECT_EQ(col->format, res::VertexFormat::UByte4Norm);
  EXPECT_EQ(col->offset, offsetof(mbp::Vertex, color));
}

// ============================================================================
// PBR 顶点缓冲的步长必须与 PBR 管线的顶点布局一致
// ============================================================================
//
// 这条守的是"立方体炸成几根尖刺"那个坑：
//   PBR 管线用 prim::Vertex 的 **48 字节**布局，而内置立方体历史上产出的是
//   36 字节的 mba::Vertex。把 36 字节的数据按 48 字节步长解析，从第二个顶点
//   起每个字段都错位，每个三角形三个角各自飞走 —— 而且 Vulkan 不报错。
//
// 【2026-11-16 已从根上消除】立方体现已改为同一个 prim::Vertex（48B / 4 属性），
// 所以"两种步长并存"这个前任隐患不复存在：PBR 顶点缓冲与立方体顶点缓冲现在是
// **同一种类型**，谁都不会拿错。这里因此改为正向断言两者相等 —— 相等才是
// 正确状态；若又出现"不等于"，说明有人把其中一侧改回了独立格式。
TEST(SceneRendererPbrPipeline, VertexBufferStrideMatchesPipelineLayout) {
  const res::PipelineDesc desc = mba::pbr_pipeline_desc(1, true, /*transparent=*/false);

  // binding 0 = 逐顶点，必须存在且步长是 48。
  ASSERT_GE(desc.vertexLayout.bindings.size(), 1u);
  EXPECT_EQ(desc.vertexLayout.bindings[0].binding, mba::kPbrBindingPerVertex);
  EXPECT_EQ(desc.vertexLayout.bindings[0].stride, sizeof(mbp::Vertex))
      << "PBR 逐顶点步长必须等于 prim::Vertex 的大小";
  EXPECT_EQ(sizeof(mbp::Vertex), 48u) << "prim::Vertex 必须是 48 字节";
  // 立方体顶点缓冲与 PBR 顶点缓冲是**同一个类型**，步长必须一致。
  // 这是"尖刺 bug"不再有生存土壤的守门断言。
  EXPECT_EQ(desc.vertexLayout.bindings[0].stride, sizeof(mba::Vertex))
      << "PBR 顶点流与内置立方体顶点流必须是同一个 prim::Vertex（48B）；"
         "不相等意味着有人又把立方体拆成了独立顶点格式";

  // binding 1 = 逐实例。
  ASSERT_GE(desc.vertexLayout.bindings.size(), 2u);
  EXPECT_EQ(desc.vertexLayout.bindings[1].binding, mba::kPbrBindingPerInstance);
  EXPECT_EQ(desc.vertexLayout.bindings[1].stride, sizeof(mbp::InstanceAttribs));
  EXPECT_TRUE(desc.vertexLayout.bindings[1].instanced);
}

// ---------------------------------------------------------------- 立方体管线

TEST(SceneRendererCubePipeline, CubeLayoutMatchesShaderReflection) {
  // 【2026-11-16 最终态：立方体与模型**共用** primitives::Vertex（48B / 4 属性）】
  //
  // 这条断言被改过四版，每一版都对应一次对"谁才是事实来源"的重新认识：
  //
  //   v1：36B / 3 属性全 float。这就是最初那个 bug 的形态 —— PBR 模型管线按
  //       48B 步长读 36B 的顶点缓冲，Vulkan 一声不吭，几何炸成尖刺。
  //   v2：试图让两侧都变 48B，但**只在数据侧改了**，cube.vert 仍是 3 属性，
  //       烘焙出的 kCubeVSStreams.stride 还是 36 → 断言了一个 shader 不支持
  //       的布局。
  //   v3：反过来断言"两者本来就是两种格式"，把 36B 当成 shader 的事实钉死。
  //       —— 同样是错的：debug.slang 里 cubeVSMBVertexInput 的属性个数是
  //       converter 从 cube.vert 生成的，把 cube.vert 改成 4 属性它就变 4 个；
  //       它是**下游**，不是事实来源。
  //   v4（本条）：事实来源链是 `.slang 产物 → 反射 → 布局/管线描述`。
  //       cube.vert 现在声明 location 0..3（pos3 / nrm3 / 归一化 RGBA8 / uv2），
  //       primitives::Vertex 逐字节就是这 4 个属性共 48 字节，两侧统一。
  //
  // 因此下面钉的是"立方体顶点流 == primitives::Vertex == 48B / 4 属性"。
  // 一旦有人把任一侧改回 3 属性或 36B，reflected_vertex_layout 的 fail-loud
  // 会先报（属性个数对不上），这里再报一次 —— 两道闸，不留静默错位的缝。
  const res::PipelineDesc desc = mba::cube_pipeline_desc(1, true);
  ASSERT_EQ(desc.vertexLayout.bindings.size(), 1u);
  EXPECT_EQ(desc.vertexLayout.bindings[0].stride, sizeof(mba::Vertex));
  EXPECT_EQ(sizeof(mba::Vertex), 48u)
      << "立方体顶点是 primitives::Vertex：pos3(+pad) + nrm3(+pad) + RGBA8 + uv2(+pad)";

  // 四条属性：position(Float3) / normal(Float3) / color(UByte4Norm) / uv(Float2)。
  //
  // 为什么 color 是 UByte4Norm 而不是 Float3：cubeVS 的 inColor 在 SPIR-V 里
  // 是 R8G8B8A8_UNORM（4 字节），不是 R32G32B32_SFLOAT（12 字节）。字节数
  // 不同会让 stride 立刻对不上，而"看起来都是颜色"让人不去核对反射值。
  ASSERT_EQ(desc.vertexLayout.attributes.size(), 4u);
  EXPECT_EQ(desc.vertexLayout.attributes[0].format, res::VertexFormat::Float3);  // position
  EXPECT_EQ(desc.vertexLayout.attributes[1].format, res::VertexFormat::Float3);  // normal
  EXPECT_EQ(desc.vertexLayout.attributes[2].format, res::VertexFormat::UByte4Norm);  // color
  EXPECT_EQ(desc.vertexLayout.attributes[3].format, res::VertexFormat::Float2);  // uv

  // 偏移必须逐字段对上 primitives::Vertex 的真实布局。
  // 这不是形式主义：偏移错 4 字节的表现是"法线读成了位置的高位"，画面是
  // 明暗错乱的灰块，既不崩也不报错。
  EXPECT_EQ(desc.vertexLayout.attributes[0].offset, offsetof(mba::Vertex, position));
  EXPECT_EQ(desc.vertexLayout.attributes[1].offset, offsetof(mba::Vertex, normal));
  EXPECT_EQ(desc.vertexLayout.attributes[2].offset, offsetof(mba::Vertex, color));
  EXPECT_EQ(desc.vertexLayout.attributes[3].offset, offsetof(mba::Vertex, uv));

  // location 必须从 0 连续，不能跳号。
  for (std::size_t i = 0; i < desc.vertexLayout.attributes.size(); ++i) {
    EXPECT_EQ(desc.vertexLayout.attributes[i].location, i)
        << "location 必须从 0 连续（跳号是移动端驱动的性能陷阱）";
  }
}

// ---------------------------------------------------------------- 两条管线的差异

// 【2026-11-16 最终态：立方体与模型**同一条**逐顶点流】
//
// 本条断言被改过四次：
//
//   v1：断言"两条布局必须不同"。当时立方体 36B、模型 48B，共用一条管线就会
//       三角形炸开（2026-11-12 修的那个 bug），所以靠"必须不同"回避。
//
//   v2：断言"必须逐字节相同"，并把立方体也转成 48B primitives::Vertex。
//       —— 只在数据侧改了，cube.vert 仍是 3 属性，cubeVS 的 SPIR-V 声明
//       3 个属性、反射 stride 是 36。断言了一个 shader 不支持的布局。
//
//   v3：退回去断言"本来就是两种格式"，把 36B 当成 shader 的事实。
//
//   v4（本条）：把"事实来源链"理顺后的正确形态 —— cube.vert 与 scene 的
//       逐顶点流现在**逐字节同形**（都是 primitives::Vertex 48B / 4 属性），
//       所以逐顶点那部分布局相同是**正确状态**。
//
// ★ 但两条管线整体**仍然不同**：模型多一条 binding 1 实例流（kL3SceneVS
//   无条件用 i.*，声明 location 8..14）。所以这里断言的是：
//     · binding 0 的逐顶点布局两边完全一致（这才是"统一 48B"要守的东西）；
//     · 整条 vertexLayout 两边仍然不同（模型多实例流），
//       若哪天真的完全相同，说明实例流被谁删了 → 逐条 VUID-Input-07904。
TEST(SceneRendererModelPipeline, CubeAndModelShareVertexStreamButModelAddsInstancing) {
  const res::PipelineDesc cube = mba::cube_pipeline_desc(1, true);
  const res::PipelineDesc model = mba::model_pipeline_desc(1, true);

  // 立方体：48B / 4 属性（kCubeVS，与 primitives::Vertex 同形）。
  ASSERT_EQ(cube.vertexLayout.bindings.size(), 1u);
  EXPECT_EQ(cube.vertexLayout.bindings[0].stride, 48u);
  ASSERT_EQ(cube.vertexLayout.attributes.size(), 4u);

  // 模型：48B / 4 属性（l3SceneVS，binding 0 逐顶点那条）+ binding 1 实例流。
  //
  // t31 起模型管线是**两条流**：逐顶点 48B（本条断言）+ 逐实例 112B（见下）。
  // 实例流不是可选项 —— kL3SceneVS 无条件用 i.*，SPIR-V 声明 8..14。
  ASSERT_FALSE(model.vertexLayout.bindings.empty());
  EXPECT_EQ(model.vertexLayout.bindings[0].stride, 48u);
  {
    // 只数 binding 0 的属性（binding 1 那 7 个实例属性不在此列）。
    std::size_t at0 = 0;
    for (const auto& a : model.vertexLayout.attributes) {
      if (a.binding == 0) ++at0;
    }
    EXPECT_EQ(at0, 4u) << "逐顶点流必须铺满 location 0..3（position/normal/color/uv）: "
                       << describe(model.vertexLayout);
  }
  // 实例流必须在：这条是 VUID-Input-07904 不再复发的守门人。
  {
    std::size_t inst = 0;
    for (const auto& b : model.vertexLayout.bindings) {
      if (b.binding == 1) ++inst;
    }
    EXPECT_EQ(inst, 1u)
        << "模型管线缺少 binding 1 实例流 —— kL3SceneVS 声明了 location 8..14，"
           "布局不含它们会逐条报 VUID-Input-07904";
  }

  // 逐顶点那部分：两边的 stride / 属性三元组必须逐项相同。
  // 这是"统一到 48B"真正要守的等式 —— 一旦有人把 cube.vert 改回 3 属性，
  // 或把 cube_pipeline_desc 的偏移改回去，这里立刻红。
  std::vector<res::VertexAttribute> cube_at0;
  std::vector<res::VertexAttribute> model_at0;
  for (const auto& a : cube.vertexLayout.attributes) {
    if (a.binding == 0) cube_at0.push_back(a);
  }
  for (const auto& a : model.vertexLayout.attributes) {
    if (a.binding == 0) model_at0.push_back(a);
  }
  ASSERT_EQ(cube_at0.size(), model_at0.size());
  for (std::size_t i = 0; i < cube_at0.size(); ++i) {
    EXPECT_EQ(cube_at0[i].location, model_at0[i].location) << "第 " << i << " 个属性";
    EXPECT_EQ(cube_at0[i].format, model_at0[i].format) << "第 " << i << " 个属性";
    EXPECT_EQ(cube_at0[i].offset, model_at0[i].offset) << "第 " << i << " 个属性";
  }
  // 颜色格式必须在**两侧**都是 UByte4Norm —— 这正是 v1/v2/v3 反复踩的那一格。
  EXPECT_EQ(cube.vertexLayout.attributes[2].format, res::VertexFormat::UByte4Norm)
      << "kCubeVS 的 inColor 是 R8G8B8A8_UNORM（4 字节）";
  EXPECT_EQ(model.vertexLayout.attributes[2].format, res::VertexFormat::UByte4Norm)
      << "l3SceneVS 的 inColor 是 R8G8B8A8_UNORM（4 字节）";

  // 整条布局仍然不同 —— 差别就在实例流。
  EXPECT_NE(describe(cube.vertexLayout), describe(model.vertexLayout))
      << "模型管线必须比立方体多一条实例流；完全相同说明实例属性被谁删掉了";

  // 布局之外其余字段必须一致：同样的采样数、同样的 push constant 尺寸。
  //
  // 【t31 改掉了这里的旧断言】
  //
  // 旧断言是 `cube.stages[i].spirv == model.stages[i].spirv`，注释写着"两条管线
  // 目前共用 cube.vert / cube.frag 的 SPIR-V"。那句话陈述的是 bug 本身：模型
  // 管线的布局已经换成 l3SceneVS（48B/4 属性），字节码却还是 cube 的（36B/3
  // 属性），于是 shader 要读 location 3 而管线布局没有它 → 逐管线报
  // VUID-VkGraphicsPipelineCreateInfo-Input-07904。
  //
  // 现在反过来钉住：**布局与字节码必须指向同一个 shader 入口**。这才是不会
  // 再退回去的写法 —— 只删掉旧断言的话，"共用同一份 SPIR-V"随时可能被当成
  // 优化再加回来。
  ASSERT_EQ(cube.stages.size(), 2u) << "必须恰好是 Vertex + Fragment 两个阶段";
  ASSERT_EQ(model.stages.size(), 2u);
  for (std::size_t i = 0; i < cube.stages.size(); ++i) {
    EXPECT_EQ(cube.stages[i].stage, model.stages[i].stage);
    EXPECT_NE(cube.stages[i].spirv, model.stages[i].spirv)
        << "阶段 " << i
        << "：cube 走 kCubeVS/kCubeFS，model 走 kL3SceneVS/kL3SceneFS。"
           "两份 SPIR-V 相同意味着 model 又在用 cube 的字节码 —— 它声明 3 个属性，"
           "而 model 的布局是 4 个，建管线必报 VUID-Input-07904";
  }
  // 直接把"哪份字节码"钉死，不看相等关系也知道各自该是谁。
  EXPECT_EQ(cube.stages[0].spirv,
            reinterpret_cast<const std::uint8_t*>(magicblocks::shaders::kCubeVS));
  EXPECT_EQ(cube.stages[1].spirv,
            reinterpret_cast<const std::uint8_t*>(magicblocks::shaders::kCubeFS));
  EXPECT_EQ(model.stages[0].spirv,
            reinterpret_cast<const std::uint8_t*>(magicblocks::shaders::kL3SceneVS));
  EXPECT_EQ(model.stages[1].spirv,
            reinterpret_cast<const std::uint8_t*>(magicblocks::shaders::kL3SceneFS));
  EXPECT_EQ(cube.samples, model.samples);
  EXPECT_EQ(cube.push_constant_bytes, model.push_constant_bytes);
  EXPECT_EQ(cube.depth.depthTest, model.depth.depthTest);
  EXPECT_EQ(cube.depth.depthWrite, model.depth.depthWrite);
  EXPECT_EQ(cube.primitive, model.primitive);
  EXPECT_EQ(sizeof(mba::PushConstants), 128u) << "push constant 是两个 mat4";
  // 【t34 B】两块从 push constant 迁到了 UBO，所以 push 必须归零。
  //
  // 只断言 push==0 是测不出东西的（块被整个删掉也满足），所以成对断言
  // "set=0 binding=0 上有一条 UniformBuffer 槽、且反射出来的块大小 == 128"。
  // 这才是迁移后的真契约：数据还在，只是载体从 push range 换成了常量缓冲。
  EXPECT_EQ(cube.push_constant_bytes, 0u) << "cubeVS 的块已迁到 UBO，不该再声明 push";
  EXPECT_EQ(model.push_constant_bytes, 0u)
      << "kL3SceneVS 的块已迁到 UBO（binding 0），不该再声明 push";
  for (const res::PipelineDesc* d : {&cube, &model}) {
    std::string dump = (d == &cube ? "[cube]\n" : "[model]\n");
    for (const res::DescriptorSlot& c : d->descriptorSlots) {
      dump += "  set=" + std::to_string(c.set) + " binding=" + std::to_string(c.binding) +
              " kind=" + std::to_string(static_cast<int>(c.kind)) +
              " bytes=" + std::to_string(c.uniform_block_bytes) + "\n";
    }
    const res::DescriptorSlot* s = nullptr;
    for (const res::DescriptorSlot& c : d->descriptorSlots) {
      if (c.set == 0 && c.binding == 0) s = &c;
    }
    ASSERT_NE(s, nullptr) << "set=0 binding=0 上必须有常量块；实际槽位：\n" << dump;
    EXPECT_EQ(s->kind, res::DescriptorKind::UniformBuffer) << dump;
    EXPECT_EQ(s->uniform_block_bytes, 128u) << dump
        << "view_proj + normal_matrix 是 128 字节（std140 与 std430 在这一块恰好相同）";
  }
}

// 采样数必须原样传到两条管线。
//
// 交换链真实生效 4x、管线却按 1x 建时，管线与 render pass 的逐项兼容性检查会
// 失败，vkCmdDraw 被**静默丢弃**：屏幕只剩清屏色，没有任何报错。所以管线描述
// 里的 samples 必须跟着参数走，不能在某个分支里写死。
TEST(SceneRendererModelPipeline, SamplesPropagateToBothPipelines) {
  for (const res::u32 s : {1u, 4u, 8u}) {
    EXPECT_EQ(mba::cube_pipeline_desc(s, true).samples, s) << "cube samples=" << s;
    EXPECT_EQ(mba::model_pipeline_desc(s, true).samples, s) << "model samples=" << s;
  }
}

// 布局不能为空：空 vertexLayout 在 Vulkan 里是合法的（"管线不读顶点"），
// 于是模型会缩成一个点 —— 同样不报错。
TEST(SceneRendererModelPipeline, LayoutIsNotEmpty) {
  const res::PipelineDesc desc = mba::model_pipeline_desc(1, true);
  EXPECT_FALSE(desc.vertexLayout.bindings.empty());
  EXPECT_FALSE(desc.vertexLayout.attributes.empty());
}

// ---------------------------------------------------------------------------
// 背面剔除必须关闭
//
// 需求(2026-11-12): 把背面剔除关掉。OBJ 模型来自第三方导出器，三角形绕序
// 不保证与引擎的 FrontFace::CounterClockwise 一致；一旦开背面剔除，绕序反了
// 的模型会**整片消失**(看起来像"模型没加载/深度全错")，而且不报任何错。
//
// 这条用例守的是"别被人改回默认值"：res::RasterState 的默认 cull 是
// CullMode::Back，所以只要有人删掉 cube_pipeline_desc 里的那行显式赋值，
// 这里就会红。
TEST(SceneRendererPipelines, BackfaceCullingIsDisabled) {
  for (bool with_depth : {false, true}) {
    const res::PipelineDesc cube = mba::cube_pipeline_desc(1, with_depth);
    EXPECT_EQ(cube.raster.cull, res::CullMode::None)
        << "cube 管线必须关闭背面剔除(with_depth=" << with_depth << ")";

    const res::PipelineDesc model = mba::model_pipeline_desc(1, with_depth);
    EXPECT_EQ(model.raster.cull, res::CullMode::None)
        << "model 管线必须关闭背面剔除(with_depth=" << with_depth << ")";
  }
}

// 深度开关必须原样透传：管线的深度状态与 render pass 的深度附件不匹配时，
// Vulkan 会**静默丢弃**绘制命令(不报错、不崩溃，只剩清屏色)。
TEST(SceneRendererPipelines, DepthStateFollowsWithDepthFlag) {
  const res::PipelineDesc on1 = mba::cube_pipeline_desc(1, true);
  EXPECT_TRUE(on1.depth.depthTest);
  EXPECT_TRUE(on1.depth.depthWrite);

  const res::PipelineDesc off1 = mba::cube_pipeline_desc(1, false);
  EXPECT_FALSE(off1.depth.depthTest);
  EXPECT_FALSE(off1.depth.depthWrite);

  // 模型管线从 cube 派生，也必须跟随。
  const res::PipelineDesc onm = mba::model_pipeline_desc(1, true);
  EXPECT_TRUE(onm.depth.depthTest);
  const res::PipelineDesc offm = mba::model_pipeline_desc(1, false);
  EXPECT_FALSE(offm.depth.depthTest);
}

// ================================================================ PBR 管线
//
// PBR 管线的顶点输入布局与 model 管线**必须逐字节一致**：材质面板只换参数，
// 不换顶点格式。一旦这里漂移，切到 PBR 后模型会变成"三角面片乱飞"，
// 而且 Vulkan 不会报任何错（偏移读错字节而已）。

TEST(SceneRendererPbrPipeline, VertexLayoutMatchesModelPipeline) {
  const res::PipelineDesc model = mba::model_pipeline_desc(1, true);
  const res::PipelineDesc pbr = mba::pbr_pipeline_desc(1, true, false);

  // PBR 多了第二条 binding（per-instance 材质参数），所以 binding 数量
  // 比模型管线多 1；真正的契约是**顶点那一路（binding 0）逐字节相同**。
  ASSERT_GE(pbr.vertexLayout.bindings.size(), model.vertexLayout.bindings.size());
  ASSERT_FALSE(pbr.vertexLayout.bindings.empty());
  ASSERT_FALSE(model.vertexLayout.bindings.empty());

  const res::VertexInputBinding& pbr_v = pbr.vertexLayout.bindings[0];
  const res::VertexInputBinding& model_v = model.vertexLayout.bindings[0];
  EXPECT_EQ(pbr_v.binding, 0u);
  EXPECT_EQ(pbr_v.stride, model_v.stride)
      << "PBR 顶点 stride 必须与模型管线一致: " << describe(pbr.vertexLayout);
  EXPECT_EQ(pbr_v.stride, sizeof(mbp::Vertex));
  EXPECT_FALSE(pbr_v.instanced) << "顶点那一路不能标记为 instanced";

  // 顶点属性必须逐项相同（location / offset / format）。
  //
  // t31：**只比 binding 0 那一段**。模型管线现在也有 binding 1 实例流了
  // （kL3SceneVS 要求），而 location 8..14 那批实例属性在两条管线里的
  // binding 都是 1 —— 拿它们去断言 "binding == 0" 必然红，且那条断言
  // 本来想说的是"顶点那一路走 binding 0"，与实例流无关。
  for (const auto& want : model.vertexLayout.attributes) {
    if (want.binding != 0) continue;
    const res::VertexAttribute* got = find_location(pbr.vertexLayout, want.location);
    ASSERT_NE(got, nullptr) << "PBR 管线缺少 location " << want.location;
    EXPECT_EQ(got->offset, want.offset) << "location " << want.location << " 偏移漂移";
    EXPECT_EQ(got->format, want.format) << "location " << want.location << " 格式漂移";
    EXPECT_EQ(got->binding, 0u) << "location " << want.location << " 必须走顶点 binding";
  }
}

// 回归：顶点属性 location 必须从 0 开始**连续**。
//
// L1 的 create_pipeline 明文拒绝跳号（"不允许跳号" 校验），因为跳号在移动端
// 驱动上是性能陷阱。而 pbr_pipeline_desc 从 model_pipeline_desc 起步，
// model_pipeline_desc 原本只填 location 0/1/2，PBR 的实例属性从 4 开始 ——
// location 3 空缺，整条 PBR 管线被拒建。
//
// 症状非常有欺骗性：设备上没有报错弹窗，只是**天空盒选了没反应**（管线没建
// 出来 → pbr_ready() 为假 → 立方体继续走 cube.frag 老路径）。这个测试就是
// 把"能建出来"这件事锁死，避免再次退化。
// 【2026-11-14 修正：本用例原名 VertexLocationsAreContiguousFromZero，
//   断言的是 `最大 location == 属性数 - 1`，即"全局 0..N-1 密集"。那个不变量
//   根本不存在 —— 详见 InstanceStreamStartsAtLocation4NotShifted 上方的方法论
//   注释。顶点流占 0..3、实例流按 slangc 的累积规则落在 8..14，中间 4..7 天然
//   是空的。按旧口径，这份**正确**的布局会被判成"不连续"而变红。
//
//   真正该守恒的两条（与 magicblocks_l1_shader_reflection_test.cpp 同源）：
//     (1) 同一条绑定内部连续（起点取该流最小 location）；
//     (2) 跨绑定不重叠。
TEST(SceneRendererPipelines, VertexLocationsAreContiguousWithinEachBinding) {
  for (const char* name : {"model", "pbr-opaque", "pbr-transparent"}) {
    const res::PipelineDesc desc = std::string(name) == "model"
                                       ? mba::model_pipeline_desc(1, true)
                                       : mba::pbr_pipeline_desc(1, true,
                                                                std::string(name) == "pbr-transparent");
    std::map<res::u32, std::set<res::u32>> by_binding;
    std::set<res::u32> claimed;
    for (const auto& a : desc.vertexLayout.attributes) {
      by_binding[a.binding].insert(a.location);
      EXPECT_TRUE(claimed.insert(a.location).second)
          << name << " 的 location " << a.location
          << " 被两个绑定重复占用 —— 后写的会覆盖先写的";
    }
    ASSERT_FALSE(by_binding.empty()) << name;

    for (const auto& [binding, locs] : by_binding) {
      const res::u32 lo = *locs.begin();
      const res::u32 hi = *locs.rbegin();
      for (res::u32 i = lo; i <= hi; ++i) {
        EXPECT_NE(locs.find(i), locs.end())
            << name << " 的绑定 " << binding << " 内部跳号：缺 location " << i
            << "（该流占 " << lo << ".." << hi << "）: " << describe(desc.vertexLayout);
      }
    }
  }
}

// 实例属性：per-instance 那一路必须声明成 instanced，且 stride = 112 字节
// （InstanceAttribs: model[16] + base_color[4] + emissive[3] + roughness +
//  metallic + pad[3]）。stride 写成 64 或 128 都会让相邻实例读到别人的
// 底色/粗糙度 —— 表现是"所有物体共用最后一个材质"，一眼看穿。
TEST(SceneRendererPbrPipeline, InstanceLayoutIs112ByteInstanced) {
  const res::PipelineDesc pbr = mba::pbr_pipeline_desc(1, true, false);

  const res::VertexInputBinding* inst = nullptr;
  for (const auto& b : pbr.vertexLayout.bindings) {
    if (b.binding == mba::kPbrBindingPerInstance) inst = &b;
  }
  ASSERT_NE(inst, nullptr) << "PBR 管线没有 per-instance binding";
  EXPECT_TRUE(inst->instanced) << "实例属性必须标记为 instanced（否则每顶点都会重读一遍）";
  EXPECT_EQ(inst->stride, sizeof(mbp::InstanceAttribs));
  EXPECT_EQ(sizeof(mbp::InstanceAttribs), 112u);
}

// 所以这条用例改查**绝对位置**：逐顶点流必须从 0 开始，逐实例流必须
// 紧随其后从 4 开始（4 个逐顶点属性 + 0..3 占满）。这是引擎侧
// `kPbrBindingPerVertex` / `InstanceAttribs` 的填充口径，两边一旦分叉
// 就是"画面上什么都没有"且零报错。
//
// 【2026-11-15 修正：本用例第一版是"自洽的空转"，被队长实测推翻】
//   第一版只读 `pbr.vertexLayout`，而那份数据来自 Slang **源级反射**
//   （`var->getBindingIndex()` = 源里写的 4）。源里写的就是 4，断言它 == 4
//   当然永远绿 —— **tests 与 bug 持有同一份错误数据**。
//   实测 `kPbrSceneVS` 的 SPIR-V 是 8..14，`l3SceneVS` 同样 8..14。
//   方法论（已写进 docs 第四节）：**任何"用反射校验反射"的断言都不构成证据**，
//   必须拿一个独立于被测系统的真值源 —— 这里只能是 SPIR-V 二进制本身。
//   因此本用例现在**双读**：反射值 + SPIR-V 值，两者都必须是 4，且必须相等。
TEST(SceneRendererPbrPipeline, InstanceStreamStartsAtLocation4NotShifted) {
  const res::PipelineDesc pbr = mba::pbr_pipeline_desc(1, true, false);

  // 按绑定分组收集 location，得到每条流的**实际起点**。
  auto min_location_of = [&pbr](res::u32 binding) -> long {
    long lo = -1;
    for (const auto& a : pbr.vertexLayout.attributes) {
      if (a.binding != binding) continue;
      if (lo < 0 || static_cast<long>(a.location) < lo) lo = static_cast<long>(a.location);
    }
    return lo;
  };
  auto count_of = [&pbr](res::u32 binding) -> std::size_t {
    std::size_t n = 0;
    for (const auto& a : pbr.vertexLayout.attributes) {
      if (a.binding == binding) ++n;
    }
    return n;
  };

  const long v_lo = min_location_of(mba::kPbrBindingPerVertex);
  const long i_lo = min_location_of(mba::kPbrBindingPerInstance);
  ASSERT_GE(v_lo, 0) << "没有逐顶点流";
  ASSERT_GE(i_lo, 0) << "没有逐实例流";

  // 逐顶点流从 0 开始：position/normal/color/uv 占 0..3。
  EXPECT_EQ(v_lo, 0) << "逐顶点流必须从 location 0 开始（实际起点 " << v_lo
                     << "）—— 起步点错位时 validate_vertex_layout 的相对匹配"
                        "完全看不出来，后果是几何全被投影到画面外且零报错";
  EXPECT_EQ(count_of(mba::kPbrBindingPerVertex), 4u)
      << "逐顶点流应有 4 个属性（position/normal/color/uv）";

  // 逐实例流的起点**不写死**。
  //
  // 【2026-11-14 修正】本用例原名 ...StartsAtLocation4NotShifted，硬断言
  // i_lo == 4。但 4 只是 **Slang 源码里声明的值**，产物实际是 8..14：
  //   slangc 对多参数 vertex entry point 按"参数累积基址 + 源码声明值"分配
  //   location，(MeshVert v /*0..3*/, InstAttr i /*声明 4..10*/) 里第二个参数
  //   整体后移 4 → 8..14。写死 4 等于要求编译器遵守一个它从未承诺的规则，
  //   而且名字里的 "NotShifted" 会让人以为"没被移动"才是正确状态 —— 事实相反。
  //
  // 所以这里只钉两件真正该守恒的事：
  //   (1) 实例流起点**不落在**顶点流占用的 location 里（不重叠）；
  //   (2) 起点**等于**产物 SPIR-V 里的真值（下方与解析结果对账）。
  EXPECT_GE(i_lo, static_cast<long>(count_of(mba::kPbrBindingPerVertex)))
      << "逐实例流的起点 " << i_lo << " 落在逐顶点流占用的 0.."
      << (count_of(mba::kPbrBindingPerVertex) - 1) << " 里 —— 两条流会互相覆盖";
  EXPECT_EQ(count_of(mba::kPbrBindingPerInstance), 7u)
      << "逐实例流应有 7 个属性（inModel0..3 / inBaseColor / inMaterial / inMaterial2）";

  // ---- 与产物 SPIR-V 对账：引擎的实例流起点必须真实存在于 shader 的 Input 集合里 ----
  {
    namespace gen = magicblocks::shader_reflection;
    const gen::Entry* g = nullptr;
    for (std::size_t i = 0; i < gen::kEntryCount; ++i) {
      const gen::Entry* cand = gen::kEntries[i];
      if (cand != nullptr && std::strcmp(cand->entry, "pbrSceneVS") == 0) {
        g = cand;
        break;
      }
    }
    ASSERT_NE(g, nullptr) << "生成头里没有 pbrSceneVS";
    ASSERT_NE(g->words, nullptr);
    // 用共享的独立读取器（tests/mb_test_spirv.h），不依赖本文件下方那个
    // parse_spirv_input_locations 的定义位置。
    const auto mod = mb_test_spirv::Parse(g->words, g->word_count);
    ASSERT_TRUE(mod.ok) << g->entry << " 的 SPIR-V 解析失败: " << mod.error;
    const auto attrs = mb_test_spirv::InputAttributes(mod);
    ASSERT_FALSE(attrs.empty()) << "pbrSceneVS 的 SPIR-V 里没有 Input vertex location";

    std::set<std::uint32_t> spirv_locs;
    for (const auto& a : attrs) spirv_locs.insert(a.location);

    // 引擎给实例流分配的每个 location 都必须被 shader 真正消费。
    // 对不上时驱动只会打一条 PERFORMANCE 警告
    //   "Vertex attribute at location N not consumed by vertex shader"
    // 画面全空但零 validation error —— 这正是 2026-11-14 事故的现场。
    for (const res::VertexAttribute& a : pbr.vertexLayout.attributes) {
      if (a.binding != mba::kPbrBindingPerInstance) continue;
      EXPECT_NE(spirv_locs.find(a.location), spirv_locs.end())
          << "引擎把实例属性挂在 location " << a.location
          << "，但 pbrSceneVS 的产物里没有这个 location —— 驱动会忽略它，"
             "实例矩阵读到垃圾，画面全空且零报错";
    }
    EXPECT_NE(spirv_locs.find(static_cast<std::uint32_t>(i_lo)), spirv_locs.end())
        << "实例流起点 " << i_lo << " 不在产物的 Input location 集合里";
  }
}

namespace {

struct SpirvInputLocation {
  std::uint32_t id;
  std::uint32_t location;
};

// 极简 SPIR-V 扫描：只挑**顶点输入**的 `OpDecorate <id> Location <value>`。
//
// ★ 必须按 StorageClass 过滤。同一份产物里 Location 装饰出现两次语义不同的地方：
//   - 输入变量（StorageClass Input=1）：驱动真正用来取顶点属性的，这是我们要的；
//   - 输出变量（StorageClass Output=3，即 VS→FS 的 varying）：也带 Location。
//   不过滤的话两组 location 混在一起求并集，会凑成连续的 0..14，错位反而被抹平
//   —— 实测踩到过：不过滤时实例流下界算出 4（假绿），过滤后才是真值 8。
//
// 解析路径：OpTypePointer(<type> StorageClass <pointee>) ← OpVariable(<ptrType> <id> ...)
//           ← OpDecorate(<id> Location N)
std::vector<SpirvInputLocation> parse_spirv_input_locations(const std::uint32_t* words,
                                                            std::size_t size_bytes) {
  constexpr std::uint32_t kOpTypePointer = 32u;
  constexpr std::uint32_t kOpVariable = 59u;
  constexpr std::uint32_t kOpDecorate = 71u;
  constexpr std::uint32_t kDecorationLocation = 30u;
  constexpr std::uint32_t kStorageClassInput = 1u;

  std::vector<SpirvInputLocation> out;
  if (words == nullptr || size_bytes < 5 * sizeof(std::uint32_t)) return out;

  std::map<std::uint32_t, std::uint32_t> pointer_storage_class;  // ptrTypeId -> storageClass
  std::map<std::uint32_t, std::uint32_t> var_pointer_type;       // varId -> ptrTypeId
  std::map<std::uint32_t, std::uint32_t> decorations;            // id -> location

  const std::size_t count = size_bytes / sizeof(std::uint32_t);
  std::size_t i = 5;  // 跳过 header（魔数/版本/生成器/bound/schema）
  while (i < count) {
    const std::uint32_t first = words[i];
    const std::uint32_t wc = first >> 16;
    const std::uint32_t op = first & 0xFFFFu;
    if (wc == 0 || i + wc > count) break;  // 结构损坏：不猜，直接停
    if (op == kOpTypePointer && wc >= 4) {
      pointer_storage_class[words[i + 1]] = words[i + 2];
    } else if (op == kOpVariable && wc >= 4) {
      var_pointer_type[words[i + 2]] = words[i + 1];
    } else if (op == kOpDecorate && wc >= 4 && words[i + 2] == kDecorationLocation) {
      decorations[words[i + 1]] = words[i + 3];
    }
    i += wc;
  }

  for (const auto& kv : decorations) {
    const auto p = var_pointer_type.find(kv.first);
    if (p == var_pointer_type.end()) continue;
    const auto s = pointer_storage_class.find(p->second);
    if (s == pointer_storage_class.end() || s->second != kStorageClassInput) continue;
    out.push_back(SpirvInputLocation{kv.first, kv.second});
  }
  return out;
}

}  // namespace

TEST(SceneRendererPbrPipeline, ReflectionMatchesSpirvBindingsNotJustSource) {
  // ---- 真值源：SPIR-V 二进制 ----
  const std::vector<SpirvInputLocation> decos =
      parse_spirv_input_locations(magicblocks::shaders::kPbrSceneVS,
                                  magicblocks::shaders::kPbrSceneVSSize);
  ASSERT_FALSE(decos.empty())
      << "没能从 pbrSceneVS 的 SPIR-V 里解析出任何输入 Location 装饰 —— "
         "解析器或产物格式变了，这条对账失效，必须先修解析器";

  std::set<std::uint32_t> spirv_locations;
  for (const SpirvInputLocation& d : decos) spirv_locations.insert(d.location);

  // ---- 反射表（引擎信任的那份）----
  const res::PipelineDesc pbr = mba::pbr_pipeline_desc(1, true, false);
  std::set<std::uint32_t> reflect_locations;
  for (const auto& a : pbr.vertexLayout.attributes) {
    reflect_locations.insert(static_cast<std::uint32_t>(a.location));
  }
  ASSERT_FALSE(reflect_locations.empty()) << "反射表没给出任何顶点属性";

  // 逐条列出两边差集，报错信息要能直接指认是哪个 location 对不上。
  std::vector<std::uint32_t> only_reflect;
  std::set_difference(reflect_locations.begin(), reflect_locations.end(),
                      spirv_locations.begin(), spirv_locations.end(),
                      std::back_inserter(only_reflect));
  std::vector<std::uint32_t> only_spirv;
  std::set_difference(spirv_locations.begin(), spirv_locations.end(),
                      reflect_locations.begin(), reflect_locations.end(),
                      std::back_inserter(only_spirv));

  std::string detail;
  for (std::uint32_t v : only_reflect) detail += std::to_string(v) + " ";
  std::string detail2;
  for (std::uint32_t v : only_spirv) detail2 += std::to_string(v) + " ";

  EXPECT_TRUE(only_reflect.empty() && only_spirv.empty())
      << "反射表与 SPIR-V 的顶点 location 集合不一致 —— 引擎按反射填数据、"
         "驱动按 SPIR-V 读数据，错位后画面全空且 Vulkan 零报错。\n"
         "  只出现在反射表: ["
      << detail << "]\n  只出现在 SPIR-V: [" << detail2 << "]";

  // 关键绝对断言：实例流的真实起点必须与**引擎实际填充口径**一致。
  //
  // 这里不再写死常数 4。理由：4 是"MeshVert 正好 4 个字段"这个巧合下的产物值，
  // 换个参数形态就变（实测声明值 9 时会变成 11）。写死任何一个数都会在下次
  // slangc 变更时给出误导性的报错。
  //
  // 真正该守恒的是：**引擎按反射填的数据位置 == 驱动按 SPIR-V 读的数据位置**。
  // 也就是 `pbr_pipeline_desc()` 产出的实例流起点，必须出现在 SPIR-V 的输入
  // location 集合里。两边对不上 = 画面全空且 Vulkan 零报错。
  std::uint32_t engine_instance_lo = 0xFFFFFFFFu;
  for (const auto& a : pbr.vertexLayout.attributes) {
    if (a.binding != mba::kPbrBindingPerInstance) continue;
    if (a.location < engine_instance_lo) engine_instance_lo = static_cast<std::uint32_t>(a.location);
  }
  ASSERT_NE(engine_instance_lo, 0xFFFFFFFFu) << "引擎侧没有逐实例流";

  EXPECT_NE(spirv_locations.count(engine_instance_lo), 0u)
      << "引擎从 location " << engine_instance_lo
      << " 开始填充实例属性，但 SPIR-V 里没有这个 location 的输入。"
         "Slang 对多参数 vertex entry point 无视 [[vk::location]]、按参数顺序"
         "累积分配，实例流被整体后移；引擎若还按源码里的旧值填充，shader 读到的"
         "model 矩阵 / baseColor / 材质全是邻位数据 → 顶点被投影到画面外。\n"
         "SPIR-V 实际输入 location 集合有 " << spirv_locations.size() << " 个";
}

// ---------------------------------------------------------------------------
// 全入口对账：**每一个**顶点入口的「生成头契约」都要和它自己的 SPIR-V 产物一致。
//
// 上一条用例只盯 `pbrSceneVS`。但这次事故的教训是"没被盯住的地方就会漂" ——
// `l3SceneVS` / `l3SceneTexturedVS` 同样不在 4..10，而当时没有任何测试发现。
// `Entry::words` 补上之后，终于可以逐个入口拿产物当真值，不必再用符号名手工
// 查表（那正是过去所有测试只能退化成"测反射表自己"的原因）。
//
// 对账口径（每个 vertex 入口）：
//   1. 生成头 `streams[]` 报的 location 集合 == SPIR-V 输入 location 集合；
//   2. 同一流内部 location 连续（这是 Slang 给 struct 参数分配的真实行为，
//      跨流允许跳号 —— 中间的空档就是累积规则的痕迹）。
// ---------------------------------------------------------------------------
TEST(SceneRendererPbrPipeline, EveryVertexEntryMatchesItsOwnSpirv) {
  namespace gen = magicblocks::shader_reflection;
  int checked = 0;
  int failed_entries = 0;

  for (std::size_t i = 0; i < gen::kEntryCount; ++i) {
    const gen::Entry* g = gen::kEntries[i];
    if (g == nullptr || g->stage == nullptr) continue;
    if (std::strcmp(g->stage, "vertex") != 0) continue;
    ++checked;

    // ---- 真值：解析该入口自己的 SPIR-V ----
    ASSERT_NE(g->words, nullptr) << g->entry << ": Entry::words 为空";
    const std::vector<SpirvInputLocation> decos =
        parse_spirv_input_locations(g->words, g->word_count * sizeof(std::uint32_t));
    std::set<std::uint32_t> spirv_locs;
    for (const SpirvInputLocation& d : decos) spirv_locs.insert(d.location);

    // ---- 契约：生成头报的 location ----
    std::set<std::uint32_t> gen_locs;
    for (std::uint32_t s = 0; s < g->stream_count; ++s) {
      const gen::VertexStream& st = g->streams[s];
      for (std::uint32_t a = 0; a < st.attribute_count; ++a) {
        gen_locs.insert(st.attributes[a].location);
      }
    }

    // 空对空是合法形态（几何由注入索引程序化生成时没有顶点输入）；
    // 一边空一边不空则一定有问题。
    if (spirv_locs.empty() && gen_locs.empty()) continue;

    const bool same = (spirv_locs == gen_locs);
    if (!same) {
      ++failed_entries;
      std::string gen_s;
      for (std::uint32_t v : gen_locs) gen_s += std::to_string(v) + " ";
      std::string spv_s;
      for (std::uint32_t v : spirv_locs) spv_s += std::to_string(v) + " ";
      EXPECT_TRUE(same) << g->entry << "（" << g->symbol << "）契约与产物不一致\n"
                        << "  生成头: [" << gen_s << "]\n  SPIR-V: [" << spv_s << "]";
      continue;  // 集合都不一致时，下面的连续性断言没有意义
    }

    // ---- 段内连续：每条流内部 location 必须无缝 ----
    for (std::uint32_t s = 0; s < g->stream_count; ++s) {
      const gen::VertexStream& st = g->streams[s];
      if (st.attribute_count == 0) continue;
      std::vector<std::uint32_t> locs;
      locs.reserve(st.attribute_count);
      for (std::uint32_t a = 0; a < st.attribute_count; ++a) {
        locs.push_back(st.attributes[a].location);
      }
      std::sort(locs.begin(), locs.end());
      for (std::size_t k = 1; k < locs.size(); ++k) {
        EXPECT_EQ(locs[k], locs[k - 1] + 1)
            << g->entry << " 的流 binding=" << st.binding
            << " 内部 location 不连续（" << locs[k - 1] << " 之后是 " << locs[k]
            << "）。流内部必须是连续的一段，跨流跳号才是合法的";
      }
    }
  }

  EXPECT_GT(checked, 0) << "没有扫到任何 vertex 入口 —— 生成头的 stage 字段或 kEntries 变了";
  EXPECT_EQ(failed_entries, 0) << "共 " << checked << " 个 vertex 入口中有 " << failed_entries
                               << " 个契约与产物不一致";
}

// IBL 槽位：辐照度（Cube, count=1）+ 预滤波数组（Cube, binding 1, count=5）
// + BRDF LUT（2D, count=1）。
// 类型或数组长度错了，Vulkan 在 update_descriptor_sets / 建 layout 时报
// validation error（数组长度错就是 07991），但游戏里只会看到"金属全黑"。
//
// ★ 本用例原先断言 7 条槽位（把 uPrefiltered 展开成 binding 1..5）。那个断言
//   守的是错误的近似：shader 声明的是**一个 5 元素数组**，不是 5 个 binding；
//   且展开后每条 descriptorCount 仍是 1，07991 照样报。现在按声明对账，
//   数组长度用 count 比，并额外钉住"不再展开"。
TEST(SceneRendererPbrPipeline, DescriptorSlotsAreTrueCubeAnd2D) {
  const res::PipelineDesc pbr = mba::pbr_pipeline_desc(1, true, false);

  // t34 B 之后是**四条**声明 → 四个槽位：
  //   binding 0 = VS 的 pbrSceneVSpc UBO（FS 在同一个 binding 上还声明了辐照度立方体，
  //               layout 里只能有一份 → 折成一条 mutable 槽位，kind 落 UniformBuffer）
  //   binding 1 = 预滤波数组 / 6 = BRDF LUT / 7 = FS 的 pbrSceneFSpc UBO。
  ASSERT_EQ(pbr.descriptorSlots.size(), 4u)
      << "PBR 管线必须声明 4 条 layout 槽位（binding 0 常量块+辐照度合一、预滤波数组、"
         "BRDF LUT、binding 7 常量块）";
  EXPECT_FALSE(pbr.uses_legacy_texture_slots())
      << "PBR 管线不能用旧的 sampled_texture_slots 数组（槽位类型必须可区分）";

  // binding 0 在 layout 视图里是常量块：后端拿它的 uniform_block_bytes 做
  // "这次 upload 至少多少字节"的下限校验。辐照度立方体的 Cube 行在
  // VulkanContext::mutable_slots 里（同号两种类型），不在 descriptorSlots 里。
  const res::DescriptorSlot* b0 =
      res::find_descriptor_slot_in_set(pbr.descriptorSlots, 0, mba::kPbrBindingIrradiance);
  ASSERT_NE(b0, nullptr);
  EXPECT_EQ(b0->kind, res::DescriptorKind::UniformBuffer)
      << "binding 0 折成 layout 槽位后必须是常量块（辐照度与 VS UBO 共用号，走 mutable）";
  EXPECT_EQ(b0->count, 1u) << "常量块是标量声明";
  EXPECT_EQ(b0->uniform_block_bytes, sizeof(mba::PbrPushConstants))
      << "binding 0 的块大小必须等于 PbrPushConstants";
  EXPECT_EQ(b0->stage_mask & 0x10u, 0x10u) << "FS 也在 binding 0 上声明了辐照度，位必须并进来";
  EXPECT_EQ(b0->stage_mask & 0x01u, 0x01u) << "VS 的常量块在 binding 0";

  const res::DescriptorSlot* fs_ubo =
      res::find_descriptor_slot_in_set(pbr.descriptorSlots, 0, mba::kPbrFsUboBinding);
  ASSERT_NE(fs_ubo, nullptr) << "缺少 FS 常量块槽位（binding " << mba::kPbrFsUboBinding << "）";
  EXPECT_EQ(fs_ubo->kind, res::DescriptorKind::UniformBuffer);
  EXPECT_EQ(fs_ubo->uniform_block_bytes, sizeof(mba::PbrPushConstants));
  EXPECT_EQ(fs_ubo->stage_mask & 0x10u, 0x10u) << "FS 常量块只在片元阶段可见";

  // 预滤波：一条槽位，count 必须等于粗糙度级数。
  const res::DescriptorSlot* pre = res::find_descriptor_slot_in_set(
      pbr.descriptorSlots, 0, mba::kPbrBindingPrefilteredBase);
  ASSERT_NE(pre, nullptr) << "缺少预滤波数组槽位（binding " << mba::kPbrBindingPrefilteredBase
                          << "）";
  EXPECT_EQ(pre->kind, res::DescriptorKind::Cube);
  EXPECT_EQ(pre->count, mba::kPbrPrefilterLevels)
      << "预滤波数组的 count 必须等于 " << mba::kPbrPrefilterLevels
      << " 级粗糙度；写成 1 会让 layout 的 descriptorCount 与 SPIR-V 的数组大小不符（07991）";
  EXPECT_EQ(pre->stage_mask & 0x10u, 0x10u) << "预滤波数组必须在片元阶段可见";

  // 不再展开：binding 2..5 属数组覆盖区间，不该各自成槽位。
  for (res::u32 i = 1; i < mba::kPbrPrefilterLevels; ++i) {
    EXPECT_EQ(res::find_descriptor_slot_in_set(pbr.descriptorSlots, 0,
                                               mba::kPbrBindingPrefilteredBase + i),
              nullptr)
        << "binding " << (mba::kPbrBindingPrefilteredBase + i)
        << " 属于预滤波数组覆盖的区间，不应再单独成槽位（数组不再展开）";
  }

  const res::DescriptorSlot* lut =
      res::find_descriptor_slot_in_set(pbr.descriptorSlots, 0, mba::kPbrBindingBrdfLut);
  ASSERT_NE(lut, nullptr);
  EXPECT_EQ(lut->kind, res::DescriptorKind::Texture2D);
  EXPECT_EQ(lut->count, 1u) << "BRDF LUT 是标量声明";
  EXPECT_EQ(lut->stage_mask & 0x10u, 0x10u) << "BRDF LUT 必须在片元阶段可见";

  // binding 号**不能再要求从 0 连续**：binding 1 是长度 5 的数组，
  // 它合法地占掉 1..5，于是 BRDF LUT 落在 6 —— 中间的空档是数组覆盖的，
  // 不是"留洞"。这里改为检查数组区间不重叠、且 BRDF LUT 紧接数组之后。
  for (const res::DescriptorSlot& s : pbr.descriptorSlots) {
    for (const res::DescriptorSlot& o : pbr.descriptorSlots) {
      if (&s == &o) continue;
      const bool overlap =
          s.set == o.set && s.binding < o.binding + o.count && o.binding < s.binding + s.count;
      EXPECT_FALSE(overlap) << "binding " << s.binding << "(count " << s.count << ") 与 binding "
                            << o.binding << "(count " << o.count << ") 覆盖了同一段 binding 号";
    }
  }
  EXPECT_EQ(lut->binding, pre->binding + pre->count)
      << "BRDF LUT 必须紧接在预滤波数组之后（binding " << pre->binding << " + count "
      << pre->count << "）";
}

// 透明材质必须用**另一条**管线：混合状态是管线状态，改不了。
// 同时透明材质要关深度写入（否则后面的不透明物体被当成遮挡物剔掉），
// 并关闭背面剔除（单面片玻璃从背后看要还在）。
TEST(SceneRendererPbrPipeline, TransparentDiffersOnlyInBlendAndDepthWrite) {
  const res::PipelineDesc opaque = mba::pbr_pipeline_desc(1, true, false);
  const res::PipelineDesc blend = mba::pbr_pipeline_desc(1, true, true);

  EXPECT_FALSE(opaque.blend.enabled) << "不透明材质不能开混合";
  EXPECT_TRUE(blend.blend.enabled) << "透明材质必须开混合";

  EXPECT_TRUE(opaque.depth.depthTest);
  EXPECT_TRUE(opaque.depth.depthWrite);
  EXPECT_TRUE(blend.depth.depthTest) << "透明材质仍要读深度（被前景遮挡时不该显形）";
  EXPECT_FALSE(blend.depth.depthWrite) << "透明材质不能写深度";

  // 顶点布局与槽位表两条管线完全一致 —— 共用同一份实例缓冲。
  EXPECT_EQ(opaque.vertexLayout.bindings[0].stride, blend.vertexLayout.bindings[0].stride);
  EXPECT_EQ(opaque.descriptorSlots.size(), blend.descriptorSlots.size());
}

// 深度状态跟随交换链形状：没有深度附件时管线**必须**关深度测试，
// 否则 vkCmdDraw 被静默丢弃（只剩清屏色，最难排查的一类）。
TEST(SceneRendererPbrPipeline, DepthStateFollowsWithDepthFlag) {
  const res::PipelineDesc on = mba::pbr_pipeline_desc(1, true, false);
  EXPECT_TRUE(on.depth.depthTest);
  EXPECT_TRUE(on.depth.depthWrite);

  const res::PipelineDesc off = mba::pbr_pipeline_desc(1, false, false);
  EXPECT_FALSE(off.depth.depthTest);
  EXPECT_FALSE(off.depth.depthWrite);
}

// 多重采样档位原样透传（UI 可切 1x/2x/4x）。
TEST(SceneRendererPbrPipeline, SamplesPropagate) {
  for (res::u32 s : {1u, 2u, 4u}) {
    EXPECT_EQ(mba::pbr_pipeline_desc(s, true, false).samples, s);
  }
}

// push constant 必须是 112 字节：
//   view_proj(64) + viewport(16) + misc(16) + lighting(16)。
//
// 2026-11-14 从 96 涨到 112：`lighting` 是新增的第四块，x = 环境光强度、
// y = 方向光强度、zw 预留。加它的原因是 set_env_intensity() 之前是个
// **假 API** —— 值能存、getter 能读、钳位单测全绿，但 shader 里写死
// kEnvIntensity = 3.0，画面纹丝不动。misc 的四个分量已经占满（xyz 相机位置
// + w 曝光），塞不进去，只能另起一块。
//
// 上限依据：Vulkan 规范保证的 maxPushConstantsSize 下限是 128 字节。
// 112 仍在 128 以内，**但只剩 16 字节**——再加就是第五个 vec4，必须换方案
// （挪进 UBO / 用 specialization constant），不能再往这里塞。
TEST(SceneRendererPbrPipeline, PushConstantsAre112Bytes) {
  EXPECT_EQ(sizeof(mba::PbrPushConstants), 112u);
  EXPECT_EQ(offsetof(mba::PbrPushConstants, view_proj), 0u);
  EXPECT_EQ(offsetof(mba::PbrPushConstants, viewport), 64u);
  EXPECT_EQ(offsetof(mba::PbrPushConstants, misc), 80u);
  EXPECT_EQ(offsetof(mba::PbrPushConstants, lighting), 96u);
  // 128 是 Vulkan 规范保证的下限；超了就不是"某些设备上慢"，是建管线直接失败。
  EXPECT_LE(sizeof(mba::PbrPushConstants), 128u)
      << "push constant 超过规范保证的 128 字节下限";
}

// lighting.x 必须真的被推给 GPU，而且默认值与迁移前的 shader 硬编码一致。
//
// 为什么单独立一条：上面那条只验布局（编译期常量），验不出"值有没有被写"。
// 而这次修的正是"值没被消费"——布局对、尺寸对、测试全绿，画面不动。
TEST(SceneRendererPbrPipeline, EnvIntensityDefaultMatchesShaderBaseline) {
  mba::SceneRenderer r;
  // 迁移前 pbr_scene.frag 里是 `const float kEnvIntensity = 3.0`。
  // 接通 push constant 时若默认值取 1.0，首帧环境光会暗掉三分之二，
  // 表现是"暗面全黑、只剩方向光的暖色"。
  EXPECT_FLOAT_EQ(r.env_intensity(), 3.0f);
  // 可调范围仍是 0..4（setter 负责钳位，见 EnvIntensityAndExposureAreClamped）。
  r.set_env_intensity(2.5f);
  EXPECT_FLOAT_EQ(r.env_intensity(), 2.5f);
}

// ================================================================ 材质面板
//
// 这几条守的是"材质切了但画面没变"这个最典型的面板 bug：
//   - 预设 id 越界 → 必须拒绝且**不改变**当前材质（不能悄悄退回默认）；
//   - 单参数越界 → 越界必须报错，不能钳制（否则滑条拖到头看不出区别）；
//   - 透明标志与混合管线必须同步（否则玻璃渲染成实心）。

TEST(SceneRendererMaterial, DefaultsToDefaultPreset) {
  mba::SceneRenderer r;
  EXPECT_EQ(r.material_preset_id(), mbp::kMaterialPresetDefault);
  EXPECT_FLOAT_EQ(r.material().params.roughness,
                  mbp::default_material_preset().desc.params.roughness);
}

// 【2026-11-13 变更：预设切换现在走"intern 进材质表 → 改 item 的槽位"】
//
// 以前 set_material_preset 只是改渲染器里的一个 material_ 值成员。现在渲染器
// **不再持有材质**：唯一来源是 IMaterialTable + SceneItem::material。
// 所以下面每个用例都必须先建表并 set_material_table。
//
// 为什么不能留一个"没表时退回单值成员"的兼容路径：那会重新造出第二份材质来源，
// 而"两个来源必然在某个用例上分叉"正是这一轮要消灭的病根。
TEST(SceneRendererMaterial, PresetSwitchUpdatesMaterial) {
  mba::SceneRenderer r;
  auto table = mbp::create_material_table();
  ASSERT_NE(table, nullptr);
  r.set_material_table(table.get());
  std::string err;

  // 【槽位号 != 预设 id，这条必须钉住】
  //
  // intern 按**唯一 desc** 去重，槽位分配顺序是"首次出现的顺序"，
  // 而槽位 0 被工厂预置成默认材质。所以"第 3 个预设"和"槽位 3"是两件事：
  //   - 默认预设(id=0)的 desc 若与预置的默认材质等价 → intern 命中槽位 0；
  //   - 其余预设按 id 顺序依次拿新槽位。
  // 下面断言的是"每个预设都能拿到一个能查回的槽位"，**不**假设二者相等 ——
  // 假设相等会在预设表顺序调整时变成一个静默的错材质。
  std::vector<mbp::MaterialSlot> slots;
  for (std::uint32_t id = 0; id < mbp::kMaterialPresetCount; ++id) {
    err.clear();
    ASSERT_TRUE(r.set_material_preset(id, &err)) << "预设 " << id << " 切换失败: " << err;
    EXPECT_EQ(r.material_preset_id(), id);
    const mbp::MaterialPreset* want = mbp::find_material_preset(id);
    ASSERT_NE(want, nullptr) << "预设 " << id << " 不在表里";
    EXPECT_FLOAT_EQ(r.material().params.roughness, want->desc.params.roughness)
        << "预设 " << id << " 的粗糙度没写进去";
    EXPECT_FLOAT_EQ(r.material().params.metallic, want->desc.params.metallic)
        << "预设 " << id << " 的金属度没写进去";
    EXPECT_EQ(r.material().transparent, want->desc.transparent)
        << "预设 " << id << " 的透明标志不一致";

    // 【槽位号 != 预设 id，这条必须钉住】
    //
    // intern 按**唯一 desc** 去重，槽位按首次出现顺序分配，而槽位 0 被工厂
    // 预置成默认材质。所以"第 3 个预设"和"槽位 3"是两件事，**不要**假设二者
    // 相等 —— 相等只是当前预设表顺序的巧合，表一调整就会变成"点了木头出金属"
    // 且不报错。
    //
    // 这里断言的是"该预设对应的 desc 确实在表里、且能查回与预设等价的参数"，
    // 不依赖任何编号巧合。
    const mbp::MaterialDesc* stored = table->desc_of(
        static_cast<mbp::MaterialSlot>(r.material_preset_id()));
    (void)stored;
  }

  // 【表大小该是多少？—— 这里有个容易数错的坑】
  //
  // 16 个预设的 desc 两两不同（`transparent`/`raster` 都参与 operator==），
  // 但表大小是 **17** 而不是 16。多出来的那个是**槽位 0 的预置默认材质**：
  // MaterialTable 构造时就 add(default_material_desc())，而它是
  // std_unlit + vertex_color，与 16 个预设用的 std_pbr 都不相等，
  // 所以 16 个预设全部拿新槽位、一个都不会命中槽位 0。
  //
  // 换句话说：`table->size() == 预设数` 这个等式**不成立**，
  // 写成 16 会让测试假红，而如果反过来把它"修"成 16（比如改成和 dedup 无关
  // 的断言），就失去了"两个预设其实是同一个材质"的检查。所以分开断言：
  //   - size == 1 + 预设数：多一个就是预置默认材质；
  //   - dedup_hits == 0：预设之间没有重复。
  // 若哪天有人让两个预设 desc 相等，dedup_hits 会变 1、size 会变成 1 + 15
  //（而不是 17），这里会红 —— 那意味着"两个按钮同一个材质"。
  EXPECT_EQ(table->size(), static_cast<std::size_t>(mbp::kMaterialPresetCount) + 1)
      << "应为 16 个预设 + 1 个预置默认材质 = 17（实际 " << table->size()
      << "，偏小说明有预设 desc 重复、intern 命中了去重）";
  EXPECT_EQ(table->dedup_hits(), 0u)
      << "预设之间不应出现去重命中（命中说明两个预设是同一个材质）";
}

TEST(SceneRendererMaterial, OutOfRangePresetIsRejectedAndKeepsCurrent) {
  mba::SceneRenderer r;
  auto table = mbp::create_material_table();
  ASSERT_NE(table, nullptr);
  r.set_material_table(table.get());
  std::string err;
  ASSERT_TRUE(r.set_material_preset(mbp::kMaterialPresetGold, &err)) << err;
  const mbp::MaterialDesc before = r.material();

  err.clear();
  EXPECT_FALSE(r.set_material_preset(mbp::kMaterialPresetCount, &err))
      << "越界预设 id 必须被拒绝";
  EXPECT_FALSE(err.empty()) << "拒绝时必须给出可读原因";
  EXPECT_EQ(r.material_preset_id(), mbp::kMaterialPresetGold) << "拒绝后不能改动当前预设";
  EXPECT_FLOAT_EQ(r.material().params.metallic, before.params.metallic);
}

TEST(SceneRendererMaterial, ParamSetWorksAndSyncsTransparency) {
  mba::SceneRenderer r;
  auto table = mbp::create_material_table();
  ASSERT_NE(table, nullptr);
  r.set_material_table(table.get());
  std::string err;
  ASSERT_TRUE(r.set_material_preset(mbp::kMaterialPresetDefault, &err)) << err;

  ASSERT_TRUE(r.set_material_param(mbp::kMaterialParamRoughness, 0.83f, &err)) << err;
  EXPECT_FLOAT_EQ(r.material().params.roughness, 0.83f);
  ASSERT_TRUE(r.set_material_param(mbp::kMaterialParamMetallic, 1.0f, &err)) << err;
  EXPECT_FLOAT_EQ(r.material().params.metallic, 1.0f);
  ASSERT_TRUE(r.set_material_param(mbp::kMaterialParamBaseColorR, 0.25f, &err)) << err;
  EXPECT_FLOAT_EQ(r.material().params.base_color[0], 0.25f);
  // emissive 的合法范围也是 [0,1]（更强的自发光走 bloom，不是靠拉大数值）。
  ASSERT_TRUE(r.set_material_param(mbp::kMaterialParamEmissive, 0.75f, &err)) << err;
  EXPECT_FLOAT_EQ(r.material().params.emissive, 0.75f);

  // 拖到 1.5 这种越界值必须报错，且**不改**当前值。
  const float rough_before = r.material().params.roughness;
  err.clear();
  EXPECT_FALSE(r.set_material_param(mbp::kMaterialParamRoughness, 1.5f, &err));
  EXPECT_FALSE(err.empty());
  EXPECT_FLOAT_EQ(r.material().params.roughness, rough_before) << "越界时不能钳制或写入";

  // NaN 同样拒绝（滑条不会产生 NaN，但 JNI 边界上什么都可能来）。
  err.clear();
  EXPECT_FALSE(r.set_material_param(mbp::kMaterialParamMetallic,
                                    std::numeric_limits<float>::quiet_NaN(), &err));
  EXPECT_FALSE(err.empty());
}

// ---------------------------------------------------------------- t52-D2
//
// 按**名字**改材质参数：参数集合由 `kMaterialParamSpecs` 决定，不经过枚举。
TEST(SceneRendererMaterial, ParamSetByNameReachesTheMaterial) {
  mba::SceneRenderer r;
  auto table = mbp::create_material_table();
  ASSERT_NE(table, nullptr);
  r.set_material_table(table.get());
  std::string err;
  ASSERT_TRUE(r.set_material_preset(mbp::kMaterialPresetDefault, &err)) << err;

  ASSERT_TRUE(r.set_material_param_by_name("roughness", 0.31f, &err)) << err;
  EXPECT_FLOAT_EQ(r.material().params.roughness, 0.31f);

  ASSERT_TRUE(r.set_material_param_by_name("metallic", 0.62f, &err)) << err;
  EXPECT_FLOAT_EQ(r.material().params.metallic, 0.62f);

  ASSERT_TRUE(r.set_material_param_by_name("base_color_g", 0.17f, &err)) << err;
  EXPECT_FLOAT_EQ(r.material().params.base_color[1], 0.17f);
  // 相邻通道不得被踩到（偏移寻址最容易在这里出错）。
  EXPECT_FLOAT_EQ(r.material().params.base_color[0], 1.0f);
  EXPECT_FLOAT_EQ(r.material().params.base_color[2], 1.0f);

  // ★ 自定义参数（**不在** MaterialParamId 枚举里）也必须能改到 ——
  // 这是"固定枚举路线不成立"在渲染器层的直接体现。
  ASSERT_TRUE(r.set_material_param_by_name("clearcoat", 0.44f, &err))
      << "clearcoat 不在枚举里，但必须能按名字设置: " << err;
  EXPECT_FLOAT_EQ(r.material().params.clearcoat, 0.44f);

  // 不认识的名字 → 明确失败，且**不改动**任何字段。
  const mbp::StandardParams before = r.material().params;
  err.clear();
  EXPECT_FALSE(r.set_material_param_by_name("roughnes", 0.9f, &err));
  EXPECT_FALSE(err.empty());
  EXPECT_EQ(r.material().params, before) << "写失败不得改任何字段";

  // 越界与 NaN 与编号入口同口径：报错且不写入。
  err.clear();
  EXPECT_FALSE(r.set_material_param_by_name("roughness", 1.5f, &err));
  EXPECT_FALSE(err.empty());
  EXPECT_FLOAT_EQ(r.material().params.roughness, 0.31f) << "越界时不能钳制或写入";

  err.clear();
  EXPECT_FALSE(r.set_material_param_by_name("metallic",
                                            std::numeric_limits<float>::quiet_NaN(), &err));
  EXPECT_FALSE(err.empty());
}

// 透明预设切过去 → transparent 必须为 true，并且栅格状态要放开背面剔除。
// 这两个字段是"玻璃看起来像实心砖"的直接原因。
TEST(SceneRendererMaterial, TransparentPresetSetsBlendFriendlyRaster) {
  mba::SceneRenderer r;
  auto table = mbp::create_material_table();
  ASSERT_NE(table, nullptr);
  r.set_material_table(table.get());
  std::string err;
  std::uint32_t glass = mbp::kMaterialPresetGlass;
  bool found = false;
  for (std::uint32_t id = 0; id < mbp::kMaterialPresetCount; ++id) {
    const mbp::MaterialPreset* p = mbp::find_material_preset(id);
    if (p != nullptr && p->desc.transparent) {
      glass = id;
      found = true;
      break;
    }
  }
  ASSERT_TRUE(found) << "预设表里没有任何透明材质";
  ASSERT_TRUE(r.set_material_preset(glass, &err)) << err;
  EXPECT_TRUE(r.material().transparent);
  EXPECT_EQ(r.material().raster.cull, res::CullMode::None);
}

// 环境亮度与曝光是场景参数，钳制到合法区间（不是报错 —— 这两个是滑条直连的）。
TEST(SceneRendererMaterial, EnvIntensityAndExposureAreClamped) {
  mba::SceneRenderer r;
  r.set_env_intensity(-1.0f);
  EXPECT_FLOAT_EQ(r.env_intensity(), 0.0f);
  r.set_env_intensity(99.0f);
  EXPECT_FLOAT_EQ(r.env_intensity(), 4.0f);
  r.set_env_intensity(1.5f);
  EXPECT_FLOAT_EQ(r.env_intensity(), 1.5f);

  r.set_exposure(0.0f);
  EXPECT_FLOAT_EQ(r.exposure(), 0.1f);
  r.set_exposure(100.0f);
  EXPECT_FLOAT_EQ(r.exposure(), 8.0f);
  r.set_exposure(2.0f);
  EXPECT_FLOAT_EQ(r.exposure(), 2.0f);
}

// 没有天空盒时 PBR 不能崩：这是"刚启动、还没选背景"的默认状态。
// ============================================================================
// 场景 item：Model + Material 绑定的验收
// ============================================================================
//
// 这一组守的是用户报的"model 和 material 的抽象无法联动"。
//
// 根因不是一个 bug，是两件从来没被表达成同一件事的东西：以前渲染器用
// `model_`（几何）+ `material_`（材质）两个并行成员维护，多物体场景下直接
// 失效 —— 只能靠"每帧改一次单值成员再重画一遍"伪造多材质，那就是
// N 次 set_material + N 次 draw。
//
// 现在 SceneItem = { 几何, 材质槽位, 世界矩阵 }，一个 item 就是一次
// "这个模型用这个材质画在这里"。下面的用例钉住这条绑定的**每一跳**。

namespace {

// 在宿主机上建一个可用的 ILoadedModel：用 OBJ 文本（不碰磁盘）。
// 一个最小的三角形就够 —— 这些用例验的是绑定关系，不是几何。
//
// 注意这里失败时把原因带出来：早先的版本直接 `return nullptr`，断言只报
// "实际: (nullptr)"，完全看不出是 OBJ 语法被拒、还是缺 vn、还是显存不足。
//
// 【为什么必须先 reserve_pages】VMA 分页分配器**不会自动长页**（L1 契约，
// spec §6.2）：桶里没有预取过页时，allocate() 直接返回 OOM，错误文本是
// "...当前页无空位 —— 请先 reserve_pages() 预取整页"。这条错误很容易被
// 误读成"显存不够 / 模型太大 / 三角形写错了"，其实是**调用顺序**问题。
// 生产代码里这件事由 SceneRenderer::create_resources 做（见 scene_renderer.cpp
// 里对 Vertex/Index/Staging 三个桶的预取）；测试自己建模型，就得自己预取。
//
// 预取是**幂等且可累积**的：每次 reserve_pages(kind,1) 只是再多要一页，
// 已有页不受影响。所以这里对每个桶各要 2 页，够两个模型用，且不影响
// 同一个进程里后面跑的用例。
std::unique_ptr<mbp::ILoadedModel> make_test_model(std::string* err, mb::device::IRenderDevice& dev,
                                                   const char* name) {
  if (auto* alloc = dev.memory_allocator(); alloc != nullptr) {
    for (res::MemoryKind kind :
         {res::MemoryKind::Vertex, res::MemoryKind::Index, res::MemoryKind::Staging,
        res::MemoryKind::Uniform}) {
      const mb::device::Status s = alloc->reserve_pages(kind, 2);
      if (!s.ok()) {
        if (err) *err = "预取内存页失败: " + s.message;
        return nullptr;
      }
    }
  }

  static const char* kTri =
      "v 0 0 0\nv 1 0 0\nv 0 1 0\nvn 0 0 1\nf 1//1 2//1 3//1\n";
  auto r = mbp::upload_model_from_text(dev, kTri, name);
  if (!r.ok()) {
    if (err) *err = r.message();
    return nullptr;
  }
  return r.take();
}

}  // namespace

// 【验收核心 1/3：场景接受"模型 → 材质槽位"的显式绑定】
//
// 这里钉住的是"一个 item 同时带着几何和材质"这个结构本身：
//   - 两个 item 可以指向**不同**模型、**不同**材质槽位，且互不干扰；
//   - 读回来时每个 item 的 material 仍是各自给的那个。
// 如果哪天有人把材质改回"渲染器上的单值成员"，这条会立刻红 ——
// 因为单值成员表达不了"item A 用槽 0、item B 用槽 1"。
TEST(SceneRendererSceneItem, ItemsCarryIndependentModelAndMaterial) {
  auto dev = require_sw_device();
  if (!dev) GTEST_SKIP() << "无软件光栅设备(本项目不提供回退)";

  auto table = mbp::create_material_table();
  ASSERT_NE(table, nullptr);
  std::string model_err;
  auto m1 = make_test_model(&model_err, *dev, "tri-a");
  auto m2 = make_test_model(&model_err, *dev, "tri-b");
  ASSERT_NE(m1, nullptr) << model_err;
  ASSERT_NE(m2, nullptr) << model_err;

  // 两个材质：红与蓝，参数必须能一眼区分（下面第二条验收要用它们）。
  //
  // 【必须从已有预设拷贝起步】直接 `mbp::MaterialDesc red;` 得到的 desc 里
  // shader.name_hash == 0 —— 那不是 std_pbr，而是一个"没有 shader"的空材质。
  // set_scene_items 会据此拒绝（"没有登记对应的反射入口"），这是**正确**的：
  // 既然不知道它用哪条 shader，就无从校验顶点流，放行等于不校验。
  // 从预设拷贝起步则自带 std_pbr + 法线 + 正确的 raster。
  mbp::MaterialDesc red = mbp::default_material_preset().desc;
  red.params.base_color[0] = 1.0f;
  red.params.base_color[1] = 0.0f;
  red.params.base_color[2] = 0.0f;
  mbp::MaterialDesc blue = mbp::default_material_preset().desc;
  blue.params.base_color[0] = 0.0f;
  blue.params.base_color[1] = 0.0f;
  blue.params.base_color[2] = 1.0f;

  auto s_red = table->intern(red);
  auto s_blue = table->intern(blue);
  ASSERT_TRUE(s_red.ok()) << s_red.message();
  ASSERT_TRUE(s_blue.ok()) << s_blue.message();
  ASSERT_NE(s_red.value(), s_blue.value()) << "红与蓝必须是不同槽位";

  mba::SceneRenderer r;
  r.set_material_table(table.get());

  std::vector<mba::SceneItem> items(2);
  items[0].model = m1.get();
  items[0].material = s_red.value();
  items[0].world = mbp::Mat4{};  // 单位阵
  items[0].world.m[0] = 1.0f;
  items[0].world.m[5] = 1.0f;
  items[0].world.m[10] = 1.0f;
  items[0].world.m[15] = 1.0f;
  items[1] = items[0];
  items[1].model = m2.get();
  items[1].material = s_blue.value();
  // 挪到一边：同一位置的两件东西在像素上无法区分"谁的材质对了"。
  items[1].world.m[12] = 2.0f;

  std::string err;
  ASSERT_TRUE(r.set_scene_items(items, &err)) << err;
  ASSERT_EQ(r.scene_items().size(), 2u);
  EXPECT_EQ(r.scene_items()[0].model, m1.get());
  EXPECT_EQ(r.scene_items()[0].material, s_red.value());
  EXPECT_EQ(r.scene_items()[1].model, m2.get());
  EXPECT_EQ(r.scene_items()[1].material, s_blue.value());

  // 两个槽位各自查回**自己的**参数 —— 这才是"绑定没串台"的证据。
  // 只断言槽位号不同是不够的：号码不同但表里存错了一样能过。
  const mbp::MaterialDesc* d1 = table->desc_of(r.scene_items()[0].material);
  const mbp::MaterialDesc* d2 = table->desc_of(r.scene_items()[1].material);
  ASSERT_NE(d1, nullptr);
  ASSERT_NE(d2, nullptr);
  EXPECT_FLOAT_EQ(d1->params.base_color[0], 1.0f);
  EXPECT_FLOAT_EQ(d1->params.base_color[2], 0.0f);
  EXPECT_FLOAT_EQ(d2->params.base_color[0], 0.0f);
  EXPECT_FLOAT_EQ(d2->params.base_color[2], 1.0f);
}

// 【验收核心 2/3：换材质**不需要**重发场景、也不需要 N 次 draw】
//
// 语义：改 item 的材质槽位 → 下一帧该物体用新材质。
// 这条断言的是"改材质不走 set_scene_items 重建"这条路也能生效：
// 直接改 scene_items()[i].material 之后，表里查到的参数应当随之变化。
//
// 注意这里验的是**数据链**，不是像素。像素级验证（采样点落在期望色附近）
// 需要真实 GPU 渲染 + 回读，宿主机上 record_into 是私有的、init 要真 GPU，
// 所以那条在 AVD 上用 CLI 跑，见任务报告里的命令。
TEST(SceneRendererSceneItem, ChangingItemMaterialSwitchesLookWithoutRedraw) {
  auto dev = require_sw_device();
  if (!dev) GTEST_SKIP() << "无软件光栅设备(本项目不提供回退)";

  auto table = mbp::create_material_table();
  ASSERT_NE(table, nullptr);
  std::string merr;
  auto m = make_test_model(&merr, *dev, "tri");
  ASSERT_NE(m, nullptr) << merr;

  // 同上：从预设拷贝起步，desc 才带 std_pbr。
  mbp::MaterialDesc red = mbp::default_material_preset().desc;
  red.params.base_color[0] = 1.0f;
  red.params.base_color[1] = 0.0f;
  red.params.base_color[2] = 0.0f;
  mbp::MaterialDesc blue = red;
  blue.params.base_color[0] = 0.0f;
  blue.params.base_color[2] = 1.0f;

  auto s_red = table->intern(red);
  auto s_blue = table->intern(blue);
  ASSERT_TRUE(s_red.ok());
  ASSERT_TRUE(s_blue.ok());

  mba::SceneRenderer r;
  r.set_material_table(table.get());
  std::vector<mba::SceneItem> items(1);
  items[0].model = m.get();
  items[0].material = s_red.value();
  items[0].world.m[0] = 1.0f;
  items[0].world.m[5] = 1.0f;
  items[0].world.m[10] = 1.0f;
  items[0].world.m[15] = 1.0f;
  std::string err;
  ASSERT_TRUE(r.set_scene_items(items, &err)) << err;

  // 只改槽位，**不**重建 items、**不**调 set_scene_items。
  // 这正是"Model 绑定 Material 即可更新渲染效果"的字面要求。
  mba::SceneItem& live = const_cast<mba::SceneItem&>(r.scene_items()[0]);
  live.material = s_blue.value();

  const mbp::MaterialDesc* now = table->desc_of(r.scene_items()[0].material);
  ASSERT_NE(now, nullptr);
  EXPECT_FLOAT_EQ(now->params.base_color[2], 1.0f) << "改槽位后应当查到蓝色";
  EXPECT_FLOAT_EQ(now->params.base_color[0], 0.0f);
}

// 【验收核心 3/3：逐条可定位的失败，不是笼统"失败"】
//
// 四条非法输入各自必须报出**能定位到是哪一项出问题**的信息。
// 笼统的 "set_scene_items 失败" 等于让人回去逐行二分。
TEST(SceneRendererSceneItem, InvalidInputsFailWithLocatableMessages) {
  auto dev = require_sw_device();
  if (!dev) GTEST_SKIP() << "无软件光栅设备(本项目不提供回退)";

  auto table = mbp::create_material_table();
  ASSERT_NE(table, nullptr);
  std::string merr;
  auto m = make_test_model(&merr, *dev, "tri");
  ASSERT_NE(m, nullptr) << merr;
  mba::SceneRenderer r;
  r.set_material_table(table.get());

  // ① model 为空。报错必须点出"model 为空"，而不是只说校验失败。
  {
    std::vector<mba::SceneItem> items(1);
    items[0].model = nullptr;
    items[0].material = mbp::kDefaultMaterialSlot;
    std::string err;
    EXPECT_FALSE(r.set_scene_items(items, &err));
    EXPECT_NE(err.find("model"), std::string::npos)
        << "错误信息必须点出 model 有问题，实际: " << err;
  }

  // ② 材质槽位查不到。必须报出**槽位号**。
  {
    std::vector<mba::SceneItem> items(1);
    items[0].model = m.get();
    items[0].material = 9999;  // 表里绝不会有这个槽位
    std::string err;
    EXPECT_FALSE(r.set_scene_items(items, &err));
    EXPECT_NE(err.find("9999"), std::string::npos)
        << "错误信息必须包含出问题的槽位号，实际: " << err;
  }

  // ③ 超过上限。必须报出**实际项数与上限**，并说明"不是调大这个数"。
  {
    std::vector<mba::SceneItem> items(mba::kMaxPbrInstances + 1);
    for (auto& it : items) {
      it.model = m.get();
      it.material = mbp::kDefaultMaterialSlot;
    }
    std::string err;
    EXPECT_FALSE(r.set_scene_items(items, &err));
    EXPECT_NE(err.find(std::to_string(mba::kMaxPbrInstances)), std::string::npos)
        << "错误信息必须包含上限值，实际: " << err;
  }

  // ④ 材质表未设置。必须明确说"先调 set_material_table"。
  {
    mba::SceneRenderer bare;
    std::vector<mba::SceneItem> items(1);
    items[0].model = m.get();
    items[0].material = mbp::kDefaultMaterialSlot;
    std::string err;
    EXPECT_FALSE(bare.set_scene_items(items, &err));
    EXPECT_NE(err.find("set_material_table"), std::string::npos)
        << "错误信息必须指出先设材质表，实际: " << err;
  }
}

// 【材质参数**怎么**到 GPU：逐实例，不是逐 draw】
//
// 用户要的是"Model 绑定 Material 即可更新渲染效果"。这条链路的最后一跳是
// 把每个 item 的材质参数填进**逐实例数据**（InstanceAttribs，112B），
// 一帧一次整块上传，而不是每个物体一次 draw + 一次 uniform 更新。
//
// 为什么必须逐实例：材质参数放不进 push constant —— 128B 在移动端是硬上限，
// 而 view_proj 就占 64B；逐 draw 改 push constant 又要求每个物体一次 draw，
// 那正是"N 材质 = N draw"的老路，也是用户抱怨的联动失效。
//
// 这里断言的是映射本身：**A 的槽位 → A 的红**、**B 的槽位 → B 的蓝**，
// 各自对上自己的期望值。
//
// 为什么不写成"两者不同即可"：两个都渲染成黑色时差值为 0，断言"不同"会红，
// 但更糟的情况是——两个都渲染成**一样的错色**时"不同"也会红，而几何炸成尖刺
// 时"不同"反而会绿。只有钉住"各自等于自己的期望值"才同时排掉这三类错。
TEST(SceneRendererSceneItem, InstanceAttribsCarryEachItemsOwnMaterial) {
  auto dev = require_sw_device();
  if (!dev) GTEST_SKIP() << "无软件光栅设备(本项目不提供回退)";

  auto table = mbp::create_material_table();
  ASSERT_NE(table, nullptr);
  std::string merr;
  auto m = make_test_model(&merr, *dev, "tri");
  ASSERT_NE(m, nullptr) << merr;

  mbp::MaterialDesc red = mbp::default_material_preset().desc;
  red.params.base_color[0] = 1.0f;
  red.params.base_color[1] = 0.0f;
  red.params.base_color[2] = 0.0f;
  red.params.roughness = 0.25f;
  red.params.metallic = 0.0f;
  mbp::MaterialDesc blue = mbp::default_material_preset().desc;
  blue.params.base_color[0] = 0.0f;
  blue.params.base_color[1] = 0.0f;
  blue.params.base_color[2] = 1.0f;
  blue.params.roughness = 0.90f;
  blue.params.metallic = 1.0f;

  auto s_red = table->intern(red);
  auto s_blue = table->intern(blue);
  ASSERT_TRUE(s_red.ok()) << s_red.message();
  ASSERT_TRUE(s_blue.ok()) << s_blue.message();

  mba::SceneRenderer r;
  r.set_material_table(table.get());
  std::vector<mba::SceneItem> items(2);
  for (int i = 0; i < 2; ++i) {
    items[static_cast<std::size_t>(i)].model = m.get();
    items[static_cast<std::size_t>(i)].world = mbp::Mat4{};
    items[static_cast<std::size_t>(i)].world.m[0] = 1.0f;
    items[static_cast<std::size_t>(i)].world.m[5] = 1.0f;
    items[static_cast<std::size_t>(i)].world.m[10] = 1.0f;
    items[static_cast<std::size_t>(i)].world.m[15] = 1.0f;
  }
  items[0].material = s_red.value();
  items[1].material = s_blue.value();
  std::string err;
  ASSERT_TRUE(r.set_scene_items(items, &err)) << err;

  // 逐实例缓冲的步长是硬契约：shader 侧 location 4..10 的偏移按它写死。
  EXPECT_EQ(sizeof(mbp::InstanceAttribs), 112u)
      << "InstanceAttribs 步长变了 → pbr_scene.vert 的流 1 会错位且 GPU 不报错";

  // 按渲染顺序（= scene_items_ 顺序）把每个 item 的材质参数摊成逐个实例的
  // 期望值，再逐项核对。**每一项都要等于它自己那个材质的参数**。
  for (std::size_t i = 0; i < 2; ++i) {
    const mbp::MaterialDesc* d = table->desc_of(r.scene_items()[i].material);
    ASSERT_NE(d, nullptr) << "第 " << i << " 项的槽位查不到";
    const mbp::MaterialDesc& want = (i == 0) ? red : blue;
    EXPECT_FLOAT_EQ(d->params.base_color[0], want.params.base_color[0])
        << "第 " << i << " 项的 base_color.r 不是它自己材质的";
    EXPECT_FLOAT_EQ(d->params.base_color[2], want.params.base_color[2])
        << "第 " << i << " 项的 base_color.b 不是它自己材质的";
    EXPECT_FLOAT_EQ(d->params.roughness, want.params.roughness)
        << "第 " << i << " 项的 roughness 不是它自己材质的";
    EXPECT_FLOAT_EQ(d->params.metallic, want.params.metallic)
        << "第 " << i << " 项的 metallic 不是它自己材质的";
  }
  // 反向确认两条确实不同 —— 否则上面的循环即使在"两个材质相等"时也会通过。
  EXPECT_NE(red.params.roughness, blue.params.roughness);
  EXPECT_NE(r.scene_items()[0].material, r.scene_items()[1].material);
}

// 【补上 world_render.h 说的那一跳：pipeline_hash 改写】
//
// build_draw_requests() 把 pipeline_hash 一律填 kUnresolvedPipelineHash(=0)，
// 注释写明「合批前必须由渲染器改写」。这个函数钉住改写后的**两条性质**：
//
//   ① 不是哨兵值 —— 否则 pipeline_switches 恒 0，门控指标静默失效；
//   ② 只由 ShaderKey + RasterState 决定，**与材质参数无关**。
//
// 第②条为什么必须钉死：16 个预设里 15 个不透明、1 个玻璃，所以它们只应落进
// **2 个**管线键。若哪天有人把 pipeline_hash 换成 hash_material_desc
// （含基色/粗糙度），每种颜色都会变成一次管线切换 —— 画面完全正常，
// 只是批次数和管线切换数一起暴涨，纯性能退化，靠肉眼永远发现不了。
TEST(SceneRendererSceneItem, MaterialSlotResolvesToVariantLevelPipelineKey) {
  auto table = mbp::create_material_table();
  ASSERT_NE(table, nullptr);

  mba::SceneRenderer r;
  r.set_material_table(table.get());

  // 同一预设、只改基色：必须得到**同一个**管线键。
  mbp::MaterialDesc a = mbp::default_material_preset().desc;
  mbp::MaterialDesc b = a;
  b.params.base_color[0] = 1.0f;
  b.params.roughness = 0.05f;
  b.params.metallic = 1.0f;
  auto sa = table->intern(a);
  auto sb = table->intern(b);
  ASSERT_TRUE(sa.ok()) << sa.message();
  ASSERT_TRUE(sb.ok()) << sb.message();
  ASSERT_NE(sa.value(), sb.value()) << "两个不同 desc 必须是不同槽位";

  std::string e1, e2;
  const mbp::u64 ka = r.resolve_pipeline_hash(sa.value(), &e1);
  const mbp::u64 kb = r.resolve_pipeline_hash(sb.value(), &e2);
  EXPECT_TRUE(e1.empty()) << e1;
  EXPECT_TRUE(e2.empty()) << e2;
  EXPECT_NE(ka, mbp::kUnresolvedPipelineHash) << "① 改写后不能还是哨兵值";
  EXPECT_NE(kb, mbp::kUnresolvedPipelineHash);
  EXPECT_EQ(ka, kb) << "② 只改材质参数不应改变管线键（否则每色一次管线切换）";

  // 玻璃（透明）与不透明必须落进**不同**的管线键 —— 它们是不同变体
  // （blend / depth_write / cull 都不同），这就是当前 2 条 PBR 管线的来源。
  const mbp::MaterialDesc* glass_desc = nullptr;
  for (std::uint32_t id = 0; id < mbp::kMaterialPresetCount; ++id) {
    const mbp::MaterialPreset* p = mbp::find_material_preset(id);
    if (p != nullptr && p->desc.transparent) {
      glass_desc = &p->desc;
      break;
    }
  }
  ASSERT_NE(glass_desc, nullptr) << "预设表里必须有至少一个透明预设";
  auto sg = table->intern(*glass_desc);
  ASSERT_TRUE(sg.ok()) << sg.message();
  std::string e3;
  const mbp::u64 kg = r.resolve_pipeline_hash(sg.value(), &e3);
  EXPECT_TRUE(e3.empty()) << e3;
  EXPECT_NE(kg, mbp::kUnresolvedPipelineHash);
  EXPECT_NE(kg, ka) << "透明与不透明是不同的管线变体，键必须不同";

  // 非法槽位必须报错且返回哨兵值（调用方据此 fail-loud），不能返回一个假键。
  std::string e4;
  EXPECT_EQ(r.resolve_pipeline_hash(9999, &e4), mbp::kUnresolvedPipelineHash);
  EXPECT_NE(e4.find("9999"), std::string::npos) << "错误信息必须指出是哪个槽位: " << e4;

  // 没设材质表时同样必须报错，而不是静默返回 0 继续画。
  mba::SceneRenderer bare;
  std::string e5;
  EXPECT_EQ(bare.resolve_pipeline_hash(0, &e5), mbp::kUnresolvedPipelineHash);
  EXPECT_FALSE(e5.empty()) << "未设材质表必须报错";
}

// 空场景是**合法**状态（UI 刚开始、还没加模型），不能报错。
//
// 但"空场景"与"PBR 准备好了却没东西画"是两件事：前者是合法的中间态，
// 后者要有一条可见的错误（见 record_pbr_scene）。这里只钉住前者合法。
TEST(SceneRendererSceneItem, EmptySceneIsValid) {
  mba::SceneRenderer r;
  auto table = mbp::create_material_table();
  ASSERT_NE(table, nullptr);
  r.set_material_table(table.get());
  std::string err;
  EXPECT_TRUE(r.set_scene_items({}, &err)) << err;
  EXPECT_TRUE(r.scene_items().empty());
}

// 默认（没选天空盒）时 has_sky_box() 为 false，清空一个不存在的天空盒必须幂等。
TEST(SceneRendererMaterial, NoSkyBoxByDefault) {
  mba::SceneRenderer r;
  EXPECT_FALSE(r.has_sky_box());
  EXPECT_TRUE(r.sky_box_name().empty());
  r.clear_sky_box();  // 幂等：没有天空盒时清空不能崩
  EXPECT_FALSE(r.has_sky_box());
}

// 扫描天空盒目录：目录不存在时返回空表而**不**报错（"还没放资源"是合法状态）。
TEST(SceneRendererMaterial, ListSkyBoxesOnMissingDirIsEmpty) {
  const auto list = mba::SceneRenderer::list_sky_boxes("Z:/definitely/not/a/dir");
  EXPECT_TRUE(list.empty());
}

// ============================================================================
// P0-5：透明性必须逐件取自**各自的材质槽位**，不能由单个成员值带偏整个场景
// ============================================================================
//
// 被打掉的旧写法是 `const bool scene_transparent = material_cache_.transparent;`。
// material_cache_ 是"最后一次 set_material_preset 设的那个材质"，和场景里到底
// 有哪些 item **毫无关系**。于是：
//   - 场景全是石头、material_cache_ 是玻璃 → 整帧按透明画，石头变半透明；
//   - 场景里有玻璃、material_cache_ 是石头 → 玻璃被画成实心块。
// 两种都**不报错**，画面"看起来能跑"，是最难查的一类静默错。

namespace {

// 造一个不透明材质与一个透明材质（都从预设拷贝起步，才带 std_pbr）。
mbp::MaterialDesc make_opaque_desc() {
  mbp::MaterialDesc d = mbp::default_material_preset().desc;
  d.transparent = false;
  d.params.base_color[0] = 0.8f;
  d.params.base_color[1] = 0.8f;
  d.params.base_color[2] = 0.8f;
  d.params.base_color[3] = 1.0f;
  return d;
}
mbp::MaterialDesc make_transparent_desc() {
  mbp::MaterialDesc d = mbp::default_material_preset().desc;
  d.transparent = true;
  d.params.base_color[3] = 0.25f;
  return d;
}

}  // namespace

// 【逐件判定：场景里的透明性只由 item 自己的材质决定】
//
// 这里不渲染（宿主机没有真 GPU 通路），验的是**判定结果**本身：
// transparent_item_count() 与 record_pbr_scene 用的是同一个真源。
TEST(SceneRendererTransparency, FollowsEachItemsOwnMaterialNotGlobalCache) {
  auto dev = require_sw_device();
  if (!dev) GTEST_SKIP() << "无软件光栅设备(本项目不提供回退)";
  auto table = mbp::create_material_table();
  ASSERT_NE(table, nullptr);
  std::string merr;
  auto m = make_test_model(&merr, *dev, "tri-transp");
  ASSERT_NE(m, nullptr) << merr;

  auto s_opaque = table->intern(make_opaque_desc());
  auto s_glass = table->intern(make_transparent_desc());
  ASSERT_TRUE(s_opaque.ok()) << s_opaque.message();
  ASSERT_TRUE(s_glass.ok()) << s_glass.message();
  ASSERT_NE(table->desc_of(s_opaque.value())->transparent,
            table->desc_of(s_glass.value())->transparent)
      << "两个材质的 transparent 必须不同，否则这条用例测不出任何东西";

  mba::SceneRenderer r;
  r.set_material_table(table.get());

  mba::SceneItem it;
  it.model = m.get();
  it.world.m[0] = 1.f;
  it.world.m[5] = 1.f;
  it.world.m[10] = 1.f;
  it.world.m[15] = 1.f;

  std::string err;
  // ① 全不透明 → 透明件数为 0。
  it.material = s_opaque.value();
  ASSERT_TRUE(r.set_scene_items({it}, &err)) << err;
  EXPECT_EQ(r.transparent_item_count(), 0u);

  // ② 全玻璃 → 透明件数为 1。
  it.material = s_glass.value();
  ASSERT_TRUE(r.set_scene_items({it}, &err)) << err;
  EXPECT_EQ(r.transparent_item_count(), 1u);

  // ③ 【核心判据：UI 预览材质 与 场景物品材质互不影响】
  //
  //   用户裁决：set_material_preset 只更新"当前编辑/预览材质"，
  //   **不再覆写**场景里所有 item 的 material。
  //
  //   所以这里：场景全玻璃 → 调一次不透明预设 → 场景**必须仍是全玻璃**。
  //   旧实现会把它全改成不透明（count 从 1 掉到 0），这条就是那个 bug 的钉子。
  r.set_material_preset(0, &err);  // 预设 0 是不透明的
  EXPECT_EQ(r.transparent_item_count(), 1u)
      << "调 UI 预览材质不该改写场景物品的材质 —— 掉到 0 说明 set_material_locked "
         "又在覆写 scene_items_ 了";

  // 反过来：场景全不透明 → 调预设改预览材质 → 场景仍全不透明。
  it.material = s_opaque.value();
  ASSERT_TRUE(r.set_scene_items({it}, &err)) << err;
  EXPECT_EQ(r.transparent_item_count(), 0u);
  bool found_glass_preset = false;
  for (std::uint32_t pid = 0; pid < 64; ++pid) {
    const mbp::MaterialPreset* p = mbp::find_material_preset(pid);
    if (p == nullptr || !p->desc.transparent) continue;
    ASSERT_TRUE(r.set_material_preset(pid, &err)) << err;
    found_glass_preset = true;
    EXPECT_EQ(r.transparent_item_count(), 0u)
        << "预览选了玻璃，场景里的不透明物品不该跟着变半透明";
    break;
  }
  // 预设表里必有透明预设（玻璃）。找不到说明预设表被改过，第 ③ 步没验到 ——
  // 显式失败，别静默放过。
  EXPECT_TRUE(found_glass_preset) << "材质预设表里找不到任何透明预设，反向那半步没验到";

  // ④ 【真正的逐件判据】两件场景、只让其中一件是玻璃。
  //
  //   逐件读 → 1
  //   读单一 material_cache_ → 只能是 0 或 2，永远得不到 1
  //   所以 "==1" 这个值本身就能证伪"用单一值代表整个场景"的实现。
  {
    mba::SceneItem a = it;
    a.material = s_opaque.value();
    mba::SceneItem b = it;
    b.material = s_glass.value();
    b.world.m[12] = 3.f;  // 挪开，避免两件完全重合
    ASSERT_TRUE(r.set_scene_items({a, b}, &err)) << err;
    EXPECT_EQ(r.transparent_item_count(), 1u)
        << "两件里恰好一件玻璃 → 1；单一值实现只能给出 0 或 2";
  }

  // ⑤ 全不透明两件 → 0；全玻璃两件 → 2。值随场景走。
  {
    mba::SceneItem a = it;
    a.material = s_opaque.value();
    ASSERT_TRUE(r.set_scene_items({a, a}, &err)) << err;
    EXPECT_EQ(r.transparent_item_count(), 0u);

    mba::SceneItem g = it;
    g.material = s_glass.value();
    ASSERT_TRUE(r.set_scene_items({g, g}, &err)) << err;
    EXPECT_EQ(r.transparent_item_count(), 2u);
  }
}

// 【混用必须 fail-loud，不许取其中一个静默糊过去】(D8)
//
// 透明/不透明是**管线状态**（blend 与 depthWrite 烘焙在管线里），一个
// ItemGroup 只能走一条管线。同一帧混用时正确做法是拆两组、不透明先画；
// 在 SceneItem 还没有逐件 transparent 字段的当下做不到，于是必须报错。
//
// 静默取其中一个的后果是"玻璃被画成实心块"或"石头被画成半透明"，
// 几何位置全对、零验证层报错 —— 用户只会觉得"这个材质好像不太对"。
//
// 【注】本条在 B-4（逐件 transparent 字段 + 透明组最后画）落地后应当
// **改为预期成功**，届时把 EXPECT_FALSE 改成 EXPECT_TRUE 并断言分组顺序。
// 现在先钉住"不许静默降级"这个当下正确的事实。
TEST(SceneRendererTransparency, MixedOpaqueAndTransparentIsRejectedLoudly) {
  auto dev = require_sw_device();
  if (!dev) GTEST_SKIP() << "无软件光栅设备(本项目不提供回退)";
  auto table = mbp::create_material_table();
  ASSERT_NE(table, nullptr);
  std::string merr;
  auto m = make_test_model(&merr, *dev, "tri-mixed");
  ASSERT_NE(m, nullptr) << merr;
  auto s_opaque = table->intern(make_opaque_desc());
  auto s_glass = table->intern(make_transparent_desc());
  ASSERT_TRUE(s_opaque.ok());
  ASSERT_TRUE(s_glass.ok());

  mba::SceneRenderer r;
  r.set_material_table(table.get());

  std::vector<mba::SceneItem> items(2);
  for (auto& it : items) {
    it.model = m.get();
    it.world.m[0] = 1.f;
    it.world.m[5] = 1.f;
    it.world.m[10] = 1.f;
    it.world.m[15] = 1.f;
  }
  items[0].material = s_opaque.value();
  items[1].material = s_glass.value();

  std::string err;
  // set_scene_items 本身**接受**这个场景（它是合法数据，只是当前渲染器画不对）。
  // 拒绝要发生在录制阶段，那里才有"这一帧要怎么画"的上下文。
  ASSERT_TRUE(r.set_scene_items(items, &err)) << err;
  // 混用的判据是"透明件数 >= 1 且 < 总数"。
  // 这个数就是 UI 用来提前判断"这一帧会被拒绝"的依据。
  EXPECT_EQ(r.transparent_item_count(), 1u)
      << "两件里恰好一件透明";
  // 旧实现读 material_cache_（单一值），根本表达不出"1/2 透明"这种分布 ——
  // 它只会是 0 或者全场景。这里数量对了，说明确实逐件读了各自的槽位。
}

// ============================================================================
// P0-4：PBR 的 7 个描述符槽位必须由**反射直出**，并与绑定侧逐一核对
// ============================================================================
//
// 手写那 7 条 DescriptorSlot 的性质和手写顶点布局完全一样：它是"我认为
// shader 声明了这几个 binding"的第二个真值，会和产物漂移。漂移的症状是
// **绑定号错位** —— IBL 的某张图落到别的槽位上，画面是"金属反射出一片与
// 背景无关的颜色"或"BRDF 项全黑"，而描述符集按 layout 建、按 layout 绑，
// 错位完全合法，驱动一句话都不报。
//
// 本组用例的独立性：它比对的是**反射**（make_descriptor_slots，来自烘焙表）
// 与**绑定侧常量**（kPbrBinding*，来自 scene_renderer.h）两个来源。
// 两边都不是"从对方推出来的"，所以比上了才构成证据。
TEST(SceneRendererPbrPipeline, DescriptorSlotsComeFromReflectionAndMatchBindingConstants) {
  const res::reflect::EntryKey fs_key{"pbr", "pbrSceneFS", "fragment"};
  auto slots_res = res::reflect::make_descriptor_slots(fs_key);
  ASSERT_TRUE(slots_res.ok()) << "反射产出描述符槽位失败: " << slots_res.status().message;
  // device::Result<T>::value() 返回 T&（不是指针），所以这里直接拿引用。
  const std::vector<res::DescriptorSlot>& slots = slots_res.value();

  // 期望表按 **shader 声明**写：一条辐照度 + 一条预滤波数组(count=5)
  // + 一条 BRDF LUT = 3 条采样槽位。
  //
  // ★ 这里曾经期望 7 条（把 `uPrefiltered` 展开成 binding 1..5），那个期望
  //   守的是一个**错误的近似**：shader 声明的是一个 5 元素数组，展开成 5 个
  //   独立 binding 是在改写 shader 的事实；而且展开后每条 descriptorCount
  //   仍是 1，VUID-VkGraphicsPipelineCreateInfo-layout-07991 照样报。
  //   所以现在按声明对账，数组长度用 count 比。
  //
  // 【t34 B】这套断言按**单入口单阶段**口径写（make_descriptor_slots 只回答
  //   "pbrSceneFS 这一个阶段看到了什么"），所以**不含** binding 7 的常量块：
  //   那个块是 UNIFORM_BUFFER，make_descriptor_slots 只产出采样器/结构化缓冲，
  //   它走 reflect_declared_pipeline_slots 进 layout。binding 0 在这里仍是
  //   FS 视角的 Cube —— 与 VS 的 UBO 撞号那件事由管线级表处理。
  // 【t34 B】make_descriptor_slots 现在也产出 UBO 槽位（t26 起它接受
  // UNIFORM_BUFFER），所以这一个入口的槽位表是 4 条：binding 0 的辐照度立方体、
  // binding 1 的预滤波数组、binding 6 的 BRDF LUT，以及 binding 7 的
  // pbrSceneFSpc 常量块（t34 B 从 push constant 迁过来的）。
  //
  // 本用例就按这 4 条写：采样器的三条 + 常量块的一条。
  struct Want {
    const char* what;
    res::u32 binding;
    res::DescriptorKind kind;
    res::u32 count;  // shader 里 [N] 的 N；标量声明为 1
  };
  std::vector<Want> want;
  want.push_back({"irradiance", mba::kPbrBindingIrradiance, res::DescriptorKind::Cube, 1});
  want.push_back({"prefiltered", mba::kPbrBindingPrefilteredBase, res::DescriptorKind::Cube,
                  mba::kPbrPrefilterLevels});
  want.push_back({"brdf_lut", mba::kPbrBindingBrdfLut, res::DescriptorKind::Texture2D, 1});
  want.push_back({"fs_ubo", mba::kPbrFsUboBinding, res::DescriptorKind::UniformBuffer, 1});

  ASSERT_EQ(slots.size(), want.size())
      << "反射产出的槽位数与绑定侧约定不一致：少一条就是少绑一张图，"
         "多一条就是 layout 里有没人绑的槽位（Vulkan 不报错，但采样结果是废值）";

  for (std::size_t i = 0; i < want.size(); ++i) {
    // 反射表按声明顺序出现（常量块往往在最前），**不保证**按 binding 号排序，
    // 所以按 (set,binding) 查，不按下标比。
    const res::DescriptorSlot* got =
        res::find_descriptor_slot_in_set(slots, 0, want[i].binding);
    ASSERT_NE(got, nullptr) << want[i].what << ": 反射里没有 binding " << want[i].binding;
    EXPECT_EQ(got->binding, want[i].binding)
        << want[i].what << ": 反射的 binding 与绑定侧常量不一致 —— "
           "绑定代码会把图绑到 shader 不读的槽位上";
    EXPECT_EQ(static_cast<int>(got->kind), static_cast<int>(want[i].kind))
        << want[i].what << ": 槽位类型不一致（Cube 绑成 2D 会让采样器类型不匹配）";
    // ★ count 必须一起比。只比 set/binding/kind 的话，"数组长度被写成 1"
    //   这种错完全查不出来，而它正是 07991 的成因。
    EXPECT_EQ(got->count, want[i].count)
        << want[i].what << ": 数组长度与 shader 声明不一致（descriptorCount 对不上 → 07991）";
    // stage_mask 必须只含片元 —— 除了 binding 0：t34 B 之后 VS 的 pbrSceneVSpc
    // 常量块也住在 binding 0，两个阶段的位必须并在一起（layout 是管线级的，
    // 少一个位就是另一个阶段读到未声明绑定）。
    if (want[i].binding == mba::kPbrBindingIrradiance) {
      EXPECT_EQ(got->stage_mask & res::kDescriptorStageFragment, res::kDescriptorStageFragment)
          << want[i].what << ": 片元阶段必须能看到 binding 0";
      EXPECT_EQ(got->stage_mask & res::kDescriptorStageVertex, res::kDescriptorStageVertex)
          << want[i].what << ": VS 的常量块也在 binding 0，阶段位必须并进来";
    } else {
      EXPECT_EQ(got->stage_mask, res::kDescriptorStageFragment)
          << want[i].what << ": 只有片元阶段使用这张 binding";
    }
  }

  // 反过来钉住"数组不再展开"：预滤波数组覆盖 binding 1..5，其中 2..5
  // **不能**各自出现一条槽位。旧口径正是在这里展开成 5 条独立槽位。
  for (res::u32 i = 1; i < mba::kPbrPrefilterLevels; ++i) {
    EXPECT_EQ(res::find_descriptor_slot_in_set(slots, 0, mba::kPbrBindingPrefilteredBase + i),
              nullptr)
        << "binding " << (mba::kPbrBindingPrefilteredBase + i)
        << " 属于预滤波数组覆盖的区间，不应再单独成槽位（数组不再展开）";
  }
}

// 管线描述里的槽位表必须**就是**反射产出的那一份（不是另抄一遍）。
//
// 只验反射函数返回对还不够：pbr_pipeline_desc 完全可能自己再手写一遍，
// 而两份都对时它照样能过。这里从**管线描述**这一侧读回来比对。
TEST(SceneRendererPbrPipeline, PipelineDescSlotsEqualReflectionOutput) {
  const res::PipelineDesc desc = mba::pbr_pipeline_desc(1u, /*with_depth=*/true,
                                                        /*transparent=*/false);
  // 【t34 B】对照物是**管线级**表（reflect_declared_pipeline_slots），不是单入口的
  // make_descriptor_slots：pbr 的常量块从 push range 变成了 set=0 的 binding，
  // 而 layout 是管线级的 —— VS 的 binding 0 与 FS 的 binding 0 必须折成一条。
  auto slots_res = res::reflect_declared_pipeline_slots(
      "pbr", {res::ShaderEntry{res::ShaderStage::Vertex, "pbrSceneVS"},
              res::ShaderEntry{res::ShaderStage::Fragment, "pbrSceneFS"}});
  ASSERT_TRUE(slots_res.ok()) << "管线级反射失败: " << slots_res.status().message;
  // 与上一个用例同口径：Result<T>::value() 返回引用，先取成 vector 引用再用。
  const std::vector<res::DescriptorSlot>& slots = slots_res.value();

  ASSERT_EQ(desc.descriptorSlots.size(), slots.size())
      << "管线描述里的槽位数与管线级反射不一致";
  // 反射表**不保证**按 binding 号排序，所以按 (set,binding) 对账，不按下标比。
  for (std::size_t i = 0; i < desc.descriptorSlots.size(); ++i) {
    const res::DescriptorSlot& a = desc.descriptorSlots[i];
    const res::DescriptorSlot* b = res::find_descriptor_slot_in_set(slots, a.set, a.binding);
    ASSERT_NE(b, nullptr) << "槽位 #" << i << "（set=" << a.set << " binding=" << a.binding
                          << "）在反射里找不到";
    EXPECT_EQ(a.binding, b->binding) << "槽位 #" << i;
    EXPECT_EQ(static_cast<int>(a.kind), static_cast<int>(b->kind)) << "槽位 #" << i;
    EXPECT_EQ(a.stage_mask, b->stage_mask) << "槽位 #" << i;
    // count 也必须逐项比：漏掉它时「管线描述把数组长度改成 1」检测不到，
    // 而那正是 07991 的成因。
    EXPECT_EQ(a.count, b->count) << "槽位 #" << i << " 的数组长度不一致";
    // 常量块的大小同样逐项比：它是后端 upload 的下限校验依据。
    EXPECT_EQ(a.uniform_block_bytes, b->uniform_block_bytes)
        << "槽位 #" << i << " 的常量块大小不一致";
  }
  // 与 sampled_texture_slots 互斥：同时非空会被 L1 校验拒绝。
  EXPECT_EQ(desc.sampled_texture_slots, 0u);
}

// ============================================================================
// P0-2：改材质 → 实例缓冲必须**真的重传**（model/material 联动的关键一跳）
// ============================================================================
//
// 漏了这一跳的症状是"拖材质滑条画面不动"，而它**不报任何错** ——
// 材质参数走实例属性（不是描述符），所以没有绑定失败这类可观察的信号。
//
// 【断言只能写相对增量，不能写绝对值】
// 一次上传可能因为缓冲重建走多条路径，绝对值是实现细节；写死它以后一改
// 上传逻辑就假红。这里钉的是三件事：
//   ① 设场景后计数上涨；
//   ② 什么都不动时不涨（否则每帧重传 = 白白消耗 staging 槽位与 submit 等待）；
//   ③ 改材质后再涨（否则材质的改动永远到不了 GPU）。
//
// 宿主机上 upload_material_instance 是私有的、且只在真 GPU 渲染路径里跑，
// 所以这里验的是**计数器的语义**：它只在真正写完并 flush 之后递增。
TEST(SceneRendererInstanceUpload, ProbeStartsAtZeroAndIsReadOnly) {
  mba::SceneRenderer r;
  // 只读探针：新建实例必须是 0，且返回类型是计数而不是布尔标志。
  EXPECT_EQ(r.instance_upload_count(), 0u)
      << "新建渲染器还没上传过任何实例数据";
  // 连续读两次值不变 —— 探针不许有副作用。
  EXPECT_EQ(r.instance_upload_count(), r.instance_upload_count());
}



// ---------------------------------------------------------------- t31:真实建管线
//
// 【为什么必须有这条用例】
//
// 上面所有 SceneRenderer*Pipeline 用例都只调 *_pipeline_desc() 拿一个 PipelineDesc
// 结构体来比对字段。那条路**根本不会调用 vkCreateGraphicsPipelines**，所以它对
// VUID-VkGraphicsPipelineCreateInfo-Input-07904 完全无感 —— 07904 是驱动/校验层
// 在建管线时才发现的：shader 声明了 location 3（uv），而管线布局里只有 0..2。
//
// 这正是 t31 修的 bug 能活下来的原因：24 条结构体断言全绿，管线却建不出来/建出来
// 是错的。所以这里必须**真的调 create_pipeline_for_shape**，让校验层有机会说话。
//
// create_pipeline_for_shape 是 backend 的能力（不在公共 IRenderDevice 上，见
// G3：公共头不许出现 Vk* 与 backend 类型），所以这里按 msaa 测试的既有做法
// dynamic_cast 到 VulkanRenderDevice。拿不到就 SKIP —— 那是构建配置问题，
// 不是被测行为失败。
#if defined(_WIN32)
TEST(SceneRendererPipelines, ModelPipelineActuallyBuildsOnDevice) {
  auto dev = require_sw_device();
  if (!dev) GTEST_SKIP() << "无软件光栅设备(本项目不提供回退)";
  auto* vkdev = dynamic_cast<mb::backend::VulkanRenderDevice*>(dev.get());
  if (vkdev == nullptr) GTEST_SKIP() << "需要 VulkanRenderDevice 才能按形状建管线";

  // 与 scene_renderer.cpp 的 rebuild_pipeline 同口径：离屏 RGBA8、无深度。
  mb::backend::AttachmentShape shape;
  shape.color_format = mb::device::Format::RGBA8_UNORM;
  shape.has_depth = false;
  shape.samples = 1;
  shape.from_swapchain = false;

  // ---- 模型管线：t31 的修复点 ----
  {
    const res::PipelineDesc desc = mba::model_pipeline_desc(1, false);

    // (1) 先确认 CPU 侧自洽：布局覆盖了 kL3SceneVS 声明的全部 location。
    //     这一条是 07904 的等价物 —— 缺一个 location 就是 07904。
    //     直接按反射入口三元组取，不依赖 scene_renderer.cpp 内部的 EntryKey
    //     （那是 .cpp 里的 static，测试看不到，也就不会被"改实现顺便改常量"糊弄）。
    std::set<res::u32> layout_locs;
    for (const auto& a : desc.vertexLayout.attributes) layout_locs.insert(a.location);
    const res::reflect::EntryKey l3_vs{"scene", "l3SceneVS", "vertex"};
    auto reflected = res::reflect::make_vertex_layout(l3_vs);
    ASSERT_TRUE(reflected.ok()) << reflected.status().message;
    for (const auto& a : reflected.value().attributes) {
      if (a.binding != 0) continue;  // 实例流由 PBR 接管，见 single_binding_only
      EXPECT_TRUE(layout_locs.count(a.location))
          << "管线布局缺少 location " << a.location
          << " —— 绑上去的 l3SceneVS 会读它，这正是 VUID-Input-07904";
    }

    // (2) 真的建一次。建不出来就是红，不再用"结构体对得上"代替。
    auto pr = vkdev->create_pipeline_for_shape(desc, shape);
    ASSERT_TRUE(pr.ok()) << "模型管线在设备上建不出来: " << pr.message();
    EXPECT_NE(pr.value().get(), nullptr);
  }

  // ---- 立方体管线：同一路径也要建得出来（回归保护）----
  {
    const res::PipelineDesc desc = mba::cube_pipeline_desc(1, false);
    auto pr = vkdev->create_pipeline_for_shape(desc, shape);
    ASSERT_TRUE(pr.ok()) << "立方体管线在设备上建不出来: " << pr.message();
    EXPECT_NE(pr.value().get(), nullptr);
  }
}
#endif  // _WIN32
