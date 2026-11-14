# RenderGraph / DAG 资源依赖图 调研与落地建议

> 交付人：队长（原派发的调研 subagent 无输出且已停工，其下载的源码素材已保留并被我直接阅读理解）
> 素材位置：`.probe-tmp/_rg_src/filament/`（Filament FrameGraph 全套）、`.probe-tmp/_rg_src/diligent/`
> 许可证：Filament `LICENSE.txt` = **Apache-2.0**；Diligent 为 MIT/Apache-2.0 双许可。**两者均可商用**。

---

## 零、先纠正一个任务前提：仓库里已经有 `IRenderGraph`

`include/magicblocks/scene/render_graph.h`（115 行）+ `src/scene/render_graph_impl.cpp`（126 行）**已存在且可用**：

- `PassDesc{name, layer, channel, clear_color/depth, area, color_output, color_inputs, own_target}`
- `AttachmentRef{ExternalTarget | PassOutput(producer_pass)}`
- `IRenderGraph::add_pass / clear / pass_count / passes / resolve / validate`
- `validate()` 已实现的规则：pass 名非空、输出可解析、**禁止前向引用**、输入必须可解析（先写后读）、**幂等**

所以 t9 不是"从零实现 RenderGraph"，而是**"把线性 pass 列表升级成真正的 DAG 资源依赖图"**。
这个纠正很重要：否则会有人推倒重写，把已经正确的幂等/先写后读/命令流哈希约束一起丢掉。

### 现有实现与用户要求的差距（三层）

| 层 | 用户要的 | 现状 | 差距 |
|---|---|---|---|
| **1. 依赖图结构** | DAG，能表达多读者/多写者 | 只有单 `color_output` + `PassOutput` 单生产者引用 | 无深度附件、无缓冲附件、无条件/分支、无多版本（versioning） |
| **2. 资源生命周期** | 资源依赖图 | 无 | 无"谁最后读"分析、无资源裁剪、无瞬态内存复用、无别名 |
| **3. 执行与诊断** | RenderGraph | 严格声明序执行 | 无自动拓扑排序（当前是**故意不做**，见下）、无可视化、无环检测 |

**关键张力（必须在设计里显式回答，不能装看不见）**：

`render_graph.h:3-6` 明确写着「pass 按声明序执行，渲染图**不做**自动重排 —— 重排会让命令流哈希随实现漂移」。
而真正的 RenderGraph 的价值恰恰在于**由依赖图自动决定顺序**。这两者冲突。

我的判断：**保留声明序作为默认执行序**（因为命令流哈希是 L2 的硬契约，golden 和回放都依赖它），
但**新增**一个 `analyze()` 阶段做依赖分析，输出：
- 每 pass 的真实前驱/后继
- 每资源的首读/末读 pass 下标
- 可裁剪的 pass 集合（无人读其输出的）
- 环检测结果

即：**分析可以自动、执行仍按声明序**。这样既能拿到 RenderGraph 的诊断价值，又不动已经稳定且被 golden 锁死的命令流。
自动重排留作可选项 `ExecutionOrder::DependencySorted`，默认 OFF，等用户明确要再开。

---

## 一、Filament FrameGraph 的做法（读了源码，不是二手描述）

### 1.1 双节点类型：PassNode 与 ResourceNode

Filament 把图建成**二部图**：pass 节点和资源节点交替，边表示"pass 读写该资源"。
这比"pass 直接连 pass"多了一层，好处是**资源成为一等公民**，于是能做资源级别的生命周期分析。

我们的 `AttachmentRef` 只有 `IRenderTarget*` 指针，**没有资源身份**。
指针无法区分"同一块 target 被复用"和"两个不同 target"，也就无法做末读分析。
⇒ **这是第一优先要补的：把附件从裸指针升级成 `ResourceHandle`（带稳定 id）**。

### 1.2 引用计数裁剪 `cull()`

`DependencyGraph.cpp:104-142`：给每个 `from` 节点累加 refCount，然后从 refCount==0 的节点出发，
沿入边**反向传播递减**，归零的继续入栈。最终 refCount==0 的就是**整条无用链**，全部裁掉。

这是"culling"的精髓：不是判断单个 pass 有没有用，而是**从没人读的末端开始，把整条死链一起裁**。
我们目前的 `validate()` 只验证合法性，**完全不做裁剪** ⇒ 所有声明了但没人消费的 pass 都会照常执行，白跑。

### 1.3 环检测 `isAcyclic()`

`DependencyGraph.cpp:250-291`：反复找"有入边无出边"的叶子节点并删除其全部边，全部删完则无环。
这是标准 Kahn 算法。注意它 **在 `NDEBUG` 下恒返回 true**（debug-only 检查）。

