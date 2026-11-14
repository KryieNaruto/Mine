// MagicBlocks L4 —— 魔法积木(F-BL)：外形 → 单位网格（design §7.1 / §7.2）
//
// ============================ Q-BL-3：不做几何合并 ============================
// 早期想法是"把同形同色的积木合并成一个网格"。被否决，理由在 design §7.1：
//   合并会把"改一块的选中包围盒"退化成"重建整批网格"，而 L3 的实例化
//   （单位网格 + 实例矩阵）已经把这笔账算清了 —— N 个立方积木 = 1 个网格 + N 个实例。
//
// 所以本模块只做一件极窄的事：**把 `BlockShape` 映射成一个单位网格**（几何落在
// 近似 `[-0.5, +0.5]³` 内，真实尺寸由实例矩阵的缩放给出）。
// 不同外形 = 不同 `MeshId` = 合批器上一次管线/缓冲切换。
// `BlockShape` 只有 7 种 ⇒ draw 上限天然 = 7，远低于 `kMaxDrawcalls = 300`。
//
// ============================ 网格是**不可变**的（§7.3） ============================
// L3 的 `IMesh` 不可变。落块**不重建**网格 —— 只改实例矩阵。
// 于是"稳态零 VMA"（design §10 / A11）成立的口径是：
//   启动期一次性建好 7 个网格 → 之后每帧只写实例缓冲。
// 本模块的返回值因此是**一次性**的：调用方建好后应把它当只读常量。
//
// ============================ 外形取舍与 D8 ============================
// design §7.2 的表只给了 6 种内置外形 + 1 种导入。`BlockShape` 的注释里写明了
// **不提供**平行四边形/圆锥的原因：`IMeshFactory` 没有对应图元，
// 而 D8 禁止"拿别的形状冒充"。
#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "magicblocks/features/blocks/block_types.h"
#include "magicblocks/primitives/mesh.h"

namespace magicblocks::features::blocks {

namespace mbp = magicblocks::primitives;
using device::Status;

// 网格生成选项。
//
// 曲面细分度单列成参数而不是写死进 `build_block_meshes`，是为了让用例能断言
// "细分度只影响顶点数、不影响 bounds 的近似程度与确定性"——
// 但**生产路径**（CLI / 会话）必须传 `default_mesh_options()`：
// 细分度一变，`mesh_hash` 与 golden PNG 都跟着变，那是"改了参数就换了一张 golden"，
// 只有在明确要重新生成基线时才允许动。
struct MeshOptions {
  std::uint32_t cylinder_segments = 24;  // design §7.2 表给的默认
  std::uint32_t sphere_rings = 16;
  std::uint32_t sphere_segments = 24;
  std::uint32_t prism_sides = 6;
  std::uint32_t trapezoid_segments = 16;
  std::uint32_t brick_ratio = 2;  // Brick 沿 X 方向的格数（2 ⇒ 1×1×1 单位网格上 x=2）
};

MeshOptions default_mesh_options();

// 6 种内置外形 + 1 个 Imported 槽位的单位网格。
//
// `shape_mesh[i]` 的下标**就是** `static_cast<u8>(BlockShape)`。
// 未启用的外形（`Imported` 且没有导入任何 OBJ）保持 `empty()` ——
// 用例 `BlockMeshes.ImportedIsEmptyUntilProvided` 钉住这一点，
// 避免"没给 OBJ 却悄悄用立方体顶上"（D8）。
struct BlockMeshSet {
  // kBlockShapeCount = 7。用定长数组而不是 map：下标即枚举值，查表 O(1) 且无哈希序。
  mbp::MeshData shape_mesh[kBlockShapeCount];
  // 槽位 → `BlockMeshSet::imported` 里的下标。空 = 该外形未启用。
  //
  // 首轮只允许**一个**导入槽位（design §12 R5）：`imported.size() > 1` 必须报错，
  // 因为"每个积木都导自己的 OBJ"会让 draw 次数与外形种数解耦（draw = OBJ 种数）。
  std::vector<mbp::MeshData> imported;
  // 派生结果的指纹（沿用 F-SK 口径：派生结果也要有指纹）。
  // 逐字段喂：外形名、顶点数、索引数、bounds；**不**喂顶点浮点值 ——
  // 浮点逐位喂进去会让"换个编译器就换指纹"，反而不稳定。
  std::uint64_t mesh_hash = 0;

  // 该外形是否可用（网格非空）。
  bool available(BlockShape shape) const;
  // 取外形对应的网格；不可用返回 nullptr（**不**回退到 Cube）。
  const mbp::MeshData* find(BlockShape shape) const;
  // 可用外形的 MeshId（下标 + 1，0 是 kInvalidMeshId）。
  // 不可用外形返回 kInvalidMeshId。
  mbp::MeshId mesh_id(BlockShape shape) const;
};

// 生成全部内置外形。
//
// 失败（`IMeshFactory` 创建失败、任一内置外形产出空网格）：返回错误，
// **不**返回一个"缺几个外形"的半成品集 —— 那种半成品在画面上表现为
// "某种积木不见了"，既不报错也难以归因（D8）。
device::Status build_block_meshes(const MeshOptions& opts, BlockMeshSet* out);

// 追加一个 OBJ 导入外形（design §7.4）。
//
// - 导入**只做一次**（启动期）：落块不重复解析文件，
//   这样命令回放不受文件系统状态影响（脚本 golden 因此没有文件依赖）；
// - 失败（文件不存在/无法解析）→ 明确报错，**不**回退成 Cube；
// - 首轮只允许一个导入槽位：已有 ≥1 个时再调 → 报错。
device::Status import_block_mesh_obj(const std::string& obj_path, BlockMeshSet* out);

// 由 `MeshData` 重算 `mesh_hash`（`build_block_meshes` / `import_block_mesh_obj`
// 末尾都会调它；单列成公开函数是为了让用例能验证"同样的输入 → 同样的指纹"）。
std::uint64_t compute_mesh_hash(const BlockMeshSet& set);

// 该外形的实例缩放（相对"一格"的倍数，不含 cell_size —— 后者由调用方乘）。
//
//   Cube  / Cylinder / Sphere / Prism / Trapezoid / Imported → (1, 1, 1)
//   Brick → (brick_ratio, 1, 1)
//
// **Brick 的网格与 Cube 逐字节相同**（都是 `IMeshFactory::cube()`）：
// design §7.2 明确说"Brick 只是缩放后的 Cube"，不用 `box_faces()` 是因为后者会把
// 面从网格里剔掉、再也放不回来。长宽比只体现在这里给出的非均匀缩放上，
// 这样 Brick 不额外占用一个 draw 批次（与 Cube 共用同一 MeshId）。
//
// 用 `brick_ratio` 做参数而不是写死 2：`MeshOptions::brick_ratio` 是单一真源，
// 网格与缩放两处从同一个字段推导，避免"网格做宽了、缩放没做宽"。
void block_shape_scale(BlockShape shape, std::uint32_t brick_ratio, float out[3]);

// 便捷重载：用 `default_mesh_options().brick_ratio`。生产路径用它。
void block_shape_scale(BlockShape shape, float out[3]);

}  // namespace magicblocks::features::blocks
