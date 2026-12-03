# 渲染器集成层交付说明（t4 / t8）

> 目的：把「哪些改动属于渲染器集成、各自落在哪个文件、验证到什么程度」写实，
> 便于 review 时逐条对照，而不是看"实现完成"这类自述。
>
> 写作纪律：**只记我实际改的**。别人并行完成的部分单列在
> 「非本人交付」一节，避免把他人成果算作自己的。

---

## 一、两个抽象断线问题（用户原始诉求）

| # | 症状（用户可见） | 根因 | 是否已修 |
|---|---|---|---|
| 1 | 点预设模型时「立方体炸成几根尖刺」，Vulkan 零报错 | 内置立方体顶点 36B（pos3+nrm3+col3），PBR 管线按 48B 步长解析 → 从第 2 个顶点起字段全错位 | **已修**（单一 48B 路径 + 反射校验） |
| 2 | 换材质画面没反应 | 渲染器用 `model_` / `material_` 两个平行单值成员，语义是「整个屏幕一种材质」，表达不了「A 用红、B 用蓝」 | **已修**（`SceneItem` = 几何 + 材质 + 变换） |

---

## 二、改动归属：按"改了什么"分类，落到具体文件

### A. 两条新管线接入 `SceneItem`（顶点布局 / 管线描述）

| 改动 | 文件 | 说明 |
|---|---|---|
| 内置立方体改为 48B `prim::Vertex`，删除 36B `Vertex` 路径 | `src/android/scene_renderer.h`（`Vertex` 注释改为"不是顶点流格式"）<br>`src/android/scene_renderer.cpp`（`build_cube_prim_vertices`） | 消灭 36B/48B 交叉的温床。**这是问题 1 的正解**，此前"另造一份 48B 缓冲"是绕法，已删。 |
| 立方体包成 `ILoadedModel`（`ProceduralModel` 适配器 + `wrap_mesh_as_loaded_model`） | `src/android/scene_renderer.cpp`（匿名 namespace） | 让 cube 与预设 OBJ 走**同一条类型路径**，消除 `if (cube)` 分支。 |
| `cube_pipeline_desc` / `model_pipeline_desc` 统一为 48B + `offsetof` + 4 属性 | `src/android/scene_renderer.cpp` | 原本两者步长不同，是问题 1 的直接来源。现在两条 desc 的 `vertexLayout` **逐字段相同**（测试 `CubeAndModelShareIdenticalVertexLayout` 钉住）。 |
| 顶点流契约校验（`ShaderKey → 反射入口 → validate_vertex_layout`） | `src/android/scene_renderer.cpp`（`check_item_vertex_contract`） | 见第三节。 |

### B. material 联动（问题 2）

| 改动 | 文件 | 说明 |
|---|---|---|
| 新增 `SceneItem{model, material, world}` | `src/android/scene_renderer.h` | 一个 item = "这个模型用这个材质画在这里"。删除 `material_` 单值成员。 |
| `set_scene_items()` / `scene_items()` | 同上 | 全量校验通过才落值，不做"半个场景"。 |
| `set_material_table()` / `material_table()` | 同上 | 借用不持有；必须先设表，否则槽位无从校验。 |
| `upload_material_instance` 逐 item 从材质表取参数 | `src/android/scene_renderer.cpp` | 每 item 一条 `InstanceAttribs`(112B)，一帧整块上传。材质参数**不进** push constant（移动端 128B 硬上限，view_proj 已占 64B）。 |
| `record_pbr_scene` 按模型分组、每组一次实例化 draw | 同上（`build_item_groups`） | 同一模型的 N 个 item → 一次 `bind_vertex_buffer` + 一次 `draw_indexed`，`first_instance` 切片。**换材质只改 `item.material`，不需要 `set_material_preset` + 重画**。 |
| `set_material_locked` 走 `intern` 并改写所有 item 的槽位 | 同上 | 唯一 `intern` 调用点；**绝不在每帧路径里 intern**（槽位不回收，每帧 intern 会撑爆表且槽位号不可复现）。 |

### C. `pipeline_hash` 改写这一跳（t8 的唯一净增量）

| 改动 | 文件 | 说明 |
|---|---|---|
| `resolve_pipeline_hash(MaterialSlot, std::string*)` | `src/android/scene_renderer.h` / `.cpp` | `world_render.h:131-137` 声称"合批前必须由渲染器改写"、**全仓库无人做**的那一步。权威取 `IMaterial::pipeline_key()`。 |