我们**完全没做环检测**。虽然"禁止前向引用"（`validate()` 规则 2/3）实际上已经隐含排除了环，
但那是**副作用排除**而不是**显式保证**，一旦将来放开前向引用就会静默出现环。应显式补上。

### 1.4 其它可借鉴点

- **`Blackboard`**（`Blackboard.h`）：pass 之间传递非资源数据（相机矩阵、曝光等）的黑板模式，避免 pass 之间直接耦合。我们目前 camera/exposure 是靠 `record_pbr_scene` 内部手工拼的，可借鉴。
- **`export_graphviz`**（`DependencyGraph.cpp:149-248`）：把图导出成 graphviz。**调试价值极高**，成本极低。
  建议我们就此实现一个 `dump_graphviz()`，测试失败时打印出来，一眼看出依赖错在哪。
- **`FrameGraphId<T>`**（`FrameGraphId.h`）：类型化的资源句柄，编译期区分 Texture/Texture2D/Depth。
  我们的 `AttachmentRef` 无类型区分，深度附件和颜色附件在类型上不可分。

---

## 二、是否需要引入第三方库

**结论：不引入。借鉴设计，自己实现。**

理由：

1. **Filament 的 FrameGraph 与 Filament 引擎深度耦合**（`FEngine`、`Driver`、`utils::Arena` 等），
   剥离成本远高于重写一个适配本项目的版本；而且本项目有硬约束 G3（L2 层零 Vulkan），
   Filament 的 FrameGraph 直接操作 Driver，引入即违规。
2. **Diligent 的 `PipelineResourceSignature`** 解决的是"管线资源签名绑定"，并非渲染图；
   它对我们 P0-4（反射驱动 binding）有参考价值，但**不是 RenderGraph 方案**。
3. 现有的 `IRenderGraph` 已经完成 60% 的工作（声明、解析、合法性校验、幂等），
   补 DAG 分析层的增量工作量约 300~400 行，远小于集成第三方。

**参考清单（可商用）**：

| 项目 | 许可证 | 借鉴什么 |
|---|---|---|
| [Filament](https://github.com/google/filament) | Apache-2.0 | 二部图、refCount 裁剪、graphviz 导出、Blackboard |
| [Diligent](https://github.com/DiligentGraphics/DiligentEngine) | MIT/Apache-2.0 | `PipelineResourceSignature` 的反射驱动 binding（服务 P0-4） |

---

## 三、落地建议（按依赖顺序，可与主线并行）

### 阶段 A：资源身份化（低风险，先行）
- 新增 `ResourceHandle{kind: Color|Depth|Buffer, id: uint32}`，`AttachmentRef` 携带它。
- 保持 `IRenderTarget*` 作为**解析结果**而非**身份**。
- 收益：为后续所有分析打地基；对现有调用方**非破坏**（旧的 `make_external/make_pass_output` 可保留重载）。

### 阶段 B：`analyze()` 依赖分析（核心增量）
- 输出 `GraphAnalysis{ order_declared, order_dependency, edges, resource_first_read, resource_last_read, culled_passes, acyclic }`
- 补环检测（Kahn）
- 补 refCount 裁剪（照 Filament `cull()` 的反向传播）
- **不改执行序**，只出诊断信息

### 阶段 C：诊断与门禁
- `dump_graphviz()`，接入测试失败时的输出
- 加断言：每次 `validate()` 通过后 `analyze().acyclic == true`

### 阶段 D（需用户批准）：执行序与内存
- `ExecutionOrder::DependencySorted` 可选开关
- 瞬态资源别名复用（依赖 VMA paging allocator，与 G4 约束契合）
- **这一阶段会改变命令流哈希，必须用户点头才能开**

---

## 四、给 t9 任务的校正

原 t9 任务描述要求"必须参考 `.probe-tmp/rendergraph-research.md` 的推荐方案"，该文件此前不存在（现已由本文件补上）。
t9 应以**本文件**为输入重开，且范围应明确为：

- **做**：阶段 A + B + C
- **不做**：阶段 D（执行序重排、内存别名），留待用户批准
- **必读**：`include/magicblocks/scene/render_graph.h:3-18` 的"不做自动重排"约束及其理由，**不得擅自推翻**

---

## 五、与 P0 修复的关系

RenderGraph 是**架构层**工作，P0 修复是**正确性**工作。用户已明示「先修完所有真 bug」。
因此 **P0 优先，RenderGraph 并行推进但不得阻塞 P0**。
若两者冲突（比如 P0-5 透明分组要改 `record_pbr_scene` 的 pass 组织），**以 P0 为准**，
RenderGraph 的接入等到 P0 全绿之后再做。
