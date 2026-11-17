# t1：手写 location 修正表 → 反射自动生成

分层归属：**L1 `resources/`**（`shader_reflection.*` + 烘焙工具 + 它依赖的 `.slang`）。
基线提交 `926c1b5`，分支 `refactor/t1-shader-reflect`。

---

## 一、删掉了什么

`tools/mb_shader_tool.cpp` 里的整块手写 location 修正表：

| 符号 | 基线位置 | 作用 | 现状 |
|---|---|---|---|
| `struct StreamContract` | ~426 | 一条流的契约（signature / binding / stride / instanced / overrides） | **删除** |
| `StreamContract::FormatOverride` | ~426 | 单属性格式覆盖（location → vk_format + 宽度） | **删除** |
| `kMeshVertexOverrides[]` | ~470 | 网格顶点 4 条覆盖（position/normal/color/uv） | **删除** |
| `kOverlayVertexOverrides[]` | ~500 | 2D 图元颜色覆盖（float4 → RGBA8） | **删除** |
| `kStrokeVertexOverrides[]` | ~510 | 笔迹顶点覆盖 | **删除** |
| `kStreamContracts[]` | ~512 | 全部流形的表（`{"*","v","inPosition@12,...",0,48,false,...}` 等 8 条） | **删除** |
| `FindStreamContract` | ~700 | 按 (入口名, 参数名, signature) 认领契约 | **删除** |
| `ApplyStreamContracts` | ~728 | 把契约里的 stride / binding / 格式写回反射结果 | **删除** |
| `SpirvFormatName` / `FormatSpecText` | ~640 | 只服务于上面那张表的格式化函数 | **删除** |

`src/resources/shader_reflection_table.h` 里与之配套的手写表也整份删除：
`struct CpuStructBinding` 与 `kCpuStructs[]`（以 `(binding, stride)` 为键认领 CPU 结构体名）。

**为什么那张表必须走**（不是审美问题，是两次真实事故）：

1. **`override_count` 误写成 1**（代码里原本就留着这条注释）。表里 `kMeshVertexOverrides`
   有 4 个元素，`override_count` 却写成 1，于是只有 location 0（position）的覆盖生效，
   normal / color / uv 全退回"紧凑累加"得到 12 / 24 / 40 —— 而 `primitives::Vertex`
   的真实布局是 48B 的 position@0 / normal@16 / color(ubyte4)@32 / uv@36。
   后果：`inColor` 的格式还是 float4(16B)，装配器从 24 开始读 16 字节，读到的是 normal
   的尾巴。**Vulkan 一条消息都没有**，画面从第二个顶点起全错位。
2. **覆盖按 location 认领，slangc 一重排 location 就静默失效**。这正是本任务的原始症状：
   表里的取键量（location）本身就是会被编译器改动的那一个，于是"表在但没生效"。

第二点暴露了更深的问题：`kCpuStructs[]` 以 `(binding, stride)` 为键，而 **stride 正是
宽度算错时第一个变的量**。用"可能算错的结果"去查表认领"用来纠错的真值"，是一个自指的环。

---

## 二、换成了什么

### 2.1 每个量现在都有一个不用手抄的来源

| 量 | 旧来源（手写表） | 新来源 |
|---|---|---|
| `binding` | `kStreamContracts[].binding` | 入口签名里 varying 参数的**序号** |
| `instanced` | `kStreamContracts[].instanced` | 产物里该参数**是否真的读** `BuiltIn InstanceIndex`(=42)（`ProveStreamStepRates`），否则按"第一个 varying 参数 = 逐顶点、其余 = 逐实例"的位置约定 |
| `location` | 表里认领 + override | **SPIR-V 产物**里的 `Decoration Location`(=30)（`ReconcileVertexLocations`） |
| `offset` | `StreamContract` 的签名串 | 按 location 升序累加 `storage_size + storage_padding`（`FinalizeVertexStreams`） |
| `stride` | 表里写死的 48 / 36 / 112 / 24 / 28 | 同上累加的终点，即 CPU 结构体的 `sizeof` |
| 存储格式 / 宽度 | `FormatOverride` 表 | **CPU 结构体声明**（`kCpuVertexStructs`，见 2.2） |
| CPU 结构体名 | `kCpuStructs[]` 按 `(binding,stride)` 查 | 工具在烘焙时写进生成头的 `cpu_struct` 字段 |