**为什么必须钉死"参数变化不改变管线键"**：该键只含 `ShaderKey + RasterState`，**不含**基色/粗糙度/金属度。16 个预设里 15 个不透明 + 1 个玻璃 → 只落进 **2 个**管线键。若误用 `hash_material_desc`（含参数值），每种颜色都变成一次管线切换：画面完全正常，只是批次数与 `pipeline_switches` 一起暴涨 —— 纯性能退化，肉眼永远发现不了。

### D. 测试

| 测试 | 接口 | 钉住什么 |
|---|---|---|
| `SceneRendererCubePipeline.CubeLayoutIsFortyEightBytePrimVertex` | 语句级 | 立方体布局 = 48B + 4 属性 + `offsetof` |
| `SceneRendererModelPipeline.CubeAndModelShareIdenticalVertexLayout` | 语句级 | cube 与 model 布局**逐字段相同**（语义反转：旧断言要求"必须不同"） |
| `SceneRendererPbrPipeline.InstanceStreamStartsAtLocation4NotShifted` | 语句级 | 实例流**绝对起点 = 4**（详见第四节） |
| `SceneRendererSceneItem.ItemsCarryIndependentModelAndMaterial` | 设备（软件光栅，历史环境） | 2 模型 / 2 材质各自绑定不串台 |
| `SceneRendererSceneItem.InstanceAttribsCarryEachItemsOwnMaterial` | 设备 | 逐 item 断言**各自期望值**（红/蓝、粗糙度、金属度），不是"两者不同" |
| `SceneRendererSceneItem.ChangingItemMaterialSwitchesLookWithoutRedraw` | 设备 | 改槽位即可换观感，不需要重建场景 |
| `SceneRendererSceneItem.InvalidInputsFailWithLocatableMessages` | 设备 | 4 类非法输入各自报出**可定位**信息 |
| `SceneRendererSceneItem.MaterialSlotResolvesToVariantLevelPipelineKey` | 纯 | `pipeline_hash` 非哨兵值、参数无关、透明/不透明不同键、非法输入 fail-loud |
| `SceneRendererSceneItem.EmptySceneIsValid` | 纯 | 空场景合法（不是错误态） |

### E. 无天空盒默认 IBL（全黑）

| 改动 | 文件 | 说明 |
|---|---|---|
| `create_neutral_ibl()` | `src/android/scene_renderer.cpp` | 没选天空盒时给一个**全黑** IBL：环境项整项为 0，只剩方向光。**不**走天空盒 pass（`SkyPass::prepare` 拒绝空 cube）。 |
| 启动自动选默认天空盒 | `MainActivity.kt` / `EngineSurfaceView.kt` | 扫描完天空盒列表后自动加载一个（`qwantani*` 优先）；引擎尚未就绪时入队，`ensureEngine()` 补应用。正常启动不会停在无天空盒状态。 |
| `status_text()` 标 `ibl=neutral` | `src/android/scene_renderer.cpp` | 让人一眼知道当前环境光不是所选天空盒。 |

> **决策说明**（用户提的「要么内置默认 IBL，要么 UI 提示」二选一）：**两者都做**。
> 理由：`pbr_ready()` 在 IBL 未就绪时返回 false，画面会静默退到非 PBR 的 `cube.frag` 分支，
> 于是"换材质没反应"——这比"材质坏了"更难查，因为没有任何报错。
> 默认 IBL 让 PBR 通路**永远可用**，同时 `status_text()` 标 `ibl=neutral`。
> 默认 IBL 的颜色必须是**黑**：常量辐照度 × `env_intensity`（默认 3.0）会把
> 白漆材质压成无渐变的纯白剪影；黑 IBL 让模型保持方向光下的明暗与形状。
> 产品形态由"启动默认带天空盒"保证，黑 IBL 只是加载前 / 用户显式关闭时的回退。
> 只做 UI 提示不解决问题：用户仍会看到材质无变化，只是多了一行字。

---

## 三、顶点流契约校验：现在真正查了什么

链路：`MaterialDesc → ShaderKey(name_hash 比对) → 模块+入口 → EntryKey → find_vertex_input → validate_vertex_layout(StructDecl{offsetof})`

- `ShaderKey` 只有 `name_hash`、**反推不出名字**，所以按已知模板名逐个哈希比对；比不出来就**拒绝**，绝不猜默认模板（猜错 = 拿 A 的契约给 B 放行）。
- `StructDecl` 用 `offsetof` 写死，与**反射表**对账，两边独立来源才能互相纠错。
- **覆盖范围**：流 0（逐顶点 48B）已对账；流 1（逐实例 112B）**尚未**对账，代码注释里明确写明，不假装全查过。

---

## 四、教训：相对匹配抓不到"整体平移"

