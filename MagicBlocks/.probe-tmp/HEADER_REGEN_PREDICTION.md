# 生成头重生成 —— 影响预测清单（解析法，未跑 GPU）

作者：renderer-integrator　｜　用途：给 captain 交叉验证重生成结果

## 0. 先作废我自己的一条错误证据
我此前说「Slang 产物多出 `OpTranspose` ×3，GLSL 没有」。
用我自己的解析脚本复核**全部 24 个入口**时，`RowMajor/ColMajor` 计数**全部为 0**，
包括必然含矩阵的 `kPbrSceneVS`/`kSkyVS`/`kCubeVS` —— 说明我的 OpMemberDecorate
解码方式不可靠（取值位置/操作数顺序假设错了），**这条静态证据不成立，已作废**。
我自己再去解析生成头的矩阵装饰同样不可信，所以下面**不再给任何 SPIR-V 级推断**，
只给「基于运行时可复现事实 + 解析几何」的预测。

## 1. 已被运行时钉死的事实（我的受控实验）

手工搭管线（自建顶点/索引/实例缓冲，绕开 stack_render 与反射表），只让 shader 变：

| 喂给 `l3SceneVS` 的数据 | 前景像素 | 包围盒 |
|---|---|---|
| ① 按设计喂（平移在列主序 `model[12..14]`） | **6 px** | x[65,67] y[75,78] |
| ② 平移清零 | **0 px** | 空 |
| ③ 平移挪到 w 列 `model[3],model[7],model[11]` | **1238 px** | x[0,59] y[0,67] |

结论：**出厂 SPIR-V 把传入矩阵当行主序消费**（等价于对列主序矩阵做了一次转置），
平移项落到 `w` 被丢弃 → 所有实例塌到原点。
源 `scene.slang` 的 `mul(v, M)` 在 ColMajor 下等价 `M·v`，是**正确**的 —— captain 判断一致。

## 2. 哪些入口共享同一风险面

`mul(vec4, matrix)` 这一写法出现在这些源里：

| 入口 | 文件:行 | 与 l3SceneVS 同一写法 |
|---|---|---|
| `l3SceneVS` | `scene.slang:61,63,69` | 是（已运行时证实受影响） |
| `l3SceneTexturedVS` | `scene.slang:156,159,165` | 是 |
| `pbrSceneVS` | `pbr.slang:81,96` | 是（`float4 world = mul(float4(v.inPosition,1.0), model);` + `mul(world, view_proj)`） |
| `skyFS` | `sky.slang:52` | 是（`mul(float4(ndc,1,1), inv_proj_rot)`） |
| `cubeVS` | `debug.slang:42,43,44` | 是（`mul(float4(v.inPosition,1.0), cubeVSpc.world)` + `mul(world_pos, view_proj)`） |
| `solidVS` | `debug.slang:117` | 是（`mul(float4(v.inPosition,1.0), solidVSpc.view_proj)`） |

所以重生成会**同时**翻正这 6 个入口的矩阵语义。

## 3. 预测：重生成后会自己消失的失败

判据是"这个失败的现象能被『实例不再塌到原点』解释"。

| 用例 | 现状 | 预测 | 依据 |
|---|---|---|---|
| `MsaaPixel.DefaultPath_FvxInnerPassIsSmoothAndDistinct` | coverage 0.00037 | **应转绿** | 解析预测 4 格柱占比 2.6%（阈值 1%），塌原点时只有 6px |
| `StackRender.BothPassesRenderOnDepthTarget` | bbox 39×34（宽>高） | **应转绿** | 解析预测 29.5×51.0（竖长），断言要求 width<height |
| `StackRender.SingleInstanceColumnRenders` | foreground 0 | **应转绿** | 单格解析预测 57px，塌原点时 0px |
| `StackCellOrder.SameBoardDifferentStrokeOrderGivesSameInnerPixels` | fg 99 vs >500 | **很可能转绿** | fg 过小与"塌缩"同源；但若重生成后仍偏小，则是内面序的真 bug |
| `StackInstanceSlotRing.ReusesSlotAfterNFramesWithoutCorruption` | fg 105 vs >200 | **很可能转绿** | 同上 |
| `BlocksRender.RendersAndRespectsDrawBudget` | ratio 0.0064 vs >0.01 | **应转绿** | `block_render.cpp:66` 用的正是 `kL3SceneVS`，与塌缩同源 |

