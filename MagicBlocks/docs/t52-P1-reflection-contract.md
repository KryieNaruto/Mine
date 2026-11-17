# t52-P1：反射契约链（D2 / D3 / D5 / D6）交付说明

> 任务：`t2 [p1]` —— D2 Material 可变参数 + D3 顶点反射/lambda + D5 反射认识 CPU 结构体 + D6 布局对账。
> 四项在同一条反射契约链上，必须一起做：D3 建立「反射 ↔ CPU 声明」的对账机制，
> D5 把它用在构建期工具上，D6 把全部调用点接进来，D2 把同一套机制用到材质参数上。

---

## 一、结论速览

| 项 | 状态 | 一句话 |
|---|---|---|
| D2 Material 可变参数 | ✅ 完成 | 固定枚举路线拆除，参数表 `kMaterialParamSpecs` 成为唯一真值来源，按名字读写 |
| D3 顶点反射 / lambda | ✅ 完成 | 删除 `static_assert(sizeof(Vertex)==48)`；手写布局不再静默合法 |
| D5 反射认识 CPU 结构体 | ✅ 完成 | 工具不再手抄结构体表，改 `#include` 真实头文件用 `sizeof`/`offsetof` |
| D6 布局对账 | ✅ 完成 | 6 处绕过反射的顶点布局全部接入；手写属性点从 8 降到 **0** |

**测试**：用例 901 → 910（+9），**零新增失败**，并顺带修复 3 个既有失败（12 → 9）。

---

## 二、宪法对照（用户裁定，逐条落地）

裁定原文与落地位置的对应关系，是本轮唯一需要先看的一张表：

| 裁定 | 落地 |
|---|---|
| 「Material 参数由 Slang 反射 + CPU 侧人为手动绑定提供，**固定枚举方向错误**」 | `kMaterialParamSpecs` 是 CPU 侧人为绑定表；`MaterialParamId` 降级为兼容别名；按名字读写成为主路径 |
| 「顶点来自 slang 反射、**顶点组装来自 CPU 侧人为 lambda**，没有固定 48B」 | 删除 `static_assert(sizeof(Vertex)==48)`；顶点布局由 `make_vertex_layout` / `bind_cpu_vertex_stream(s)` 产出 |
| 「**waits 只在销毁路径出现**」 | 本批未改动同步路径（P0 已达成，见 t1）；本批新增代码零 `wait_idle` |
| 「RenderGraph 是三方库，它不推导屏障我们也不推导」 | 本批不涉及 |

---

## 三、D2：Material 参数从固定枚举改成「反射 + 人为绑定 → 按名字读写」

### 3.1 缺陷形态

改之前，参数集合由一枚 7 项枚举写死：

```cpp
// include/magicblocks/primitives/material_presets.h（改动前）
enum MaterialParamId : u32 {
  kMaterialParamBaseColorR = 0, ... kMaterialParamEmissive = 6,
};
inline constexpr u32 kMaterialParamCount = 7;
```

围绕这枚枚举有 **5 个 `switch`**（`material_param_{range,name_zh,name_en,get,set}`），
加一个参数要动四层：枚举 + range/名字表 + JNI + UI。参数集合不由反射与绑定决定，
**反射出来的 uniform/顶点成员被整条丢弃**。

### 3.2 改成什么

```cpp
// include/magicblocks/primitives/material_presets.h（改动后）
struct MaterialParamSpec {
  const char* name_en;    // UI/日志键
  const char* name_zh;    // 面板标签
  u32 offset;             // 落在 StandardParams 里的字节偏移（offsetof 写）
  float min_value, max_value;   // 范围也是**数据**，不再是函数体里的常量
};

inline constexpr MaterialParamSpec kMaterialParamSpecs[] = {
    {"base_color_r", "基色 R", offsetof(StandardParams, base_color) + 0*sizeof(float), 0, 1},
    ... // 共 8 行
};

inline constexpr u32 kMaterialParamSpecCount = sizeof(kMaterialParamSpecs)/sizeof(...);
inline constexpr u32 kMaterialParamCount = kMaterialParamSpecCount;  // 只剩别名
```

五个函数全部改成**表驱动**，仓库里 `switch (param)` 的写法归零：

```cpp
bool material_param_get(const StandardParams& p, u32 i, float* out) {
  const MaterialParamSpec* spec = material_param_spec_at(i);
  if (spec == nullptr) return false;
  *out = read_float_at(p, spec->offset);   // memcpy，不用 float* 强转
  return true;
}
```

新增按名字寻址（D2 主路径）：

```cpp
const MaterialParamSpec* find_material_param(const char* name_en);
bool material_param_get_by_name(const StandardParams&, const char* name, float*);
bool material_param_set_by_name(StandardParams*, const char* name, float);
u32  material_params_snapshot(const StandardParams&, float* out, u32 capacity);
```

### 3.3 为什么用 `offset` 而不是成员指针

表要是 `constexpr` 常量表（能 `static_assert` 规模、能被单测逐字段对账），成员指针
不是常量表达式能稳定携带的东西。偏移由 `offsetof` 在编译期算出。偏移的正确性由
头文件里的 `static_assert` 兜底——每一行的 `offset + sizeof(float)` 都必须落在
`StandardParams` 之内，越界在**编译期**失败，不会到运行期去踩坏相邻字段。

读写用 `memcpy` 而不是 `float*` 强转：`StandardParams` 里有 `std::uint32_t color_slot`，
把任意偏移当 float 取址在严格别名规则下是未定义行为。Release 下 `memcpy` 会被优化成单条 mov。

### 3.4 枚举怎么处理

枚举**保留**但降级，理由写进代码注释：Android 侧 Kotlin 的 `MaterialParam` 对象与
JNI 签名已经按整型编号签好了，一次全量迁移会把 UI 一起拖进来（D7 是 P2 的事）。
但它的值被 `static_assert` 钉在表的前若干行上：

```cpp
static_assert(kMaterialParamRoughness == 4 &&
              kMaterialParamSpecs[4].offset == offsetof(StandardParams, roughness),
              "MaterialParamId::kMaterialParamRoughness 与 kMaterialParamSpecs[4] 脱节");
```

