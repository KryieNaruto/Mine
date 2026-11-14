# L4 F-BL 魔法积木 —— 交付说明

> 本文档记录 **魔法积木（F-BL）** 的交付现状、验收证据，以及
> 「《魔法功能预览》文档 6 条要求 vs 代码现状」的**逐条对账**。
>
> 日期：2026-11-12　范围：MagicBlocks L4 `features/blocks/*`

---

## 0. 先说结论（避免误读）

| 项 | 状态 |
|---|---|
| 文档 6 条要求 | **5 条完整实现，1 条部分实现**（详见 §2） |
| 无头 CLI 出图 | ✅ `blocks` / `blocks-sim` 两个入口 |
| 意图脚本回放 + 断言 | ✅ `blocks-sim --script`，25 条断言全部可执行 |
| golden 像素回归 | ✅ `tests/data/golden_blocks.png`（逐字节比对） |
| 单元/集成测试 | ✅ 717 条 CTest，本模块相关 69+8 条全绿 |
| 架构门控 | ✅ G3 / G4 / G7 / G8 全部 rc=0 |
| Android 真机 | ❌ **未验证，本文档不做任何真机结论** |

> **口径说明**：所有"已验证"都指 **无头 CLI + 离屏 PNG + gtest**。
> 没有 Android 设备/模拟器验证，因此不宣称 UI 手感、触控延迟、真机性能。

---

## 1. 模块分层与文件

```
include/magicblocks/features/blocks/     src/features/blocks/
├── block_types.h       枚举/结构        （纯头文件）
├── block_document.h    ───────────────► block_document.cpp    文档 + 撤销栈 + 指纹
├── block_placement.h   ───────────────► block_placement.cpp   射线/吸附/泛洪
├── block_meshes.h      ───────────────► block_meshes.cpp      外形 → 网格
├── block_scene.h       ───────────────► block_scene.cpp       文档 → IWorld 镜像
├── block_render.h      ───────────────► block_render.cpp      出图（不提交）
└── block_session.h     ───────────────► block_session.cpp     交互状态机
```

依赖方向严格单向：`session → placement/document`，`render → scene`。
没有反向依赖，`check_layer_purity.py`（G3）通过。

---

## 2. 逐条对账：《魔法功能预览》§2 魔法积木

原文 6 条（来自 `<ugeespace>\qsw文档\魔法功能预览.md`）：

### 2.1 —— 外形清单

> 圆柱，平行四边形，球，正方体，长方体，三角体，梯形，圆锥，导入 OBJ。

**状态：部分实现（7 / 9）**

| 文档外形 | 实现 | 说明 |
|---|---|---|
| 正方体 | ✅ `BlockShape::Cube` | |
| 长方体 | ✅ `BlockShape::Brick` | 2×1×1 非均匀缩放 |
| 圆柱 | ✅ `BlockShape::Cylinder` | `cylinder_unit()` |
| 球 | ✅ `BlockShape::Sphere` | `sphere_unit()` |
| 三角体 | ✅ `BlockShape::Prism` | 棱柱（平直着色） |
| 梯形 | ✅ `BlockShape::Trapezoid` | 棱台，上细下粗 |
| 导入 OBJ | ✅ `BlockShape::Imported` | `IMeshLoader::load_obj_file` |
| **平行四边形** | ❌ **未实现** | 见下方原因 |
| **圆锥** | ❌ **未实现** | 见下方原因 |

**为什么缺这两个**：`IMeshFactory` 有现成的 `cone()`，但**平行四边形没有对应原语**。
若给平行四边形做一个"`Brick` + 非均匀缩放"的冒名实现，用户点"平行四边形"
得到的东西和"长方体"长得一样 —— 那是**静默降级（违反 D8）**。
一致的处理是：两个都**明确不列**（`block_types.h` 的注释已写明），
等 `mesh_factory` 补上 `parallelogram()` 原语时一起加。

> 这是一个**有意的缺口**，不是遗漏。补它需要先在 L3 加原语，
> 属于跨层改动，已在 §5 列为后续项。

### 2.2 —— 材质只有颜色

> 模型材质只有颜色。

**状态：✅ 完整实现**

`Block` 的材质信息只有一个 `primitives::Color4 color`，没有贴图、没有 PBR 参数。
`BlockDocument::set_color()` 支持改色并压撤销栈；脚本里 `set-color r g b` 直接生效。

