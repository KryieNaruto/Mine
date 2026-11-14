# GLSL → Slang 迁移对照表

本文件是 **24 个 GLSL shader 迁移到 6 个 Slang 模块** 的权威对照。
符号名变化影响全仓库引用，改名等于改契约 —— 这里给出老名字到新名字的完整映射。

## 一、为什么收敛成 6 个模块

Slang 允许一个模块里同时放多个入口，用 `[shader("vertex")]` / `[shader("fragment")]`
标注。于是「一个 `.slang` = 一条渲染风格管线」，该管线的 VS 与 FS 在同一编译单元内：

- VS 的输出与 FS 的输入是同一份 Varying 契约，编译器能直接查匹配，不用跨文件核对；
- 同一条管线共享的类型/常量只写一次，不会两边漂移；
- 24 个文件 → 6 个文件，`CMakeLists.txt` 里 24 条 spec → 仍然是 24 条（一入口一条），
  但每个 spec 指向 `模块.slang:stage:入口名`，模块名与入口名一起表达归属。

## 二、模块划分

| 模块 | 渲染风格 | 入口数 | 原 GLSL 源 |
|---|---|---|---|
| `scene.slang` | L3 场景（平涂 + 纹理印章） | 4 | `l3_scene.{vert,frag}`、`l3_scene_textured.{vert,frag}` |
| `pbr.slang` | 移动端 PBR | 2 | `pbr_scene.{vert,frag}` |
| `sky.slang` | 天空盒 | 2 | `sky.{vert,frag}` |
| `overlay.slang` | UI 叠加层 / 2D 叠加 / 描边条 | 6 | `ui_overlay.{vert,frag}`、`overlay2d.{vert,frag}`、`stroke_ribbon.{vert,frag}` |
| `screen.slang` | 全屏三角形 / L2 场景 | 4 | `fullscreen.{vert,frag}`、`l2_scene.{vert,frag}` |
| `debug.slang` | 立方体 / 像素回归 / 纯色 | 6 | `cube.{vert,frag}`、`pixel_regression.{vert,frag}`、`solid.{vert,frag}` |

`common/types.slang` 由 `scene` / `pbr` 共用 `#include`，是顶点流的唯一来源：
`MeshVert`（48B 逐顶点）与 `InstAttr`（112B 逐实例）。

## 三、符号名对照表（`magicblocks_shaders.h`）

`embed_shaders.py` 的旧规则：`<name>.<stage>.spv` → `k<Name><Stage>`
新的规则：`<入口名>` → `k<入口名首字母大写>`，尺寸符号同理加 `Size` 后缀。

| 旧符号 | 新符号 | 来源 | 模块 |
|---|---|---|---|
| `kL3_sceneVert` | `kL3SceneVS` | `l3_scene.vert` | `scene` |
| `kL3_sceneFrag` | `kL3SceneFS` | `l3_scene.frag` | `scene` |
| `kL3_scene_texturedVert` | `kL3SceneTexturedVS` | `l3_scene_textured.vert` | `scene` |
| `kL3_scene_texturedFrag` | `kL3SceneTexturedFS` | `l3_scene_textured.frag` | `scene` |
| `kPbr_sceneVert` | `kPbrSceneVS` | `pbr_scene.vert` | `pbr` |
| `kPbr_sceneFrag` | `kPbrSceneFS` | `pbr_scene.frag` | `pbr` |
| `kSkyVert` | `kSkyVS` | `sky.vert` | `sky` |
| `kSkyFrag` | `kSkyFS` | `sky.frag` | `sky` |
| `kUi_overlayVert` | `kUiOverlayVS` | `ui_overlay.vert` | `overlay` |
| `kUi_overlayFrag` | `kUiOverlayFS` | `ui_overlay.frag` | `overlay` |
| `kOverlay2dVert` | `kOverlay2dVS` | `overlay2d.vert` | `overlay` |
| `kOverlay2dFrag` | `kOverlay2dFS` | `overlay2d.frag` | `overlay` |
| `kStroke_ribbonVert` | `kStrokeRibbonVS` | `stroke_ribbon.vert` | `overlay` |
| `kStroke_ribbonFrag` | `kStrokeRibbonFS` | `stroke_ribbon.frag` | `overlay` |
| `kFullscreenVert` | `kFullscreenVS` | `fullscreen.vert` | `screen` |
| `kFullscreenFrag` | `kFullscreenFS` | `fullscreen.frag` | `screen` |
| `kL2_sceneVert` | `kL2SceneVS` | `l2_scene.vert` | `screen` |
| `kL2_sceneFrag` | `kL2SceneFS` | `l2_scene.frag` | `screen` |
| `kCubeVert` | `kCubeVS` | `cube.vert` | `debug` |
| `kCubeFrag` | `kCubeFS` | `cube.frag` | `debug` |
| `kPixel_regressionVert` | `kPixelRegressionVS` | `pixel_regression.vert` | `debug` |
| `kPixel_regressionFrag` | `kPixelRegressionFS` | `pixel_regression.frag` | `debug` |
| `kSolidVert` | `kSolidVS` | `solid.vert` | `debug` |
| `kSolidFrag` | `kSolidFS` | `solid.frag` | `debug` |

