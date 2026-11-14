# MagicBlocks Model / Material / Scene / Light 抽象健壮性审计

审计对象：`E:\workspace\myspace\Mine\MagicBlocks`
审计方式：逐文件实读（下述每条结论均带 `文件:行号`）
审计日期：2026-11-14

---

## 0. 结论速览（先看这 8 行）

1. **四个抽象里只有 `Material` 是"真的"**：`Material` 有值语义 + 稳定句柄（槽位）+ 去重 + 快照；`Model` 是"网格 + 缓冲所有权"的壳、从不参与材质；`Light` **在 C++ 侧完全不存在**（只以 shader 里 `static const` 的形式存在）；`Scene` 被切成 `IWorld`（不可渲染）与 `SceneRenderer::SceneItem`（不可 ECS）两半。
2. **`Material` 职责混装**：PBR 参数值（`StandardParams`）与固定功能状态（`RasterStateL3`）被塞进同一个结构体 `MaterialDesc`，与 `shader_library.h:91-92` 自己写的规则「RasterState **不进** MaterialDesc」直接矛盾。
3. **`batch.h:37` 的哨兵注释不是"一处 TODO"，而是一条三个组件共同违约的断线的具象化**：world 填 0 → 渲染器改写 0 → 合批合并全部 → `pipeline_switches` 恒 0 → 门控指标假绿；并且这条断线**链上的每一个消费者都有独立违约证据**（见 §3.1）。
4. **"Material = Shader 的 DescriptorSet 集合"作为目标形态成立，但作为"Definition"不成立**。正确形态是 **Material = 参数 blob（per-material）+ 纹理引用（per-descriptor-slot）+ pipeline key（固定功能）**；DescriptorSet 是它**烘出来的 GPU 镜像**，不是它本身。
5. **当前"参数走逐实例顶点属性"的路线在本项目的核心诉求（多材质、无纹理）上是正确且更优的**，不需要推翻；需要改的是**补上它打不了的孔**：alpha、AOMap、UV 变换、纹理引用。
6. **零纹理不是"暂未支持"，是结构性的**：`StandardParams` 里没有任何纹理字段（`material.h:44-72`），`IMaterialTable::intern` 无法持有 GPU 资源（纯 CPU 表，`material.h:149`），最终形态 `DrawItem` 只带 `MaterialSlot`（`scene_renderer.h:174`）。在 Material 上挂纹理，**必然**打散合批。
7. **用户验收判据（"Model 绑定 Material 即可更新渲染效果"）在"每个模型一个材质"层面已经能跑通**（`scene_renderer.cpp:1539-1541` 改 slot → `upload_material_instance` 重填实例属性），但它的**单测是假通过**（只断言了材质表，没断言 GPU 数据流，见 §3.3-D）；在中途改 slot 场景下会静默失效（`pbr_instance_dirty_` 未置位）。
8. **最近的一条"会咬人"的坑不是架构，而是一个 3 行修复**：`pbr_pipeline_desc` 里 `desc.depth.depthTest = with_depth`（`scene_renderer.cpp:480`）与 `depthWrite = with_depth && !transparent`（:482）在 `with_depth=false` 时退化成"不测深度也不写深度"，而 preset 的 `.raster`（`:99-130` 里从未被消费）宣称 `depth_test=true`/`depth_write=true`。

---

## 1. 证据基座：四个抽象的真实形态

### 1.1 Material —— 唯一被真正对象化的抽象

| 能力 | 证据 | 结论 |
|---|---|---|
| 值语义 | `material.h:76-91` `MaterialDesc` 全 POD + `operator==` | ✅ |
| 稳定句柄 | `types.h:252-253` `MaterialSlot`；`material.h:119-144` 槽位**永不回收** | ✅ |
| 去重 | `src/primitives/material.cpp:82-93` 哈希 + 全字段比较 | ✅ |
| 管线键 | `material.cpp:44-54` `hash_pipeline_key_material`（**只含 ShaderKey + Raster**） | ✅ 语义正确 |
| 快照/回放 | `material.h:137-140` | ✅ |
| **纹理引用** | `material.h:44-72` 无任何纹理字段；`material.h:149` "纯 CPU 表，不经 GPU" | ❌ 结构性缺失 |
| **继承/覆盖** | 无（只有 16 个扁平预设 `material_presets.h:76-95`） | ❌ 缺失 |
| 职责单一 | `material.h:76-91` 同时含 `params` 与 `raster` | ❌ 混装 |

### 1.2 Model —— 只是"网格 + 缓冲所有权"

- `IMesh`（`mesh.h:92-114`）是不可变几何，头注释明写"不负责材质"（`mesh.h:4-5`）。
- `ILoadedModel`（`model_catalog.h:131-141`）只多出 `name/cpu_data/load()`，**没有材质**。
- 真正的"Model + Material 绑定"发生在 `scene_renderer.h:158-178` 的 `SceneItem{model*, MaterialSlot, Mat4}` —— 那是**渲染器私有结构**，不是 L3 抽象。
- **后果**：`scene_renderer.h:170` `const prim::ILoadedModel* model` 是裸指针，生命周期契约只能靠注释（`scene_renderer.cpp:366-368`）。`load_model` 会整体替换 `model_`（`scene_renderer.cpp:1234-1235`）并 `model_.reset()`（:1243），如果此时 `scene_items_` 还指向旧模型，就是悬垂指针 → 花屏/崩溃。

### 1.3 Light —— **C++ 侧不存在**

- 全仓 grep `Light|DirectionalLight|PointLight` 在 `include/**/*.h` 里**零命中**（只有 `in_flight` 这种误匹配）。
- 光源是 shader 里的编译期常量：
  - `shaders/slang/pbr.slang:117-118` `static float3 pbrSceneFSkLightDir = normalize(float3(0.45, 0.85, 0.30));` / `kLightColor = float3(1.0, 0.96, 0.90);`
  - `shaders/slang/pbr.slang:114-115` `kEnvIntensity = 3.0` / `kDirectIntensity = 1.0` 同样是**写死的**。
  - `shaders/cube.frag:14`、`shaders/l3_scene.frag:25`、`shaders/slang/debug.slang:62`、`shaders/slang/scene.slang:70` —— 共 5 处各自写死一份光方向。
- **后果**：多光源、光源动画、场景级光照配置**在当前架构里不可表达**，而且连"环境光强度"这个用户可见滑条也是死的：`scene_renderer.h:411` 存了 `env_intensity_`，`jni_bridge.cpp:550` 能设，但 `record_pbr_scene` 填的 push constant `misc[3] = exposure_`（`scene_renderer.cpp:2353`），`misc[0..2]` 是相机位置（:2350-2352），`env_intensity_` **从未进过任何 GPU 数据**；而 `pbr.slang:114` 的 `kEnvIntensity` 是常量 3.0。`docs/RENDERER_INTEGRATION_DELIVERY.md:125` 已自认这是"死状态"。

### 1.4 Scene —— 被切成两半，且两半互不相识

