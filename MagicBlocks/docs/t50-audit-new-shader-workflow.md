# Q3 审计：新增一个风格化 Shader 是否只需四步

> 审计对象：用户假设
> 「我是否只需要写好一个 slang，在创建 Shader 时指定 Shader 里需要的结构体等 CPU 侧需要传的布局，vertex 的组装 lambda 即可变成全新的 Shader，然后创建 Material 可以调节参数，实时显示到应用场景中，去调这个 Shader？」
>
> 审计方式：**真的做了一遍**。在 `MagicBlocks/.probe-q3/` 里新增了一支卡通着色（toon）shader，
> 从 GLSL 源一路走到反射产物与 `register_template` 编译，记录每一步实际撞到的阻碍。
> 主树实现代码只读，未修改。探针目录在报告完成后清理。
>
> 基线：`refactor/baseline-20261114-201737` @ `ae78a0f`，构建目录 `MagicBlocks/build-t1merge`。

---

## 总判定

| 环节 | 用户以为 | 实际判定 |
|---|---|---|
| 1. 写好一个 slang | 写一个 slang | **能但需要额外手写 3 处**（且真正的源不是 slang） |
| 2. 指定 CPU 侧布局 | 需要手写 | **不需要手写**（反射够用）—— 但**必须先进反射表**，而进表要手写 3 处 |
| 3. vertex 组装 lambda | 给个 lambda | **不能**。全仓没有 lambda 入口，只有预生成 `MeshData` + 固定图元工厂 |
| 4. Material 调参 + 实时 | 拖一下就看到 | **能做，但只限 7 个固定参数**。自定义 UBO 参数无处安放，且拖动中不生效 |

**用户的四步假设不成立**。不是差一点点，而是第 3、4 环节在抽象层面就缺位：
引擎的材质参数是**固定的 7 个枚举**、顶点是**固定的 `primitives::Vertex` 结构**，
新风格化 shader 的自定义参数（本例的 `toon_levels`）在整个 L3 没有任何槽位可以承载。

---

## 环节 1：写好一个 slang —— 能但需要额外手写 3 处

### 实测过程

我先按"新用户会写的样子"写了一份 GLSL：`.probe-q3/toon.vert` / `toon.frag`
（std140 UBO 带 `view_proj/world/toon_levels`，顶点用现有 `primitives::Vertex` 布局）。

**第一处意外：用户写的不是 slang，是 GLSL。**

`shaders/slang/debug.slang:1` 首行写着：

> `// 由 MagicBlocks/tools/mb_glsl2slang 自动生成，请勿手改。`

也就是说 `.slang` 是**生成产物**，真正的作者写 `shaders/*.vert|*.frag`，
再由 `mb_glsl2slang` 转成 `.slang`。用户说「写好一个 slang」，实际要写的是 GLSL。

**第二处意外：转换器不在构建图里，且本机的是陈旧的。**

`CMakeLists.txt:268` 明文：

> `# 背景（一次真实的全团队阻塞）：mb_glsl2slang 是独立可执行文件，不在构建图里；`

实测：`tools/mb_glsl2slang.cpp` 源文件 mtime `2026-11-17 16:03`，
而唯一的 `build-t31/mb_glsl2slang.exe` 是 `2026-11-16 13:00` —— **陈旧一天**。
必须手工用 `cl.exe` 重编一份才能用（我编到了 `.probe-q3/mb_glsl2slang.exe`）。
`tools/check_conv_fresh.cmake` 存在的意义正是拦这个，但它只拦、不替你编。

### 需要额外手写的 3 处

| # | 文件 | 具体位置 | 不写会怎样 |
|---|---|---|---|
| 1 | `tools/mb_glsl2slang.cpp` | `ModuleSpecs()` 里加一条 `{"toon", "<风格描述>", {{"toon.vert","toonVS"},{"toon.frag","toonFS"}}}`（现有末尾在 `:3750-3756`） | 转换器不认识新源文件，不产出 `toon.slang` |
| 2 | `MagicBlocks/CMakeLists.txt` | `MB_SHADER_SPECS`（`:112-148`）加 `"toon.slang:vertex:toonVS"` / `:fragment:toonFS` | SPIR-V 不生成、不内嵌、反射表里没有这条 |
| 3 | `tools/mb_shader_tool.cpp` | `:3666` 生成的 `static_assert(kEntryCount == 26, ...)` 是**硬编码数字**，加 shader 必须同步改 | 生成头一被编译就 `static_assert` 失败 |