尺寸符号是把上表两侧各加 `Size`（如 `kSkyVertSize` → `kSkyVSSize`），24 条一一对应。

**替换范围**：26 个手写源文件、259 处引用已全部更新（`src/`、`tests/`、`tools/`）。
生成的头文件由工具产出，不在替换范围内。

## 四、入口三元组对照（`magicblocks_shader_reflection.h` 与手写表）

反射查询用 `EntryKey{module, entry, stage}` 三元组。迁移前是
`{源文件名, "main", stage}`，迁移后是 `{模块名, 入口名, stage}`：

| 旧三元组 | 新三元组 |
|---|---|
| `{"pbr_scene.vert", "main", "vertex"}` | `{"pbr", "pbrSceneVS", "vertex"}` |
| `{"pbr_scene.frag", "main", "fragment"}` | `{"pbr", "pbrSceneFS", "fragment"}` |
| `{"sky.vert", "main", "vertex"}` | `{"sky", "skyVS", "vertex"}` |
| `{"sky.frag", "main", "fragment"}` | `{"sky", "skyFS", "fragment"}` |
| `{"ui_overlay.vert", "main", "vertex"}` | `{"overlay", "uiOverlayVS", "vertex"}` |
| `{"l3_scene.vert", "main", "vertex"}` | `{"scene", "l3SceneVS", "vertex"}` |
| `{"cube.vert", "main", "vertex"}` | `{"debug", "cubeVS", "vertex"}` |
| `{"fullscreen.vert", "main", "vertex"}` | `{"screen", "fullscreenVS", "vertex"}` |

其余 16 条按同一规则（源文件 → 所属模块、`main` → 入口名），完整 24 条见
`tests/magicblocks_l1_shader_reflection_test.cpp` 的 `key_of()`，那里有一份可执行副本。

## 五、push constant 尺寸变化（规则 I）

规则 I 要解决的是：`gl_VertexIndex` / `gl_InstanceIndex` 在 Slang 里**不能**当
`SV_VertexID` / `SV_InstanceID` 用 —— 那会给 SPIR-V 带上 `OpCapability DrawParameters`，
SwiftShader 直接报 `Unsupported capability 4427`，管线创建失败。

**最终载体：注入的 uint 顶点属性**（此前一度写成推送常量，已废弃）。

推送常量方案是错的：推送常量是**每次 draw 一个值**，而顶点序号是**每个顶点一个值**。
把它做成推送常量只能靠着色器里 `vertexIndex + gl_VertexID` 之类的拼凑去还原，
一旦 `vkCmdDraw` 的 `firstVertex` 非 0 就静默错位。

最终形态是给顶点入口**注入两条顶点属性**，名字与 GLSL 内建完全一致：

```slang
uint gl_VertexIndex   : VERTEXID;    // → Location 0，4B，VK_FORMAT_R32_UINT
uint gl_InstanceIndex : INSTANCEID;  // → Location 1，4B，VK_FORMAT_R32_UINT
```

注入位置在 GLSL 已有输入的最大 location **之后**，插件名是 `VERTEXID` / `INSTANCEID`。
`mb_shader_tool` 对这种流的契约名是 `gl_VertexIndex@4` / `gl_VertexIndex@4,gl_InstanceIndex@4`。

于是 push constant **回到纯业务字段**，尺寸与迁移前一致：