| 半 | 能做什么 | 不能做什么 | 证据 |
|---|---|---|---|
| `IWorld`（ECS） | SOA 存储、`TransformComp`/`MeshRefComp`/`MaterialRefComp` | **不能被渲染**（没有消费者） | `world.h:350-510`；`world_render.h:144` |
| `SceneRenderer::SceneItem` | 被渲染 | 没有 ECS：没有父子、没有可见性、没有脏标记 | `scene_renderer.h:158-178` |

- `world.h:467-468` 明写"Material/Mesh **不进 scene**"，`src/primitives/world.cpp:457-458` 同样注释。
- `world.h:557` 有 `LayerComp`，`world.h:559-562` 有 `VisibleComp`，但 `SceneItem` 里一个都没有 —— 渲染器根本不看这些。
- **`SceneItem` 永远是空数组**：全仓 grep `set_scene_items(` 的调用点，`src/android/` 目录下**零调用**（`jni_bridge.cpp` 78 个 JNI 导出里没有任何一个能到达 `set_scene_items`）。渲染器实际走的是 `record_into` 里 `model_` 单值路径（`scene_renderer.cpp:1104-1116`）——当 `pbr_ready()` 为真时**优先走 PBR 分支**（:980-983），而 `scene_items_` 为空 → `build_item_groups()` 返回空（:1265）→ `record_pbr_scene` 在 :2375-2379 直接 `fail("…未绘制任何 PBR 几何")`。
  > 这是**当前可用性最强的 bug**：只要 IBL 就绪（中性环境默认就绪），`load_model` 画出来的东西就消失了，`last_error_` 里留一句"未绘制任何 PBR 几何"。它恰好证明"Scene 抽象没有接线"这件事不是文档问题，是运行期可见的黑洞。

---

## 2. 问题 1：抽象是否足够

### 2.1 "同一模型多个材质实例"

- **能表达，但只在"静态 + 同透明性"前提下**：
  - 同一 `ILoadedModel*` 给多个 `SceneItem` → `build_item_groups`（`scene_renderer.cpp:1263-1299`）按模型指针分组 → 一次 `draw_indexed`，`instance_count = N`，每个 instance 带自己的 `base_color/roughness/metallic`（`scene_renderer.cpp:2151-2179`）。✅
  - **透明性混用就塌**：`const bool scene_transparent = material_cache_.transparent;`（`scene_renderer.cpp:2296`）——**整帧只有一条 PBR 管线**。注释自认（:2290-2295）"当前 SceneItem 没有逐件 transparent 字段…混用时透明材质那几件被当成不透明画（不报错）"。
  - **材质数量上限变相存在**：`build_item_groups` 要求同模型的 item 在 `scene_items_` 里**下标连续**（:1285-1286），否则拆组；拆组本身没问题，但 `kMaxPbrInstances = 256`（`scene_renderer.h:188`）是硬上限。
- **判定**：可以表达"N 个实例各自不同材质"，**不能**表达"N 个实例各自不同管线"。

### 2.2 "材质参数动画"

- **可以做，但实现方式是灾难**：`set_material_param` → `set_material_locked` → `intern(新 desc)` → **新槽位**（`scene_renderer.cpp:1581-1583` → :1535）→ 改写**场景里所有 item** 的槽位（:1539-1541）→ `pbr_instance_dirty_ = true`（:1544）。
- **后果 A**：每次插值都 `intern` 一个新槽位，而槽位**永不回收**（`material.h:116-118`）。60fps 拖 10 秒 = 600 个永久槽位。`material.cpp:108-113` 的 `snapshot()` 每次把这些全拷一遍 → 命令流/回放体积线性膨胀。
- **后果 B**：插值只能改"**当前材质**"，不能改"某个实例的材质"（头注释自认，`scene_renderer.h:342-343`）。
- **后果 C**：`material_cache_.params` 是 UI 回读的唯一来源（`jni_bridge.cpp:518`），但它只是缓存；`scene_renderer.cpp:1578-1580` 的注释承认曾经因为"改错来源"导致"拖滑条画面不动"。
- **判定**：**参数动画不可用**（性能 + 语义双重），而这不是 bug，是"Material 是不可变值 + intern 全集"的直接推论。

### 2.3 "多光源"

- **完全不可表达**。见 §1.3。连单光源的方向都改不了，因为它在 `pbr.slang:117` 里。
- 环境光（IBL）是唯一的"可配置"光照，而且它的强度旋钮也是死的（§1.3）。
- **要支持多光源需要新概念**：`LightSet`（场景级描述符/SSBO）+ `LightComp`（逐光源实体）+ shader 侧循环。当前 `DescriptorSpec`（`shader_reflection.h:206-210`）只认 `COMBINED_IMAGE_SAMPLER` 与 `STORAGE_BUFFER` 两种（:190-193），而 `make_descriptor_slots` **只接受 set=0 + COMBINED_IMAGE_SAMPLER**（:313-318，注释："别的 set / 别的描述符类型不是一个已有能力，硬翻译过去等于假装支持 —— 直接 Unsupported"）→ **光源 SSBO 走不通**。

### 2.4 职责混装清单

| # | 混装 | 证据 | 危害 |
|---|---|---|---|
| M1 | `MaterialDesc` 同时含 PBR 参数与 `RasterStateL3` | `material.h:76-91` | 与 `shader_library.h:91-92` 自定规则冲突；改剔除模式会让材质槽位 / `MaterialKey` / 命令流快照全变 |
| M2 | `MaterialDesc::raster` **在消费侧几乎不被读** | `scene_renderer.cpp:478-484` 手写 `cull=None` / `blend=transparent` / `depthWrite=with_depth && !transparent`；全文件无 `.raster.` 读取 | preset 宣称的 `cull=Back`（`material_presets.cpp:91`）与渲染器实际 `CullMode::None`（`scene_renderer.cpp:484`）**矛盾且无人发现** |
| M3 | `transparent` **三处冗余表达** | `material.h:64`（DrawRequest）/ `material.h:84`（MaterialDesc）/ `shader_library.h:71`（ShaderKey flag） | `material.h:81-83` 自认"不改 ShaderKey"，于是三者可互相矛盾；`scene_renderer.cpp:2296` 只读 `material_cache_.transparent`，与 `MaterialKey` 完全脱钩 |
| M4 | `StandardParams::color_slot` 是死字段 | `material.h:62`；消费侧 `upload_material_instance` 从不读它（:2166-2178） | 预留了一个"不走 descriptor 的纹理替身"，说明作者隐约知道缺纹理，但没接上 |
| M5 | `InstanceAttribs` 同时承载**变换**与**材质** | `batch.h:100-109` | 材质与实例生命周期耦合：改材质必须重传整块实例缓冲（`scene_renderer.cpp:2181-2198`），256 实例 = 28KB/帧 |
| M6 | 管线键有两个不同定义 | `material.cpp:44-54`（不含 shape） vs `shader_library.cpp:45-59`（含 shape） | `IMaterial::pipeline_key()` 与 `IPipeline::hash()` **永远不相等**；`resolve_pipeline_hash`（`scene_renderer.cpp:1432`）返回的是前者，`register_pipeline` 期望的是后者 → 见 §3.1 |

### 2.5 必要概念缺失