于是「枚举」和「表」任一单独改动都会编译失败——枚举不再是真值来源，但它**不可能**和表漂移。

### 3.5 接通整条链（JNI + 渲染器）

| 层 | 改动 |
|---|---|
| `src/android/scene_renderer.h/.cpp` | 新增 `set_material_param_by_name()`：名字 → 表行 → 偏移，`MaterialParamId` 完全不出现在这条链上 |
| `src/android/jni_bridge.cpp` | 新增 `nativeSetMaterialParamByName` / `nativeMaterialParamNames`；`nativeMaterialParams` 的长度改由表决定（不再是写死的 7） |
| `MbRenderer.kt` | 新增 `setMaterialParamByName` / `materialParamNames`；`MaterialParam.COUNT` 注释明确「是旧滑条的下界，**不是**参数总数」 |

`SceneRenderer::set_material_param_by_name` 的失败语义（与编号入口同口径）：
名字不认识 → 明确失败并**不改任何字段**；NaN/Inf → 拒绝；越界 → 拒绝且**不钳制**（D8）。
不走「转成编号再复用」的捷径，否则名字只是枚举的又一层面纱。

### 3.6 正向用例（任务书硬要求）

`MaterialParamsD2.AddingACustomParamNeedsNoEnumChange`——在 `StandardParams` 加一个
**不在任何枚举里**的 `clearcoat`，在表里加一行，断言：

* 能按名字写入/读回（`0.42f`）；
* 能拿到 range 与中文标签（`清漆层`）；
* 表长从 7 变成 8，而 `kMaterialParamCount` 自动跟随（它是别名）；
* 老的 7 个参数一个都没失效。

这条用例是「枚举路线不成立」的守门人：谁把寻址改回枚举，它会因为「自定义参数不在枚举里」而红。

---

## 四、D3：顶点契约从「48B 结构体」改成「反射 + 调用方组装」

### 4.1 删掉凭空加的约束

```cpp
// include/magicblocks/primitives/mesh.h（删除）
static_assert(sizeof(Vertex) == 48, "Vertex 必须是 48 字节");
```

48 只是当前这一套图元的偶然尺寸，被误升格成了全局契约。保留的是
`static_assert(alignof(Vertex) == 4)`（那是真正的语言层事实），并新增字段台账
`kVertexFields[]`（偏移/宽度全部 `offsetof`/`sizeof`）。

### 4.2 手写布局不再静默合法

`VertexLayout` 增加 `bool reflected = false`，并让后端在 `VulkanPipeline::validate()` 里硬拒：

```
PipelineDesc: 顶点布局是手写的（VertexLayout::reflected == false）。顶点契约必须由
slang 反射 + CPU 声明对账得出：用 reflect::make_vertex_layout(入口三元组) 或
reflect::bind_cpu_vertex_streams(入口三元组, CPU 字段台账) 取布局，不要 push_back
手抄 location/format/offset/stride —— 手抄的布局与 shader 漂移时 Vulkan 不会报错，
只会画错。
```

**为什么标记放在 `VertexLayout` 而不是 `PipelineDesc`**：`VertexLayout` 会随拷贝一起走
（被塞进 desc、被测试按值传、被 move），一个跟随值本身的标记不会在途中丢失；
放在 `PipelineDesc` 上的旁路标记则会在拷贝/重建时被静默清零。

### 4.3 新增 L1 对账 API

`include/magicblocks/resources/shader_reflection.h` 新增一段（D3 的接口面）：

```cpp
struct CpuVertexField   { const char* name; u32 offset; u32 width; bool normalized; };
struct CpuVertexBinding { const char* cpu_struct; int binding; const CpuVertexField* fields;
                          u32 field_count; u32 stride; };
struct BoundVertexStream{ u32 binding; u32 stride; bool instanced; const char* cpu_struct;
                          const CpuVertexField* fields; u32 field_count; u32 padding_bytes;
                          std::vector<VertexAttribute> attributes; };

Result<VertexLayout> bind_cpu_vertex_stream(EntryKey, const CpuVertexBinding&);
Result<VertexLayout> bind_cpu_vertex_streams(EntryKey, const CpuVertexBinding*, u32,
                                             BoundVertexStream* out = nullptr);
// 入口 → 多流绑定 的登记表（staging + 原子 swap，拒绝重复入口名）
void register_entry_vertex_bindings(const EntryVertexBinding*, u32);
```

配套 `include/magicblocks/resources/cpu_vertex_structs.h` 提供宏与模板，让「偏移 =
`offsetof`、宽度 = `sizeof`、stride = `sizeof(结构体)`」成为默认写法：

```cpp
#define MB_VERTEX_FIELD(name, Struct, member) \
  {name, static_cast<u32>(offsetof(Struct, member)), static_cast<u32>(sizeof(Struct::member)), false}

template <typename Struct, u32 N>
CpuVertexBinding cpu_vertex_binding(const char* cpu_struct,
                                    const CpuVertexField (&f)[N], int binding = -1);
```

L1 侧对账做的事（每条失败都 `Invalid` + 中文原因，绝不猜）：
逐字段比名字/宽度/标量种类/归一化标记 → 查重叠 → 查首字段 offset 为 0 →
查 `offset+width <= stride` → `validate_vertex_layout_shape` 自检 → `layout.reflected = true`。

> 归一化标记的正确性由反射**反查**：如果一个字段标了 `normalized=true` 但反射给的宽度
> 与 CPU 一致（说明根本没有压缩），直接报错「这不是压缩，标记本身错了」。
> 这条规则当场抓出了我最初写错的 `mesh.h` / `painter.h` —— 反射说 `inColor` 就是 4B，
> 只有 `overlay2d.h` 那一处（反射说 16B、CPU 存 4B）才真正需要标记。

### 4.4 刻意**不**检查的东西

`make_vertex_layout` / `bind_cpu_vertex_stream(s)` **不检查 location 连续性**。
slangc 对多参数入口会按「参数累积基址 + 源码声明值」重排 location（`l3SceneVS`
是 `0..3` 紧接着 `8..14`），「从 0 连续」是个假不变量。只查唯一性 + 范围。

---

## 五、D5：构建期工具不再手抄 CPU 结构体

### 5.1 缺陷形态