### 2.2 唯一新增的声明：`kCpuVertexStructs`

顶点**存储格式**在这个 Slang 版本里没有 shader 侧的来源可读：
- `[[vk::format("r8g8b8a8_unorm")]]` 实测**不产生** SPIR-V 的 `Format` 装饰（571）；
- 反射出的 `inColor` 类型是 `float4`（16B），而 CPU 里是 4 字节归一化 RGBA8。

所以字节真值只能来自 CPU 结构体那一端：

```cpp
struct CpuVertexField {
  const char* shader_name;   // 与反射属性名一致
  unsigned storage_format;   // 结构体里真实的 VkFormat
  unsigned storage_width;    // 该字段自身字节数
  unsigned storage_padding;  // 该字段之后的填充字节（尾部填充记在最后一个字段上）
};
```

10 条结构体：`primitives::Vertex` / `InstanceAttribs` / `OverlayVertex` / `UiVertex` /
`RibbonVertex`，`screen::NdcPlaceholder` / `L2SceneVertex` / `SolidVertex`，
`injected::VertexIndex` / `VertexIndexAndInstanceIndex`。

**这不是"又一张覆盖表"**，判别标准有三条：
1. **键不再是 location，也不是 stride**——是属性名序列 + 每个字段的声明的
   `vk_format`/`size_bytes`。`MatchCpuVertexStruct` 做两级匹配：先要求格式逐个精确相等
   （这一级能把 `solid.vert` 的 `inPosition`(float3)+`inColor`(float4) 与
   `overlay2d.vert` 的 `inPosition`(float2)+`inColor`(float4) 分开，光看名字会认错）；
   再放宽到唯一允许的压缩 `float4 ↔ R8G8B8A8_UNORM`。两级都不中就**硬失败**。
2. **它不描述 shader，它描述 CPU 结构体**——改 shader 不需要碰它，改结构体才需要，
   而改结构体本来就是唯一能让字节数变化的事件。
3. **匹配不到就报错，不降级**：`ApplyCpuStructWidths` 输出
   「顶点参数 'v' 的属性序列 {…} 在 kCpuVertexStructs 里找不到对应的 CPU 结构体」，
   并说明"那是事实来源，不是覆盖表"。

### 2.3 顺带修掉的一个真 bug：stride 漏了填充

落地过程中暴露出这个任务最容易漏的一环。`FinalizeVertexStreams` 原本注释写的是
「stride = 累加总和 / 结构体里若有尾部对齐填充，由消费侧的结构体声明去对账 ——
工具不猜填充」。但填充**属于顶点**：`primitives::Vertex` 的 sizeof 是 48，而
12+12+4+8 = **36**。漏掉填充的 stride 会让 GPU 从第二个顶点起每个字段都读在错位的
字节上，而 Vulkan 只按 stride 算偏移、不校验语义。

修法：`CpuVertexField` 增加 `storage_padding`，`FinalizeVertexStreams` 改成
`offset = p.offset + p.storage_size + p.storage_padding`，生成的
`VertexAttribute` 也带上 `padding` 字段。

生成结果（`magicblocks_shader_reflection.h`）现在是：

```c
// 顶点流 0：stride = 48 字节，CPU 侧 primitives::Vertex
inline constexpr VertexAttribute kL3SceneVSStream0Attributes[] = {
    {"inPosition", 0, 106, 0, 12, 4},    // float3 @0  + 4 填充
    {"inNormal",   1, 106, 16, 12, 4},   // float3 @16 + 4 填充
    {"inColor",    2,  37, 32,  4, 0},   // RGBA8  @32
    {"inUv",       3, 103, 36,  8, 4},   // float2 @36 + 4 尾部填充
};
{0, 48, false, kL3SceneVSStream0Attributes, 4, "primitives::Vertex"},
```