| 缺失 | 现状证据 | 后果 |
|---|---|---|
| **纹理引用** | `material.h:44-72` 无字段 | 无法表达 albedo/normal/roughness 贴图（§4） |
| **DescriptorSet 归属** | `descriptor.h:80-103` 的 `DescriptorSlot` 挂在 `PipelineDesc`（`pipeline.h:320-327`） | 描述符是**管线**属性而非**材质**属性 → 同一管线下所有材质被迫共享同一组纹理 |
| **材质继承/覆盖** | `material_presets.h:99-115` 预设是扁平值 | 改"全局粗糙度"要改 16 份；没有 `extends` / `override` |
| **材质实例 vs 定义分离** | `IMaterialTable::intern` 对唯一 desc 建一个不可变 `IMaterial`（`material.cpp:56-72`），无 setter | 参数动画不可能（§2.2） |
| **Alpha 通道** | `pbr.slang:204` `output.outColor = float4(color * input.vColor.a, input.vColor.a);` —— 全通道乘 `vColor.a` | `vColor` 在 `pbr.slang:72` = `v.inColor * i.inBaseColor` → **albedo alpha 被当成不透明度**。磨砂石材设置 `base_color.a=0.5` 会整块半透明；而"透明度"本应由"材质是否透明"决定，不是从一个颜色通道捡来的 |
| **光照抽象** | §1.3 | 多光源不可表达 |

---

## 3. 问题 2：Material == Shader 的 DescriptorSet 集合，成立吗？

### 3.1 先把「哨兵注释」那条断线完整剖开

**注释位置（双份，字面一致）**：
- `include/magicblocks/primitives/batch.h:36-47`：`kUnresolvedPipelineHash = 0`
- `include/magicblocks/primitives/world_render.h:23-35`（世界侧为什么没资格填）
- 消费侧落点：`src/android/scene_renderer.cpp:1410-1453`

**它意味着的断线**：

> `IWorld`（ECS）知道"谁要用什么材质"，但不知道"什么材质对应什么管线"；`SceneRenderer` 知道管线，但从不 `take_dirty()` 也从不 `take()` 任何 `IWorld`。两边之间没有一根线。

**这不是一处缺口，是一条线上每一节都断**：

| 环节 | 应当发生 | 实际 | 证据 |
|---|---|---|---|
| ① world 产出 | `DrawRequest.pipeline_hash = 0` | ✅ 按设计 | `world_render.h:205` |
| ② 渲染器改写 | 遍历请求改成真键 | **从未发生**。`resolve_pipeline_hash` 已写好且被单测覆盖，但没有调用方 | `scene_renderer.cpp:1432`；`tests/magicblocks_android_scene_renderer_test.cpp:1361-1426` 只测函数本身 |
| ③ 合批 | 按真键合并 | 全 0 → `less_key` 第 0 键恒等（`src/primitives/batch.cpp:39`）→ 排序退化到 `material_key` | `batch.cpp:38-44` |
| ④ 指标 | `pipeline_switches ≤ 16` 有意义 | `build()` 只比较 `batches_[k].pipeline_hash != batches_[k-1].pipeline_hash`（`batch.cpp:149-153`）→ **恒 0** | `batch.cpp:147-153` |
| ⑤ 实例数据 | `InstanceAttribs` 按排序后的顺序填世界矩阵 + 材质 | **`write_instances` 只 `memset` 0**（`batch.cpp:202-215`），`DrawRequest` 里没有 `InstanceAttribs` 的出处，被合的实例数据**全部丢失** | `batch.cpp:196-215` |
| ⑥ 单实例 | 单实例也填 model 矩阵 | `if (instance_count > 1) write_instances(); else instance_offset = 0;`（`batch.cpp:133-137`）→ 单实例批次**零实例数据** | 同上 |
| ⑦ 消费 | `IPrimitiveRenderer::record_frame` 拒收 0 | `register_pipeline` 拒绝 0（`src/primitives/primitive_renderer.cpp:37-42`）→ `find_pipeline(0) == nullptr` → `++missing_pipelines`，**继续画别的**，只记 `last_status` | `primitive_renderer.cpp:74-80` |
| ⑧ 生产 | 有人调用 `build_draw_requests` | **全仓零调用点**（`world_render.h:144` 只有定义与测试） | `world_render.h:144-235` |

**具体会导致的错误行为（按严重度）**：

1. **无意义的绿灯**：`BatchStats::pipeline_switches` 恒 0，而它是 §4.1 的门控指标（`batch.h:89`）。拿含哨兵的请求断言这个指标 → 永远通过。这正是注释自己预言的那件事。
2. **静默少画**：真把请求喂进 `record_frame`，所有批次都被判 `missing_pipelines` 而跳过，画面**全空**，错误只藏在 `RenderStats::last_status` 里（`primitive_renderer.cpp:74-80`）。
3. **实例数据全错位**：即便有人补了②，③-⑥ 会让被合并的实例拿到 `memset` 的零矩阵 —— 所有实例缩到原点，这正是注释里"一半物体用单位矩阵画在原点"的同类症状（`world_render.h:78`）。
4. **排序失去意义**：`material_key` 被填成**槽位号**而非 `hash_material_desc`（`world_render.h:131-134` 有意为之），而 `BatchDraw.material_key` 又被 `order_hash` 混进去（`batch.cpp:159`）→ `order_hash` 的语义与 `MaterialKey` 的语义**混为一谈**，回放指纹失去跨进程一致性（槽位号依赖 intern 顺序）。
5. **`LayerComp`/`VisibleComp` 永远不生效**：`build_draw_requests` 的掩码只有三个组件（`world_render.h:148-150`），`visible` 字段恒 `true`（`batch.h:65`）。

### 3.2 两种方案的取舍

| 维度 | 当前：参数走**逐实例顶点属性** | 替代：Material = **DescriptorSet 集合** |
|---|---|---|
| 同 draw 内不同材质 | **0 次额外绑定**，任意多材质一次 instanced draw（`batch.h:100-114`） | 每个材质一次 `vkCmdBindDescriptorSets`；N 材质 = N 段绘制（或 bindless） |
| 移动端硬约束 | 实例流 112B/实例（`batch.h:113-114`），256 实例 = 28KB/帧 | descriptor 数量卡 `maxPerStageDescriptorSamplers`（Mali/Adreno 通常 16） |
| 纹理 | **表达不了** | 天生支持 |
| alpha / AOMap | **表达不了**（112B 已满，加字段要改 stride + 反射表，`batch.h:110-114`） | 免费 |
| blend / depthWrite / cull | **本来就是管线状态**，两种方案都一样要按 pipeline 分组 | 同左 |
| 材质参数动画 | 改一个 float 要重传 28KB（`scene_renderer.h:182-188`） | 可以写到 per-material UBO，`vkCmdUpdateBuffer` 只改 4B |
| 参数更新的粒度和频率 | **逐实例 × 逐帧**（实例缓冲整块重传） | **逐材质 × 变更时**（buffer 常驻显存，无需每帧上传） |
| 描述符生命周期 | 不存在 | 必须解决（§3.3） |
| 回放确定性 | 好（FFI 值在实例缓冲里） | 需要把"材质 → descriptor 内容"也纳入快照 |
| 与反射对齐 | 只需校验实例流的 `offsetof`（**当前流 1 尚未对账**，`scene_renderer.cpp:1317-1318`、:1405-1407） | 需要 `DescriptorSpec` 驱动的自动生成 + 校验 |

