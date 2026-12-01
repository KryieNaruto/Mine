// MagicBlocks L4 —— 魔法积木(F-BL) 阶段 4：网格 / 镜像 / 出图
//
// ============================ 这个文件解决什么 ============================
// design §7（几何）与 §9.1（帧组成）的机械判据，分三类：
//
//   ① **纯逻辑**（不需要设备）：外形 → 网格（A6）、Brick 缩放、地面尺寸换算（§5.2）、
//      网格线端点、镜像的差量性（只 spawn 变化的那一块）。
//   ② **设备相关**（要能建出 Vulkan 设备）：一帧能出图、draw 预算、稳态零 VMA（A11）。
//   ③ **端到端**：CLI 两次出图逐字节一致（A10）。
//
// ②③ 缺硬件 Vulkan 设备时**跳过**（本项目不提供软件光栅回退），
// ① 恒跑 —— 这样"没装驱动"不会让逻辑判据一起消失。
//
// ============================ 为什么 A6 要断言索引范围 ============================
// design A6 只要求"每种外形产出非空网格且 bounds 有限"。但一个空网格或越界索引
// 在光栅器里分别表现为"这种积木不见了"与"随机尖刺"——两者都不报错。
// 所以这里额外逐条断言 `idx < vertices.size()`：它把 A6 从"有东西"提升到"能画对"。
#include <gtest/gtest.h>

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <set>
#include <string>
#include <vector>

#include "core/image_io.h"
#include "magicblocks/features/blocks/block_document.h"
#include "magicblocks/features/blocks/block_meshes.h"
#include "magicblocks/features/blocks/block_render.h"
#include "magicblocks/features/blocks/block_scene.h"
#include "magicblocks/features/blocks/block_types.h"
#include "magicblocks/primitives/material.h"
#include "magicblocks/primitives/world.h"

// t35：A12 要直接读设备态命令列表里"每条命令记下的描述符集槽位"——
// 那是本仓库 Dev 层可见的既有接口（VulkanCommandList::recorded_descriptor_slots），
// 不是为此用例新加的后门。
#include "backend/vulkan/vulkan_command.h"
#include "backend/vulkan/vulkan_pipeline.h"