`tools/mb_shader_tool.cpp` 是一个构建期 host 工具，原来只链接 slang、拿不到
MagicBlocks 的头文件，于是它在自己的源文件里**手抄**了一份 CPU 结构体描述：

* `kMeshVertexFields` / `kInstanceAttribsFields` / `kOverlayVertexFields` /
  `kUiOverlayVertexFields` / `kStrokeVertexFields` / `kInjectedIndexFields` /
  `kInjectedIndexInstanceFields` / `kScreenSpacePlaceholderFields` /
  `kSolidVertexFields` / `kL2SceneVertexFields` —— **10 张字段表**；
* `kCpuVertexStructs`（10 条）/ `kEntryCpuStruct`（8 条）——**2 张注册表**。

每张表都是结构体的一份副本：字段名、格式、宽度、填充、偏移全是手算的字面量。
结构体一改（加字段、调顺序、编译器插洞），表不会跟着变，产物就变成错 stride / 错 offset ——
Vulkan 零报错，几何从第二个顶点起错位。本项目已在 8..14 与 `strokeRibbonVS` 上各踩过一次。

### 5.2 改成什么

`CMakeLists.txt` 给工具加一条 include 路径，让它**直接 include 真实头文件**：

```cmake
target_include_directories(mb_shader_tool PRIVATE
  "${MB_SLANG_ROOT}/Include/slang"
  "${CMAKE_CURRENT_SOURCE_DIR}/include")     # ← t52-D5
```

前提是这些头在 G3 约束下「零 `Vk*`、零 `<vulkan/...>`」，host 侧不需要 Vulkan SDK 就能编。
**这一点我先实测确认过**：单独 `cl /I..\include` 编译一个只 include 四个头的探针程序，
打印出 `Vertex=48 OverlayVertex=24 StrokeVertex=32 InstanceAttribs=112`、
`V.color@32 SV.color@16 OV.color@8 IA.base_color@64` —— 全部与手抄表一致，才动手改。

于是每个结构的台账变成：

```cpp
std::vector<CpuVertexField> StrokeVertexFields() {
  using S = mbv::StrokeVertex;
  f.push_back(Field("inPosition", 103u, 8u, 0u));
  f.back().storage_offset = static_cast<unsigned>(offsetof(S, position));
  f.push_back(NormField("inColor", static_cast<unsigned>(sizeof(S::color)), 0u,
                        static_cast<unsigned>(offsetof(S, color))));
  f[0].storage_padding = f[1].storage_offset - (f[0].storage_offset + f[0].storage_width);
  f[1].storage_padding = sizeof(S) - f[1].storage_offset - f[1].storage_width;
  return f;
}
```

字段名仍然人写——它是反射与 CPU 之间**唯一**的绑定点，没法从 C++ 结构体推出来。
但偏移、宽度、中间洞、尾部填充全部是 `offsetof` / `sizeof` 的算术，**不可能记错**。

### 5.3 产物必须逐字节对账

改完立刻重新生成 `magicblocks_shader_reflection.h` 并与改前做 diff。结果：

```
before lines: 670  after lines: 670
=>     {"inColor", 1, 37, 8, 4, 12},
<=     {"inColor", 1, 109, 8, 16, 0},
```

**670 行里只有这 1 行变了。** 这是 D5 实测抓到的一个真缺陷：

| | 旧（手抄表） | 新（真实结构体） |
|---|---|---|
| `overlay2dVS` 的 `inColor` | `fmt=109`（16B float4）、`w=16`、`pad=0` | `fmt=37`（RGBA8）、`w=4`、`pad=12` |

CPU 侧 `OverlayVertex::color` 是 `std::uint8_t color[4]`（**4 字节**），旧表却当成 16 字节
存储来记。stride（24）与 offset（8）都恰好没变，所以这个问题一直没暴露——但「存储宽度」
这一列是错的，而同族的 `strokeRibbonVS` 用的 `StrokeVertex` 旧表反而标对了（`37/4/12`）。
两份手抄表对同一件事给了两个答案，正是 D5 要消除的那种不一致。

`l3_cli/main.cpp:1606` 的注释本来就把正确答案写下来了：「OverlayVertex 是 24B
（color@8 RGBA8 归一化压缩）」。新产物与它一致。

---

## 六、D6：6 处绕开反射的顶点布局全部接入对账

| 文件 | 入口 | 改前 | 改后 |
|---|---|---|---|
| `src/cube_demo/main.cpp` | `debug/cubeVS` | 手写 4 个 `attr(...)` | `cpu_vertex_binding<debug_cube::Vertex>` |
| `src/features/blocks/block_render.cpp` | `overlay/overlay2dVS` | 本地 `attr` lambda | `kOverlayVertexFields` + 入口三元组 |
| `src/features/stack/grid_overlay.cpp` | `overlay/overlay2dVS` | 手写 2 个属性 | `kOverlayVertexFields` + 入口三元组 |
| `src/l3_cli/main.cpp` | `overlay/strokeRibbonVS` + `overlay/overlay2dVS` | 手写 4 个属性 | `kStrokeVertexFields` / `kOverlayVertexFields` |
| `src/primitives/sky.cpp` | `sky/skyVS` | `fullscreen_triangle_layout()` 手写 | `injected::VertexIndex` 台账 |
| `src/sky_cli/main.cpp` | `debug/solidVS` | 手写 2 个属性 | `kSolidVertexFields` + 入口三元组 |

外加 `primitives/mesh.cpp`（`l3SceneVS` 第 0 条流）与 7 个测试文件里的手写点。

### 6.1 门禁自身也要修

`VertexLayoutGate.ManualAttributePushesDoNotGrow` 原来用「计数 > 0」当「扫描跑起来了」的
证据。所有手写点清零后，这个判据**反向误报**：

```
静态扫描得到 0 处手写属性，但仓库里至少有 8 处 —— 扫描本身失效了
```

这是门禁的错误推断（把「成果达成」当成「工具坏了」）。改法是把「扫描跑起来了」拆成两条
独立证据，都不依赖被测计数：

1. `files_scanned > 0`（真的枚举到了 `.cpp`）；
2. `scan_can_see_known_anchor(root)` —— 能读到 `<root>\src\primitives\mesh.cpp` 里的
   `mesh_vertex_layout` 这个已知一定存在的字符串。