**结论**：这是**正交的两个轴**，不是二选一。

- **轴 A（参数值通道）**：逐实例顶点属性 vs per-material UBO。当前选择在"无纹理 + 多材质"场景下是**正确且优于** descriptor 的。
- **轴 B（纹理通道）**：**只能走 descriptor**，没有别的路（`descriptor.h:1-32` 已把这条通路的边界画得很清楚：set=0 单集、每 binding 单资源、不 bindless）。

用户说的"Material 实质就是 Shader 的 DescriptorSet 集合"**在轴 B 上是对的**（纹理必然经由 descriptor set 交给 shader），**在轴 A 上是错的**（参数值不需要 descriptor，逐实例更省）。所以正确的表述是：

> **Material = 参数 blob（轴 A）+ 纹理引用表（轴 B）+ 固定功能状态（管线键）。**
> DescriptorSet 是"纹理引用表"的 GPU 烘制品，不是 Material 的定义。

### 3.3 改成 descriptor 化之后，四个必须回答的问题

#### ① 如何与反射出的 `DescriptorSpec` 对齐校验？

三层，**全部在 CPU 侧 fail-loud**：

1. **source ↔ 反射**：`make_descriptor_slots(EntryKey)`（`shader_reflection.h:313-321`）已能从烘焙表产出 `DescriptorSlot` 列表。但**消费侧没有用它**：`scene_renderer.cpp:464-476` 是手写 7 个槽位，只靠一个 `static_assert(kPbrBindingBrdfLut < kMaxDescriptorSlotsPerSet)`（`scene_renderer.h:82`）兜底。→ **P0-4**：改成 `reflect::make_descriptor_slots({"pbr","pbrSceneFS","fragment"})` + 与手写常量逐项 `==` 比对。
2. **反射 ↔ Material 声明**：新增 `MaterialTextureBinding{ set, binding, kind }`，材质对象声称要绑哪些槽位；校验器比对"材质声明的 ∪ 管线声明的"必须**逐项相等**（缺一个 = 采样器读到垃圾；多一个 = 静默浪费）。
3. **绑定期**：`ICommandList::descriptor_slot_kind(binding, &kind)`（`command.h:177`，实现见 `src/backend/vulkan/vulkan_command.cpp:911-927`）**已经能查**声明种类，但 `scene_renderer.cpp` **一次都没调用**（grep 零命中）。→ 绑定时若 `kind` 与材质里该项的 kind 不符 → 报错，而不是让驱动采样出花屏。

#### ② 如何做材质池化 / 去重？

**保持现有 `IMaterialTable` 的哈希 + 全字段比较（`material.cpp:82-93`），只把纹理引用加进哈希输入**：

- `MaterialKey` 的输入扩展为 `shader + params + raster + transparent + textures[]`，其中 `textures[]` 按 `(set,binding, ResourceId)` 排序后参与哈希（`ResourceId` 是 `u64`，见 `handles.h`）。
- **不引入"材质实例"概念**：保持"一个唯一 desc = 一个槽位"，因为槽位永不回收（`material.h:116-118`）意味着"去重 = 不增长"是最大收益。
- **纹理对象本身也要去重**（同一张 png 被两个材质引用必须同一 `ResourceId`），这是 `TextureCache` 的职责，不属于 Material。

#### ③ 如何避免每帧重建 descriptor set？

这是当前 L1 实现里**最危险的一点**，必须先讲清楚事实：

> **`VkDescriptorSet` 被放在 `VulkanPipeline` 上，每条管线只有 1 个**：`src/backend/vulkan/vulkan_pipeline.h:151-154`（`vk_set_layout()` / `vk_descriptor_pool()` / `vk_descriptor_set()`），池子在 `~VulkanPipeline` 里销毁（`src/backend/vulkan/vulkan_pipeline.cpp:444-474`），写入发生在 `write_sampled_texture`（`vulkan_pipeline.cpp:559-640`，`vkUpdateDescriptorSets` 在 :640）。

也就是说：**描述符集是"管线的一个字段"，不是"材质的资源"**。今天之所以没出事，是因为 PBR 只有 2 条管线（`scene_renderer.cpp:1873-1888`），且每帧把同样的 7 张 IBL 表重新写进同一个 set（`scene_renderer.cpp:2311-2330` → 每个 binding 一次 `write_sampled_texture` + `vkCmdBindDescriptorSets`，见 `src/backend/vulkan/vulkan_command.cpp:876-880`）。

**若照用户设想"每个材质一个 descriptor set"，现状会直接崩**：所有材质共享同一条管线的同一个 set，后写的覆盖先写的。

**正确做法（分三阶段）**：

- **S0（现在就能做，零 backend 改动）**：把描述符集的分配从 `VulkanPipeline` 上**剥出来**，变成按 `(PipelineDesc 的 descriptorSlots 形状)` 共享的池子。L1 已有两把钥匙：`has_descriptor_set()` 与 `vk_descriptor_pool()`，但**没有** reset。→ 需要给 `IPipeline` 补一个 `descriptor_set_layout()` 访问器并把池子交给设备层的 `DescriptorPoolCache`。
- **S1（推荐主路径）**：**材质 → descriptor set 的映射只在 intern 时发生一次**。`IMaterialTable::intern` 命中已有槽位 → 复用已有 set；新 desc → 在主池里 `vkAllocateDescriptorSets` 一次，写入纹理，存进材质表的 `gpu_sets_[slot]`。**帧内只 `vkCmdBindDescriptorSets`，不写**。
- **S2（材质数量大时）**：按 set 内容做 hash 分桶（相同的 `(shape, textures[])` 共享一个 set），这才是真正的"池化"。N 个材质共享 K 张纹理时，set 数 = 纹理组合数而不是材质数。

**每帧的代价**：只有 `vkCmdBindDescriptorSets`（廉价，可视为 pipeline 状态的一部分）。**绝不能**每帧重新 `vkUpdateDescriptorSets` —— 那既是当前代码的做法（`vulkan_command.cpp:876`），也是移动端最典型的开销来源。

#### ④ 与"逐实例"路线如何共存？

**不要替换，而是"补孔"**：

- 保留 `InstanceAttribs` 承载 `model` + `base_color` + `roughness/metallic/emissive`（轴 A）。
- **把 alpha 从 `base_color.a` 里拿出来**，塞进那个**从未被使用的** `_pad[3]`（`batch.h:108`，3 个 float 空着，`sizeof` 112 不变）：`_pad[0] = opacity`、`_pad[1] = tex_uv_scale`、`_pad[2] = flags(AOMap?normalScale?)`。**stride 不变 = 反射表不用重生成 = 现有 golden 不受影响**（这是本报告里性价比最高的一条改动）。
- 材质级纹理（albedo/normal/AO）走 S1 的 descriptor set，按 `MaterialSlot` 分组绘制：`(pipeline, material_set, mesh)` 三键排序。**注意**：这会改变合批粒度 —— 材质数量从"实例数"降到"唯一纹理组合数"，在积木场景（几百个同质感不同颜色的块）里几乎无损失，因为颜色仍在实例属性里。

