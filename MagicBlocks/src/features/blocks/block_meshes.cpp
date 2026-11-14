// MagicBlocks L4 —— 魔法积木(F-BL)：外形 → 单位网格实现
//
// 逐条实现 block_meshes.h 顶部的契约。本文件**只**调 L3 的公共图元接口，
// 不碰设备、不碰 vkCmd（G3 只禁 `vkCmd`/`CmdDraw`，玩法名在这里合法）。
#include "magicblocks/features/blocks/block_meshes.h"

#include <cmath>
#include <cstring>
#include <limits>
#include <memory>
#include <string>

#include "magicblocks/primitives/mesh_factory.h"
#include "magicblocks/primitives/mesh_loader.h"

namespace magicblocks::features::blocks {

namespace {

using device::StatusCode;

// FNV-1a 常量。**刻意不叫 kHashSeed**:`block_types.h` 已经把同名的常量
// 放在 `magicblocks::features::blocks` 命名空间里,而本文件在匿名命名空间里,
// 不限定名查找时会看到外层那个 —— 于是 `kHashSeed` 成为不明确符号(C2872)。
// 两个常量数值相同,但**名字必须不同**,否则每次 include 顺序变化都可能换一个
// 报告点,排查成本极高。
constexpr std::uint64_t kMeshHashSeed = 1469598103934665603ull;
constexpr std::uint64_t kMeshHashPrime = 1099511628211ull;

std::uint64_t hash_append(std::uint64_t h, const void* data, std::size_t n) {
  const auto* p = static_cast<const std::uint8_t*>(data);
  for (std::size_t i = 0; i < n; ++i) {
    h ^= static_cast<std::uint64_t>(p[i]);
    h *= kMeshHashPrime;
  }
  return h;
}

std::uint64_t hash_str(std::uint64_t h, const char* s) {
  const std::size_t n = std::char_traits<char>::length(s);
  h = hash_append(h, &n, sizeof(n));
  return hash_append(h, s, n);
}

// bounds 的有效性判据（A6："bounds 有限"）。
// NaN 的比较恒 false，所以用 `!(x <= max)` 形式把它一起抓进来 ——
// 写成 `x > max` 的话 NaN 会漏过去，于是"bounds 有限"这条断言对该形状**永不失败**，
// 这正是 A6 想防的那类假绿。
bool bounds_finite(const mbp::Box& b) {
  const float lo[3] = {b.min.x, b.min.y, b.min.z};
  const float hi[3] = {b.max.x, b.max.y, b.max.z};
  const float kInf = std::numeric_limits<float>::infinity();
  for (int i = 0; i < 3; ++i) {
    if (!(lo[i] <= hi[i])) return false;
    if (!(std::fabs(lo[i]) < kInf)) return false;
    if (!(std::fabs(hi[i]) < kInf)) return false;
  }
  return true;
}

bool mesh_usable(const mbp::MeshData& m) {
  return !m.vertices.empty() && !m.indices.empty() && bounds_finite(m.bounds);
}

}  // namespace

MeshOptions default_mesh_options() { return MeshOptions{}; }

// ---------------------------------------------------------------- BlockMeshSet

bool BlockMeshSet::available(BlockShape shape) const {
  // Imported 的可用性由 `imported` 决定，不看 shape_mesh[Imported]。
  if (shape == BlockShape::Imported) {
    return !imported.empty() && mesh_usable(imported.front());
  }
  const std::size_t i = static_cast<std::size_t>(shape);
  if (i >= kBlockShapeCount) return false;
  return mesh_usable(shape_mesh[i]);
}

const mbp::MeshData* BlockMeshSet::find(BlockShape shape) const {
  if (!available(shape)) return nullptr;
  if (shape == BlockShape::Imported) return &imported.front();
  return &shape_mesh[static_cast<std::size_t>(shape)];
}

mbp::MeshId BlockMeshSet::mesh_id(BlockShape shape) const {
  if (!available(shape)) return mbp::kInvalidMeshId;
  // Brick 与 Cube 共用**同一份**网格数据（见 build_block_meshes 里的注释），
  // 所以必须共用同一个 MeshId —— 否则合批器会把它们当成两种网格，
  // 白白多一次管线/缓冲切换，而 draw 预算的"≤ 外形种数"就失去依据。
  // 形状差异完全由实例矩阵的非均匀缩放表达（block_shape_scale）。
  const BlockShape canonical = (shape == BlockShape::Brick) ? BlockShape::Cube : shape;
  // +1 把"下标 0"避开 `kInvalidMeshId = 0`。
  // Imported 落在最后一个槽位（= 6 + 1 = 7），因为它与内置形状不是一一对应关系。
  return static_cast<mbp::MeshId>(static_cast<std::size_t>(canonical)) + 1u;
}

// ---------------------------------------------------------------- 缩放

void block_shape_scale(BlockShape shape, std::uint32_t brick_ratio, float out[3]) {
  out[0] = 1.0f;
  out[1] = 1.0f;
  out[2] = 1.0f;
  if (shape == BlockShape::Brick) {
    // brick_ratio == 0 的话写进去就是零缩放 ⇒ 顶点全部塌到原点 ⇒
    // "积木不见了但不报错"。这里夹到 1；真正的参数校验在 build_block_meshes
    // （它要求 brick_ratio >= 1）。本函数只保证自己不会产出零缩放。
    out[0] = static_cast<float>(brick_ratio == 0 ? 1u : brick_ratio);
  }
}

void block_shape_scale(BlockShape shape, float out[3]) {
  block_shape_scale(shape, default_mesh_options().brick_ratio, out);
}

// ---------------------------------------------------------------- 生成

device::Status build_block_meshes(const MeshOptions& opts, BlockMeshSet* out) {
  if (out == nullptr) {
    return device::Status::Invalid("build_block_meshes: out 为空");
  }
  // 先在局部对象上建，全部成功才移交 —— 失败时 out 保持原样，
  // 不出现"一半外形是新的、一半是旧的"这种不可判定的中间态。
  BlockMeshSet built;

  if (opts.brick_ratio < 1) {
    return device::Status::Invalid(
        "build_block_meshes: brick_ratio 必须 >= 1（零缩放会让积木塌成不可见）");
  }
  if (opts.cylinder_segments < 3) {
    return device::Status::Invalid("build_block_meshes: cylinder_segments 必须 >= 3");
  }
  if (opts.prism_sides < 3) {
    return device::Status::Invalid("build_block_meshes: prism_sides 必须 >= 3");
  }
  if (opts.sphere_rings < 2 || opts.sphere_segments < 3) {
    return device::Status::Invalid("build_block_meshes: sphere 的 rings/segments 过小");
  }
  if (opts.trapezoid_segments < 3) {
    return device::Status::Invalid("build_block_meshes: trapezoid_segments 必须 >= 3");
  }

  std::unique_ptr<mbp::IMeshFactory> factory = mbp::create_mesh_factory();
  if (!factory) {
    return device::Status::InitFailed("build_block_meshes: 创建网格工厂失败");
  }

  const auto at = [&built](BlockShape s) -> mbp::MeshData& {
    return built.shape_mesh[static_cast<std::size_t>(s)];
  };

  // 每一条都对照 design §7.2 的表。参数是该表写死的值，不是调优点。
  at(BlockShape::Cube) = factory->cube();
  // Brick 与 Cube **逐字节相同**：形状差异由实例非均匀缩放表达（见 block_shape_scale）。
  // 复用同一份数据而不是再调一次 cube()：两次调用即便今天等价，
  // 将来 mesh_factory 改动就可能让两者分叉，而那种分叉在画面上是"砖比方块亮/暗一点"。
  at(BlockShape::Brick) = at(BlockShape::Cube);
  at(BlockShape::Cylinder) =
      factory->cylinder(0.5f, 1.0f, static_cast<mbp::u32>(opts.cylinder_segments));
  at(BlockShape::Sphere) = factory->sphere(0.5f, static_cast<mbp::u32>(opts.sphere_rings),
                                           static_cast<mbp::u32>(opts.sphere_segments));
  at(BlockShape::Prism) = factory->prism(0.5f, 1.0f, static_cast<mbp::u32>(opts.prism_sides));
  at(BlockShape::Trapezoid) =
      factory->trapezoid(0.5f, 0.3f, 1.0f, static_cast<mbp::u32>(opts.trapezoid_segments));
  // Imported 刻意留空 —— 没导入就用立方体顶上，是 D8 明令禁止的静默降级。
  at(BlockShape::Imported).clear();

  // 逐条校验：任一内置外形不合格即整批失败（不返回"缺几个外形"的半成品）。
  for (std::uint8_t i = 0; i < static_cast<std::uint8_t>(BlockShape::Imported); ++i) {
    const BlockShape s = static_cast<BlockShape>(i);
    const mbp::MeshData& m = built.shape_mesh[i];
    if (m.vertices.empty() || m.indices.empty()) {
      return device::Status::InitFailed(std::string("build_block_meshes: 外形 ") +
                                        block_shape_name(s) + " 产出空网格");
    }
    if (!bounds_finite(m.bounds)) {
      return device::Status::InitFailed(std::string("build_block_meshes: 外形 ") +
                                        block_shape_name(s) + " 的 bounds 含 NaN/Inf");
    }
    // 索引越界会让 GPU 读到随机顶点（画面上是"随机尖刺"，不崩也不报错）。
    for (std::uint32_t idx : m.indices) {
      if (idx >= m.vertices.size()) {
        return device::Status::InitFailed(std::string("build_block_meshes: 外形 ") +
                                          block_shape_name(s) + " 的索引 " +
                                          std::to_string(idx) + " 超出顶点数 " +
                                          std::to_string(m.vertices.size()));
      }
    }
  }

  built.mesh_hash = compute_mesh_hash(built);
  *out = std::move(built);
  return device::Status::Ok_();
}

device::Status import_block_mesh_obj(const std::string& obj_path, BlockMeshSet* out) {
  if (out == nullptr) {
    return device::Status::Invalid("import_block_mesh_obj: out 为空");
  }
  if (obj_path.empty()) {
    return device::Status::Invalid("import_block_mesh_obj: 路径为空");
  }
  // R5：首轮只允许一个导入槽位。第二个导入直接报错，不覆盖第一个 ——
  // 覆盖会让"先导入的积木悄悄变成第二个模型"，而 draw 次数与外形种数的
  // 解耦（draw = OBJ 种数）也就无从约束了。
  if (!out->imported.empty()) {
    return device::Status::Unsupported(
        "import_block_mesh_obj: 首轮只允许一个导入外形（已有一个），"
        "再导入会让 draw 次数与外形种数解耦（design §12 R5）");
  }

  std::unique_ptr<mbp::IMeshLoader> loader = mbp::create_mesh_loader();
  if (!loader) {
    return device::Status::InitFailed("import_block_mesh_obj: 创建网格加载器失败");
  }
  mbp::MeshLoadResult r = loader->load_obj_file(obj_path);
  if (!r.ok()) {
    // D8：不回退成 Cube。把加载器的原始 message（含行号）原样带出去。
    return device::Status::Io("import_block_mesh_obj: 无法加载 " + obj_path + ": " + r.message);
  }
  if (!mesh_usable(r.data)) {
    return device::Status::InitFailed("import_block_mesh_obj: " + obj_path +
                                      " 加载出的网格为空或 bounds 非有限");
  }

  out->imported.push_back(std::move(r.data));
  // Imported 的"当前生效网格"就是 `imported.front()`，
  // shape_mesh[Imported] 恒空（见 BlockMeshSet::available 的注释）。
  out->shape_mesh[static_cast<std::size_t>(BlockShape::Imported)].clear();
  out->mesh_hash = compute_mesh_hash(*out);
  return device::Status::Ok_();
}

std::uint64_t compute_mesh_hash(const BlockMeshSet& set) {
  std::uint64_t h = kMeshHashSeed;

  // 版本号：口径一旦变化（比如将来把顶点法线也算进去）必须让旧 golden 自然失配，
  // 而不是"看起来还能比"。加版本字段是让失配可归因的最便宜做法。
  constexpr std::uint32_t kFormatVersion = 1;
  h = hash_append(h, &kFormatVersion, sizeof(kFormatVersion));

  // 逐外形喂：名字 + 顶点数 + 索引数 + bounds。
  //
  // **刻意不喂顶点浮点值**：
  //   · 浮点逐位进哈希会让"换个编译器/换个优化级别"就换指纹 ——
  //     而顶点数据本来就是派生结果，真源是"外形 + 细分度"；
  //   · 真正决定 golden 的是点数/索引数与几何范围，这两样已经进来了。
  constexpr std::uint32_t kShapeCount = static_cast<std::uint32_t>(kBlockShapeCount);
  h = hash_append(h, &kShapeCount, sizeof(kShapeCount));
  for (std::uint32_t i = 0; i < kShapeCount; ++i) {
    const BlockShape s = static_cast<BlockShape>(i);
    h = hash_str(h, block_shape_name(s));
    const mbp::MeshData* m = set.find(s);
    if (m == nullptr) {
      // 用 0 而不是跳过：跳过会让"某个外形消失了"与"它从来没在哈希口径里"
      // 长得一样。这里显式记一个 0/0 的占位。
      const std::uint32_t zero = 0;
      h = hash_append(h, &zero, sizeof(zero));
      h = hash_append(h, &zero, sizeof(zero));
      continue;
    }
    const std::uint32_t nv = static_cast<std::uint32_t>(m->vertices.size());
    const std::uint32_t ni = static_cast<std::uint32_t>(m->indices.size());
    h = hash_append(h, &nv, sizeof(nv));
    h = hash_append(h, &ni, sizeof(ni));
    const float bb[6] = {m->bounds.min.x, m->bounds.min.y, m->bounds.min.z,
                         m->bounds.max.x, m->bounds.max.y, m->bounds.max.z};
    h = hash_append(h, bb, sizeof(bb));
  }

  // 导入外形：数量 + 每个的点数/索引数（同样不喂顶点值）。
  const std::uint32_t n_imported = static_cast<std::uint32_t>(set.imported.size());
  h = hash_append(h, &n_imported, sizeof(n_imported));
  for (const mbp::MeshData& m : set.imported) {
    const std::uint32_t nv = static_cast<std::uint32_t>(m.vertices.size());
    const std::uint32_t ni = static_cast<std::uint32_t>(m.indices.size());
    h = hash_append(h, &nv, sizeof(nv));
    h = hash_append(h, &ni, sizeof(ni));
  }
  return h;
}

}  // namespace magicblocks::features::blocks