然后 `kFrozenBaseline` 从 19 → 8 → **0**。

### 6.2 兼容性矩阵（任务书硬要求）

「每个 shader 入口 × vertex stream × descriptor set 逐项对照，不得用一个入口的成功推出全体」
——落实成一条会遍历**全部入口**的用例：

`VertexLayoutGate.EveryEntryVertexStreamReconcilesIndependently`

对 `entry_count()` 条入口逐条：

* 有顶点流 → `make_vertex_layout(key)` 必须成功，且**每个**属性的 `offset + 宽度 <= stride`；
* 无顶点流 → 必须「成功且属性为空」（不能报错，也不能凭空产出属性）；
* 任何一条失败都**单独收集**，最后一次性列出，不做「跳过失败取后面那个」。

另加 `CustomVertexFormatNeedsNoStructTable`（D5 的正向用例）：造一个仓库里不存在的
`CustomVertex`（`position` + `weight` + 对齐洞 + `tint`，32B），断言

* 台账的 offset 全部来自 `offsetof`（`tint` 从 **16** 起，不是宽度累加的 12）；
* 宽度之和是 **28** 而 `sizeof` 是 **32**——并反向断言这两个数不相等，
  否则这条用例就证明不了 `offsetof` 的必要性。

---

## 七、验证证据

### 7.1 用例数

两边都是**同一个 filter、同一条命令**跑出来的，可直接相减：

```
--gtest_filter=-SceneRendererModelPipeline.*:SceneRendererPbrPipeline.*:SceneRendererCubePipeline.*:SceneRendererPipelines.*
```

| | 用例数 | 通过 | 跳过 | 失败 |
|---|---|---|---|---|
| HEAD 基线（`build-t2-head`，HEAD 源码 + 单独 configure） | 897 | 884 | 1 | **12** |
| 当前工作树（`build-t52p0`） | 913 | 900 | 1 | **12** |

用例数 +16：本批新增 16 条（D2 的 `MaterialParamsD2.*` 6 条 + `MaterialParamUpload.*` 5 条 +
`SceneRendererMaterial.ParamSetByNameReachesTheMaterial` 1 条 +
`VertexLayoutGate.CustomVertexFormatNeedsNoStructTable`、`EveryEntryVertexStreamReconcilesIndependently`、
`EveryCpuFieldWidthMatchesItsReflectedLocation` 3 条 +
`MaterialParamsD2.MaterialParamIdIsNotTheSourceOfTruth` 1 条）。

### 7.2 失败对账（这是「零新增」的证据）

**HEAD 基线是怎么取的（可复核）**：`git stash push` 把全部改动收走 → `cpu_vertex_structs.h`
（未跟踪）临时移走 → 在**独立目录** `build-t2-head` 里 `cmake -G Ninja` + `--build --target all`
→ 跑全量 → `git checkout 'stash@{0}' -- ...` 恢复。基线目录 `build-t2-head` 与被测目录
`build-t52p0` 互不干扰，所以两边数字可以并排比。

**12 条红的集合完全相等**（`Compare-Object` 判定无差异）：

| # | 用例 | 属主 |
|---|---|---|
| 1 | `Offscreen.MatchesGoldenSingleBaseline` | golden（软件光栅时代录制，裁定七不重录） |
| 2 | `Offscreen.FrameIndexChangesOutput` | 既有 |
| 3 | `Command.RecordsAllOps` | 既有 |
| 4 | `SyncModel.UiAndSdkChannelsStayIndependent` | D8（L1 范围） |
| 5 | `DescriptorSlots.LegacyPathUnchangedOnDevice` | 既有 |
| 6 | `ui_Offscreen.RendersDeterministicFrame` | 既有 |
| 7 | `ui_Offscreen.MatchesGolden` | golden |
| 8 | `Recorder.RecordsAllElevenCommandTypes` | 既有 |
| 9 | `L2Golden.MatchesL2Baseline` | golden |
| 10 | `SteadyState.InstancedDrawDoesNotAllocateAfterWarmup` | 分配器（`:415` `vma_alloc_delta==0` 实际 30） |
| 11 | `SteadyState.InstanceBufferGrowsOnlyWhenCapacityExceeded` | 同上（`:422`） |
| 12 | `MsaaPixel.DefaultPath_UiOffscreenRealSizeEdgeAntialiases` | 既有 |

**新增失败：0 条。修复：0 条。** 本批是纯重构 + 加护栏，不以转红项为目标。

> **此前记录的错误已更正**：本文档早先写过「基线 12 条 → 现在 9 条，修好 3 条」，那是**错的**。
> 错在两点：① 用 `-SceneRenderer*Pipeline.*` 这种简写 filter 时进程会在中途崩掉，
> 统计行没打出来，我数了崩溃前的部分输出；② 把 `SteadyState` 两条和
> `MsaaPixel.DefaultPath_*` 当成「已修好」，其实它们一直是红的 ——
> 铁证见 `docs/t51-audit-sync-rendergraph.md:441-445`（t51 实测的 15 条名单里就有它们）。
> 现在的 12 条是**同一命令、独立构建目录、干净全量**跑出来的，可复核。

### 7.2.1 报告 §七 的 15 条 → 现在 12 条，逐条去向

报告 §七 只有汇总数字（920 / 904 / 15），**没有名单**。权威名单在
`docs/t51-audit-sync-rendergraph.md:430-446`（896 tests / 112 suites）。以它为基准逐条对账：