### 3.4 具体的数据结构草案（C++）

> 以下为**草案**，位于 `include/magicblocks/primitives/material.h` 的改造方向。标 `★破坏性` 的改动必须获批后动手。

```cpp
// ============================================================
// A. 纹理引用（per-material，与 DescriptorSpec 同构）
// ============================================================
namespace magicblocks::primitives {

// 一个材质对某个 (set,binding) 的占用。字段顺序与
// resources::DescriptorSlot 一一对应，便于直接喂给 PipelineDesc。
struct MaterialTextureBinding {
  std::uint32_t set     = 0;
  std::uint32_t binding = 0;
  resources::DescriptorKind kind = resources::DescriptorKind::Texture2D;
  resources::ResourceId texture = 0;   // ITexture::id() / ICubeMap::id()
  resources::ResourceId sampler = 0;   // ISampler::id()（0 = 用默认采样器）
  // 参与哈希；不做比较时不稳，所以**必须**在 hash 前按 (set,binding) 排序。
  bool operator==(const MaterialTextureBinding& o) const {
    return set == o.set && binding == o.binding && kind == o.kind &&
           texture == o.texture && sampler == o.sampler;
  }
};

// ============================================================
// B. MaterialDesc（★破坏性：加字段 + raster 迁出）
// ============================================================
struct StandardParams {
  float base_color[4]   = {1, 1, 1, 1};  // rgb 线性；alpha **不再**是 opacity
  float roughness       = 0.5f;
  float metallic        = 0.0f;
  float emissive        = 0.0f;
  float opacity         = 1.0f;          // ★新：不透明度（与 base_color.a 解耦）
  float uv_scale        = 1.0f;          // ★新：UV 平铺（走实例属性 _pad[1]）
  std::uint32_t color_slot = 0;          // 保留；或直接删（见 P2-3）
  std::uint32_t flags   = 0;             // ★新：kMatFlagHasAlbedo 等位，参与 pipeline 派生
};

// 固定功能状态**迁出** MaterialDesc —— 它是"怎么画"，不是"是什么材质"。
// 命名与 shader_library.h:93-105 的 RasterStateL3 保持一致，合并为唯一来源。
// （若决定保留它，则必须让 SceneRenderer 真的读它，见 §2.4-M2。）

struct MaterialDesc {
  ShaderKey shader{};
  StandardParams params{};
  std::vector<MaterialTextureBinding> textures;   // ★新：按 (set,binding) 升序规范化
  // raster 迁出到 MaterialVariant（见 C）
};

// 哈希输入变更 → MaterialKey 全变。这是**故意**的：不变量是"同一 desc 同 key"，
// 跨版本不承诺（命令流快照里带 version，restore 时按 version 拒绝跨版本快照）。
MaterialKey hash_material_desc(const MaterialDesc& desc);
}
```

```cpp
// ============================================================
// C. MaterialVariant（渲染变体）—— 解决"同 Material 不同固定功能状态"
// ============================================================
struct MaterialVariant {
  RasterStateL3 raster{};        // 来自 preset 或调用方
  bool transparent = false;      // **唯一**透明度真源（不再从 base_color.a 捡）
  resources::PrimitiveType primitive = resources::PrimitiveType::TriangleList;

  // 派生键 = ShaderKey + raster + 本变体 → 管线。
  std::uint64_t pipeline_key() const;
};

// 槽位 → (desc, variant)。variant 不进 MaterialKey（否则玻璃预设永远无法与
// 不透明预设共享参数），但进 pipeline_key（这正是 material.cpp:44-54 的语义）。
```

```cpp
// ============================================================
// D. 渲染器侧的"材质实例"（解决参数动画 + 槽位膨胀）
// ============================================================
// 关键洞察：**不要**为了动画而 intern 新 desc。
// 材质表里存的是"材质定义"，动画改的是"这个实例此刻的参数覆盖"。
struct MaterialInstance {
  MaterialSlot base = kDefaultMaterialSlot;     // 定义（可去重、可回放）
  StandardParams overrides{};                   // 空 = 用 base 的值
  std::uint32_t override_mask = 0;              // 位图：哪些字段被覆盖
  // 应用到实例属性时的合并规则：override_mask 为 0 时直接 memcpy base。
  StandardParams resolve(const StandardParams& base_params) const;
};

// SceneItem 改为：
struct SceneItem {
  const ILoadedModel* model = nullptr;
  MaterialInstance material{};   // ★ 不再是裸 MaterialSlot
  Mat4 world{};
};
```

```cpp
// ============================================================
// E. GPU 侧：材质 → descriptor set 的池化（L1 扩展，★破坏性）
// ============================================================
// 目标：set 分配从 pipeline 上剥出来，按 "descriptor 形状" 共享池。
class IDescriptorPoolCache {
 public:
  // 按一组 descriptorSlots 取一个兼容的池。形状相同 → 同一池（引用计数）。
  virtual Result<DescriptorPoolHandle> acquire(const std::vector<DescriptorSlot>& shape) = 0;
  // 帧间释放：池子只在"形状变化/设备重建"时整体 reset，不进每帧路径。
  virtual void release(DescriptorPoolHandle) = 0;
};

// 材质表扩展（不改 IMaterial 的纯 CPU 语义，另起一个 GPU 侧伴生表）：
class IMaterialGpuBinding {
 public:
  // 仅当材质 desc 变更且槽位未被淘汰时调用。**内部**做 vkUpdateDescriptorSets。
  virtual Status ensure(MaterialSlot slot, const MaterialDesc& desc,
                        const MaterialVariant& variant) = 0;
  // 帧内热路径：只返回已就绪的 set，绝不写。
  virtual bool set_of(MaterialSlot slot) const = 0;
};
```

```cpp
// ============================================================
// F. Light（新增，解决 §1.3）—— 注意 L1 描述符限制，见 §2.3
// ============================================================
// 短期（不碰 descriptor 类型）：光源走 push constant 的 misc 高 4 字节 +
// 一个 96B push 的预算重排，只能表达"1 个方向光"。
// 中期（需要 L1 支持 STORAGE_BUFFER，★破坏性）：光源走 SSBO。
struct LightComp {
  enum class Kind : std::uint32_t { Directional = 0, Point = 1, Spot = 2 };
  Kind kind = Kind::Directional;
  float direction[3] = {0.45f, 0.85f, 0.30f};
  float color[3]    = {1.0f, 0.96f, 0.90f};
  float intensity   = 1.0f;
  float range       = 10.0f;
  float spot_angle  = 0.5f;
};
// 新增 DirtyKind::Light；IWorld 增加一个"光源收集"视图（光源是少数，
// 可以在 begin_frame 里 O(n_lights) 收集进帧内 buffer，无需 SOA 高优化）。
```

### 3.5 从当前结构迁移的步骤