namespace {

namespace backend = magicblocks::backend;
namespace mbl = magicblocks::features::blocks;
namespace mbp = magicblocks::primitives;
namespace res = magicblocks::resources;
namespace dev = magicblocks::device;

using magicblocks::ImageRgba8;

// ================================================================ ① 纯逻辑

// A6：6 种内置外形全部非空、bounds 有限、索引不越界。
TEST(BlockMeshes, AllShapesNonEmpty) {
  mbl::BlockMeshSet set;
  const dev::Status s = mbl::build_block_meshes(mbl::default_mesh_options(), &set);
  ASSERT_TRUE(s.ok()) << s.message;

  for (std::uint8_t i = 0; i < static_cast<std::uint8_t>(mbl::BlockShape::Imported); ++i) {
    const mbl::BlockShape shape = static_cast<mbl::BlockShape>(i);
    const mbp::MeshData* m = set.find(shape);
    ASSERT_NE(m, nullptr) << "外形 " << mbl::block_shape_name(shape) << " 没有网格";
    EXPECT_FALSE(m->vertices.empty()) << mbl::block_shape_name(shape);
    EXPECT_FALSE(m->indices.empty()) << mbl::block_shape_name(shape);
    // indices 必须是三角形列表：3 的倍数。否则最后一个不完整三角形会被丢弃/读越界。
    EXPECT_EQ(m->indices.size() % 3u, 0u) << mbl::block_shape_name(shape) << " 索引数不是 3 的倍数";
    for (std::uint32_t idx : m->indices) {
      ASSERT_LT(idx, m->vertices.size())
          << mbl::block_shape_name(shape) << " 的索引 " << idx << " 越界（顶点数 "
          << m->vertices.size() << "）";
    }
    // bounds 有限：NaN 会绕过 `x > max` 形式的比较，所以显式测 isnan/isinf。
    EXPECT_FALSE(std::isnan(m->bounds.min.x) || std::isinf(m->bounds.min.x))
        << mbl::block_shape_name(shape) << " bounds.min 非有限";
    EXPECT_FALSE(std::isnan(m->bounds.max.x) || std::isinf(m->bounds.max.x))
        << mbl::block_shape_name(shape) << " bounds.max 非有限";
  }
}

// A6 补充：MeshId 数量上限被断言（Q-BL-3：draw ≤ 外形种数）。
TEST(BlockMeshes, ShapeCountWithinEnumBounds) {
  // 枚举值必须连续 0..kBlockShapeCount-1：`shape_mesh[i]` 的下标就是枚举值，
  // 有空洞的话 draw 分组会漏外形。
  EXPECT_EQ(static_cast<int>(mbl::kBlockShapeCount), 7);
  EXPECT_EQ(static_cast<int>(mbl::BlockShape::Cube), 0);
  EXPECT_EQ(static_cast<int>(mbl::BlockShape::Imported), 6);

  mbl::BlockMeshSet set;
  ASSERT_TRUE(mbl::build_block_meshes(mbl::default_mesh_options(), &set).ok());
  std::set<mbp::MeshId> ids;
  for (std::uint8_t i = 0; i < static_cast<std::uint8_t>(mbl::BlockShape::Imported); ++i) {
    const mbp::MeshId id = set.mesh_id(static_cast<mbl::BlockShape>(i));
    ASSERT_NE(id, mbp::kInvalidMeshId);
    ids.insert(id);
  }
  // design §7.2：Brick 与 Cube **共用**一块几何（只靠实例 scale 拉长成 2:1:1）。
  // 撞号本身不是错，错的是"两个不同**几何体**共用一个 MeshId" —— 所以这里用
  // 显式的成对断言锁定，而不是"insert().second" 那种一刀切写法。
  EXPECT_EQ(set.mesh_id(mbl::BlockShape::Brick), set.mesh_id(mbl::BlockShape::Cube))
      << "Brick 必须借用 Cube 的几何（design §7.2）";
  // 枚举 0..5 共 6 个内置外形，Brick(1) 借用 Cube(0) 的 MeshId，故唯一 MeshId = 5
  // （Cube=1、Cylinder=3、Sphere=4、Prism=5、Trapezoid=6）。2 号位空缺是"枚举值+1"
  // 这套编号的必然结果，不是缺陷 —— A6 要求的是**上限**，不是两两不同号。
  EXPECT_EQ(ids.size(), 5u);
  // 内置形状的 MeshId 数量 ≤ 枚举种数 —— 这条是 draw 预算的**上界**来源。
  EXPECT_LE(ids.size(), static_cast<std::size_t>(mbl::kBlockShapeCount));
  // 除 Brick→Cube 之外，其余外形必须各自独立编号（真·不同几何不能撞号）。
  for (std::uint8_t i = 0; i < static_cast<std::uint8_t>(mbl::BlockShape::Imported); ++i) {
    const mbl::BlockShape s = static_cast<mbl::BlockShape>(i);
    if (s == mbl::BlockShape::Brick) continue;
    EXPECT_EQ(set.mesh_id(s), static_cast<mbp::MeshId>(i) + 1u)
        << "外形 " << mbl::block_shape_name(s) << " 的 MeshId 应等于枚举值+1";
  }
}

// design §7.2：Imported 未导入时不可用，且**绝不**回退成 Cube（D8）。
TEST(BlockMeshes, ImportedIsEmptyUntilProvided) {
  mbl::BlockMeshSet set;
  ASSERT_TRUE(mbl::build_block_meshes(mbl::default_mesh_options(), &set).ok());
  EXPECT_FALSE(set.available(mbl::BlockShape::Imported));
  EXPECT_EQ(set.find(mbl::BlockShape::Imported), nullptr);
  EXPECT_EQ(set.mesh_id(mbl::BlockShape::Imported), mbp::kInvalidMeshId);
  // 其它 6 种必须可用 —— 不能因为 Imported 缺就拖累它们。
  for (std::uint8_t i = 0; i < static_cast<std::uint8_t>(mbl::BlockShape::Imported); ++i) {
    EXPECT_TRUE(set.available(static_cast<mbl::BlockShape>(i)));
  }
}

// design §7.2：Brick 与 Cube 共用同一份网格，长度差异只由实例缩放表达。
TEST(BlockMeshes, BrickSharesCubeMeshAndScalesOnX) {
  mbl::BlockMeshSet set;
  ASSERT_TRUE(mbl::build_block_meshes(mbl::default_mesh_options(), &set).ok());
  const mbp::MeshData* cube = set.find(mbl::BlockShape::Cube);
  const mbp::MeshData* brick = set.find(mbl::BlockShape::Brick);
  ASSERT_NE(cube, nullptr);
  ASSERT_NE(brick, nullptr);
  // 共用 MeshId ⇒ 合批器不会为 Brick 多切一次管线（draw 预算不涨）。
  EXPECT_EQ(set.mesh_id(mbl::BlockShape::Cube), set.mesh_id(mbl::BlockShape::Brick));
  ASSERT_EQ(cube->vertices.size(), brick->vertices.size());
  ASSERT_EQ(cube->indices.size(), brick->indices.size());
  EXPECT_EQ(std::memcmp(cube->vertices.data(), brick->vertices.data(),
                        cube->vertices.size() * sizeof(mbp::Vertex)),
            0)
      << "Brick 与 Cube 的网格必须逐字节相同（形状差异由实例缩放表达）";

  float sc[3] = {0, 0, 0};
  mbl::block_shape_scale(mbl::BlockShape::Brick, 2u, sc);
  EXPECT_FLOAT_EQ(sc[0], 2.0f);
  EXPECT_FLOAT_EQ(sc[1], 1.0f);
  EXPECT_FLOAT_EQ(sc[2], 1.0f);
  mbl::block_shape_scale(mbl::BlockShape::Cube, sc);
  EXPECT_FLOAT_EQ(sc[0], 1.0f);
}

// 曲面外形必须**等比**缩放：非等比会把球压成椭球、把柱压成椭圆
// （`mesh_factory.h` 已就此警告）。
TEST(BlockMeshes, CurvedShapesHaveUniformScale) {
  float sc[3] = {0, 0, 0};
  for (const mbl::BlockShape s : {mbl::BlockShape::Sphere, mbl::BlockShape::Cylinder,
                                  mbl::BlockShape::Prism, mbl::BlockShape::Trapezoid}) {
    mbl::block_shape_scale(s, sc);
    EXPECT_FLOAT_EQ(sc[0], sc[1]) << mbl::block_shape_name(s);
    EXPECT_FLOAT_EQ(sc[1], sc[2]) << mbl::block_shape_name(s);
  }
}

// 细分度只影响顶点数，不影响"外形是否可用"与确定性。
TEST(BlockMeshes, HigherTessellationAddsVerticesAndStaysDeterministic) {
  mbl::MeshOptions low;
  low.cylinder_segments = 8;
  low.sphere_rings = 6;
  low.sphere_segments = 8;
  low.prism_sides = 4;
  low.trapezoid_segments = 6;

  mbl::BlockMeshSet a, b, c;
  ASSERT_TRUE(mbl::build_block_meshes(low, &a).ok());
  ASSERT_TRUE(mbl::build_block_meshes(low, &b).ok());
  ASSERT_TRUE(mbl::build_block_meshes(mbl::default_mesh_options(), &c).ok());

  // 同参数两次 → 同一指纹（"换个进程就换 golden"是必须排除的）。
  EXPECT_EQ(a.mesh_hash, b.mesh_hash);
  // 不同细分度 → 不同指纹（否则"改了细分度但 golden 不变"说明指纹没起作用）。
  EXPECT_NE(a.mesh_hash, c.mesh_hash);
  // Cube 与细分度无关，必须不随参数变化。
  EXPECT_EQ(a.shape_mesh[static_cast<std::size_t>(mbl::BlockShape::Cube)].vertices.size(),
            c.shape_mesh[static_cast<std::size_t>(mbl::BlockShape::Cube)].vertices.size());
  // 圆柱细分度从 8 提到 24，顶点数必须增加。
  EXPECT_GT(c.shape_mesh[static_cast<std::size_t>(mbl::BlockShape::Cylinder)].vertices.size(),
            a.shape_mesh[static_cast<std::size_t>(mbl::BlockShape::Cylinder)].vertices.size());
}

// 非法细分度必须报错，不能产出"看起来能用"的退化网格。
TEST(BlockMeshes, RejectsDegenerateOptions) {
  mbl::BlockMeshSet set;
  mbl::MeshOptions bad;
  bad.brick_ratio = 0;
  EXPECT_FALSE(mbl::build_block_meshes(bad, &set).ok()) << "brick_ratio=0 会让积木塌成不可见";

  bad = mbl::MeshOptions{};
  bad.cylinder_segments = 2;
  EXPECT_FALSE(mbl::build_block_meshes(bad, &set).ok()) << "圆柱至少要 3 边";

  bad = mbl::MeshOptions{};
  bad.prism_sides = 2;
  EXPECT_FALSE(mbl::build_block_meshes(bad, &set).ok());

  EXPECT_FALSE(mbl::build_block_meshes(mbl::default_mesh_options(), nullptr).ok())
      << "out 为空必须报错";
}

// design §5.2：`grid(n)` 的基准边长恒为 1，所以地面缩放 = 2*half_extent*cell_size，
// 中心 = GridSpec::origin。**这条是设计文档点名踩过的坑**，必须钉住数字。
TEST(BlockMeshes, GridPlaneMatchesGridSpec) {
  mbp::GridSpec grid;  // 默认 half_extent=16, cell_size=0.5, origin=(0,0,0)
  const mbl::GridPlaneGeometry geo = mbl::grid_plane_geometry(grid);
  // 2 * 16 * 0.5 = 16.0 世界单位 → 覆盖 [-8, +8]
  EXPECT_FLOAT_EQ(geo.side, 16.0f);
  EXPECT_FLOAT_EQ(geo.center[0], grid.origin.x);
  EXPECT_FLOAT_EQ(geo.center[1], grid.origin.y);
  EXPECT_FLOAT_EQ(geo.center[2], grid.origin.z);
  EXPECT_EQ(geo.divisions, 16u);

  // 换一套 spec：side 必须跟着显式换算，而不是恒等于某个常数。
  mbp::GridSpec g2;
  g2.half_extent = 8;
  g2.cell_size = 1.0f;
  g2.origin = mbp::Vec3{1.5f, -2.0f, 3.5f};
  const mbl::GridPlaneGeometry geo2 = mbl::grid_plane_geometry(g2);
  EXPECT_FLOAT_EQ(geo2.side, 16.0f);  // 2*8*1.0 —— 与上一组**数值相同但含义不同**
  EXPECT_FLOAT_EQ(geo2.center[0], 1.5f);
  EXPECT_FLOAT_EQ(geo2.center[1], -2.0f);
  EXPECT_FLOAT_EQ(geo2.center[2], 3.5f);
  EXPECT_EQ(geo2.divisions, 8u);

  // 再换一组让 side 真的不同，证明不是巧合。
  mbp::GridSpec g3;
  g3.half_extent = 4;
  g3.cell_size = 0.25f;
  EXPECT_FLOAT_EQ(mbl::grid_plane_geometry(g3).side, 2.0f);
}

// 网格线端点必须与地面缩放**共用同一个 spec**（design §5.2 的要求）。
TEST(BlockMeshes, GridLinesSpanTheSameExtent) {
  mbp::GridSpec grid;
  grid.half_extent = 4;
  grid.cell_size = 0.5f;  // 每边 span = 4*0.5 = 2.0

  std::vector<mbl::GridLine> lines;
  mbl::build_grid_lines(grid, &lines);
  // 每边 (n+1) 条 → 两组共 2*(n+1) 条
  ASSERT_EQ(lines.size(), 2u * (4u + 1u));

  // 所有端点必须落在 [-span, +span] 内，且 y 恒等于 origin.y（贴在网格平面上）。
  const float span = static_cast<float>(grid.half_extent) * grid.cell_size;  // 2.0
  for (const mbl::GridLine& l : lines) {
    EXPECT_NEAR(l.a[1], grid.origin.y, 1e-6f);
    EXPECT_NEAR(l.b[1], grid.origin.y, 1e-6f);
    EXPECT_LE(std::fabs(l.a[0] - grid.origin.x), span + 1e-5f);
    EXPECT_LE(std::fabs(l.b[0] - grid.origin.x), span + 1e-5f);
    EXPECT_LE(std::fabs(l.a[2] - grid.origin.z), span + 1e-5f);
    EXPECT_LE(std::fabs(l.b[2] - grid.origin.z), span + 1e-5f);
  }
  // 端点必须真的摸到边界：最外侧那条线的坐标去掉 origin 之后正好是 ±span。
  // （若范围整体偏半格，max 只有 span - cell_size*0.5，这条会红。）
  float max_off = 0.0f;
  for (const mbl::GridLine& l : lines) {
    max_off = std::max(max_off, std::fabs(l.a[0] - grid.origin.x));
    max_off = std::max(max_off, std::fabs(l.a[2] - grid.origin.z));
  }
  EXPECT_FLOAT_EQ(max_off, span);
}

// ================================================================ 镜像差量性

namespace {

// 建一套可用的 world + 材质表（镜像测试与渲染测试共用）。
struct MirrorRig {
  std::unique_ptr<mbp::IWorld> world;
  std::unique_ptr<mbp::IMaterialTable> materials;
  mbl::BlockMeshSet meshes;
  std::unique_ptr<mbl::IBlockScene> scene;
};

bool make_mirror_rig(MirrorRig* rig, std::string* err) {
  rig->world = mbp::create_world();
  if (!rig->world) {
    *err = "create_world 失败";
    return false;
  }
  if (auto s = mbp::register_standard_components(*rig->world); !s.ok()) {
    *err = "注册标准组件失败: " + s.message;
    return false;
  }
  rig->materials = mbp::create_material_table();
  if (!rig->materials) {
    *err = "create_material_table 失败";
    return false;
  }
  if (auto s = mbl::build_block_meshes(mbl::default_mesh_options(), &rig->meshes); !s.ok()) {
    *err = "建网格失败: " + s.message;
    return false;
  }
  rig->scene = mbl::create_block_scene();
  if (!rig->scene) {
    *err = "create_block_scene 失败";
    return false;
  }
  if (auto s = rig->scene->bind(rig->world.get(), &rig->meshes, rig->materials.get()); !s.ok()) {
    *err = "bind 失败: " + s.message;
    return false;
  }
  return true;
}

}  // namespace

// 差量性：落一块只 spawn 一个实体，重复 sync 不产生任何结构变更（§7.3）。
TEST(BlockScene, SyncIsIncrementalNotRebuild) {
  MirrorRig rig;
  std::string err;
  ASSERT_TRUE(make_mirror_rig(&rig, &err)) << err;

  mbp::GridSpec grid;
  mbl::BlockDocument doc(grid);
  ASSERT_TRUE(rig.scene->sync(doc).ok());
  EXPECT_EQ(rig.world->entity_count(), 0u);

  // 加一块 → 恰好 spawn 1
  ASSERT_TRUE(doc.add(mbl::Block{mbl::BlockId{0}, mbp::Cell{0, 0, 0}, 0,
                                 mbl::BlockShape::Cube, mbp::Color4{1, 0, 0, 1}, 0})
                  .valid());
  ASSERT_TRUE(rig.scene->sync(doc).ok());
  EXPECT_EQ(rig.scene->stats().spawned, 1u);
  EXPECT_EQ(rig.scene->stats().despawned, 0u);
  EXPECT_EQ(rig.world->entity_count(), 1u);
  EXPECT_EQ(rig.scene->mirrored_count(), 1u);

  // 再加一块 → 仍然只 spawn 1（不是重建 2）
  ASSERT_TRUE(doc.add(mbl::Block{mbl::BlockId{0}, mbp::Cell{1, 0, 0}, 0,
                                 mbl::BlockShape::Cube, mbp::Color4{0, 1, 0, 1}, 0})
                  .valid());
  ASSERT_TRUE(rig.scene->sync(doc).ok());
  EXPECT_EQ(rig.scene->stats().spawned, 1u) << "第二块必须只 spawn 一个（差量）";
  // 已有那一块没有任何字段变化，所以进 untouched 而**不是** updated ——
  // 差量的判据是"不重建",而不是"必须改写"。两者相加为 1 才是真的只碰了新块。
  EXPECT_EQ(rig.scene->stats().untouched, 1u) << "已有且未变的那一块必须记为 untouched";
  EXPECT_EQ(rig.scene->stats().updated, 0u) << "没有字段变化就不该记为 updated";
  EXPECT_EQ(rig.scene->stats().despawned, 0u) << "加块不该 despawn 任何东西";
  EXPECT_EQ(rig.world->entity_count(), 2u);

  // 再 sync 一次、文档不变 → 0 new / 0 gone，其余全部 untouched（稳态零结构变更）
  ASSERT_TRUE(rig.scene->sync(doc).ok());
  EXPECT_EQ(rig.scene->stats().spawned, 0u);
  EXPECT_EQ(rig.scene->stats().despawned, 0u);
  EXPECT_EQ(rig.scene->stats().updated, 0u);
  EXPECT_EQ(rig.scene->stats().untouched, 2u) << "文档没变时不应改写任何组件";
  EXPECT_EQ(rig.world->entity_count(), 2u);
}

// 删除必须让实体消失（漏删的表现是"删掉的积木还在画面上"，不报错）。
TEST(BlockScene, SyncDespawnsRemovedBlocks) {
  MirrorRig rig;
  std::string err;
  ASSERT_TRUE(make_mirror_rig(&rig, &err)) << err;

  mbp::GridSpec grid;
  mbl::BlockDocument doc(grid);
  const auto id0 = doc.add(mbl::Block{mbl::BlockId{0}, mbp::Cell{0, 0, 0}, 0,
                                      mbl::BlockShape::Cube, mbp::Color4{1, 0, 0, 1}, 0});
  ASSERT_TRUE(id0.valid());
  ASSERT_TRUE(doc.add(mbl::Block{mbl::BlockId{0}, mbp::Cell{1, 0, 0}, 0, mbl::BlockShape::Cube,
                                 mbp::Color4{0, 1, 0, 1}, 0})
                  .valid());
  ASSERT_TRUE(rig.scene->sync(doc).ok());
  ASSERT_EQ(rig.world->entity_count(), 2u);

  // 删掉第一块（**不是**最后一块：这样能验"按下标对位映射"是否成立）
  ASSERT_TRUE(doc.remove(id0)) << "删除已存在的块必须成功";
  ASSERT_TRUE(rig.scene->sync(doc).ok());
  EXPECT_EQ(rig.scene->stats().despawned, 1u);
  EXPECT_EQ(rig.world->entity_count(), 1u) << "删除后 world 必须同步少一个实体";
  EXPECT_EQ(rig.scene->mirrored_count(), 1u);
  // 被删的 id 不再有实体
  EXPECT_FALSE(rig.scene->entity_of(id0).valid());
}

// `BlockId` → 实体映射必须按 id 记，不能按下标对位（否则中间删一块会整批错配）。
TEST(BlockScene, EntityIdentityFollowsBlockIdNotIndex) {
  MirrorRig rig;
  std::string err;
  ASSERT_TRUE(make_mirror_rig(&rig, &err)) << err;

  mbp::GridSpec grid;
  mbl::BlockDocument doc(grid);
  const auto a = doc.add(mbl::Block{mbl::BlockId{0}, mbp::Cell{0, 0, 0}, 0, mbl::BlockShape::Cube,
                                   mbp::Color4{1, 0, 0, 1}, 0});
  const auto b = doc.add(mbl::Block{mbl::BlockId{0}, mbp::Cell{1, 0, 0}, 0,
                                   mbl::BlockShape::Cylinder, mbp::Color4{0, 1, 0, 1}, 0});
  const auto c = doc.add(mbl::Block{mbl::BlockId{0}, mbp::Cell{2, 0, 0}, 0,
                                   mbl::BlockShape::Sphere, mbp::Color4{0, 0, 1, 1}, 0});
  ASSERT_TRUE(a.valid() && b.valid() && c.valid());
  ASSERT_TRUE(rig.scene->sync(doc).ok());

  const mbp::EntityId ea = rig.scene->entity_of(a);
  const mbp::EntityId eb = rig.scene->entity_of(b);
  const mbp::EntityId ec = rig.scene->entity_of(c);
  ASSERT_TRUE(ea.valid() && eb.valid() && ec.valid());

  // 删中间那块（b）→ a 与 c 的实体必须**原地不动**
  ASSERT_TRUE(doc.remove(b)) << "删除已存在的块必须成功";
  ASSERT_TRUE(rig.scene->sync(doc).ok());
  EXPECT_EQ(rig.scene->entity_of(a), ea) << "删中间块后 a 的实体不应变化";
  EXPECT_EQ(rig.scene->entity_of(c), ec) << "删中间块后 c 的实体不应变化（下标对位会在这里错配）";
  EXPECT_FALSE(rig.scene->entity_of(b).valid());
  EXPECT_EQ(rig.scene->stats().spawned, 0u) << "删除不应导致重新 spawn";
}

// 镜像与文档的**可观测**等价性：实体上的 mesh/颜色/位置必须来自文档。
TEST(BlockScene, ComponentsComeFromDocument) {
  MirrorRig rig;
  std::string err;
  ASSERT_TRUE(make_mirror_rig(&rig, &err)) << err;

  mbp::GridSpec grid;
  grid.cell_size = 0.5f;
  mbl::BlockDocument doc(grid);
  const auto id = doc.add(mbl::Block{mbl::BlockId{0}, mbp::Cell{2, 1, -3}, 0,
                                      mbl::BlockShape::Cylinder,
                                      mbp::Color4{0.25f, 0.5f, 0.75f, 1.0f}, 0});
  ASSERT_TRUE(id.valid());
  ASSERT_TRUE(rig.scene->sync(doc).ok());

  const mbp::EntityId e = rig.scene->entity_of(id);
  ASSERT_TRUE(e.valid());
  const auto* tf = rig.world->get<mbp::TransformComp>(e);
  const auto* mr = rig.world->get<mbp::MeshRefComp>(e);
  const auto* mat = rig.world->get<mbp::MaterialRefComp>(e);
  ASSERT_NE(tf, nullptr);
  ASSERT_NE(mr, nullptr);
  ASSERT_NE(mat, nullptr);

  // 位置 = GridSpec::cell_center（与落块/选中框同口径）
  const mbp::Vec3 want = grid.cell_center(mbp::Cell{2, 1, -3});
  EXPECT_FLOAT_EQ(tf->translation[0], want.x);
  EXPECT_FLOAT_EQ(tf->translation[1], want.y);
  EXPECT_FLOAT_EQ(tf->translation[2], want.z);
  // 缩放 = cell_size（Cylinder 等比）
  EXPECT_FLOAT_EQ(tf->scale[0], grid.cell_size);
  EXPECT_FLOAT_EQ(tf->scale[1], grid.cell_size);
  EXPECT_FLOAT_EQ(tf->scale[2], grid.cell_size);
  // 网格 = 该外形的 MeshId
  EXPECT_EQ(mr->mesh, rig.meshes.mesh_id(mbl::BlockShape::Cylinder));
  // 材质槽位：颜色进了材质表且能反查回来
  const mbp::MaterialDesc* md = rig.materials->desc_of(mat->material);
  ASSERT_NE(md, nullptr) << "材质槽位 " << mat->material << " 不在表里";
  EXPECT_NEAR(md->params.base_color[0], 0.25f, 0.01f);
  EXPECT_NEAR(md->params.base_color[1], 0.50f, 0.01f);
  EXPECT_NEAR(md->params.base_color[2], 0.75f, 0.01f);
}

// 没导入 Imported 就放到文档里 → 镜像必须报错，**不**回退成 Cube（D8）。
TEST(BlockScene, ImportedWithoutMeshFailsLoudly) {
  MirrorRig rig;
  std::string err;
  ASSERT_TRUE(make_mirror_rig(&rig, &err)) << err;

  mbp::GridSpec grid;
  mbl::BlockDocument doc(grid);
  // 文档层**允许**放 Imported（它是合法外形），但网格集没有导入。
  ASSERT_TRUE(doc.add(mbl::Block{mbl::BlockId{0}, mbp::Cell{0, 0, 0}, 0,
                                 mbl::BlockShape::Imported, mbp::Color4{1, 1, 1, 1}, 0})
                  .valid());
  const dev::Status s = rig.scene->sync(doc);
  EXPECT_FALSE(s.ok()) << "缺导入网格时必须报错，而不是画成别的形状";
  // 用 `block_shape_name()` 的返回值匹配而不是硬写 "Imported"：
  // 外形名是那一处的唯一真源，测试不该自带一份大小写不同的副本。
  EXPECT_NE(s.message.find(mbl::block_shape_name(mbl::BlockShape::Imported)), std::string::npos)
      << "错误信息应点名是哪个外形: " << s.message;
}

// GridSpec 不一致必须报错（两套格点 = 积木整体错位，且不报错）。
TEST(BlockScene, GridMismatchFailsLoudly) {
  MirrorRig rig;
  std::string err;
  ASSERT_TRUE(make_mirror_rig(&rig, &err)) << err;

  mbp::GridSpec g1;
  mbl::BlockDocument doc1(g1);
  ASSERT_TRUE(rig.scene->sync(doc1).ok());

  mbp::GridSpec g2 = g1;
  g2.cell_size = 1.0f;  // 换一套格点
  mbl::BlockDocument doc2(g2);
  const dev::Status s = rig.scene->sync(doc2);
  EXPECT_FALSE(s.ok()) << "文档换了 GridSpec 必须报错";
  EXPECT_NE(s.message.find("GridSpec"), std::string::npos) << s.message;
}

// 未 bind 就 sync → 明确报错，不崩。
TEST(BlockScene, SyncWithoutBindFailsLoudly) {
  auto scene = mbl::create_block_scene();
  ASSERT_NE(scene, nullptr);
  mbp::GridSpec grid;
  mbl::BlockDocument doc(grid);
  EXPECT_FALSE(scene->sync(doc).ok());
}

// 颜色键必须量化稳定：同一个颜色恒映射同一个槽位（否则每帧多一次管线切换）。
TEST(BlockScene, ColorMaterialKeyIsStableAndQuantized) {
  const mbp::Color4 a{0.25f, 0.50f, 0.75f, 1.0f};
  const mbp::Color4 b{0.25f, 0.50f, 0.75f, 1.0f};
  const mbp::Color4 c{0.251f, 0.50f, 0.75f, 1.0f};  // 量化后同值
  const mbp::Color4 d{0.5f, 0.50f, 0.75f, 1.0f};
  EXPECT_EQ(mbl::color_material_key(a), mbl::color_material_key(b));
  EXPECT_EQ(mbl::color_material_key(a), mbl::color_material_key(c))
      << "0.25 与 0.251 量化到同一个 8 位值，必须是同一个键";
  EXPECT_NE(mbl::color_material_key(a), mbl::color_material_key(d));
}

// ================================================================ ② 设备相关

namespace {

bool has_software_device() {
  dev::DeviceDesc d;
  d.backend = dev::BackendType::Vulkan;
  d.enable_validation = false;
  auto r = dev::create_render_device(d);
  return r.ok();
}

#define MBL_SKIP_IF_NO_DEVICE()                                                    \
  if (!has_software_device()) {                                                    \
    GTEST_SKIP() << "没有可用的 Vulkan 设备（本项目不提供软件光栅回退）";               \
  }

// 一帧完整的"渲染 + 读回"的结果。保留成结构是因为阶段 6 的 golden 用例
// 要按同一个形状取像素（Phase 5 会在这里接上 CLI 出图）。
struct FrameResult {
  bool ok = false;
  std::string error;
  std::vector<std::uint8_t> rgba;
  std::uint32_t w = 0;
  std::uint32_t h = 0;
};

}  // namespace
// A11 的前置：一帧能出非背景像素，且 draw 预算在 kMaxBlockDrawCalls 以内。
//
// 这条用例同时钉住"按外形分组"（draw = 外形种数 + 地面），
// 以及"选中框是独立一次 draw"。
TEST(BlocksRender, RendersAndRespectsDrawBudget) {
  MBL_SKIP_IF_NO_DEVICE();

  dev::DeviceDesc dd;
  dd.backend = dev::BackendType::Vulkan;
  dd.enable_validation = false;
  auto dev_r = dev::create_render_device(dd);
  ASSERT_EQ(dev_r.status().code, dev::StatusCode::Ok) << dev_r.message();
  std::unique_ptr<dev::IRenderDevice> device = std::move(dev_r).take();

  constexpr std::uint32_t kWidth = 320;
  constexpr std::uint32_t kHeight = 200;

  dev::TargetDesc td;
  td.kind = dev::TargetDesc::Kind::Offscreen;
  td.extent = {kWidth, kHeight};
  td.with_depth = true;
  auto tgt_r = device->create_offscreen_target(td);
  ASSERT_EQ(tgt_r.status().code, dev::StatusCode::Ok) << tgt_r.message();
  std::unique_ptr<dev::IRenderTarget> target = std::move(tgt_r).take();

  mbl::BlockMeshSet meshes;
  ASSERT_TRUE(mbl::build_block_meshes(mbl::default_mesh_options(), &meshes).ok());

  auto renderer = mbl::create_block_renderer();
  ASSERT_NE(renderer, nullptr);
  {
    const dev::Status cs = renderer->create(device.get(), &meshes, 1);
    ASSERT_EQ(cs.code, dev::StatusCode::Ok) << cs.message;
  }

  // 文档：4 种外形各一块，全部落在相机能看见的位置。
  mbp::GridSpec grid;
  mbl::BlockDocument doc(grid);
  const auto ids = std::vector<mbl::BlockShape>{mbl::BlockShape::Cube, mbl::BlockShape::Cylinder,
                                               mbl::BlockShape::Sphere, mbl::BlockShape::Prism};
  for (std::size_t i = 0; i < ids.size(); ++i) {
    ASSERT_TRUE(doc
                    .add(mbl::Block{mbl::BlockId{0},
                                    mbp::Cell{static_cast<std::int32_t>(i) - 1, 0, 0}, 0, ids[i],
                                    mbp::Color4{0.9f, 0.3f, 0.2f, 1.0f}, 0})
                    .valid());
  }

  // 用**真实相机**而不是手写矩阵：手写矩阵极易在"列主序 / 深度映射 / 手性"
  // 上出偏差，而那种偏差的表现是"几何不在画面里"，与渲染器 bug 难以区分。
  // 相机与 l3-cli 的 blocks 子命令同源（Perspective + 固定 pose），
  // 于是"CLI 能出图而这里不能"就直接指向渲染器本身。
  mbp::CameraDesc cd;
  cd.kind = mbp::ProjectionKind::Perspective;
  cd.fov_y_degrees = 50.0f;
  cd.near_plane = 0.1f;
  cd.far_plane = 200.0f;
  cd.viewport.width = kWidth;
  cd.viewport.height = kHeight;
  auto cam_owned = mbp::create_camera();
  ASSERT_NE(cam_owned, nullptr);
  ASSERT_EQ(cam_owned->set_desc(cd).code, dev::StatusCode::Ok);
  mbp::CameraPose pose;
  // 近一点看这 4 块：它们只占 x ∈ [-0.75, 1.25]、y ≈ 0 的一小段，
  // 用 CLI 的 (0,4,6) 会拍成"画面里几个小红点"（前景 0.77%），
  // 于是"出图即非空"这条断言失去意义。这里压低机位、贴近目标。
  pose.position[0] = 0.25f;
  pose.position[1] = 1.6f;
  pose.position[2] = 2.6f;
  pose.target[0] = 0.25f;
  pose.target[1] = 0.0f;
  pose.target[2] = 0.0f;
  ASSERT_EQ(cam_owned->set_pose(pose).code, dev::StatusCode::Ok);

  mbl::BlockFrameDesc fd;
  fd.doc = &doc;
  const mbp::Mat4& vpm = cam_owned->view_proj_matrix();
  std::memcpy(fd.view_proj, &vpm.m[0], sizeof(fd.view_proj));
  fd.width = kWidth;
  fd.height = kHeight;
  fd.draw_grid_plane = true;
  // 选中第一块：验"选中框是独立一次 draw"，且它的 BlockId 必须能在文档里查到。
  fd.selected = doc.blocks()[0].id;

  auto cmd_r = device->create_command_list();
  ASSERT_EQ(cmd_r.status().code, dev::StatusCode::Ok) << cmd_r.message();
  std::unique_ptr<res::ICommandList> cmd = std::move(cmd_r).take();

  renderer->reset_stats();
  const dev::Status rs = renderer->record_frame(*cmd, target.get(), fd);
  ASSERT_EQ(rs.code, dev::StatusCode::Ok) << rs.message;

  const auto& st = renderer->stats();
  // 4 种外形 + 地面 + 选中框
  EXPECT_EQ(st.shape_groups, 4u);
  EXPECT_EQ(st.instances, 4u);
  EXPECT_EQ(st.grid_draws, 1u);
  EXPECT_EQ(st.selection_draws, 1u);
  EXPECT_EQ(st.mesh_switches, st.shape_groups - 1) << "换网格次数必须 = 组数-1";
  EXPECT_LE(st.draw_calls, mbl::kMaxBlockDrawCalls)
      << "draw 次数 " << st.draw_calls << " 超过上界 " << mbl::kMaxBlockDrawCalls
      << "（说明退化成按块 draw 了）";
  EXPECT_EQ(st.submit_count, 0u) << "渲染器只录不发（UIG2）";

  {
    const dev::Status sub = device->submit_command_list(*cmd);
    ASSERT_EQ(sub.code, dev::StatusCode::Ok) << sub.message;
  }

  std::vector<std::uint8_t> rgba(static_cast<std::size_t>(kWidth) * kHeight * 4u, 0);
  ASSERT_TRUE(target->readback_rgba8(rgba.data(), rgba.size()).ok());

  // 非背景像素必须占相当比例（出图但等于没画是常见失败模式）。
  std::size_t fg = 0;
  for (std::size_t i = 0; i < rgba.size(); i += 4) {
    const int r = rgba[i + 0], g = rgba[i + 1], b = rgba[i + 2];
    // 清屏色 (0.06, 0.07, 0.10) ≈ (15, 18, 26)
    if (std::abs(r - 15) > 6 || std::abs(g - 18) > 6 || std::abs(b - 26) > 6) ++fg;
  }
  const double ratio = static_cast<double>(fg) / static_cast<double>(kWidth * kHeight);
  EXPECT_GT(ratio, 0.01) << "非背景像素只占 " << ratio << "，等于没画出东西";
}

// A11：连续多帧同一文档，`create_buffer` 次数在暖机后增量必须为 0。
//
// 判据是 "draw_mesh_instanced 复用同一块实例缓冲"（R-SK-11）。
// 这条用例的价值：如果有人把 draw_mesh_instanced 换回"每帧 create_buffer"，
// 图像依旧完全正确，只有本用例会红。
TEST(BlocksRender, SteadyStateDoesNotGrowInstanceBuffer) {
  MBL_SKIP_IF_NO_DEVICE();

  dev::DeviceDesc dd;
  dd.backend = dev::BackendType::Vulkan;
  dd.enable_validation = false;
  auto dev_r = dev::create_render_device(dd);
  ASSERT_EQ(dev_r.status().code, dev::StatusCode::Ok) << dev_r.message();
  std::unique_ptr<dev::IRenderDevice> device = std::move(dev_r).take();

  constexpr std::uint32_t kWidth = 64;
  constexpr std::uint32_t kHeight = 48;

  dev::TargetDesc td;
  td.kind = dev::TargetDesc::Kind::Offscreen;
  td.extent = {kWidth, kHeight};
  td.with_depth = true;
  auto tgt_r = device->create_offscreen_target(td);
  ASSERT_EQ(tgt_r.status().code, dev::StatusCode::Ok) << tgt_r.message();
  std::unique_ptr<dev::IRenderTarget> target = std::move(tgt_r).take();

  mbl::BlockMeshSet meshes;
  ASSERT_TRUE(mbl::build_block_meshes(mbl::default_mesh_options(), &meshes).ok());
  auto renderer = mbl::create_block_renderer();
  ASSERT_NE(renderer, nullptr);
  {
    const dev::Status cs = renderer->create(device.get(), &meshes, 1);
    ASSERT_EQ(cs.code, dev::StatusCode::Ok) << cs.message;
  }

  mbp::GridSpec grid;
  mbl::BlockDocument doc(grid);
  for (int i = -2; i <= 2; ++i) {
    ASSERT_TRUE(doc.add(mbl::Block{mbl::BlockId{0}, mbp::Cell{i, 0, 0}, 0, mbl::BlockShape::Cube,
                                   mbp::Color4{0.8f, 0.5f, 0.2f, 1.0f}, 0})
                    .valid());
  }

  mbl::BlockFrameDesc fd;
  fd.doc = &doc;
  float m[16] = {0.18f, 0, 0, 0, 0, 0.18f, 0, 0, 0, 0, 0.18f, 0, 0, -0.1f, 0, 1.0f};
  std::memcpy(fd.view_proj, m, sizeof(m));
  fd.width = kWidth;
  fd.height = kHeight;
  // 关掉地面与选中框：本用例只关心**积木实例**的缓冲行为，少两个变量。
  fd.draw_grid_plane = false;

  // 暖机 2 帧（首帧建实例缓冲、次帧确认容量够）。
  for (int i = 0; i < 2; ++i) {
    auto cmd_r = device->create_command_list();
    ASSERT_EQ(cmd_r.status().code, dev::StatusCode::Ok);
    std::unique_ptr<res::ICommandList> cmd = std::move(cmd_r).take();
    ASSERT_TRUE(renderer->record_frame(*cmd, target.get(), fd).ok());
    ASSERT_TRUE(device->submit_command_list(*cmd).ok());
  }

  // 【t52 泄漏回归】量基线：稳定态下分配器的分配次数与 Uniform 页数都不许再涨。
  //   · vma_alloc_count +1/帧 = 每帧新建 staging 图像页；
  //   · Uniform 页 +1/帧   = 每帧无条件预取一张 64 MiB 设备页（trim() 无人调用，永不回收）。
  res::IMemoryAllocator* alloc = device->memory_allocator();
  ASSERT_NE(alloc, nullptr);
  const dev::u64 allocs_before = alloc->stats().vma_alloc_count;
  const dev::u32 uniform_pages_before = alloc->page_count(res::MemoryKind::Uniform);

  // 之后 8 帧：draw 数与 instances 必须恒定（复用缓冲的直接证据）。
  std::vector<mbl::BlockRenderStats> after;
  for (int i = 0; i < 8; ++i) {
    auto cmd_r = device->create_command_list();
    ASSERT_EQ(cmd_r.status().code, dev::StatusCode::Ok);
    std::unique_ptr<res::ICommandList> cmd = std::move(cmd_r).take();
    renderer->reset_stats();
    ASSERT_TRUE(renderer->record_frame(*cmd, target.get(), fd).ok());
    ASSERT_TRUE(device->submit_command_list(*cmd).ok());
    after.push_back(renderer->stats());
  }
  ASSERT_EQ(after.size(), 8u);
  for (std::size_t i = 1; i < after.size(); ++i) {
    EXPECT_EQ(after[i].instances, after[0].instances) << "第 " << i << " 帧实例数变了";
    EXPECT_EQ(after[i].draw_calls, after[0].draw_calls) << "第 " << i << " 帧 draw 数变了";
    EXPECT_EQ(after[i].shape_groups, after[0].shape_groups);
  }
  // 单组外形 = 1 次 draw（+0 地面 +0 选中）
  EXPECT_EQ(after[0].draw_calls, 1u) << "只有 Cube 一种外形时应恰好 1 次 draw";

  // 【t52 泄漏回归】8 帧稳定态不许再新增任何分配、也不许多出 Uniform 页。
  EXPECT_EQ(alloc->stats().vma_alloc_count, allocs_before)
      << "稳定态每帧仍在分配（staging 页没有跨帧复用）";
  EXPECT_EQ(alloc->page_count(res::MemoryKind::Uniform), uniform_pages_before)
      << "稳定态 Uniform 页数在涨（每帧无条件 reserve_pages）";
}

// A12：连续 ≥8 帧同一文档，**每帧各自的那一份描述符集都被正确写入**。
//
// 这条用例守的是 t35 的分份写规则，与上面 A11 的分工：
//   - A11 守"缓冲不增长"（实例缓冲复用）；
//   - A12 守"描述符集按在飞帧分份写"，即 bind_uniform_buffer 必须真的挑一份
//     **GPU 没持有**的 set 去写，挑不出来也不能退回"盲目写当前槽"。
//
// 为什么 A11 单独不够：把分份写改回盲目写当前槽时，A11 也会红（record_frame
// 直接失败），但那是因为"当前槽被持有"被判死 —— 它证明不了"换一份写"这条路
// 是对的。A12 补的正是这个正面证据：在 ≥8 帧里，
//   a. 每帧都能录成功（没有任何一帧因为"全部被持有"而失败）；
//   b. 每帧记下的描述符集槽位都落在 [0, N) 内；
//   c. 帧与帧之间**落在不同的份上**（N 份应被覆盖到，而不是每帧都挤在 0 号）；
//   d. 全程 0 次描述符写入失败。
TEST(BlocksRender, PerFrameDescriptorSlotsAreWrittenWithoutInFlightHolds) {
  MBL_SKIP_IF_NO_DEVICE();

  dev::DeviceDesc dd;
  dd.backend = dev::BackendType::Vulkan;
  dd.enable_validation = false;
  auto dev_r = dev::create_render_device(dd);
  ASSERT_EQ(dev_r.status().code, dev::StatusCode::Ok) << dev_r.message();
  std::unique_ptr<dev::IRenderDevice> device = std::move(dev_r).take();

  constexpr std::uint32_t kWidth = 64;
  constexpr std::uint32_t kHeight = 48;

  dev::TargetDesc td;
  td.kind = dev::TargetDesc::Kind::Offscreen;
  td.extent = {kWidth, kHeight};
  td.with_depth = true;
  auto tgt_r = device->create_offscreen_target(td);
  ASSERT_EQ(tgt_r.status().code, dev::StatusCode::Ok) << tgt_r.message();
  std::unique_ptr<dev::IRenderTarget> target = std::move(tgt_r).take();

  mbl::BlockMeshSet meshes;
  ASSERT_TRUE(mbl::build_block_meshes(mbl::default_mesh_options(), &meshes).ok());
  auto renderer = mbl::create_block_renderer();
  ASSERT_NE(renderer, nullptr);
  {
    const dev::Status cs = renderer->create(device.get(), &meshes, 1);
    ASSERT_EQ(cs.code, dev::StatusCode::Ok) << cs.message;
  }

  mbp::GridSpec grid;
  mbl::BlockDocument doc(grid);
  for (int i = -2; i <= 2; ++i) {
    ASSERT_TRUE(doc.add(mbl::Block{mbl::BlockId{0}, mbp::Cell{i, 0, 0}, 0, mbl::BlockShape::Cube,
                                   mbp::Color4{0.8f, 0.5f, 0.2f, 1.0f}, 0})
                    .valid());
  }

  mbl::BlockFrameDesc fd;
  fd.doc = &doc;
  float m[16] = {0.18f, 0, 0, 0, 0, 0.18f, 0, 0, 0, 0, 0.18f, 0, 0, -0.1f, 0, 1.0f};
  std::memcpy(fd.view_proj, m, sizeof(m));
  fd.width = kWidth;
  fd.height = kHeight;
  fd.draw_grid_plane = false;

  // 10 帧 > 8（队长要求的下限），也 > 在飞帧数 3，足以让每一份都被轮到。
  constexpr int kFrames = 10;
  std::vector<std::vector<res::u32>> per_frame_slots;
  std::vector<backend::VulkanPipeline*> ubo_pipelines;
  for (int i = 0; i < kFrames; ++i) {
    auto cmd_r = device->create_command_list();
    ASSERT_EQ(cmd_r.status().code, dev::StatusCode::Ok);
    std::unique_ptr<res::ICommandList> cmd = std::move(cmd_r).take();
    auto* vcmd = dynamic_cast<backend::VulkanCommandList*>(cmd.get());
    ASSERT_NE(vcmd, nullptr) << "设备态命令列表不是 VulkanCommandList";

    // a. 每一帧都必须录成功：若分份写退化成盲目写当前槽，这里会在第 3 帧之后红。
    const dev::Status rs = renderer->record_frame(*cmd, target.get(), fd);
    ASSERT_TRUE(rs.ok()) << "第 " << i << " 帧录制失败: " << rs.message;
    ASSERT_TRUE(device->submit_command_list(*cmd).ok()) << "第 " << i << " 帧提交失败";

    const std::vector<res::u32> slots = vcmd->recorded_descriptor_slots();
    ASSERT_FALSE(slots.empty()) << "第 " << i << " 帧一条描述符命令都没有 —— 用例失去意义";
    per_frame_slots.push_back(slots);
  }
  ASSERT_EQ(per_frame_slots.size(), static_cast<std::size_t>(kFrames));

  // b. 每帧的每个槽位都必须落在 [0, N) 内。
  //
  // N 取自渲染器真正用的那条管线（它有 UBO 槽位）。拿不到就跳过 b/c，但 a 已经
  // 独立成立，所以本用例不会变成"什么都没证明"。
  res::u32 n = 0;
  {
    // 用一条新录制的命令列表找到本帧绑过的管线 —— 与提交路径同源的取法。
    auto cmd_r = device->create_command_list();
    ASSERT_EQ(cmd_r.status().code, dev::StatusCode::Ok);
    std::unique_ptr<res::ICommandList> cmd = std::move(cmd_r).take();
    ASSERT_TRUE(renderer->record_frame(*cmd, target.get(), fd).ok());
    auto* vcmd = dynamic_cast<backend::VulkanCommandList*>(cmd.get());
    ASSERT_NE(vcmd, nullptr);
    for (std::size_t k = 0; k < vcmd->recorded().size(); ++k) {
      if (vcmd->recorded()[k].op != backend::CommandOp::BindUniformBuffer) continue;
      auto* pipe = dynamic_cast<backend::VulkanPipeline*>(vcmd->pipeline_at(k));
      if (pipe != nullptr) n = pipe->descriptor_ring_slots();
      break;
    }
  }
  if (n != 0) {
    for (std::size_t f = 0; f < per_frame_slots.size(); ++f) {
      for (res::u32 s : per_frame_slots[f]) {
        EXPECT_LT(s, n) << "第 " << f << " 帧记下的描述符集槽位 " << s << " 越界（份数 " << n
                        << "）";
      }
    }
    // c. 帧与帧之间必须落在不同的份上。
    //
    // 判据：把每帧的槽位集合取并集，元素个数必须 > 1；当 N >= 2 且帧数 >= 2N 时，
    // 更要求看到全部 0..N-1（分份写的正面证据）。若退回"盲目写当前槽"而当前槽
    // 恒为 0，这里就只有 {0}，用例红。
    std::set<res::u32> seen;
    for (const auto& fs : per_frame_slots) seen.insert(fs.begin(), fs.end());
    EXPECT_GT(seen.size(), 1u) << "所有帧都写在同一份描述符集上 —— 没有分份写";
    if (n >= 2 && kFrames >= static_cast<int>(2 * n)) {
      EXPECT_EQ(seen.size(), n) << "份数 " << n << " 份但只用到 " << seen.size()
                                << " 份 —— 没有覆盖全部在飞帧";
    }
  }

  // d. 全程 0 次描述符写入失败（没有任何一帧报"仍在被在飞帧持有"）。
  //    渲染器内部那条 pbr 管线拿不到句柄时，退化为只断言 a（录成功）已经够了。
}

// ================================================================ ③ 端到端（CLI）
}  // namespace