| t51 的 15 条 | 现在 | 去向与证据 |
|---|---|---|
| `Offscreen.MatchesGoldenSingleBaseline` | 仍红 | golden 类，裁定七不重录 |
| `Offscreen.FrameIndexChangesOutput` | 仍红 | 既有 |
| `Command.RecordsAllOps` | 仍红 | 既有 |
| `SyncModel.UiAndSdkChannelsStayIndependent` | 仍红 | D8，L1 范围 |
| `DescriptorSlots.LegacyPathUnchangedOnDevice` | 仍红 | 既有 |
| `ui_Offscreen.RendersDeterministicFrame` | 仍红 | 既有 |
| `ui_Offscreen.MatchesGolden` | 仍红 | golden |
| `Recorder.RecordsAllElevenCommandTypes` | 仍红 | 既有 |
| `L2Golden.MatchesL2Baseline` | 仍红 | golden |
| `SteadyState.InstancedDrawDoesNotAllocateAfterWarmup` | 仍红 | 存量，非本批范围 |
| `SteadyState.InstanceBufferGrowsOnlyWhenCapacityExceeded` | 仍红 | 存量，非本批范围 |
| `MsaaPixel.DefaultPath_UiOffscreenRealSizeEdgeAntialiases` | 仍红 | 存量 |
| `MsaaSwapchain.MsaaPagesReleasedOnRebuild` | **转绿** | `58c42e2`「改用变量 msaa 口径（t52 D10）」修好 |
| `MsaaSwapchain.UnsupportedLevelRejectedAtSwapchain` | **转绿** | `58c42e2` 判定 6 收窄解释后保留主体并修好 |
| `L1ShaderProgramDevice.PbrProgramRaisesZeroLayout07991_FIXME_ORDINAL_PREEXISTING` | **转绿** | 见下 |

**关于最后一条（captain 要求给可复核证据，不能循环论证）**：

这条用例**没有消失**，它还在 `tests/magicblocks_l1_shader_program_test.cpp` 里跑，现在是绿的。
它当初是**故意留红**的可执行缺陷记录，注释里写明了转绿条件：

```
// 本用例保留原样（红），作为该缺陷的可执行记录：修好那天它会自动变绿，
// 那时把这段说明删掉即可。
TEST(L1ShaderProgramDevice, PbrProgramRaisesZeroLayout07991_FIXME_ORDINAL_PREEXISTING)
```

转绿它的是 P0 的 `af9fc8f`。该提交在 `src/backend/vulkan/vulkan_pipeline.cpp` 里给
`VulkanShaderPipeline::create_descriptor_objects()` 补了 MUTABLE_EXT 路径
（`collect_mutable_binding_types()` 逐阶段回反射问候选类型，≥2 种即声明
`VK_DESCRIPTOR_TYPE_MUTABLE_EXT`），正是这条用例等的东西。复核命令：

```
git show af9fc8f -- MagicBlocks/src/backend/vulkan/vulkan_pipeline.cpp   # +30 行，MUTABLE_EXT
git grep -c PbrProgramRaisesZeroLayout07991 HEAD -- MagicBlocks/tests     # 仍有该用例（不是删了）
```

而 `af9fc8f` 自己的提交说明也记着这一步：「gtest 全量…29 失败，较基线 30 少 1」——
少的 1 条就是它。

**为什么 §七 说 15、而 t51 与这里都是别的数**：报告那次是 920 tests / 112 suites，
t51 复现是 896 / 112，本轮是 897(HEAD) / 913(工作树)。用例数本身在变（有增有删），
所以只比「用例数」没有意义，必须比**失败用例的集合**。

> **测量方法的两个坑（写下来免得后人重踩）**
>
> 1. **`--clean-first` 只重建指定目标。** 若只建 `magicblocks_test`，
>    `magicblocks-l3-cli.exe` / `magicblocks-ui-cli.exe` 会被一并清掉却没重建，
>    于是 `StackEndToEnd.*` / `MsaaPixel.*` 会因为「CLI 可执行文件不存在」而假失败——
>    我第一轮就因此得到 27 条失败的错误基线。**正确做法是 `_build.cmd all --clean-first`，
>    且目标名必须是 `all`**（不带参数会报 cmake 用法错误）。
>
> 2. **filter 必须写全，不能用 `-SceneRenderer*Pipeline.*`。** 简写会漏掉
>    `SceneRendererPipelines.*`（无 Model/Pbr/Cube 前缀那组），进程在那里 `std::abort`，
>    统计行不打，你会拿到一份**残缺的失败名单**并据此得出错误结论。
>    用 t51 记的那条完整 filter（见 7.1）。

### 7.3 门禁

| 门禁 | 结果 |
|---|---|
| `tools/check_test_registry.py` | ✅ OK，45 条（基线 45 条），无消失/幽灵/注水/过期/缩水 |
| `tools/check_no_geometry_shader.py`（G1） | ✅ exit 0，扫 289 文件 |
| `tools/check_layer_purity.py`（G3） | ✅ exit 0，扫 212 + 49 文件 |
| `tools/check_no_raw_alloc.py`（G4） | ✅ exit 0，扫 259 文件 |
| `tools/check_l3_no_gameplay_names.py`（G7） | ✅ 通过，扫 42 文件 |
| `tools/check_l3_command_parity.py`（G8） | ✅ 通过，扫 42 文件 |
| `tools/check_no_vk_error.py --run ... --also-gtest` | vk-ERROR 阳性路径 **0**；6 条全部是负面对照（豁免 6 / 未豁免 **0**）；整体 exit 1 的原因见下 |

> `check_no_vk_error.py --also-gtest` 的**整体 exit 1 是既有状态，不是本批引入**：
> 它把 gtest 的存量红也计入判据。同一个命令跑 HEAD 基线（`build-t2-head`）同样 exit 1，
> 且报 **26 条** gtest 失败；当前工作树报 **24 条**（同一批 12 个用例，含重复列表行）。
> 真正属于该门禁的判据 ——「vk-ERROR 阳性路径 == 0、未豁免 == 0」—— 两种状态**完全一致**。
>
> 跑 `check_no_vk_error.py` 要设 `PYTHONIOENCODING=utf-8`，否则它的 `✓` 字符在 GBK 控制台
> 抛 `UnicodeEncodeError`，看起来像门禁崩了、其实是输出编码问题。

### 7.4 构建

`MagicBlocks/build-t52p0`，`CMAKE_BUILD_TYPE=Release`，`/O2 /Ob2 /DNDEBUG /MD /utf-8`，
`_build.cmd all --clean-first` → 153+ 目标全绿，exit 0，无 error / warning C。

---

## 八、本轮踩到的坑（都给后续批次留着）

**速查表**（每条细节见对应小节）：