| 步 | 内容 | 破坏面 | 可独立上线 |
|---|---|---|---|
| **M0** | 修 `pbr_pipeline_desc` 的深度状态（`scene_renderer.cpp:480-482`）改为"material 决定" | 仅渲染器私有头 | ✅ |
| **M1** | `InstanceAttribs::_pad[3]` 启用为 `opacity/uv_scale/flags`，**stride 112 不变**；shader 侧改读 `_pad` 而非 `vColor.a` | `batch.h`（不改 layout）+ shader | ✅ |
| **M2** | `MaterialDesc::raster` 要么迁移进 `MaterialVariant`，要么让 renderer 真的读它；二选一并写死 | ★`material.h` | ❌ |
| **M3** | `StandardParams` 加 `opacity/uv_scale/flags`；`MaterialKey` 重算并给快照加 version | ★`material.h` + 所有 golden | ❌ |
| **M4** | `MaterialTextureBinding` + `MaterialDesc::textures`；`hash_material_desc` 覆盖纹理；`validate_material_desc` 校验 (set,binding) 去重与 kind | ★`material.h` | ❌ |
| **M5** | L1：`IDescriptorPoolCache` + `IPipeline` 暴露 set layout；set 分配迁出 `VulkanPipeline` | ★`resources/pipeline.h`、`resources/descriptor.h`、backend | ❌ |
| **M6** | `IMaterialGpuBinding`：intern 时建 set 并写入纹理；热路径只 bind | 新增头 | ✅（在 M5 后） |
| **M7** | `SceneItem` 改用 `MaterialInstance`、支持逐件 `transparent`；`record_pbr_scene` 按 (pipeline, material_set, mesh) 三键分组 | ★`scene_renderer.h` | ❌ |
| **M8** | 打通 `IWorld → build_draw_requests → 改写 pipeline_hash → build()`；顺带补 `write_instances` 的真实数据源 | ★`batch.h`（`DrawRequest` 加 `const InstanceAttribs*`） | ❌ |
| **M9** | `LightComp` + `LightSet`；先支持 1 个方向光，再做 SSBO 多光源 | 新增 | ✅（M0 后） |

---

## 4. 问题 3：ECS 视角的健壮性

### 4.1 `IWorld` 是否持有材质表？

**不持有，而且这是三重的"不持有"**：

1. **接口层**：`IWorld`（`world.h:350-510`）没有任何材质相关方法。`MaterialRefComp` 只存一个 `u32 material`（`world.h:543-547`）。
2. **同步层**：`sync_to_scene` 的注释（`world.h:467-468`）与实现（`src/primitives/world.cpp:457-458`）都明写"Material/Mesh 不进 scene"。`DirtyKind::Material`（`world.h:175`）**被定义但从未被消费** —— 标脏它只会让位图多一位然后被丢掉。
3. **渲染层**：`build_draw_requests` 只把槽位号塞进 `material_key`（`world_render.h:131-134`），`pipeline_hash` 填 0（:205）。

**这条断线导致的具体错误行为**（完整链条见 §3.1，此处只列 ECS 视角）：

- **`DirtyKind::Material` 是假的**：标脏它没有任何效果。若有人（比如积木玩法）指望"改了 `MaterialRefComp` 后标脏 → 渲染器重传实例属性"，结果就是**画面不动，且没有任何报错**。
- **`MaterialRefComp` 改了不会被发现**：`IWorld` 没有"组件变更事件"，`DirtyKind` 必须由调用方手动 `mark_dirty`（`world.h:444`）。而渲染侧的 `pbr_instance_dirty_`（`scene_renderer.h` 成员，:640 附近）是**另一套独立的脏标记**，两者从不互通。
- **两个"材质"真源**：`MaterialRefComp.material`（ECS 里）与 `SceneItem.material`（渲染器里），没有任何代码保证它们一致。
- **`kUnresolvedPipelineHash` 会污染回放**：`order_hash`（`batch.cpp:155-164`）把 0 混进去，含哨兵的批次序列永远得到同一个指纹 —— 回放校验对"管线变了"完全不敏感。

### 4.2 用户验收判据差几步？

判据原文：**「Model 绑定 Material 即可更新渲染效果，不需要 N 次 `set_material_preset` + N 次 draw。」**

**现状评分（按场景细拆）**：

| 场景 | 能否满足 | 证据 |
|---|---|---|
| 单模型，UI 切预设 | ✅ **能**。走 `set_material_preset` → `intern` → 改写全部 item → `pbr_instance_dirty_` → 重填实例缓冲 | `scene_renderer.cpp:1496-1510`、:1539-1544、:2144-2199 |
| 多模型，各带不同材质（一次性给齐） | ✅ 结构上能（`SceneItem` 携带 `MaterialSlot`），**但实际跑不到**：`scene_items_` 永远为空 | `scene_renderer.cpp:1265`、:2375-2379；grep `set_scene_items(` 在 `src/android/` 零调用 |
| 多模型，中途改某一项的材质 | ❌ **静默失效**：`scene_items()` 返回 `const&`（`scene_renderer.h:375`），改 slot 不会置 `pbr_instance_dirty_`（唯一置位点在 :1489 与 :1544）→ `upload_material_instance` 直接 `return true`（:2144）→ GPU 上是旧数据 | `scene_renderer.h:375`、`scene_renderer.cpp:2144`、`tests/magicblocks_android_scene_renderer_test.cpp:1200-1209`（该用例只断言材质表，**未断言实例缓冲**） |
| 同帧透明 + 不透明 | ❌ 整帧一条管线 | `scene_renderer.cpp:2296` |
| 材质参数动画 | ❌ 槽位膨胀 + 全局改写 | §2.2 |
| 换纹理 | ❌ 不可表达 | §1.1 |

**离目标差几步**（按依赖顺序，每步都可独立验收）：

- **第 1 步（bug，半天）**：`scene_items()` 的写访问必须触发 `pbr_instance_dirty_ = true`。最小改法：加 `SceneRenderer::set_item_material(i, slot)`，或把 `scene_items()` 改成返回可写引用并在返回处置脏。**同时把 `tests/.../ChangingItemMaterialSwitchesLookWithoutRedraw` 改成断言 `InstanceAttribs` 里的 `base_color`**（当前它只断言表）。
- **第 2 步（接线，1-2 天）**：让 UI 真的能构造 `scene_items_`。现在没有任何 JNI 入口，`load_model`（`scene_renderer.cpp:1229-1235`）只替换单值 `model_`。**不加这一步，第 1 步修完也看不到效果**。
- **第 3 步（分组，1 天）**：`record_pbr_scene` 按 `(transparent, model)` 分组，而不是按全局 `material_cache_.transparent`（`scene_renderer.cpp:2296-2297`）。透明组后画、不透明组先画。
- **第 4 步（ECS 合流，3-5 天）**：`IWorld` 的 `MeshRefComp + MaterialRefComp + TransformComp` 真正喂给渲染器。必须同时解决 §3.1 的 ⑦（`register_pipeline` 键口径）与 ④（`pipeline_switches`）。
- **第 5 步（纹理 + 描述符，5-8 天）**：M5/M6，材质能带贴图。

**回答"差几步"：结构上差 1 步（第 3 步的分组 + 第 4 步的接线），但**可用的**差距是 2 步（第 1+2 步，否则"能表达"但没有入口）**。

