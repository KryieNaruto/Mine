# Shader 契约约定（GLSL → Slang 迁移）

本文件记录 Glsl→Slang 迁移过程中**用真实错误换来的**约定。每一条背后都有一次误判，
写下来是为了不再犯。改动本章涉及的行为前，请先读对应小节。

---

## 一、层次：源 → 产物 → 反射，三层不是一回事

```
shaders/*.vert|frag          GLSL 源（人读的唯一入口，但**不是**编译输入）
        ↓  mb_glsl2slang
shaders/slang/*.slang        Slang 源（**真正被编译的东西**，是翻译产物）
        ↓  slangc + 反射
shaders/generated/*.h        SPIR-V 字节 + 反射表（Android 侧直接消费）
```

**「GLSL 源里没有」≠「产物里不该有」。** `.slang` 是翻译产物，允许携带**契约增量**
（历史例子：规则 I 曾经注入的顶点索引 push constant 字段——该方案已被用户否决，见第三节）。

> **踩坑记录（两次，均发生在旧 push constant 方案时期）**：迁移期曾有两次（队长与 l1-reflect 各一次）
> 独立地把「`fullscreen.vert` 的 GLSL 源没有 `push_constant`」直接判成「生成头里的 8 字节是伪造」，
> 要求按 `ParameterCategory` 过滤掉。当时的结论是「那 8 字节是规则 I 显式注入的」。
>
> **这个结论现在已经过时**：规则 I 改走顶点属性后，这类注入增量不复存在。
> 但**方法论仍然成立**——判定「数据是否伪造」必须核到产物层（`spirv-dis` 或编译产物实测），
> 不能只看 GLSL 源，也不能只看反射表（反射表本身就是被测对象）。

---

## 二、矩阵乘法：Slang 的 `mul` 会交换操作数

slangc 在发射 `mul` 时，**把两个操作数对调后再生成 SPIR-V 指令**，且对矩阵/向量/矩阵
三种组合都如此。实测（slangc 2026.13.1，`-O2 -matrix-layout-column-major`）：

```
mul(A, B)  →  OpMatrixTimesMatrix %B %A   =  B·A   （交换）
mul(A, v)  →  OpVectorTimesMatrix %v %A   =  Aᵀ·v  （转置）
mul(v, A)  →  OpMatrixTimesVector %A %v   =  A·v   （正确）
```

因此正确的转换规则**全部需要交换**：

| GLSL | 正确 Slang | 说明 |
|---|---|---|
| `M * v` | `mul(v, M)` | 列向量右乘 |
| `v * M` | `mul(M, v)` | GLSL 是行向量左乘 `vᵀ·M` = 列向量记号的 `Mᵀ·v` |
| `A * B` | `mul(B, A)` | 矩阵×矩阵 |
| `M * s` | 保留 `*` | **逐元素缩放，不能进 `mul`** |

### 验证方法（必须这样验，别只看 ID 顺序）

1. **用 SSBO 读入矩阵**，防止常量折叠把测试值折掉：
   ```slang
   RWStructuredBuffer<float4> gOut;
   cbuffer PC { float4x4 A; float4x4 B; }
   ```
2. 看到 `OpMatrixTimesMatrix %x %y` 后，**顺着 `OpAccessChain` 追 `%x`/`%y` 的成员下标**，
   确定哪个 ID 对应源的哪个表达式——ID 顺序**不**等于数学乘序。
3. 更硬的判据是**数值指纹**：给矩阵填不对称值（`m[i][j] = i*10 + j`），比对结果向量。

> **踩坑记录**：队长曾把 `OpMatrixTimesMatrix %86 %54` 的操作数顺序直接当成数学乘序，
> 得出「`mul(A,B)` = A·B」的错误结论，并据此给出一条错的反向规则。shader-migrator
> 用 SSBO + 追 `OpAccessChain` 推翻。**同一份 SPIR-V 指令，指令种类相同、序列相同，
> 仅操作数互换，数学结果互为转置。**

### 2.1 矩阵布局：标志名 ↔ SPIR-V 装饰字面是**反向**的

上面那组实测的前提写的是「`-O2 -matrix-layout-column-major`」，但**反向标志为什么无效
从来没验证过**。2026-11-14 补验完毕，结论如下（slangc 2026.13.1-1-g84792eb15）。

**关键事实：`-matrix-layout-column-major` 产出的装饰是 `RowMajor`，反之亦然。**
标志名与 SPIR-V 里的装饰字面**方向相反**。实测同一条 `skyFS`（`shaders/slang/sky.slang`）：