实测证据：我在 `.probe-q3/` 里复制了一份转换器源码并**只加了那一行**，重编后跑模块模式：

```
  slangmod/toon.slang (2879 字节, 2 个入口)
```

产物 `toon.slang` 内容正确：入口名 `toonVS`/`toonFS` 唯一，UBO 是
`[[vk::binding(0, 0)]] ConstantBuffer<toonVSToonParams> toonVSu;`，**零 push constant**。

再用 `mb_shader_tool` 编译：

```
  toon                         vertex   spirv=1744B push=0B streams=1 bindings=1
  toon                         fragment spirv=1428B push=0B streams=0 bindings=1
```

（fragment 是 `streams=0` —— 片元阶段不消费顶点缓冲，符合预期。）

`push=0B` 说明参数确实走 UBO，符合用户裁定 #3。

### 环节 1 的两个真实坑（踩到了，记下来给下一个人）

**坑 A：未被读取的顶点输入会被 Slang 优化掉，工具直接硬失败。**

第一版我在 VS 里没用到 `inUv`，`mb_shader_tool` 报：

```
顶点输入 location 对账失败 slangout/toon.vert.slang entry='main'：
反射里的 'v.inUv' 在 SPIR-V 产物里不存在 —— 这个顶点输入没有被 shader 读取，
被 Slang 优化掉了……请让 shader 里真正消费该属性后重新烘焙。
```

这是**设计上的严格检查**（漏一个属性会让 stride 错位且 Vulkan 零报错），不是 bug。
但新用户会遇到，且报错在"编译产物"阶段而非写代码时。

**坑 B：单文件模式下两个入口都叫 `main`，符号互相覆盖。**

我最初用单文件模式（`--out-dir`），生成的反射头里：

```cpp
inline constexpr Entry kMain{ "toon.vert", "kMain", "main", "vertex", ... };
inline constexpr Entry kMain{ "toon.frag", "kMain", "main", "fragment", ... };
inline constexpr const Entry* kEntries[] = { &kMain, &kMain, };
```

两条 entry **同名 `kMain`**，这是一个**编译错误**（不是运行期问题）。
实测最小复现（`cl /std:c++17`）：

```
dup.cpp(5): error C2374: "r::kMain": 重定义；多次初始化
dup.cpp(4): note: 参见"r::kMain"的声明
dup.cpp(5): error C2086: "const r::Entry r::kMain": 重定义
```

**必须走模块模式并给入口起唯一名**。这也是为什么现有 6 个模块都用 `xxxVS`/`xxxFS`。
用单文件模式 + 都叫 `main` 时，生成的头根本编不过 —— 好在是编译期失败，不是静默错。

---

## 环节 2：指定 CPU 侧布局 —— 不需要手写（反射够用）

### 结论：反射已经能算，**这一步可以省略**

`mb_shader_tool` 编译 toon 时，自动完成了顶点对账并把结果写进产物：

```cpp
inline constexpr VertexAttribute kToonVSStream0Attributes[] = {
    {"inPosition", 0, 106, 0, 12, 4},
    {"inNormal",   1, 106, 16, 12, 4},
    {"inColor",    2, 37,  32, 4,  0},
    {"inUv",       3, 103, 36, 8,  4},
};
inline constexpr VertexStream kToonVSStreams[] = {
    {0, 48, false, kToonVSStream0Attributes, 4, "primitives::Vertex"},
};
```

注意最后那个 `"primitives::Vertex"` —— 工具自己认出了 CPU 结构体，
stride 48、4 个属性全对。**我没有手写任何 CPU 布局声明**。

L1 还提供了从反射直接生成 `VertexLayout` 的函数
（`include/magicblocks/resources/shader_reflection.h:463`，`make_vertex_layout(const EntryKey&)`）。
实测（`.probe-q3/probe_autolayout.cpp`，链 `magicblocks.lib` 真跑）：

```
内嵌反射表：26 条入口，make_vertex_layout 成功 26 条，失败 0 条
```

26/26 全成功，零失败。**"指定 CPU 侧布局"这一步在 L1 已经解决了。**

### 但有一个前提：必须先进反射表

同一支探针实测：