48 和各 offset 与 `offsetof(primitives::Vertex, …)` 逐项相等 —— 这条现在是回归用例
`ShaderReflection.VertexStrideIncludesCpuStructPadding`。

---

## 三、三条工程约束的落点

### R1 同步/异步：最大化 CPU/GPU 重叠
本任务不新增任何阻塞点。改动全部在烘焙期（构建时算一次）与纯数据查表，
运行期路径上**没有**新增 `vkDeviceWaitIdle` / `vkQueueWaitIdle`。
基线里仅存的 3 处 wait-idle 都在 teardown 路径（`vulkan_render_device.cpp:144`、
`vulkan_swapchain.cpp:107`、`vulkan_swapchain.cpp:443` 的 `wait_device_frames_idle`），
未被本任务触碰；fence ring 的 26 处等待点也未改动。

### R2 in-flight & MAILBOX
不涉及。`DeviceDesc.in_flight_frames` 默认 3、present mode 优先 MAILBOX 的逻辑未改动；
反射产出的布局是**每入口一份纯数据**，不含任何帧序号/单帧假设。

### R3 MSAA、不加深度
本任务不动管线状态。改动只影响 `vertexLayout` 的 binding / attribute / stride。
注意：`cube_pipeline_desc` 的 `samples` 与 `with_depth` 语义**未变**（仍原样透传参数），
`trim_to_binding` 只裁 binding，不重算任何数值。

---

## 四、船长追加的三件事

### 4.1 EntryKey 模块名修正
`src/android/scene_renderer.cpp` 里内置立方体的入口键：
```diff
-res::reflect::EntryKey{"scene", "cubeVS", "vertex"}   // cubeVS 不在 scene.slang
+res::reflect::EntryKey{"debug",  "cubeVS", "vertex"}   // 在 shaders/slang/debug.slang
```
其余全部 `EntryKey{` 字面量逐个核对过（4 处 + 2 处动态）：

| 位置 | 键 | 模块里有这个入口？ |
|---|---|---|
| `scene_renderer.cpp:235`（`kCubeVSKey`） | `debug/cubeVS/vertex` | ✅ 已修 |
| `scene_renderer.cpp:451` | `scene/l3SceneVS/vertex` | ✅ 在 `scene.slang` |
| `scene_renderer.cpp:506` | `pbr/pbrSceneVS/vertex` | ✅ 在 `pbr.slang` |
| `vulkan_draw.cpp:329` | `screen/{vs_entry}/vertex`（动态） | ✅ `vs_entry` 由 symbol 反查，不硬编码模块名 |
| `vulkan_ui_overlay.cpp:454` | `overlay/{ui_vs_entry}/vertex`（动态） | ✅ 同上 |
| `l2_cli/main.cpp:279` | `screen/l2SceneVS/vertex` | ✅ 在 `screen.slang` |
| `scene_renderer.cpp:1486` | `{shader_module, shader_entry, "vertex"}`（动态） | ✅ 由调用方传入 |

**除 cubeVS 外没有第二个写错模块名的字面量。** 这一类"调用方硬编码模块名"的
根治手段是让反射表成为唯一真源：动态站点（`vulkan_draw` / `vulkan_ui_overlay` /
`scene_renderer:1486`）都已经是"从 symbol 反查入口名"，本来就不会漂。

### 4.2 abort → 不杀进程
`src/android/scene_renderer.cpp` 里**全部 4 处 `std::abort()` 已清零**（现在文件里
`std::abort` 只出现在"以前这里是…"的注释中）。分两组：

**第一组：`reflected_vertex_layout` 的两条失败路径**（`make_vertex_layout` 失败、
`validate_vertex_layout` 不一致）改成：
- 用 `__android_log_print(ANDROID_LOG_ERROR, "MB", "[MB][vertex_layout] …")` 打出
  **完整原因**（字段名 / offset / 宽度 / stride 全在消息里）；