| 编译路线 | `OpMemberDecorate ...` 装饰 |
|---|---|
| 工具链 API：`desc.defaultMatrixLayoutMode = SLANG_MATRIX_LAYOUT_COLUMN_MAJOR` | `RowMajor` |
| `slangc -matrix-layout-column-major` | `RowMajor` |
| `slangc -matrix-layout-row-major` | `ColMajor` |
| `slangc`（两个标志都不给，默认） | `RowMajor` |

**所以「`-matrix-layout-row-major` 不生效」是一个观测假象**，成因有两条，都已被实测排除：

1. **默认值本来就等于 `-matrix-layout-column-major` 的结果**（都是 `RowMajor`）。
   于是「不加标志」与「加 column-major 标志」产出完全相同的字节，
   很容易被读成「这标志不起作用」；实际是**该标志恰好等于默认**。
2. `-matrix-layout-row-major` 确实生效，但它把装饰变成 `ColMajor`，
   与出厂产物不一致 → 看起来像「标志没被理会」，其实是「标志生效了、方向和直觉相反」。

两个标志同时给时**后写的赢**（实测 `-matrix-layout-row-major -matrix-layout-column-major`
→ `RowMajor`；反序 → `ColMajor`）。

**两种布局下的算术指令一条都不变。** 以 `cubeVS` 为例，row/col 两份 SPIR-V 的
`Compare-Object` 结果只有两行差异，就是那两条 `OpMemberDecorate`：

```
  OpMemberDecorate %l3SceneVSPushConstants_std430 0 RowMajor   ← 出厂 / column-major 标志
  OpMemberDecorate %l3SceneVSPushConstants_std430 0 ColMajor   ← row-major 标志
```

`OpMatrixTimesVector` 的操作数与顺序完全相同。这是**正确的语义等价**：
矩阵布局只是内存存储约定，`OpMatrixTimesVector` 的定义是「按数学矩阵作用」，
驱动读内存时依装饰解释，所以换布局不换指令。

**判据不要用「装饰叫 Row 还是 Col」，要用「出厂产物能否复现」。** 正确的复现命令是：

```powershell
slangc <src>.slang -target spirv -profile spirv_1_3 -entry <entry> -stage <stage> `
       -O2 -matrix-layout-column-major -fvk-use-entrypoint-name -o out.spv
```

`-fvk-use-entrypoint-name` **不能省**：工具链在 `tools/mb_shader_tool.cpp` 里通过
`CompilerOptionName::VulkanUseEntryPointName` 打开了它。省掉它时 `OpEntryPoint` 的名字是
`"main"`，而产物里是 `l3SceneVS` / `skyFS` 这类真名——这是手工重编与工具链之间
**唯一**的系统性差异，也曾经让人误判「出厂产物是陈旧的」。

### 2.2 出厂产物齐全性（2026-11-14 全量复核，7/7 字节级一致）

上表提到 `-fvk-use-entrypoint-name` 之后，7 个带矩阵的入口**逐一字节级（SHA256）等于**
当前工具链产物：

| 入口 | 出厂大小 | 复现结果 |
|---|---|---|
| `l3SceneVS` | 2740 B | 字节完全一致 |
| `l3SceneTexturedVS` | 3660 B | 字节完全一致 |
| `pbrSceneVS` | 3888 B | 字节完全一致 |
| `pbrSceneFS` | 5076 B | 字节完全一致 |
| `skyFS` | 1148 B | 字节完全一致 |
| `cubeVS` | 1388 B | 字节完全一致 |
| `solidVS` | 868 B | 字节完全一致 |

结论：**`shaders/generated/magicblocks_shaders.h` 不是陈旧产物**，当前工具链能一比一复现。
这条同时钉死了「`scene.slang` 里 `mul(v, M)` 是否需要改成 `mul(M, v)`」——
**不需要改**。列主序下 `mul(v,A) → OpMatrixTimesVector %A %v = A·v`（见本节开头那张表），
源是对的；改源会在下一次重生成后立刻炸。

---

## 三、DrawParameters：Slang 用 `SV_VertexID` 必然发 `DrawParameters`

只要代码用到 `SV_VertexID`/`SV_InstanceID`，slangc 就必然发：

```
OpCapability DrawParameters
OpDecorate %gl_BaseVertex BuiltIn BaseVertex
```
（因为 `gl_BaseVertex = gl_VertexIndex - vertexIndex`，它要还原顶点号就得减你传入的 base vertex；
旧 push constant 方案里这个 `vertexIndex` 来自 push constant，现在来自顶点属性，结论不变）

SwiftShader 报 `UNSUPPORTED: Unsupported capability 4427`，**整帧不渲染**。

### 无解的验证记录（不要重试这些）

以下**全部无效**，均仍含 `DrawParameters`：
`-profile glsl_450`、`-capability spirv_1_3`、`-restrictive-capability-check`、
`-fvk-use-gl-layout`、`-fvk-use-dx-layout`、`-emit-spirv-via-glsl`、`-ignore-capabilities`。

手工删除 `OpCapability DrawParameters`（`spirv-as` 能过）后 `spirv-val` 硬报错：
```
Operand 3 of Decorate requires one of these capabilities: DrawParameters
  (OpDecorate %4 BuiltIn BaseVertex)