```
查询自定义 shader 入口 toon/toonVS：找不到 ->
reflect::find_entry(toon::toonVS(vertex)): 反射表里没有这个入口
（该模块该阶段也没有任何入口）。烘焙产物与源码不同步？先重新生成 magicblocks_shader_reflection.h
```

反射表是**烘焙产物**（`magicblocks_shader_reflection.h`），只认登记过的 shader。
所以"省掉手写布局"的前提是**先完成环节 1 的那 3 处登记**。
登记完，布局就自动有了 —— 这一环节本身确实不需要手写。

### 关键缺口：UBO 槽位在 L3 模板里无处声明

`ShaderTemplateDesc`（`include/magicblocks/primitives/shader_library.h:145`）只有 5 个字段：

```cpp
std::string name;
ShaderModuleRef vertex{};
ShaderModuleRef fragment{};
VertexLayout layout{};
std::uint32_t push_constant_bytes = kPushConstantBytes;
```

**没有描述符/UBO 槽位字段。** 我的 toon shader 有 `ToonParams(set=0,binding=0,144B)`，
但用 `register_template()`（公开 API，`:172`）登记时，**这个 UBO 无处可写**。
实测 `probe_register.cpp` 编译通过并打印了这一事实。

`register_template` 的实现（`src/primitives/shader_library.cpp:128-147`）也只校验
name / vertex / fragment / layout 四项，完全不碰描述符。

---

## 环节 3：vertex 组装 lambda —— **不能，没有这个入口**

### 全仓没有任何 vertex lambda

搜遍 `include/magicblocks`：`std::function.*[Vv]ert|generate_vertices|vertex_generator|VertexGen` **零命中**。

实际供给方式是两条，都**不是 lambda**：

1. **预生成顶点数组**：`struct MeshData { std::vector<Vertex> vertices; std::vector<std::uint32_t> indices; }`
   （`include/magicblocks/primitives/mesh.h:74`）
2. **固定图元工厂** `IMeshFactory`：`cube()` / `quad()` / `grid()` / `cylinder()` / `cone()` /
   `sphere()` / `prism()` / `trapezoid()`（`include/magicblocks/primitives/mesh_factory.h:150-201`），
   以及 `IMeshLoader` 读模型文件

### 更硬的限制：顶点格式是编译期写死的

`primitives::Vertex`（`mesh.h:49`）是**固定 48 字节结构**：

```cpp
struct Vertex {
  float position[3]; float _pad0;
  float normal[3];   float _pad1;
  std::uint8_t color[4];   // RGBA8 归一化
  float uv[2];       float _pad2;
};
static_assert(sizeof(Vertex) == 48, "...");
```

`MeshData` 只能是 `std::vector<Vertex>` —— **不能承载"任意 vertex 格式"**。
用户想给风格化 shader 一套自己的顶点（比如加一个 `float band_width`），
`MeshData` 装不下。

### `kCpuVertexStructs` 那套是干什么的

`tools/mb_shader_tool.cpp:710-732` 的 `kCpuVertexStructs` 表声明了
**每个 CPU 结构体的真实字节形状**（字段偏移/格式/归一化声明），用途是
**双向对账**：拿它和反射出的 `(location 顺序, 声明类型)` 逐字段比，
对不上就硬失败并指名字段（`mb_shader_tool.cpp:489-514` 有完整说明）。

它是**校验器**，不是 lambda 的注册处。新增一种顶点格式时，
不仅要新写 C++ 结构体，还要在这张表里加一条 `CpuVertexStruct`。

**所以环节 3 判定：不能。** 要支持"任意 vertex 格式 + lambda 组装"，
需要新增：① 一个能承载可变布局的 mesh 抽象（现有 `MeshData` 是 `vector<Vertex>`）；
② 一个 lambda/回调式顶点源接口（现在完全没有）；③ 让 `kCpuVertexStructs` 之外
还有一条"运行时声明"的通路（否则每种新格式都要改工具源码重编）。

---

## 环节 4：Material 调参 + 实时显示 —— 能做，但只限 7 个固定参数

### Material 是什么

`include/magicblocks/primitives/material.h:76`：`MaterialDesc` = `ShaderKey` +
`StandardParams` + `RasterStateL3`，是**值语义的纯数据**。
`StandardParams`（`:44`）字段固定：

```cpp
float base_color[4];
float roughness;
float metallic;
float emissive;
std::uint32_t color_slot;
```