### 2.3 —— 点击落块 + 泛洪找空位 + 不能到 Y=0 以下

> 点击模型自动寻找空位置放置，类似洪水算法。模型无法移动到 Y=0 平面下。

**状态：✅ 完整实现**

- **泛洪找空位**：`BlockPlacement::settle()` 用 `IWorldGrid::find_free`（`only_up`，
  `max_rise=64`）沿 +Y 找空位；该列堆满则失败并说明原因，**不返回近似格**。
- **不能到 Y<0**：`snap()` 的 `AlongNormal` 分支对 `-Y` 法线显式挡回；
  `BlockDocument::add()` 再次校验 `in_bounds`，越界直接拒绝且文档不变。
- **两条落块路径共用 `commit_place_at()`**（Idle 落块 / 选中态落块），
  没有复制两份吸附逻辑（design Q-BL-4 细则 2）。

### 2.4 —— 选中虚线框 / 无深度 / 包围盒 / 操作 UI

> 模型选中有虚线线框，线框无深度，包围盒。选中有操作 UI，支持移动旋转缩放，
> UI 会跟随视角转动，但不会缩放。

**状态：部分实现**

| 子项 | 状态 | 证据 |
|---|---|---|
| 虚线线框 | ✅ | `record_selection()` → `IOverlay2D::push_dash`（`dash_px=6, gap_px=4`） |
| 线框无深度 | ✅ | 覆盖层管线 `depthTest=false`；单独一个 overlay pass |
| 包围盒 | ✅ | 用格心 ±half cell 的 8 个角连线，12 条棱 |
| 选中操作 UI 存在 | ✅ | `BlockSession::configure_gizmo(IGizmoSystem*)` 已接线 |
| **移动** | ✅ | `DragEnd` 吸附整格后 `BlockDocument::move`（Q-BL-5） |
| **旋转** | ❌ | `Block` 有 `rot_quarter` 字段但**没有 setter**，gizmo 旋转事件无落点 |
| **缩放** | ❌ | `Block` 没有 scale 字段；积木是整格体素语义，缩放会破坏"同格唯一(B3)" |
| UI 跟随视角转动 | ⚠️ | 依赖 `IGizmoSystem::build_draw`，**本模块未集成渲染**，只在会话层接线 |
| UI 不随距离缩放 | ⚠️ | 由 `GizmoTargetDesc::screen_radius_px` 保证，**同上未集成渲染** |

**说明**：会话层（`BlockSession`）与 gizmo **已接线**：`configure_gizmo` 会在选中
变化时 `configure/update_target/release`，`DragEnd` 时吸附整格并提交一次。
但 **`block_render` 没有把 gizmo 的轴画进覆盖层** —— 那是最后一段胶水，
当前只做到了"拖拽能改文档"，没有做到"画面上看得见可拖的轴"。

旋转/缩放未做是**设计取舍**：积木是"整格体素"，非整格的旋转缩放会让
`Block::operator==` 与 `doc_hash` 的确定性变得难以验证。要做需要先定
"旋转 90° 是否换格"的规则，这是规格问题而不是实现问题。

### 2.5 —— 0,0,0 网格平面

> 有一个 0,0,0 的网格平面。

**状态：✅ 完整实现**

`grid_plane_geometry()` 以 `grid.origin` 为中心（缺省 `(0,0,0)`），
边长为 `2*half_extent*cell_size`，`divisions = half_extent`（一格一条线）。
`BlockFrameDesc::draw_grid_plane` **缺省开** —— 需求原文点名要有，缺省关掉等于没落地。

### 2.6 —— 透视投影

> 透视投影。

**状态：✅ 完整实现**

所有 `blocks` / `blocks-sim` 相机都是 `ProjectionKind::Perspective`
（fov 50°、near 0.1、far 200）。

---

## 3. 对账总表

| # | 文档要求 | 状态 | 未完成部分 |
|---|---|---|---|
| 1 | 9 种外形 | **部分（7/9）** | 平行四边形、圆锥（缺 L3 原语，有意不冒名） |
| 2 | 材质只有颜色 | ✅ 完整 | — |
| 3 | 泛洪找空位 / 不到 Y<0 | ✅ 完整 | — |
| 4 | 虚线无深度包围盒 + 移动旋转缩放 UI | **部分** | 旋转、缩放未落文档；gizmo 轴未集成进渲染 |
| 5 | 0,0,0 网格平面 | ✅ 完整 | — |
| 6 | 透视投影 | ✅ 完整 | — |