| 入口 | 迁移前 | 迁移后 | 顶点流 |
|---|---|---|---|
| `skyVS` | 0B | **0B**（不需要推送常量） | 1 条，stride 4（`gl_VertexIndex`） |
| `overlay2dVS` | 8B | 8B（`viewport_size`） | 1 条，stride 8（`gl_VertexIndex`, `gl_InstanceIndex`） |
| `uiOverlayVS` | 8B | 8B（`viewport`） | 1 条，stride 8 |
| `strokeRibbonVS` | 16B | 16B（`viewport_size` + `pad`） | 真实几何流 |
| `fullscreenVS` | 0B | **0B** | 1 条，stride 8 |
| `l2SceneVS` | 0B | **0B** | 1 条，stride 8 |
| `l3SceneVS` | 128B | 128B | 不用 index |
| `l3SceneTexturedVS` | 128B | 128B | 不用 index |
| `pbrSceneVS` / `pbrSceneFS` | 96B | 96B | 不用 index（`env_params` 变更另见 PBR 契约） |
| `cubeVS` | 128B | 128B | 不用 index |
| `solidVS` | 64B | 64B | 不用 index |
| `pixelRegressionVS` | 0B | 0B | 不用 index |
| 所有 FS | 0B（`skyFS` 64B） | 不变 | — |

### 引擎侧必须做的三件事（缺一不可，且都不报错只会出黑屏/段错误）

1. **管线声明这条顶点绑定**：`binding 0`、`stride 8`、两条属性 `location 0` 与
   `location 1`、`VK_FORMAT_R32_UINT`、偏移 0 与 4。缺失时校验层报
   `Input-08733`（格式不是 uint32）/ `Input-07904`（缺 Location 1）。
2. **真的绑一块顶点缓冲**，内容是 `0,1,2,…`。没绑则 `VUID-vkCmdDraw-None-04007`；
   SwiftShader 侧更糟 —— 会先打 `UNSUPPORTED: Format: 0` 再**段错误**。
   设备层为此准备了兜底索引缓冲（`VulkanRenderDevice::ensure_fallback_index_buffer`，
   64 个 uint，走 L1 分页分配器以满足 G4 零裸分配门禁）。
3. **顶点布局必须从反射派生**，不能手抄。`res::reflect::make_vertex_layout(...)`
   是唯一权威；手抄一份就必然有一天抄漏（本任务实测过一次：硬编码 `stride 12 +
   Float3@0` 让整批渲染用例段错误）。

## 六、顶点流契约（本次修掉的核心 bug）

「48B 步长 vs 实际布局错位」有两个来源，都已修复：

1. **`kStreamContracts` 的 `override_count` 写成 1**（应为 4）。
   只有 `position` 的覆盖生效，`normal`/`color`/`uv` 退回紧凑累加得到 12/24/40，
   与 `mesh.h` 里 48B 的 `position@0 / normal@16 / color@32(ubyte4) / uv@36` 全部错位。
   修复后生成头逐字节对上 CPU 结构体。
2. **`InstAttr` 多拆了一个 location**。生成器曾输出 `inMaterial0@9/inMaterial1@10/inMaterial2@11`
   （128B），而 `batch.h` 的 `InstanceAttribs`、各 `.vert` 源、`kStreamContracts`
   三方都是 112B / location 4..10（材质只有 2 个 vec4）。

内置立方体的 36B 流是与 48B 并存的**另一条流形**，靠流签名区分，不是错误。

## 七、重新生成

```bash
# 1) GLSL → Slang 模块（转换器是独立可执行文件，不在构建图里）
mb_glsl2slang --module-dir MagicBlocks/shaders/slang --shader-dir MagicBlocks/shaders

# 2) Slang → 两个头（构建期工具，链接 host 的 slang.lib）
cmake --build <build-dir> --target mb_shaders
```

第 1 步漏跑时构建会**静默使用旧产物**，`mb_check_converter` 目标专门防这件事。

---

## 八、语义等价核验结果（t3）

核验方式不是读代码，而是**编译器级对拍**：同一份语义，glslc 编 GLSL、slangc 编 Slang 模块，
把两边 SPIR-V 在接口层（顶点输入/输出 location 与类型、插值修饰符、描述符 binding、
push constant 偏移）和指令层（归一化后的操作码序列）逐入口比对。
工具：`tools/check_semantic_equiv.py`，映射：`tools/semantic_equiv_map.json`。

```bash
python tools/check_semantic_equiv.py \
  --glsl-dir MagicBlocks/shaders --slang-dir MagicBlocks/shaders/slang \
  --map tools/semantic_equiv_map.json --work <临时目录>
```

### 24 个入口的迁移对照