- 返回**空布局** `res::VertexLayout{}`。

**第二组：`pbr_pipeline_desc` 的三处描述符槽位自检**（反射失败、数量对不上、
逐项对不上）改成 `std::fprintf(stderr, "[MB][pbr_pipeline_desc] …")` 后
`desc.descriptorSlots.clear(); return desc;`。

为什么"清空/空布局"是安全的兜底而不是静默降级：能走到这里的都是**反射已经失败**的
路径，兜底值不可能让一条本该成功的管线悄悄跑起来。
- 空顶点布局会缺 attribute，Vulkan 建管线时按
  VUID-VkGraphicsPipelineCreateInfo-Input-07904 确定性拒绝；
- 空槽位表会与 shader 声明的 7 个 binding 对不上，L1 的 `create_pipeline` 拒绝建管线。

错误一样响，只是不再拖死宿主进程 —— 这一点在测试里是硬需求：`abort()` 会让
[vk-ERROR] 计数那道闸门天然失效（进程死了，计数当然是 0），也会让**后面所有用例的
结果一起丢失**。基线就是这个状态（见第六节）。

### 4.3 全家桶：`trim_to_binding`
顺着"调用方硬编码"这条线查出来的**第三个同类问题**，比 EntryKey 更隐蔽：

`binding` 是函数参数，不是"调用方想用哪条"。反射给的是入口声明的**全部**顶点流，
而 `l3SceneVS` / `pbrSceneVS` 的签名是 `(MeshVert v, InstAttr i)`，所以反射给出
binding 0（顶点）+ binding 1（实例）两条。把整份布局塞进 `PipelineDesc`，等于让
**模型/立方体管线**凭空声明一条它自己从不绑定的实例流：draw 时 binding 1 是空的，
驱动读到未定义内容。症状与 stride 错位同族 —— 画面错、零报错。

基线之所以没暴露这个问题，纯粹是因为 `cube.vert` 当时只有一条流，而
`model_pipeline_desc` 直接继承 cube 的布局，那条隐式约束刚好成立。改成"三条管线都从
反射直出"之后约束就丢了，于是新增 `trim_to_binding(layout, 0)`：只裁 binding，
**不重算任何数值**（留下的那条流的 stride/offset/format 就是反射原值）。

PBR 管线**不裁** —— 它确实会在 binding 1 上绑实例缓冲
（`record_pbr_scene` 里 `bind_vertex_buffer(id, kPbrBindingPerInstance)`）。

---

## 五、`cube.vert` 的连带改动（以及一条新硬规则）

`cubeVS` 改成 4 个输入，与 `primitives::Vertex` 对齐（color 从 `float3` 变
`float4` RGBA8、新增 `float2 inUv`）。这样"两种顶点格式并存"这个 bug 温床彻底消失，
`ShaderReflection.CubeVertexLayoutIsDifferentFromMeshVertex` 也被反转成
`…SameAsMeshVertex` 语义的断言（并新增 `VertexStrideIncludesCpuStructPadding`）。

过程中查清一条**必须写进文档的硬规则**：

> 每个声明的顶点属性都必须被 shader 真正用到，否则 Slang `-O2`
> （`SLANG_OPTIMIZATION_LEVEL_HIGH`）会把不参与输出的顶点输入**整条删掉**——
> 产物里连 `OpVariable` / `OpName` 都没有，于是 stride 静默变短。

实测四种写法都会被折掉：未使用的 `VaryingInput`、`* 0.0`、`* kGlobalConstZero`、
`* pc.world[0][0] * 0.0`；只有真的把值传给 `out` varying 才存活。
`ReconcileVertexLocations` 的报错文案已改成解释这个原因（而不是含糊地说"工具漏读"），
`cube.vert` / `types.slang` 的生成注释里也记了这四种写法。

---

## 六、验证