## 4. 预测：重生成后**会新冒出来**或需要重新定性的

- **PBR / model+material 全部像素类断言**：`pbrSceneVS` 与 `l3SceneVS` 同写法，
  重生成会让 PBR 场景的实例**第一次落到正确位置**。此前凡是"PBR 画面看起来还行"
  的断言都建立在错误投影上，重生成后一律要重新核对。
- **`kCubeVS` / `kSolidVS`**：内置立方体走另一条路（`scene_renderer.cpp:281` 的 `kCubeVS`）。
  我已确认 `debug.slang:42-44` 与 `:117` 用的是**同一个** `mul(vec, matrix)` 写法，
  所以重生成同样会让内置立方体的画面**整体位移/尺寸改变**（不是变软，是位置变）。
  → `Offscreen` / `ui_Offscreen` 这类 golden 断言会整体位移，属预期。
- **`kSkyFS`**：`sky.slang:52` 的 `mul(ndc, inv_proj_rot)` 一旦翻正，
  天空盒采样方向会变成转置后的方向 → 画面内容是**镜像/旋转**关系。
  这正是那 8 条 `Sky.*` 失败里最可能被改写的一批：重生成后它们要么转绿、要么变成纯 golden 差异。
- **golden 类 9 条**：按纪律最后统一重生成，重生成头之后它们**预期全部转红**（画面变了），
  这是**正常且预期**的，不要当新 bug。

## 5. 预测：重生成**不会**影响的部分

- 顶点布局 / 反射表 / 描述符绑定：这些从生成头推导，重生成后数值稳定
  （我已核对 `kL3SceneVSStream0/1` 与 `primitives::Vertex`/`InstanceAttribs` 的 offsetof 逐字段一致）。
  **若重生成后布局表发生变化，那才是真 bug**（说明源里的 location 声明与工具链不一致）。
- 规则 I 的载体（vertexIndex/instanceIndex 顶点属性）：我解析出厂 SPIR-V 确认
  `l3SceneVS` 无 `DrawParameters` capability，入口正常。重生成若引入该 capability，
  SwiftShader 会直接拒绝 → 这是**高优先级红线**，建议重生成后第一件事就是查这个。
- 不做矩阵运算的入口（`kOverlay2dVS/FS`、`kStrokeRibbonFS`、`kSolidFS`、`kUiOverlayFS`）不受影响。

## 6. 交叉验证用的三条判据

重生成后，如果出现下面任一情况，说明不是"预期变化"而是新 bug：

1. `kL3SceneVSStream0/1Attributes` 的 location/offset/stride 变了；
2. 任何入口出现 `OpCapability DrawParameters`(4427)；
3. 某场景从"塌缩"直接变成"铺满全屏"（说明是投影矩阵被二次转置，不是修正）。

## 7. 我的建议顺序

1. 重生成头 → 先只跑 **3 条结构性用例**（上面第 3 节前三行），确认"塌缩"确实消失；
2. 再跑全量，把失败按「第 3 节预测转绿 / 第 4 节预测新红 / 都不在清单里」三分；
3. 只有「都不在清单里」的那部分才需要逐条定性；
4. 最后统一重生成 golden。

> 注：本文件是我给的**预测**，不是结论。预测与实测不符的地方就是下一个真 bug ——
> 尤其第 6 节三条判据，是用来抓"重生成本身出错"的。