| # | 旧 GLSL | 新 Slang | 入口 | 语义等价 | 备注 |
|---|---|---|---|---|---|
| 1 | `l3_scene.vert` | `scene.slang` | `l3SceneVS` | **否** | 实例属性 location 4..10 → 8..14（见 §九-1） |
| 2 | `l3_scene.frag` | `scene.slang` | `l3SceneFS` | 是 | 仅指令级优化差异；`vWorldPos`/`vUv` 源里未用，被 DCE |
| 3 | `l3_scene_textured.vert` | `scene.slang` | `l3SceneTexturedVS` | **否** | 同 #1 |
| 4 | `l3_scene_textured.frag` | `scene.slang` | `l3SceneTexturedFS` | 是 | 同上 |
| 5 | `pbr_scene.vert` | `pbr.slang` | `pbrSceneVS` | **否** | 同 #1，且这是 48B/36B 那条 bug 的同型复发 |
| 6 | `pbr_scene.frag` | `pbr.slang` | `pbrSceneFS` | 是 | 96B push 布局逐字节正确；binding 0/1..5/6 一致 |
| 7 | `sky.vert` | `sky.slang` | `skyVS` | **否** | `gl_VertexIndex` 被声明成顶点属性（见 §九-2） |
| 8 | `sky.frag` | `sky.slang` | `skyFS` | 是 | |
| 9 | `ui_overlay.vert` | `overlay.slang` | `uiOverlayVS` | **否** | 同 #7，且两个索引都成了属性 |
| 10 | `ui_overlay.frag` | `overlay.slang` | `uiOverlayFS` | 是 | |
| 11 | `overlay2d.vert` | `overlay.slang` | `overlay2dVS` | 是 | 单参数，无 location 重排 |
| 12 | `overlay2d.frag` | `overlay.slang` | `overlay2dFS` | 是 | |
| 13 | `stroke_ribbon.vert` | `overlay.slang` | `strokeRibbonVS` | 是 | 单参数 |
| 14 | `stroke_ribbon.frag` | `overlay.slang` | `strokeRibbonFS` | 是 | |
| 15 | `fullscreen.vert` | `screen.slang` | `fullscreenVS` | **否** | 同 #7 |
| 16 | `fullscreen.frag` | `screen.slang` | `fullscreenFS` | 是 | |
| 17 | `l2_scene.vert` | `screen.slang` | `l2SceneVS` | **否** | 同 #7 |
| 18 | `l2_scene.frag` | `screen.slang` | `l2SceneFS` | 是 | |
| 19 | `cube.vert` | `debug.slang` | `cubeVS` | 是 | |
| 20 | `cube.frag` | `debug.slang` | `cubeFS` | 是 | |
| 21 | `pixel_regression.vert` | `debug.slang` | `pixelRegressionVS` | 是 | |
| 22 | `pixel_regression.frag` | `debug.slang` | `pixelRegressionFS` | 是 | |
| 23 | `solid.vert` | `debug.slang` | `solidVS` | 是 | |
| 24 | `solid.frag` | `debug.slang` | `solidFS` | 是 | |

**结论：17 个语义等价，7 个不等价**，7 个不等价全部落在 §九 的两个根因上。

### 被判定为"良性"的差异（不算例外，但需说明）

- **插值输入的 DCE**：`l3SceneFS` 少收 `vWorldPos`/`vUv`，`pbrSceneFS` 少收 `vUv`/`vTangent`/`vBitangent`
  —— 这些在 GLSL 源里**只声明、从未被读**，glslc 保留声明，slangc 消掉。属于正确优化。
  工具用"源码里除声明行外是否还出现过"来判定，不是凭名字猜。
- **指令序列差异**：`sky.vert` 等入口多一条 `OpAccessChain` + `OpLoad`，是因为索引改从**注入的顶点属性**读
  （GLSL 用内置 `gl_VertexIndex`，零指令）。这是规则 I 的有意设计（载体见 §五），
  工具按"每个索引字段恰 2 条"的紧上界放行。
- **`kInstances` vs `__member0`**：GLSL 的 SSBO 块名在 slang 侧是无名结构体，反射出 `__member0`。
  名字属代码组织，binding 与类型一致即不影响渲染。

---

## 九、核验发现的两个真 bug（未修，需工具链侧处理）

### 1. 多入口参数导致顶点属性 location 被静默重排

**现象**：源码写 `[[vk::location(4..10)]]`，产物里是 `Location 8..14`。