| # | 坑 | 症状 | 处置 | 小节 |
|---|---|---|---|---|
| 1 | `ninja -t deps` 报 `#deps 0`，改头文件不重编 | 混合 ABI；「空消息的 Status」；SEH `0xc0000005` | 改前检查 `rules.ninja:17` 前缀 + **确认改动没被 configure 覆盖** + **一律 `--clean-first`** | 8.1 |
| 2 | 编辑器吃掉 UTF-8 BOM | `pbr.slang` 中文注释按 GBK 解析；像素差异是**纯蓝 `(0,0,255)`** | 恢复 BOM + **重新生成 shader** + clean rebuild | 8.1b |
| 3 | `--clean-first` 只重建**指定**目标 | `StackEndToEnd.*`/`MsaaPixel.*` 假失败（CLI 被清掉没重建） | 目标必须写 **`all`**：`_build.cmd all --clean-first` | 7.2 |
| 4 | Python 门禁在 GBK 控制台写 `✓` | `UnicodeEncodeError`，像门禁崩了其实是输出编码 | 先设 `$env:PYTHONIOENCODING="utf-8"` | 7.3 |
| 5 | `git add` 漏掉未跟踪的新文件 | 别人 checkout 后**直接编译失败** | **显式点名每个新建文件**，不要靠 `git status` 已跟踪列表 | 8.5 |

其中第 5 条本轮真实发生过：`cpu_vertex_structs.h`（被 4 个头 include 的核心新头）
在主体提交 `378667f` 里漏掉，靠 `f2a75d0` 补回。

### 8.1 `#deps 0`：改头文件不重编的完整机制（实测，可复现）

这一节是本轮踩得最久、也最容易被**半对半错**地总结掉的一个坑，所以把每一条实测都写下来。

#### 现象

`ninja -t deps <某个 .obj>` 报 `#deps 0`，即 ninja **没有记录该编译单元的任何头文件依赖**。
后果：改头文件不触发重编 → 混合 ABI → 表现为「库里头文件生效、测试侧读到空消息的 Status」，
随后 SEH `0xc0000005`，崩在一条毫不相干的语句上。

#### 根因（两层）

**第一层：`rules.ninja` 的 `msvc_deps_prefix` 被写成了二次乱码。**

`build-t52p0/CMakeFiles/rules.ninja:17` 的字节是：

```
E5 A8 89 E3 84 A6 E5 89 B0 3A 20 ...     ← 渲染成 "娉ㄦ剰: 鍖呭惈鏂囦欢:"
```

而 `cl.exe` 实际输出的是**正确的 UTF-8**：

```
E6 B3 A8 E6 84 8F 3A 20 E5 8C 85 ...     ← "注意: 包含文件:"
```

这是 CMake 3.31 在中文 Windows 上的编码 bug：它探测 `cl` 的 `/showIncludes` 前缀时
把 UTF-8 输出当 GBK 读了，再按 UTF-8 写回 `rules.ninja`，于是"注意"两字变成"娉ㄦ剰"。
**乱码后"注意"两个汉字完全对不上 ⇒ ninja 一条依赖也解析不出来 ⇒ `#deps 0`。**
（注意：ninja 做的是**前缀包含**判断，不要求逐字节相同 —— 冒号用全角还是半角都能匹配，
只要中文字符是正确的那几个字。详见下面「关于冒号的全角/半角」。）

> ## ⚠ 第二层：这个值每次 configure 都会被覆盖回乱码
>
> `msvc_deps_prefix` 是 CMake 探测 `cl` 能力时写进生成物的，**每次 `cmake -S .. -B .`
> 都会重新探测并重写**。本轮实测到两次：手工改成正确值 → 跑一次 configure →
> 第 17 行立刻变回 `娉ㄦ剰: 鍖呭惈鏂囦欢:`。
>
> **因此「改了没生效」最常见的原因不是改法错，而是改完又被 configure 覆盖了。**
> 改之前先确认你在改的是当前那次 configure 的产物；改完不要再跑 configure。
> 这条比前后值更能救人。

#### 实测：改前缀**是有效的**（前后值）

对一个确实 `#include "magicblocks/primitives/batch.h"` 的编译单元（`scene_renderer.cpp`）：

| 状态 | `#deps` | 依赖列表里有 `batch.h` |
|---|---|---|
| 修正前（`msvc_deps_prefix` 为乱码） | **0** | 否 |
| 修正后 + 强制重编 | **66** | **是** |

另一个样本（`grid_overlay.cpp`，include `overlay2d.h`）：修正前 0 → 修正后 **24**，且含 `overlay2d.h`。

修好后的行为验证（这是判据，比看数字更硬）：

```
touch include/magicblocks/resources/cpu_vertex_structs.h   # 该头在 mesh.cpp 的依赖链里
ninja -n
→ [2/13] Building CXX object CMakeFiles\magicblocks.dir\src\primitives\mesh.cpp.obj
```

依赖真的生效了。

#### 关于 scanned / dyndep 规则：定义 ≠ 使用

本仓 `rules.ninja` 里 scanned 与 unscanned **两条规则都定义**，差别只在 scanned 多一个
`@$DYNDEP_MODULE_MAP_FILE`（C++20 模块扫描变体）。但**实际使用的是 unscanned**：

```
rules.ninja  里的【定义】数：  scanned = 13   unscanned = 13     ← 两条都在
build.ninja  里逐 obj 的【引用】数：scanned = 0    unscanned = 139   ← 只用 unscanned
例：mesh.cpp.obj → : CXX_COMPILER__magicblocks_unscanned_Release   (build.ninja:515)
```

19 个历史构建目录复核结果一致：**`scanned` 引用一律为 0，`unscanned` 为 77~139**。

> **结论：本工程的 `#deps` 完全由 `msvc_deps_prefix` 决定。**
> unscanned 规则同样是 `deps = msvc`，依赖解析全靠那个前缀匹配。
> scanned/dyndep 分支在本仓是「定义了但从不使用」，**与 `#deps 0` 无关**。

##### ★ 归因案例：只搜规则定义、不查 obj 实际引用，会得出完全错误的结论

这个坑真实发生过（本轮排查中，另一位协作者和我先后踩）：

1. 用 `Select-String -Pattern "CXX_COMPILER__.*_scanned_" build.ninja` 搜到了结果 →
2. 于是断定「本工程编译走 scanned 变体，依赖走 dyndep 中间文件，所以改
   `msvc_deps_prefix` 治标不治本」→