`reflect::validate_vertex_layout` 是**相对**匹配：用流内最小 location 作 `location_base`，只校验"第 i 个字段 ↔ 第 i 个属性"和流内连续。于是：

> 实例流整体从 4 平移到 8 时，相对关系完全不变 → 校验一路绿灯。

2026-11-14 的真故障正是这一类：Slang 在多参数 vertex entry point 下**无视 `[[vk::location]]`**，按参数顺序重排，`l3SceneVS` 的实例流实际在 8..14，而引擎按 4..10 填 → 空图、零报错。

**因此新增了绝对位置断言**（`InstanceStreamStartsAtLocation4NotShifted`）：逐顶点流起点必须 = 0，逐实例流起点必须 = 逐顶点流属性个数（= 4）。这类"整体平移"只能靠绝对量级钉死。

---

## 五、验证状态（截至 2026-11-14）

| 项 | 结果 |
|---|---|
| 全量 bare ninja | `BUILD_EXIT=0` |
| `ctest -R SceneRenderer` | **32/32 全绿** |
| 全量 ctest | 821 用例，49 失败 —— **渲染器验收面零失败**；失败集中在 Sky / Stack* / MsaaPixel / Golden / CLI |

> ⚠ 上表数字在 captain 说明「Slang location 错位 bug 未修完」之前采集。该 bug 位于
> `l3SceneVS`（Stack/Blocks 路径），**不影响 PBR 路径**（本轮新增的
> `InstanceStreamStartsAtLocation4NotShifted` 实测 PBR 实例流在 4..10 正确）。
> location 修完后需复测 Stack/Blocks。

---

---

## 六、未做 / 明确排除

| 项 | 原因 |
|---|---|
| 渲染器消费 `IWorld` / `build_draw_requests()` | captain 已驳回，结论不变：`instance_index` 会破坏 `build_item_groups()` 的"同 model 相邻"假设；`build_draw_requests()` 的视锥裁剪只测 `TransformComp::translation`、**无 bbox**，交互式 UI 里拖到边缘会**静默消失**。留到 RenderGraph 一起做。 |
| `env_intensity_` 死状态接通 | **2026-11-14 已接通**（见下方注）。原记录：需改 push constant 布局，与 captain「先不要动 push constant」冲突，按指令不碰。 |
| `vColor` alpha 劫持 | shader 侧改动，归 shader-migrator / slang-toolchain。 |
| AVD 像素级验证 | `record_into` 私有、`init()` 需真 GPU，宿主机只能验数据链与管线描述层。 |

> **注（2026-11-14，shader 侧接通 `env_intensity_`）**
>
> 上一行那个"按指令不碰"的前提已经解除：用户裁定规则 I 不再走 push constant 之后，
> `skyVS` / `fullscreenVS` / `l2SceneVS` 的注入增量归零，push constant 腾出了空间。
>
> `PbrPushConstants` **96B → 112B**，新增 `float lighting[4]` @96：
> `x` = 环境光强度，`y` = 方向光强度，`zw` 预留。
>
> - `misc` 的 4 个分量早已占满（xyz 相机位置 + w 曝光），塞不进去；
>   硬塞会覆盖相机位置或曝光，症状是"整片过曝/全黑"。
> - 默认值从 `1.0` 改成 `3.0`，与迁移前 shader 里的 `const float kEnvIntensity = 3.0`
>   对齐 —— 否则接通瞬间画面会暗掉三分之二。
> - **128 字节是 Vulkan 规范保证的下限，现在只剩 16 字节余量**，再加第五个 vec4
>   就必须换方案（UBO / specialization constant）。
>
> 验证方式不是"改了并编译通过"（那恰好是假 API 的特征），而是从产物里取证：
> `kPbrSceneFS` 的 SPIR-V 中存在两处 `OpAccessChain %pbrSceneFSpc %int_3` 且
> 都被 `OpLoad` 并流进算术指令（`RESULT=READ`）；改动前的产物同样检查是
> `RESULT=NOT_READ` —— 这个判据有判别力，不是走过场。

---

## 七、非本人交付（避免误算）

以下与本次两个问题相关，但**不是**我改的，记在这里只为让时间线可读：

- 天空盒管线 `depthTest` 跟随 `shape.has_depth`（`swapchain_has_depth_` 真值探针）
- Slang 6 模块迁移、24 入口反射表、`slangc` 构建链路（t1，slang-toolchain）
- L1 反射层 `find_descriptor_slot_in_set`、`DescriptorSlot::set` 字段（l1-reflect）
- 内置立方体的面标签顶点色语义（`cube.frag` 每面一饱和色；PBR 通路不得当 albedo 用）