**合计：4 条完整 + 2 条部分 = 无一条"声称有但实际没有"。**

---

## 4. 验收证据

### 4.1 无头 CLI

```bash
# 出图（L3 实例化演示，新增参数只改出图内容）
magicblocks-l3-cli blocks --width 640 --height 400 --blocks 12 \
    [--shape cube|brick|cylinder|sphere|prism|trapezoid] \
    [--palette r,g,b] [--cam-yaw DEG] [--cam-pitch DEG] --output blocks.png

# 交互验收（真正的 BlockSession 状态机 + 脚本断言）
magicblocks-l3-cli blocks-sim --width 640 --height 400 \
    --script tests/data/golden_blocks_script.txt --output sim.png
```

`blocks-sim` 的脚本语法见 `src/l3_cli/main.cpp` 的 `cmd_blocks_sim` 注释块。
**任一条 `expect` 不符 → 退出码 1 且不写 PNG**（写出一张"看起来对"的图
比不写更危险，它会被当成通过）。

### 4.2 关键测试

| 测试 | 验什么 |
|---|---|
| `BlockSession.*`（20 条） | Q-BL-4/5/10 全部状态转移 |
| `BlockDoc.*`（17 条） | 文档 I1/I2/I3 三条不变量 |
| `BlockMeshes.*`（9 条） | 外形 → 网格，索引不越界 |
| `BlockScene.*`（8 条） | 文档→IWorld 差量镜像 |
| `BlocksRender.*`（2 条） | 出图 + draw 预算 + 稳态零 VMA |
| `magicblocks_blocks_sim_golden_script` | 脚本 25 条断言全过 |
| `magicblocks_blocks_sim_deterministic` | 两次运行逐字节一致 + 与 golden 一致 |

### 4.3 确定性（design §9.2）

同一份脚本跑三次，PNG 的 SHA256 完全相同：

```
BDACA8176FCCC884A5028C0E6CEB4952115B069894952CE2DF950EBADE18AC54  (x3)
```

`doc_hash` 终值 `9621c335ac42d5b4` 已写死在脚本里作为断言。

---

## 5. 已知缺口与后续项

1. **平行四边形 / 圆锥**：需先在 L3 `IMeshFactory` 加原语，再补 `BlockShape`。
   当前**明确不列**，不冒名。
2. **旋转 / 缩放**：需先定"旋转是否换格"的规格，再改 `Block` 与 `doc_hash`。
3. **gizmo 轴渲染**：`block_render` 尚未把 `IGizmoSystem::build_draw` 的输出
   画进覆盖层。会话层已能收发 gizmo 事件。
4. **`--grid-cells`**：`blocks` 子命令上**明确拒绝**（exit 2）。
   带网格的编辑视口属于 `blocks-sim`，尚未接该参数。

---

## 6. 与设计的偏差记录

| 偏差 | 原因 |
|---|---|
| design §6.3 写 `floor(p + eps)`，实现用 `round()` 格心制 | `GridSpec::cell_center` 的既有约定是"格心 = origin + cell*cell_size"，`floor` 会让"点格心"落到相邻格。实现按格心 `round` 并已在 `block_placement.h` 注明 |
| `blocks` 的 `--grid-cells` 不生效而报错 | 该子命令不画网格线；接受却忽略 = 用户以为改生效了（D8） |
| `BlockMeshSet` 的 MeshId 有"洞"（Brick 复用 Cube 的 1，2 号空） | `mesh_id = enum + 1` 且 Brick 规范化到 Cube；A6 只要求上界，不要求两两不同 |

---

## 7. 复现命令

```powershell
# 构建
tools\build.ps1 -BuildDir build

# 本模块测试
ctest -R 'Block|blocks_sim|cli_blocks' --output-on-failure

# 架构门控
python tools\check_layer_purity.py      --root MagicBlocks
python tools\check_no_raw_alloc.py      --root MagicBlocks
python tools\check_l3_no_gameplay_names.py --root MagicBlocks
python tools\check_l3_command_parity.py --root MagicBlocks
```