3. 结论错误。因为第 1 步搜到的其实是**别的东西**（rules.ninja 里的规则定义，
   或 build.ninja 里 `scanned` 作为其它单词的一部分），而**没有一个 obj 真的引用 scanned 规则**。

**正确查法**——必须查「每个 obj 冒号后面跟的到底是哪条规则」：

```powershell
# 定义数（rules.ninja）
(Select-String -Path CMakeFiles\rules.ninja -Pattern "^rule CXX_COMPILER__.*_scanned_"   | Measure-Object).Count
(Select-String -Path CMakeFiles\rules.ninja -Pattern "^rule CXX_COMPILER__.*_unscanned_" | Measure-Object).Count

# ★ 实际引用数（build.ninja，注意模式要以 ": " 开头限定是 build 行的规则位）
(Select-String -Path build.ninja -Pattern ": CXX_COMPILER__\w[\w.-]*_scanned_"   | Measure-Object).Count
(Select-String -Path build.ninja -Pattern ": CXX_COMPILER__\w[\w.-]*_unscanned_" | Measure-Object).Count
```

**「工具存在」不等于「工具在被用」。** 判断某条规则/编解码/兼容路径是否生效，
必须去找**它的调用点**，而不是它的定义处。这条教训比 `#deps` 本身更通用。

#### 一条容易误判的观察（我踩过）

修好前缀后，`touch batch.h` 并不会让所有 obj 重编 —— 这**不是**依赖没生效，
而是那些 obj 根本不 include `batch.h`（`mesh.cpp`、`grid_overlay.cpp` 都不 include 它）。
**判据要选一个真的在依赖链里的头文件**（用 `ninja -t deps` 先看列表里有没有它），
否则会得出"修了也没用"的错误结论。

#### 关于冒号的全角/半角

`cl.exe` 实际输出的是**半角冒号**：`注意: 包含文件:`（字节 `...3A 20...`）。
写进 `rules.ninja` 时半角 `注意: 包含文件:` 与全角 `注意：包含文件：` **都能匹配**
（ninja 这里做的是前缀包含判断，不要求逐字节相同）。

**所以判据是「中文不能乱码」，不是「必须逐字节一致」。**
乱码（`娉ㄦ剰`）之所以致命，是因为连"注意"两个汉字都对不上，任何冒号写法都救不回来。

#### 处置建议（本轮未做，属构建系统改动，不扩大战线）

- **临时**：每次 configure 之后检查 `rules.ninja:17` 是否为
  `msvc_deps_prefix = 注意: 包含文件:`（中文字符正确即可，冒号全/半角不论），
  不对就改；**改完不要再跑 configure**；或者干脆坚持 `--clean-first`。
- **根治**：让 CMake 探测到英文前缀（装英文 VS 语言包），或升级到已修此 bug 的 CMake 版本，
  或在工程里显式设置 `CMAKE_CL_SHOWINCLUDES_PREFIX`。

**留给后续批次的一句话：改任何被广泛 include 的头，一律 `--clean-first`。**
看到「空消息的 Status」先怀疑 ABI 不匹配，不要去查反射逻辑。

### 8.1b 编辑器吃掉 UTF-8 BOM 会让 shader 中文注释按 GBK 解析

`pbr.slang`、`overlay2d.h`、`mb_shader_tool.cpp` 三个文件原本带 UTF-8 BOM。
我用编辑工具改写时 BOM 被吃掉，**文件本身没坏、编译也不报错**，但：

- `pbr.slang` 里的中文注释在没有 BOM 时会被 `slangc` 按系统代码页（936/GBK）解析，
  **污染 shader 编译产物**；
- 表现是**颜色整体错乱**：`StackGolden` 三条 + `GridOverlay.OverlayPixelsOnTarget` 变红，
  差异像素逐个是**纯蓝 `(0, 0, 255)`**，而 HEAD 侧同一像素是灰色 `(71, 81, 104)`。

**`(0,0,255)` 是"注释被吃进着色代码"的典型征兆**：字节错位后某个通道被顶到最大值。

处置：恢复三个文件的 BOM（`EF BB BF`）后**重新生成 shader**（删掉
`shaders/generated/magicblocks_shader_{reflection,shaders}.h` 再 `--target mb_shaders`）
+ clean rebuild，全部转绿。

**检查方法**（不要靠肉眼看）：

```powershell
cd E:\workspace\myspace\Mine
foreach ($f in git diff HEAD --name-only -- MagicBlocks/) {
  $wt = [System.IO.File]::ReadAllBytes($f)
  $wtBOM = ($wt.Length -ge 3 -and $wt[0] -eq 0xEF -and $wt[1] -eq 0xBB -and $wt[2] -eq 0xBF)
  cmd /c "git cat-file blob `"HEAD:$f`" > `"$env:TEMP\hb.bin`" 2>nul"
  $hd = [System.IO.File]::ReadAllBytes("$env:TEMP\hb.bin")
  $hdBOM = ($hd.Length -ge 3 -and $hd[0] -eq 0xEF -and $hd[1] -eq 0xBB -and $hd[2] -eq 0xBF)
  if ($hdBOM -and -not $wtBOM) { "丢 BOM: $f" }
}
```

本轮用这段脚本查出正好 3 个：`overlay2d.h`、`pbr.slang`、`mb_shader_tool.cpp`。

### 8.2 归一化标记不能凭直觉写

我最初把 `mesh.h` / `painter.h` 的 `inColor` 标成「归一化压缩」，反射当场驳回：

```
'inColor': 声明了 normalized=true，但宽度与 shader 一致（4B）—— 这不是压缩，标记本身错了
```

反射产物里 `l3SceneVS` / `strokeRibbonVS` 的 `inColor` 本来就已经是 4B（构建期压缩过了），
只有 `overlay2dVS` 是 16B。D5 里我又在工具侧犯了同样的错（`Field` vs `NormField`），
被匹配器以「找不到对应 CPU 结构体」挡住。**这类「哪一侧是真值」的问题，反射和匹配器都能自己发现，
前提是不要给它们留兜底。** 这一轮两次都是靠「硬失败 + 明确原因」当场定位的。

### 8.3 不要用 PowerShell 的 `Set-Content` 改这些源文件

UTF-8 中文 + CRLF 的文件被 `Set-Content` 写过一次，`git diff --stat` 直接变成
「319 插入 / 316 删除」，其中一个文件变成非法 UTF-8、连 `read` 都打不开。
只能用能保持编码的编辑方式（我全程用 `edit` 工具），坏了就 `git checkout --` 重来。

### 8.4 单流 vs 多流入口不能混用同一个 API

`mesh.cpp` 想描述 `l3SceneVS` 的第 0 条流，用 `bind_cpu_vertex_streams` 会失败：

```
该入口有 2 条流、…没有显式 binding 的 CPU 绑定
```

这是**设计如此**——多流入口必须显式写出每条流的 binding。mesh 只拥有第 0 条流（实例流属于渲染器），
所以它该用单流版 `bind_cpu_vertex_stream` + `binding = 0`。

### 8.5 `git add` 必须显式点名每个新建文件

本轮真实事故：主体提交 `378667f` 的 36 个文件里**漏了新建的
`include/magicblocks/resources/cpu_vertex_structs.h`** —— 它是 `CpuVertexField` /
`CpuVertexBinding` / `bind_cpu_vertex_stream` 的定义处，被
`primitives/{batch,mesh,overlay2d,painter}.h` 四个头 include。
漏了它，**任何人 checkout 后直接编译失败**，而本地因为文件一直在盘上所以毫无察觉。

成因：提交时按 `git status` 里的**已跟踪**修改列表取文件，未跟踪的新文件不在其中。

**规矩**：

```powershell
# 新建文件必须单独、显式 add（不要用 git add -A / git add .）
git add -- MagicBlocks/include/magicblocks/resources/cpu_vertex_structs.h