**它不是 DescriptorSet 数据载体**。t4 被取消后，L3 层没有任何 `DescriptorSet` /
`descriptor_data` / `bind_descriptor` 类型的抽象（全仓 grep 仅命中 L1 的底层命令与文档注释）。
参数的实际上传走**逐实例属性** `InstanceAttribs`（112B），不是 UBO 描述符。

### 实时链路：通的，但有两个限定

链路实测存在且完整：

```
Compose Slider                 MainActivity.kt:1601
  → onParamChange              MainActivity.kt:510
  → applyMaterialParam         EngineSurfaceView.kt:1625
  → session.setMaterialParam   MbRenderer.kt:384
  → nativeSetMaterialParam     jni_bridge.cpp:493
  → SceneRenderer::set_material_param   scene_renderer.cpp:2218
  → set_material_locked → intern 新槽位 + 改写每项 SceneItem::material  (:2245-2252)
  → pbr_instance_dirty_ = true  (:2213)
  → 下一帧 upload_material_instance 重传实例缓冲  (:2885-2895)
  → GPU
```

`EngineSurfaceView.kt:1614-1616` 注释也写明「调用后下一帧就生效」。

**限定 1：拖动中不生效，松手才生效。**

`MainActivity.kt:1480-1482`：

> 拖动中（`commit=false`）只更新本地状态、**不**调 JNI：
> Compose 的 Slider 每帧都会回调，一次拖动几十次 JNI + 一次实例缓冲重传，
> 在低端机上会把拖动本身拖卡。松手（`commit=true`）才真正交给引擎。

所以不是"拖到哪里看到哪里"，是"松手即生效"。

**限定 2（致命）：只有 7 个固定参数，自定义参数无处安放。**

`include/magicblocks/primitives/material_presets.h:123`：

```cpp
enum MaterialParamId : u32 {
  kMaterialParamBaseColorR = 0, ... kMaterialParamBaseColorA = 3,
  kMaterialParamRoughness  = 4,
  kMaterialParamMetallic   = 5,
  kMaterialParamEmissive   = 6,
};
inline constexpr u32 kMaterialParamCount = 7;
```

`set_material_param` 第一件事就是查这个枚举（`scene_renderer.cpp:2227`），
查不到直接 `fail("参数 id=... 不存在")`。

而 `material_presets.h:120-122` 的注释说明了**为什么这里必须是编号枚举**：

> `params.roughness = x`：UI 层(Kotlin/JNI)拿不到 C++ 结构体的偏移，
> 只能传"要改哪个参数"的编号。把编号定义在这里，两边就有一份共同的真值表

也就是说 UI 与引擎靠**这份固定编号表**通信。要加自定义参数，
等于要给"反射出来的任意成员"也编出稳定编号 —— 这正是卡点 1 的核心工作量。

**我的 toon shader 需要调的是 `toon_levels.x`（色阶数），它不在枚举里，
没有 id，没有任何通路能让它从 UI 到 GPU。**

UI 上也确实只有 7 个滑杆（`MainActivity.kt:1487-1526`：粗糙度/金属度/自发光/不透明度/基色亮度）。**没有材质面板组件**，`include/magicblocks/ui/` 下 12 个头文件里没有任何材质相关入口。

### 另一条限制：L3 没有自定义 shader 的入口名

`include/magicblocks/primitives/shader_library.h:57-63`：

```cpp
// Shader 模板名(L3 内置的固定集合。**新增玩法不得新增名字** —— 那说明抽象不够通用)
namespace shader_names {
inline constexpr const char* kStandardPbr = "std_pbr";
...
}
```

「**新增玩法不得新增名字**」。用户想新增风格化渲染，在 L3 被这条规则直接挡住。
`register_template()` 虽是公开 API 可以登记任意名字，但走它登记的自定义模板：
① 没有 UBO 槽位（见环节 2）；② 没有参数 id（本环节）；
③ 渲染器 `record_pbr_scene` 只认内置几条管线。

---

## 直白总结：用户的假设不成立

**四步里只有"第 2 步可以省掉"，其余三步都缺东西。**

用户设想的是"数据驱动"的引擎：shader 里声明什么，引擎就支持什么。
现在的引擎是"枚举驱动"的：材质参数是 7 个枚举、顶点是 1 个固定结构、
shader 名是 5 个内置名。**新增一支自定义参数的风格化 shader，
无论怎么做都必须改引擎源码，不可能只写 shader + 配参数。**