---

## 5. 分优先级改造清单

> 标注格式：**【破坏性】** = 改公开头 / 改 layout / 改哈希 / 改 golden；**【工作量】** = 人日；**【风险】** = 最大失控点。

### P0 —— 必须改（不改就是"能用但会咬人"）

| # | 改动 | 改哪些公开头 | 工作量 | 风险 | 证据 |
|---|---|---|---|---|---|
| **P0-1** | **修 `pbr_pipeline_desc` 深度状态**：`depthTest` 不再恒 `= with_depth`，而是 `with_depth && material.depth_test`；`depthWrite` 用 material 的值。当前 `with_depth=false`（无深度交换链）时退化为"不测不写"，而 preset 宣称两 true | 无（`pbr_pipeline_desc` 是渲染器私有，`scene_renderer.h:143`） | 0.5 | 低。但会改 2 条管线的深度状态 → `SceneRendererPbrPipeline.DepthStateFollowsWithDepthFlag`（tests:815）可能需同步 | `scene_renderer.cpp:480-482` vs `material.cpp`/`material_presets.cpp:95` |
| **P0-2** | **`scene_items()` 可写路径置脏**：任何改 `item.material` 的操作必须 `pbr_instance_dirty_ = true`；并把那个"假通过"的单测改成断言实例缓冲 | `src/android/scene_renderer.h`（内部） 【破坏性：仅 Android 层】 | 0.5 | **低**，但必须补断言，否则是"用注释代替测试" | `scene_renderer.h:375`、`scene_renderer.cpp:2144`、`tests/..._test.cpp:1200-1209` |
| **P0-3** | **打通 `set_scene_items` 的入口**（JNI/壳层），否则 P0-2 修完也无从触发；同时修 `pbr_ready()==true` 但 `scene_items_` 空时的黑洞（当前直接 fail 且不画任何东西） | `jni_bridge.cpp` + Kotlin 【破坏性：JNI 签名】 | 1-2 | 中。需要决定"单值 model_ 路径"与"scene_items 路径"的优先级，两者现在是互斥分支（`scene_renderer.cpp:980-983` vs `:1104-1116`） | `scene_renderer.cpp:2375-2379`、grep `set_scene_items(` 零调用 |
| **P0-4** | **人形 7 个 binding 改为反射驱动**：`pbr_pipeline_desc` 里手写的 `DescriptorSlot` 改为 `reflect::make_descriptor_slots({"pbr","pbrSceneFS","fragment"})` 并与现有常量逐项比对 | 无（仅 cpp）；但若比对失败要决定以谁为准 | 1 | 低-中。反射表当前 `descriptorSlots` 是否完整未见验证 → 可能当场暴露表缺失 | `scene_renderer.cpp:462-476`；`shader_reflection.h:313-321` |
| **P0-5** | **让 `transparent` 只有唯一真源**：`scene_renderer.cpp:2296` 读 `material_cache_.transparent`（UI 当前材质）而非**逐 item 的材质**。改为按 item 的 `MaterialSlot → desc.transparent` 分组 | 内部 【破坏性：绘制顺序变化】 | 1 | 中。透明组必须后画，顺序变化会影响混合结果 | `scene_renderer.cpp:2290-2297`；`material.h:81-84` |
| **P0-6** | **实例流 1（112B）与反射对账**（当前 `check_item_vertex_contract` 只查流 0，注释自认 :1317-1318 / :1405-1407）。补 `StructDecl` for `primitives::InstanceAttribs` + `validate_vertex_layout(spec, 1, decl)` | 无（仅 cpp + tests） | 0.5 | 低。但 `InstanceAttribs` 有 `_pad` 字段而 shader 未声明 → 需按 `padding_bytes` 规则处理（`shader_reflection.h:374-382`） | `scene_renderer.cpp:1317-1318`、:1405-1407 |

### P1 —— 应该改（架构债，不改会持续产生同类 bug）

| # | 改动 | 改哪些公开头 | 工作量 | 风险 |
|---|---|---|---|---|
| **P1-1** | **`MaterialDesc::raster` 归位**：移入 `MaterialVariant`（§3.4-C），或让渲染器真的读它。二者选一，禁止"定义在材质里、实现在渲染器里"的双源 | ★`primitives/material.h`、`primitives/material_presets.h`、`primitives/shader_library.h`（`RasterStateL3` 迁到 material 侧） | 3-4 | **高**。`MaterialDesc::operator==`、`hash_material_desc`、`material_presets` 的 16 个预设、`snapshot/restore`、命令流回放全变；`material_presets.cpp:91-97` 与 `:504-508` 两处派生逻辑要同步 |
| **P1-2** | **alpha 与 albedo 解耦**：启用 `InstanceAttribs::_pad[0]` 为 `opacity`，**stride 保持 112**；shader 改读 `_pad` 而非 `vColor.a`（`pbr.slang:204`） | `primitives/batch.h`（不改 layout，只改语义）+ `shaders/slang/pbr.slang` 【破坏性：像素 golden】 | 1-2 | 中。所有 PBR 截图 golden 需重定基线；`vColor.a` 的其它消费点要查全（`pbr.slang:72`） |
| **P1-3** | **`MaterialTexture` 概念落地**（§3.4-A/B）：`MaterialDesc::textures` + 哈希覆盖 + `validate_material_desc` 校验 (set,binding) 去重/kind | ★`primitives/material.h` | 2-3 | **高**。`MaterialKey` 全变 → `snapshot/restore` 需加 version 拒绝跨版本恢复（`material.h:137-140` 现有语义是"前缀一致即可"，不够） |
| **P1-4** | **L1 描述符集池化**（§3.4-E）：set 从 `VulkanPipeline` 上剥出，改由 `IDescriptorPoolCache` 按形状共享；`IPipeline` 暴露 `descriptor_set_layout()` | ★`resources/pipeline.h`、`resources/descriptor.h`、backend | 5-8 | **高**。`vulkan_pipeline.cpp:444-474` 的析构顺序、`vulkan_command.cpp:876-880` 的同步写入语义、`vulkan_device_frame.cpp:800-847` 的回放都要重审。**现有 5 张 golden 与 821 个用例中的 descriptor 相关项会全动** |
| **P1-5** | **材质 → descriptor set 的绑定表**（§3.4-D/IMaterialGpuBinding）：intern 时建 set，热路径只 bind | 新增头 `primitives/material_gpu.h` | 3-4 | 中。依赖 P1-4；引入"材质表 ↔ GPU 资源生命周期"耦合（材质表现在是纯 CPU，`material.h:149`） |
| **P1-6** | **`MaterialInstance` + 参数动画**：`SceneItem` 改携带 `MaterialInstance{base, overrides, mask}`，动画不再 `intern` 新槽位 | ★`src/android/scene_renderer.h`；`primitives/material.h` 若加 mask 类型 | 3-5 | 中-高。`intern` 命中率下降、去重收益削弱；`kMaxPbrInstances` 的整块重传瓶颈仍在（`scene_renderer.h:182-188`） |
| **P1-7** | **`LightComp` + 单方向光可配**（先不动 descriptor 类型）：把 `pbr.slang:117-118` 的常量搬进 push constant 的 `misc`（现已用 4 个 float：相机 xyz + exposure，需要重排或扩块） | `primitives/world.h`（加组件）、shader | 2-3 | 中。`misc` 已满，要么扩 push 到 128B（移动端上限，`shader_library.h:123`），要么挪 `viewport.zw`（已保留，`scene_renderer.h`/`.cpp:2337-2338` 填 0） |
| **P1-8** | **`IWorld → 渲染器` 接线**（§3.1）：补 `pipeline_hash` 改写 + `write_instances` 真实数据源 + `DrawRequest` 携带 `const InstanceAttribs*` | ★`primitives/batch.h`（`DrawRequest` 加字段）、`primitives/world_render.h` | 5-8 | **高**。`docs/RENDERER_INTEGRATION_DELIVERY.md:124` 记录 captain 已驳回一次，理由是"`instance_index` 会破坏 `build_item_groups` 的'同 model 相邻'假设"。**本条必须先出方案** |