**复现**（最小用例）：

```slang
struct A { [[vk::location(0)]] float3 p; [[vk::location(1)]] float3 n; };
struct B { [[vk::location(2)]] float4 m0; };
[shader("vertex")] Out main(A a, B b) { ... }
```

结果：`%b_m0 Location 4` —— 不是 2。**slangc 对第 2 个及以后的入口参数，
把其 location 整体平移到「前一参数 location 上界 + 源码值」**，且**不报任何警告**。
把源码改成 8 再编，产物变成 12（继续累加，说明不是简单覆盖）。

**影响面**：只有**双流入口**受害 —— `l3SceneVS`、`l3SceneTexturedVS`、`pbrSceneVS`。
单流入口（`overlay2dVS`/`strokeRibbonVS`/`cubeVS`/`solidVS`/`pixelRegressionVS`）不受影响。

**为什么致命**：`mb_shader_tool` 的 `CollectVertexAttributes` 用
`var->getBindingIndex()` 取 location，拿到的是**源码值 4..10**，
而 C++ 侧 `vulkan_pipeline.cpp` 把反射出的 location 直接写进
`VkVertexInputAttributeDescription.location`。于是管线按 4..10 绑定、
shader 按 8..14 取数 —— **实例属性全部错位**，矩阵/基色/粗糙度全部读错。

**注意**：`spirv-val --target-env vulkan1.1` 对这份产物**返回 0**（语法合法），
所以这类错误不会被校验层拦住，只能靠接口层比对发现。

### 2. 零顶点输入管线多出 `gl_VertexIndex` 顶点属性 —— **已定论：这不是 bug，是规则 I 的最终形态**

**现象**：`skyVS`/`uiOverlayVS`/`fullscreenVS`/`l2SceneVS` 的产物里出现
`OpVariable %_ptr_Input_uint Input` + `OpDecorate ... Location 0`。

**源码**（`sky.slang`）：

```slang
struct skyVSMBVertexInput {
    [[vk::location(0)]] uint gl_VertexIndex;   // 注入的序号载体
};
```

**定论（2026-11-14 裁决）**：这正是规则 I 想要的载体，**不是**转换器漏改。
三条候选路径只有这一条走得通：

| 载体 | 结论 |
|---|---|
| `SV_VertexID` / `SV_InstanceID` | ✗ `OpCapability DrawParameters`，SwiftShader 报 `Unsupported capability 4427` 硬失败 |
| 推送常量 | ✗ 推送常量是**每 draw 单值**，顶点序号是**每顶点一值**，语义上就装不下 |
| **注入的 uint 顶点属性** | ✓ 命名与 GLSL 内建完全一致，每顶点各 4B，`VK_FORMAT_R32_UINT` |

因此**不是**「管线 `vertexBindingDescriptionCount` 必须为 0」，而是
「管线必须声明并绑定这条 index 流」。反射头据此生成的
`kSkyVSStreams = {0, 4, false, ...}` 是**正确契约**，不是把错误固化。

**引擎侧配套**（已落地，三处）：
- `VertexFormat::UInt` 新增取值 7，映射 `VK_FORMAT_R32_UINT`；
- `VulkanRenderDevice::ensure_fallback_index_buffer()` 设备级兜底索引缓冲
  （内容 `0..63`，走 L1 分页分配器）；
- `submit_device_frame` 在「管线要 binding 0 但本 draw 没绑」时自动补绑，
  没有兜底缓冲则**报错**而不是静默出黑屏。

**§五 已按此重出**，与该产物一致：`skyVS` 的 push constant 是 0B，
`inv_proj_rot` 是 `skyFS` 的 64B 字段，两者本来就分属不同入口。

### 3. 顺带发现：手工用 slangc 时必须显式钉 `-profile spirv_1_3`

slangc 默认输出 **SPIR-V 1.5**，而项目目标环境是 Vulkan 1.1（SPIR-V ≤ 1.3）。
`mb_shader_tool.cpp:1473` 已经知道这件事并钉在 1.3；但**任何绕过工具、直接调 slangc 的
脚本或 CI** 都会产出 1.5 的模块，表现为 `vkCreateShaderModule` 直接失败
（`Invalid SPIR-V binary version 1.5 for target environment SPIR-V 1.3`）。
做对拍/临时调试时务必带 `-profile spirv_1_3`，否则会误判成"shader 有错"。