### 卡在哪一环

最硬的两个卡点，按阻塞程度排序：

**卡点 1（环节 4，最致命）：材质参数是固定枚举。**
`toon_levels` 这种自定义参数**没有任何槽位**。`StandardParams` 字段写死，
`MaterialParamId` 枚举写死，UI 滑杆写死，JNI 签名写死。
要支持"任意参数"，需要：
- `StandardParams` 改成泛化的键值容器**或**新增 per-shader 参数块；
- `MaterialParamId` 从枚举改成**由反射驱动的动态 id**（反射里已有 UBO 的
  `block_bytes` 与成员偏移，技术上够用）；
- 参数上传路径从"逐实例 112B 固定结构"扩展为"逐实例 + UBO 描述符"两条；
- UI 从硬编码 7 个滑杆改成按反射生成。
**这是 L3 + UI + JNI 三层联动改动，不是补一个接口的事。**

**卡点 2（环节 3）：顶点格式写死 `primitives::Vertex`。**
要支持"任意 vertex 格式 + lambda 组装"，需要：
- `MeshData` 从 `vector<Vertex>` 改成可变布局（`vector<std::byte>` + 一份 `VertexLayout`）；
- 新增 lambda/回调式顶点源接口（现在零）；
- `kCpuVertexStructs` 之外补一条运行时声明通路，否则每种新格式都要改工具源码重编。
**这是 L3 数据结构的改动，会波及合批、拾取、模型目录等所有消费方。**

### 补齐它需要什么级别的改动

一个能真正支撑用户假设的最小版本，大致是：

| 改动 | 层 | 量级 |
|---|---|---|
| 反射驱动的参数 id（替代 `MaterialParamId` 枚举） | L1 已有数据，L3 改消费 | 中 |
| per-shader 参数块上传（UBO 描述符进材质路径） | L3 + backend | 大（t26 只通了底层 `bind_uniform_buffer`，L3 未接） |
| UI 按反射生成滑杆 | UI 层 | 中 |
| 可变布局 mesh + lambda 顶点源 | L3 | 大 |
| 移除 `shader_names` 的"不得新增"约束 | L3 | 小（但需先解决上面两项） |

**t26 打通的 UBO 通道是必要的基础，但只到了 L1 命令行，L3 的材质路径完全没有接上。**
如果有人要推进这件事，第一步应当是把 L3 材质参数从"固定 7 枚举 + 逐实例属性"
改成能在反射驱动下的参数块，而不是继续在 UI 上补滑杆。

---

## 附：本次实测命令与产物（`.probe-q3/`，审计后清理）

| 用途 | 命令/文件 | 结果 |
|---|---|---|
| 手工构建转换器 | `cl /std:c++17 /utf-8 mb_glsl2slang.cpp` | 成功（源比已有 exe 新一天） |
| 登记 toon 模块 | 复制转换器源码 + 加一行 `ModuleSpecs()` | `anchor hits = 1`，patched |
| 模块模式生成 | `conv2.exe --module-dir slangmod --shader-dir shaders --stream-type v=MeshVert,i=InstAttr` | `toon.slang (2879 字节, 2 入口)` |
| 编译 + 反射 | `mb_shader_tool --out-shaders ... --out-reflection ... toon.slang:vertex:toonVS ...` | `spirv=1744B push=0B streams=1 bindings=1` |
| 顶点自动对账 | 同上产物 | 自动认出 `primitives::Vertex`，stride 48 |
| 手写布局是否必需 | `probe_register.cpp` 编译运行 | 编译通过；`ShaderTemplateDesc` 无 UBO 字段 |
| 反射自动生成布局 | `probe_autolayout.cpp` + `magicblocks.lib` | `26/26 成功`；自定义 `toon/toonVS` → 找不到 |
| 未读属性是否被优化 | 第一版 toon.vert（未消费 `inUv`） | 工具硬失败并给出明确提示 |
| 单文件模式入口冲突 | 第一版单文件模式反射头 + 最小复现 | 两条 entry 同名 `kMain` → 编译错误 C2374/C2086 |

> 探针目录 `MagicBlocks/.probe-q3/`（70 个文件 / 6.2 MB）与复现目录 `.probe-q3b/`
> **已在审计结束后全部删除**。主树实现代码零改动。
> 文中所有 `文件:行号` 引用在成稿后逐条回读校验过（19 处全部吻合）。