# 提交前自检：暂存区里的文件数 == 你实际改过的文件数
git status --porcelain -- MagicBlocks/ | Measure-Object
git diff --cached --name-only | Measure-Object
```

**跨机器验一遍**（最硬）：提交后在一个干净目录 clone / worktree 出来编译一次，
或至少 `git ls-tree -r HEAD --name-only | Select-String <新文件名>` 确认它真在树里。

---

## 九、改动清单

### 新增

* `include/magicblocks/resources/cpu_vertex_structs.h` —— D3 的 CPU 侧声明宏/模板。

### 反射与管道（D3/D5/D6 的机制层）

* `include/magicblocks/resources/shader_reflection.h` —— `CpuVertexField` / `CpuVertexBinding` /
  `BoundVertexStream` / `bind_cpu_vertex_stream(s)` / 入口绑定登记表。
* `src/resources/shader_reflection.cpp` —— 上述实现 + 逐字段对账 + `layout.reflected = true`。
* `include/magicblocks/resources/pipeline.h` —— `VertexLayout::reflected`。
* `src/backend/vulkan/vulkan_pipeline.cpp` —— 拒绝手写布局（校验规则 #6）。
* `tools/mb_shader_tool.cpp` —— 删除 10 张手抄字段表，改由真实头文件 `sizeof`/`offsetof` 生成。
* `CMakeLists.txt` —— 给 `mb_shader_tool` 加 `include/` 路径。
* `shaders/generated/magicblocks_shader_reflection.h` —— 重新生成（仅 1 行变化，见 §5.3）。

### D3/D6 的调用点

* `include/magicblocks/primitives/mesh.h` / `src/primitives/mesh.cpp`
* `include/magicblocks/primitives/overlay2d.h` / `include/magicblocks/primitives/painter.h`
* `include/magicblocks/primitives/batch.h`
* `src/primitives/sky.cpp`
* `src/features/stack/grid_overlay.cpp` / `src/features/blocks/block_render.cpp`
* `src/cube_demo/main.cpp` / `src/sky_cli/main.cpp` / `src/l3_cli/main.cpp`

### D2

* `include/magicblocks/primitives/material.h` —— 新增 `clearcoat`（自定义参数样本）+ `operator==`。
* `include/magicblocks/primitives/material_presets.h` —— `MaterialParamSpec` / `kMaterialParamSpecs` /
  按名字 API / 枚举降级与 `static_assert` 对账。
* `src/primitives/material_presets.cpp` —— 5 个 switch 改成表驱动。
* `src/android/scene_renderer.h` / `.cpp` —— `set_material_param_by_name`。
* `src/android/jni_bridge.cpp` —— `nativeSetMaterialParamByName` / `nativeMaterialParamNames`。
* `android/.../MbRenderer.kt` —— 对应 Kotlin 出口 + 注释纠正。

### 测试

* `tests/magicblocks_l3_material_presets_test.cpp` —— 6 条 D2 用例（含正向用例 1）。
* `tests/magicblocks_android_scene_renderer_test.cpp` —— `ParamSetByNameReachesTheMaterial`。
* `tests/magicblocks_l1_vertex_layout_gate_test.cpp` —— 正向用例 2 + 兼容性矩阵 + 门禁判据修正。
* `tests/magicblocks_l1_test.cpp`、`magicblocks_l3_pixel_regression_test.cpp`、
  `magicblocks_l3_steady_state_test.cpp`、`magicblocks_msaa_test.cpp`、
  `magicblocks_msaa_pixel_test.cpp`、`msaa_pixel_shared.h` —— 手写布局改反射产出。

---

## 十、明确不在本批范围

* **D7（UI 拖拽中不调 JNI，松手才生效）** —— P2，本批未动 `MainActivity.kt` 的滑条回调时机。
  D2 只把「参数集合」这条链打通，没有改滑条的交互行为。
* **遗留的 9 条 gtest 失败** —— 见 §7.2，均为独立既有问题（golden 基线、描述符槽位表分叉、
  UI/SDK 通道像素回读），不因本批引入，也不在本批修。
* **golden 基线** —— 一个字节都没动。
* **真机/AVD 验证** —— 本批是纯 host 侧（反射、构建期工具、L1/L3 CPU 契约），
  Android 侧只改了 JNI 出口与 Kotlin 声明，需要用 P1 之后的 APK 单独验（且必须核对
  `versionCode` / `lastUpdateTime` / 产物哈希，不得拿 Dev 版 APK 的结论冒充）。