```
⇒ capability 与 `BuiltIn BaseVertex` **强绑定**，删了就是非法 SPIR-V。这不是验证器挑剔，是规范。

### 有效解：顶点索引走**顶点属性**（用户 2026-11-14 裁定）

> **本小节取代此前"顶点索引走 push constant"的方案。旧方案已被用户明确否决，
> 裁决全文见同目录 `RULE_I_DECISION.md`，其优先级高于本文件。**

用户裁定：
> 禁用 push constant 参与顶点相关属性，push_constant 只能用于全局着色器的变体等全顶点相同的属性

理由（这条必须理解，否则还会有人想改回去）：push constant 是**一次 draw 一份**的常量块，
表达不了"逐顶点/逐实例"不同的值。塞进去的结果是一次 drawcall 内所有顶点读到同一对索引
⇒ 四顶点塌缩到同一位置、所有实例读同一条数据。唯一"能用"的办法是拆成 `N × 4` 次 draw，
那等于摧毁合批——正是本项目要消灭的东西。

正确写法（顶点属性，`uint` / `R32_UINT`）：
```slang
struct MbVertexIndexAttributes {
    [[vk::location(0)]] uint gl_VertexIndex;
    [[vk::location(1)]] uint gl_InstanceIndex;
};
```

**调用方必须绑定真实递增的载体缓冲**，载体布局见 `RULE_I_DECISION.md`。
两条实测事故记在这里，防止重犯：

- 载体内容恒为 `{0,0}` ⇒ 四顶点全落在 `kCorners[0]` ⇒ 退化三角形 ⇒ **整图空白、校验层零报错**。
- 顶点序号写成 `0,1,2,3,4,5`（而角点表只有 6 项且是两三角形拼合）⇒ 越界读角点表、**不报错**、画面走形。
  正确：4 顶点 strip 用 `0,1,2,3`；6 顶点 list 用 `0,1,2,0,1,2`。

真正用到顶点/实例索引的只有 4 个 vert：`fullscreen` / `l2_scene` / `sky` / `ui_overlay`。
它们**不再**因此产生任何 push constant 增量。

---

## 四、push constant 是**入口级**的，不是管线级

同一管线的 VS 与 FS **各自声明**自己的 push constant 块，尺寸可以不同：

| 入口 | 尺寸 | 来源 |
|---|---|---|
| `sky.vert` | 0B | 无声明（规则 I 已不走 push constant） |
| `sky.frag` | 64B | `inv_proj_rot` |
| `pbr_scene.vert` | 96B | `view_proj`/`viewport`/`misc` |
| `pbr_scene.frag` | 96B | 同名字段（**另一个结构体**） |
| `fullscreen.frag` / `l2_scene.frag` / `ui_overlay.frag` | **0** | 无声明 |

> **上表尺寸以编译产物实测为准，不以反射表为准。** 用户裁定规则 I 改走顶点属性后，
> 凡此前含"规则 I 注入增量"的期望值都要重算；`sky.vert` 的 4B 与 `fullscreen.vert` 的 8B
> 属于旧契约残留，已归零。

⇒ **`check_push_constants(entry, bytes)` 必须带入口名**，否则
`check_push_constants("pbrSceneVS", 96)` 和 `("pbrSceneFS", 96)` 会「因为错误的原因同时通过」。

后端管线布局用的是**单一 range**（`offset=0`、`stageFlags=push_stage_mask_`、`size=push_constant_bytes`），
所以引擎 push 的尺寸必须 ≥ 该管线所有入口的最大值。

> **踩坑记录**：曾一度认为「VS/FS 必须逐字节一致，否则不能一次 push 喂两个 stage」。
> 实测 12 个 `.frag` 里只有 `pbr_scene.frag` 和 `sky.frag` 有 push constant，其余 10 个**零声明**。
> 「VS/FS 相等」既不成立，也没有必要作为规则。

### 4.1 真相来源三份归属（t28，用户 2026-11-16 裁定）

| | 真相来源 | 为什么 |
|---|---|---|
| vertex input（location/format/offset/stride） | **反射** | 有 `Location` 装饰，不靠名字 |
| struct 字段名 / 字段偏移 | **开发者 `set()` 声明** | 名字经不起编译选项；偏移是主观决定 |
| struct 块**总大小** | **反射**（只用于对账） | Offset 装饰的直接推论，不需要名字 |

`set()` 的形状：

```cpp
Shader("xxx.slang")
    ->set("ubo_0_0", /*offset*/ 0,  /*size*/ sizeof(glm::vec3), "a")
    ->set("ubo_0_0", /*offset*/ 12, /*size*/ sizeof(float),      "b");