### 全量测试：从"跑不到底"到"跑完"
| | 基线 `926c1b5` | 本分支 |
|---|---|---|
| 进程是否跑完 | **否**，在 `SceneRendererModelPipeline.ModelLayoutMatchesMeshVertexLayout` 处 `abort()`，退出码 3 | **是**，`819 tests from 104 test suites ran` |
| 结果 | `abort()` 之前的结果全部丢失 | 806 passed / 12 failed |
| `[vk-ERROR]` 条数 | 3 | 3（同一批既有 golden/像素用例） |
| 与基线相比新增失败 | — | **0** |

那 12 个失败全部是基线已有的 golden/像素比对与 Android-stub 相关用例：
`Offscreen.{MatchesGoldenSingleBaseline,FrameIndexChangesOutput}`、
`SyncModel.UiAndSdkChannelsStayIndependent`、`ui_Offscreen.MatchesGolden`、
`L2Golden.MatchesL2Baseline`、`StackGolden.{Basic,InnerPassOff,ByLayer,NoOverlay}…`、
`MsaaPixel.{L3_Overlay2dEdgesSmooth,DefaultPath_UiOffscreenIsSmooth,
DefaultPath_UiOffscreenRealSizeEdgeAntialiases}`。

> "跑完"是本任务要证明的关键点之一：`abort()` 会让 [vk-ERROR] 计数那道假绿闸门
> 天然失效（进程死了，计数当然是 0）。现在进程跑到底，计数才有意义。

### 命令
```powershell
# 1) 重新生成 .slang 与烘焙头
$env:VULKAN_SDK='E:\env\VulkanSDK\1.4.357.0'
powershell -File MagicBlocks\tools\build.ps1 -BuildDir <wt>\build-t1

# 2) 全量测试（当轮用 SwiftShader ICD 置于 PATH，未设 VK_ICD_FILENAMES；此环境已废弃）
$env:PATH = "$env:TEMP\t1-swiftshader;$env:PATH"
<wt>\build-t1\magicblocks_test.exe
```

> ⚠️ `ninja` 的依赖扫描是关闭的（`#deps 0`）。改了头文件（尤其生成头）之后
> **必须** `ninja -t clean` 再全量重建，否则会出现"库已是新 ABI、测试还是旧 ABI"
> 的 `bad allocation`（我踩过一次：152 个用例假失败，全是这一个原因）。

---

## 七、改动文件

| 文件 | 内容 |
|---|---|
| `MagicBlocks/tools/mb_shader_tool.cpp` | 删手写表；新增 `kCpuVertexStructs` / `MatchCpuVertexStruct` / `ApplyCpuStructWidths`；`FinalizeVertexStreams` 计入填充；生成头输出 `padding` 与 `cpu_struct` |
| `MagicBlocks/src/resources/shader_reflection_table.h` | 删 `CpuStructBinding` + `kCpuStructs[]`，文件头写明为什么删 |
| `MagicBlocks/src/resources/shader_reflection.cpp` | 删死代码；`vs.cpu_struct = gs.cpu_struct` 直通；去掉未注册结构体时的 `std::abort()` |
| `MagicBlocks/src/android/scene_renderer.cpp` | `cubeVS` 模块名 `scene`→`debug`；`abort()`→日志+空布局；新增 `trim_to_binding` |
| `MagicBlocks/shaders/cube.vert` / `cube.frag` | 4 输入对齐 `primitives::Vertex`（RGBA8 color + uv） |
| `MagicBlocks/shaders/slang/*.slang` | 重新生成 |
| `MagicBlocks/tools/mb_glsl2slang.cpp` | 更新生成注释（宽度权威在 CPU 侧、`[[vk::format]]` 不可用） |
| `MagicBlocks/shaders/generated/magicblocks_shader_reflection.h` | 重新生成（stride 36→48，offset 0/16/32/36，带 `padding`） |
| `MagicBlocks/tests/magicblocks_l1_shader_reflection_test.cpp` | 反转 cube 布局用例；新增 `VertexStrideIncludesCpuStructPadding` |