### P2 —— 可以缓缓

| # | 改动 | 说明 | 工作量 |
|---|---|---|---|
| **P2-1** | `StandardParams::emissive` 标量 → `float[3]` | `material.h:48-60` 列了三条拒绝理由，其中①②（哈希迁移、无真实需求）**在 P1-3 做哈希迁移时会自然消解**；③仍成立。等到真需要彩色自发光时再做 | 1-2 |
| **P2-2** | 材质预设继承（`extends` + override 表） | 当前 16 个扁平预设够用（`material_presets.h:76-95`）；只有"全局粗糙度"这类批量编辑需求出现才值得 | 3-4 |
| **P2-3** | 删 `StandardParams::color_slot` | `material.h:62`，消费侧从不读（`scene_renderer.cpp:2166-2178`）。是"纹理替身"的历史遗留；P1-3 之后可以删 | 0.5 |
| **P2-4** | 合并 `material.cpp:44-54` 与 `shader_library.cpp:45-59` 两份管线键 | 口径不同（材料版不含 shape），导致 `IMaterial::pipeline_key()` 与 `IPipeline::hash()` 永不相等。应在 P1-8 时统一 | 1 |
| **P2-5** | 多光源 SSBO | 依赖 L1 支持 `STORAGE_BUFFER` 进 descriptor set（`shader_reflection.h:190-193` 已有类型，但 `make_descriptor_slots` 只放行 COMBINED_IMAGE_SAMPLER，:313-318）→ 需要 L1 裁定 | 8-12 |
| **P2-6** | `ILoadedModel*` 裸指针 → 带 generation 的句柄 | `scene_renderer.h:161-169` 讨论过并**明确放弃**（"造一个等于新开一层资源管理"）。保持现状可以，但必须让 P0-2 的脏标记覆盖"模型被换掉"这条路径 | 3-5 |

---

## 6. 必须先报方案获批才能动手的破坏性改动

以下各项**在动任何一行代码之前必须提交方案并获得批准**。判断标准：改公开头签名/布局、改哈希输入、改命令流快照格式、改 golden 基线、跨层改动。

| # | 改动 | 为什么必须先批 |
|---|---|---|
| **B-1** | **`MaterialDesc` 结构变更**（`raster` 迁出 → `MaterialVariant`；`StandardParams` 加 `opacity/uv_scale/flags`；加 `textures[]`）= P1-1 + P1-3 | 三者共用同一份哈希与快照语义，分开做会做两遍迁移。**`hash_material_desc` 一改，所有 `MaterialKey` 失效**，`snapshot/restore` 前缀一致性检查（`material.h:137-140`）会静默接受"旧快照 + 新语义"——必须同时引入快照 version 拒绝逻辑 |
| **B-2** | **`InstanceAttribs` 语义变更**（`_pad[3]` 启用为 `opacity/uv_scale/flags`）= P1-2 | `sizeof` 不变，但 **shader 与 C++ 的字段语义同时改**，且 `batch.h:110-114` 明写"改这里必须同步改反射里的实例流声明"。当前流 1 **尚未对账**（P0-6），在未对账的结构上改语义 = 双盲 |
| **B-3** | **L1 描述符集池化** = P1-4 | 触及 `VulkanPipeline` 的析构/生命周期（`vulkan_pipeline.cpp:444-474`）、命令录制期的 `vkUpdateDescriptorSets`（`vulkan_command.cpp:876`）、回放期（`vulkan_device_frame.cpp:800-847`）。这是**唯一会动到既有 5 张 golden 与 backend 同步语义**的改动 |
| **B-4** | **`SceneItem` 携带 `MaterialInstance` 而非 `MaterialSlot`** = P1-6 | 改 Android 层公开头 `scene_renderer.h`，JNI 需同步（`jni_bridge.cpp` 的 `nativeMaterialParams` 读的是 `material_cache_`，`:518`） |
| **B-5** | **`IWorld → 渲染器` 接线 + `DrawRequest` 加字段** = P1-8 | `docs/RENDERER_INTEGRATION_DELIVERY.md:124` 记录过 captain 的驳回结论。**重新提案必须正面回答两个驳回理由**：① `instance_index` 与"同 model 相邻"的冲突；② 视锥剔除只测 `translation`、无 bbox 导致边缘物体静默消失（`world_render.h:174-186`）。建议方案：`DrawRequest` 携带 `const InstanceAttribs*`（消除 `instance_index` 的间接），并用 `LocalBoundsComp` 做球体剔除 |
| **B-6** | **push constant 布局调整**（引入光源参数）= P1-7 | `docs/RENDERER_INTEGRATION_DELIVERY.md:125` 记录 captain 指令「先不要动 push constant、等 slang-toolchain」。**该指令仍然有效**，本条须等 slang-toolchain 落地后再提 |

**P0 中的 P0-1 ~ P0-6 不需要预先审批**（全部在 `scene_renderer.cpp/.h` 与 `jni_bridge.cpp` 内部，或只加测试），可以立即施工。唯一的例外是 **P0-3**（新增 JNI 导出）需要确认 Kotlin 侧签名。

---

## 7. 附：本报告推翻/修正的三个前提

1. **"材质参数永远走逐实例、绝不走 descriptor"是过度概括**。`material.h:5-25` 的分配表是正确的，但它回答的是**轴 A**（参数值）。纹理（轴 B）**只能**走 descriptor，这是当前抽象的真实缺口，不是"以后再说"。
2. **"`kUnresolvedPipelineHash` 只是一处待改写的哨兵"不成立**。§3.1 的 8 个环节里有 5 个各自独立违约（②③④⑤⑥⑧），其中 ⑤（`write_instances` 只 `memset` 0）是**数据丢失级**的，与哨兵是否被改写无关。
3. **"Model 绑定 Material 即可更新渲染效果"已有单测覆盖"不成立**。`tests/magicblocks_android_scene_renderer_test.cpp:1164-1209` 的用例只断言了 `table->desc_of(item.material)`，**从未断言 `InstanceAttribs`**；而在同一路径上真实数据流是断的（`pbr_instance_dirty_` 未置位）。这是"注释/测试名代替了断言"的典型。