Shader("xxx.slang")->set("ubo_0_0", sizeof(ubo_0_0));   // 整块
```

反射侧与它的**唯一**交集是 `reflect::check_struct_block_decl()`：
声明的 `total_bytes` 必须等于反射出的块大小，不等就 fail-loud 并报出两个数字。

**为什么必须硬失败**：声明少了 → shader 后半段读到上一帧残留（静默错值）；
多了 → memcpy 越界写坏紧随其后的数据。**两种情况校验层都不报**（它只查 range 越界，不查语义）。

**为什么"算不出块大小"也必须硬失败**：生成器旧实现在算不出时静默 `continue`，
于是 `blocks` 为空 → 走「产物里没有 push 块是合法形态」分支 → 入口报 0B 且零报错。
那时 `set()` 的对账会变成「0 对 0 通过」，整条设计在最关键处失去意义。

### 4.2 `-O2` **不**抹字段名，`-obfuscate` 才抹（实测推翻了一个前提）

用户裁定的**事实依据**是「怕 slang 需要字段反射，就不能用高性能编译模式了，
其会把字段压成 `_0`、`_1`」。实测（slangc 2026.13.1，`-matrix-layout-column-major`，
`spirv_1_3`；原始记录 `MagicBlocks/.probe-tmp/t28/FACTS.txt`）：

| 编译选项 | `OpMemberName`（push 块字段名） | `OpMemberDecorate ... Offset` | `OpName`（vertex input） | `Location` 装饰 |
|---|---|---|---|---|
| `-O0` | 完好 | 在 | 完好 | 在 |
| `-O2` | **完好**（连只读一半成员的结构体也是） | 在 | 完好 | 在 |
| `-O2 -obfuscate` | **全部消失** | **在** | **全部消失** | **在** |

也就是说：**`-O2` 本身不动字段名**，`-obfuscate`（slangc 自述
"Remove all source file information from outputs"，发布形态会开）才抹。
而 `Offset` 装饰与 `Location` 装饰在任何模式下都在。

⇒ 裁决的**方向不变**（甚至更该做），但理由要换成实测能支撑的三条：

1. **名字经不起编译选项，偏移经不起优化器**。`-O2` 已经会把**完全没被读取**的
   push 块整块消掉（实测：产物里一个 `PushConstant` 变量都不剩）。块的存在性
   不该由优化器决定 —— 这是声明式 `set()` 的第一个硬理由。
2. **偏移是开发者的主观决定，不该由产物反推**。`misc` 摆 80 还是 96 是设计选择，
   反射只能告诉你"当前是这样"，说不出"应该这样"。
3. **`-obfuscate` 下字段名真的会消失**（上表已验证）。今天没开不代表明天不开；
   把正确性押在一个"目前恰好没开的选项"上，正是本项目反复吃过的那种亏
   （见第十节：测错了对象的绿灯比红灯危险）。

与此配套：`res::VertexAttribute::name` **保留**（诊断用），但引擎逻辑
**禁止**依赖它 —— 顶点输入的身份是 `location`。这条禁令写在
`include/magicblocks/resources/pipeline.h` 的 `VertexAttribute` 上方。

---

## 五、格式与 stride 来自**显式流契约**，不是纯反射，也不是属性累加

**纯反射**给不出真实 CPU 顶点格式：反射把 `layout(location=2) in vec4 inColor` 报成
`R32G32B32A32_SFLOAT`（16B），而 CPU 实际是 `ubyte4` 归一化（4B）。

**但工具已经在生成侧按显式流契约覆盖了**，并留下注释说明覆盖（`shaders/generated/`）：
```c
{"inColor", 2, 37, 24, 4},  // 反射类型 109/16B，按流约定存为 37/4B
```
`37` = `R8G8B8A8_UNORM`（4B），而不是反射报的 `109`（16B）。

**stride 同样来自流契约，不等于属性累加和**：
```
inPosition@0(12) + inNormal@12(12) + inColor@24(4) + inUv@28(8) = 36
stride = 48                                  ← 差 12 是结构体对齐填充
```
（若按反射的 16B 算 `12+12+16+8 = 48`，数值上凑巧相等，但这是巧合——**不能靠累加**，
因为 padding 的位置和大小由 C++ 结构体布局决定，不由属性列表决定。）

⇒ **消费侧应信任生成头的值，不要自己累加重算。**

`cpu_struct`（C++ 结构体身份）是**语义键**，由 L1 手写表维护——工具只知道 Slang 侧类型名，
不知道 C++ 名字。这是本节唯一仍需手写的部分。

> **本节的修订记录**：原版写「反射无法推断真实 CPU 顶点格式」并称「属性累加得 44」，
> 两处都错：前者描述的是工具加「按流约定覆盖」**之前**的行为，与第六节「格式以生成头
> 为权威」自相矛盾；后者 44 这个数没有任何算法能得到（正确是 36 或 48）。
> 由 l1-reflect 核对产物后发现并指出。教训：**写约定必须对着产物核，不能对着记忆写。**

---

## 六、数值只有一个权威来源

同一事实存在于两处，早晚会飘。约定：

| 数据 | 权威 | 手写表 |
|---|---|---|
| push constant 尺寸 | `shaders/generated/` | **引用 constexpr，不写数字** |
| 顶点 stride / offset / format | `shaders/generated/` | 引用 |
| 描述符 binding / count | `shaders/generated/` | 引用 |
| `cpu_struct` 语义键 | 手写表 | 手写 |
| C++ 结构体声明 | `src/primitives/*.h` | — |

> **踩坑记录**：迁移期反射表曾把 `uPrefiltered[5]`（单 binding + count=5）为了迁就
> `make_descriptor_slots` 的约束**展开成 binding 1..5 写进表**——那是用实现倒推事实，
> 表就不再反映源。后来改回 `count=5`，展开逻辑移到消费者侧。
>
> 最终裁定：PBR 的 `uPrefiltered` 在烘焙表里定成 **5 条 `count=1`**（1..5），
> 因为运行时真实绑定点是 `kPbrBindingPrefilteredBase + i`。这是**规范化，不是反射直出**，
> 必须有注释写明，否则下一轮会有人按「逐字读源」改回去。

---

## 七、变换器改动的验证方式：GLSL 基线差分

CI 必须比对「glslc 产物」与「slang 产物」的矩阵指令序列。glslc 产物是像素回归过的真基线，
不依赖转换器任何假设；而「转换器自己打标记 → 断言标记」的探针与 bug 同构（标记错了探针跟着错）。

差分**不能只比指令种类**（`OpMatrixTimesMatrix %a %b` 与 `%b %a` 种类相同、序列相同，
结果互为转置）。必须能追溯到**操作数来源**，或用数值指纹兜底。

**允许的差异必须白名单化并写明原因**（例：`* 1.0` 的常量折叠差异），
不能是「差一条就放过」——静默的等价性判断迟早会放过真错误。

---

## 八、方法：把「当前成立的断言」用测试钉成「永久成立」

本轮反复出现的错误有同一个病根：**结论看起来对，所以没人去核证据。**

| 错误 | 结论 | 假的部分 |
|---|---|---|
| 队长：`mul(A,B)` = A·B | 「`A * B` 不交换」 | 把 `OpMatrixTimesMatrix %86 %54` 的 ID 顺序当数学乘序 |
| 队长：「属性累加得 44」 | 「stride 不能靠累加」 | **44 这个数凭空写的**（正确是 36 或 48） |
| 队长：生成头的 8B 是伪造 | 「需要 category 过滤」 | 漏掉 `.slang` 是允许契约增量的翻译产物 |
| renderer-integrator：cheap 档「精度略低」 | 「默认 IBL 有精度损失」 | 常量环境下 32² 与 128² **逐字节相同**（实测 `min==max`） |
| renderer-integrator：默认 IBL 代价 7.6s | 「全质量太贵」 | 7.6s 里 6.1s 是 LUT，而 LUT **与环境无关**，只付一次 |
| slang-toolchain：「一个模块只能有一个 push constant 块」 | 「必须合并成 68/80B」 | slangc **允许并存**，各入口只发射自己那个 |

### 处方

**1. 结论必须配可复现的证据，不能配记忆。**
写进文档的每个数字、每条「做不到」，都要能指向一次实际测量或一行源码。
前面「44」的教训：正确的结论 + 假证据，比错结论更糟——后来人会因为证据假而推翻结论。

**2. 把依赖巧合的性质，改成依赖契约的性质。**
如果某个断言**当前**成立是因为「我们碰巧没做那件事」，那它迟早会破。
做法：**加一个测试钉住它**，让破坏它的改动立刻变红。

实例：常量环境的预滤波分辨率不变性，当前成立是因为默认环境是常量。
→ 加测试断言「默认环境六面像素全同」+「prefiltered 所有 mip 上 `min == max`」，
这样注释里那句「等价」将来就不会悄悄变成谎言。

**3. 断言目标，而不是断手段。**
不好：「默认 IBL 灰度取 0.5」
好：「16 个预设中至少 N 个在默认 IBL 下可见差异」+「没有预设过曝」

前者钉住的是实现细节，后者钉住的是我们真正想要的性质。

**4. 分层核查：源 → 产物 → 反射。**
见第一节。判定数据真伪必须核到**产物层**，因为 `.slang` 允许携带契约增量。
两次误判「伪造」都是因为只看了 GLSL 源。

**5. 允许的差异显式白名单化。**
见第七节。静默的等价性判断（「差一条就放过」）迟早放过真错误。

---

## 九、入口名：`pName` 不能有默认值，也不能有兜底

这是本轮**代价最大**的一条：30 个用例 SEGFAULT，而所有症状都像是「渲染坏了」。

### 事故链

```
GLSL 时代：每个 .spv 只有一个入口，叫 "main"
   → 全仓库 46 处构造 ShaderModule 时压根不填入口名
   → 也没人觉得需要填

迁到 Slang 多入口模块：入口变成 pixelRegressionVS / cubeVS / uiOverlayVS
   → ShaderModule::entry_point 的默认值被写成 "main"（注释理由：
     「为了不惊动还没迁移的调用点」）
   → 46 处漏填在**编译期完全无声**
   → 运行期 vkCreateGraphicsPipelines 拿到 pName="main"，而模块里没有这个名字
   → 校验层报 VUID-VkPipelineShaderStageCreateInfo-pName-00707
   → 随后**访问违例崩溃**；关掉校验层时更糟，行为未定义、什么都不报
```

### 两条硬规矩

**1. 入口名一律从反射表反查，不写字面量。**

```cpp
m.entry_point = reflect::entry_point_name_for_symbol("kPixelRegressionVS");
```

`symbol` 同时决定了「取哪段 SPIR-V」，于是字节码与入口名**天然同源**，
不会错配。手写 `m.entry_point = "pixelRegressionVS"` 等于在 46 个地方各抄
一遍反射表——抄错一个字母就是一整条管线建不起来。

**2. 默认值必须是 `nullptr`，兜底分支必须删掉。**

`entry_point = "main"` 这个默认值本身就是缺陷：它把「漏填」这种本该在编译期
或首次运行就炸出来的错误，伪装成「一切正常直到崩溃」。

同理 `si.pName = m.entry_point ? m.entry_point : "main"` 这种兜底也违反 D8：
它让缺入口名的模块**看起来能用**，实际撞的是未定义行为。
正确做法是 `build_graphics` 里直接 `return Status::Invalid(...)`，
把调用点强制暴露出来——fail-loud 会把原本要查几小时的崩溃，变成一条
能看到文件名的错误信息。

### 排查这类问题的判据

症状是 `SEGFAULT` / 访问违例，但**日志里通常已经写了真因**：
`[vk-ERROR][VALIDATION] ... pName "xxx" entry point not found for stage ...`。
看到这个模式，不要去查渲染逻辑、不要去查采样、不要去查材质——
先去核对 `ShaderModule::entry_point` 是否正确。
---

## 十、校验必须有**独立于被测系统**的真值源

> **任何「反射校验反射」「工具校验工具自己」的断言都不构成证据；
> 校验必须引入独立于被测系统的真值源。**

这是本轮最贵的一条，因为它让一整批「11/11 全绿」的测试在事实层面是假的。

### 事故：`ReflectionReconcile.*` 的「全绿」是自证

那一版测试的做法是：从 `shader_reflection`（L1 表）读一套顶点 layout，再从
`magicblocks_shader_reflection.h`（生成头）读另一套，然后断言两者相等。

看起来是「三方对齐」，实际是**两套都由同一个 `mb_shader_tool` 写出**。
于是出 bug 的那一天：

- 工具把 `InstAttr` 的 location 从源级 4 写成产物级 8（slangc 的真实规则，见第十一节），
- 生成头忠实记录了 8，
- L1 表忠实转抄了 8，
- 测试忠实地比较「8 == 8」，**绿**。

被测系统错了，校验用的真值也跟着错——两边是同一个错误的两份副本。
**能证伪它的只有第三份数据：嵌入的 SPIR-V 字节本身。**

### 处方：真值源必须是「不是我们写的」或「不是同一段代码写的」

| 可用的真值源 | 为什么独立 |
|---|---|
| **嵌入的 SPIR-V 字节**（`OpVariable` + `DecorationLocation` + `StorageClass`） | 是 slangc 的产物，不是我们的表 |
| **Vulkan 驱动校验层**（`vkCreateGraphicsPipelines` 的 VUID 警告） | 是驱动按 spec 判的，跟你我怎么想无关 |
| **像素/golden 图像** | 是渲染结果，不经过任何反射代码 |
| glslc 基线产物的指令序列 | 另一条工具链产的，见第七节 |

不可用的「真值源」：同一张表转抄两次、生成头对生成头、转换器打标记再断言标记。
**最后一种与 bug 同构**：标记错了，断言跟着错，而且是每次都错得很一致。

### 这就是 `Entry::words` 存在的原因

生成头的每条 `Entry` 都带 `words` / `word_count`（指向内嵌 SPIR-V 字数组）。
这两个字段**不是给 reconciler 用的便利**，而是为了让「用 SPIR-V 当真值校验反射表」
在结构上**可能**：

```cpp
// 测试侧自带一个最小 SPIR-V 读取器（tests/mb_test_spirv.h），
// 刻意不复用工具里的解析器、常量全部独立重声明。
auto mod = mb_test_spirv::Parse(e.words, e.word_count);
for (auto& a : mb_test_spirv::InputAttributes(mod)) {
    EXPECT_EQ(l1_location_of(a.param, a.field), a.location);   // 表 ← SPIR-V
}
```

若只留反射后的数字，测试就只能「拿表的副本比表」，永远无法发现工具错。

### 两个必须踩到的坑（否则真值源会给你假绿灯）

1. **必须按 `StorageClass == Input(1)` 过滤。** `DecorationLocation` 同时用于
   VS→FS 的 varyings（Output）。不过滤时全模块 location 恰好连成 0..14，
   于是「实例流下界是 4」会被判为成立——**又一次假绿**，而且这次是假绿在真值源上。
2. **测试侧的解析器要独立实现，不能 include 工具的。** 复用解析器等于把
   「解析器对 slangc 规则的理解」也一起复用了；解析器理解错时两边一起错。

### 与第八节的关系

第八节说「把当前成立的断言钉住」；本节说**钉住的时候要看钉子钉在哪**。
钉在被测系统自己身上的钉子，钉得再紧也证明不了任何事。

---

## 十一、`slangc` 会改写顶点 location：唯一权威是 SPIR-V 里的数

### 实测规则（不是「前序字段个数 + 参数内序号」）

本轮有三个人先后给出过三种说法，最后用三次独立测量才定下来：

| 模块 | 源级声明 | 产物 location | 说明 |
|---|---|---|---|
| `vsSingle(MeshVert v)`（声明 0,1） | 0,1 | **0,1** | 忠实 |
| `vsDouble(MeshVert v` (0..1)`, InstAttr i` (声明 4)) | 4 | **6** | 2 + 4 |
| `vsDoubleHigh(MeshVert v` (0..1)`, InstAttr5 i` (声明 9)) | 9 | **11** | 2 + 9 |

规则是「**累积基址偏移 + 源级声明值**」。注意第三行：源级写 9 就得出 11，
源级写 4 就得出 6——**漂移量随声明值变化，没有固定补偿量可减**。

因此任何「减去前序字段数」「按参数重编号」的补偿写法都是错的；
唯一的正确做法是**以 SPIR-V 为准，源级值只当交叉检查**。

### 受害入口与正确状态

`l3SceneVS` / `l3SceneTexturedVS` / `pbrSceneVS`：`InstAttr i` 源级声明 4..10，
产物 **8..14**，location 4..7 **合法为空**。

单参数模块（sky / overlay / screen / debug）产物仍忠实，但那只是**巧合**——
工具对全部入口一视同仁地做核对，不做「这个看起来没问题就跳过」。

### 这直接推翻了「location 不允许跳号」

旧不变量「顶点属性 location 必须从 0 连续」在**单流**时代成立，多流后是伪的。
正确的不变量是两条：

1. **同一 binding（同一顶点流）内** location 必须连续；
2. **不同 binding 之间**密度不做要求（4..7 空着是对的）。

这条错误不变量有三个副本，全部已改：`magicblocks_l1_shader_reflection_test.cpp`、
`vulkan_pipeline.cpp`（`create_passes` 里那条「缺 location=4」）、
`pipeline.h` 的公开注释。**改一处不够，因为副本就是在这种地方繁殖的**：
一条不变量被写进产品代码的校验里，它就从「测试的期望」升级成「运行时的拒绝」。

### 驱动是这次最硬的证据

```
vkCreateGraphicsPipelines(): pCreateInfos[0].pVertexInputState
  Vertex attribute at location 4 not consumed by vertex shader
```

（location 5..10 各重复一次）。这句一直躺在 ctest 的 stderr 里，
只是没人往那看——**「几何炸开」的真因不是矩阵、不是 stride、是绑定压根没对上**。

---

## 十二、`#deps 0`：改了 header 之后跑出的数字一律无效，除非先清 obj

本仓库的 ninja **关闭了依赖扫描**（`#deps 0`），`.cpp` 不会因为 `#include` 的 header
变了而重编。于是「我改了 header，重编，测试全绿」可以是**完全假的一次测量**。

一天之内三个人撞了三次，症状各不相同：

| 人 | 做了什么 | 看到的假象 |
|---|---|---|
| 队长 | 改生成头 | 数字忽高忽低，两次基线互相矛盾，最后撤回 |
| slang-toolchain | 改 `shader_reflection_table.h` | `ReflectionReconcile.*` 报 11/11 全绿，实际该文件引用的 `kEntries` 早已删除（强制重编即 `error C2039`） |
| renderer-integrator | 改公共头 | 同样的「绿得莫名其妙」 |

### 判据不是「obj 比 cpp 新」，而是 **header 时间戳**

`obj` 永远比 `cpp` 新（因为 cpp 没改）。唯一可靠的判据是：
**你动过的每一个 header 的时间戳，都要比该 obj 新**——而由于 `#deps 0`，
只有「删掉 obj」能保证这一点。所以：

> **动了 header 之后，删光该目标的全部 `.obj`（或整个 build 目录）再重编，
> 否则不要把测试数字写进任何汇报、任何文档、任何结论。**

```powershell
# 唯一可信的测量姿势
Get-ChildItem -Recurse MagicBlocks\build-slang -Filter *.obj | Remove-Item -Force
cmd /c "call vcvars64.bat >nul 2>&1 && cmake --build MagicBlocks\build-slang"
```

### 附带一条：被撤回的基线不能复用

本轮两次「基线」互相矛盾，根因都是对着陈旧二进制测的。
所以**基线只能由一次清干净后的重编产生**，且要写明是清干净之后的数。
看到「34 failed / 823」「28 failed / 823」这类数字而没有清理记录时，一律当不存在。

---

## 十三、红了先问「断言对不对」，再问「产品对不对」

第十一节的错误不变量是我自己写的测试里的一条。清干净重编后它红了：

```
scene::l3SceneVS 流[1] 从 location 8 开始，但按紧凑排布应当从 4 开始
```

两条路可选：把 8 改回 4（让测试绿），或者删掉这条断言（承认它是错的法律）。
我选后者，因为「要求 4」等于**让测试去立法规定 slangc 的行为**——
而 slangc 的行为是既定事实，测试没资格规定它。

> **测试红了，有三种可能，不是一个：**
> 1. 产品错了（最常见）；
> 2. 测试错了（本条）；
> 3. 产品与测试都按旧契约写，而契约本身被推翻了（第十一节）。
>
> 把 3 当 1 处理，就会去改产品来迎合旧契约；
> 把 1 当 2 处理，就会删掉一条真断言。**两种都必须在注释里留下反向标定**：
> 为什么这条不能断言、为什么那条第 4 项不能放宽。

**「让测试变绿」和「让测试变对」是两个目标，冲突时选后者。**
绿色只说明「当前代码与当前断言一致」，它不说明代码对，也不说明断言对；
只有第十节的独立真值源能回答「对」。