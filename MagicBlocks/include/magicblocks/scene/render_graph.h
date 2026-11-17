// MagicBlocks SDK —— L2 S3 `IRenderGraph`:渲染图与附件依赖
//
// 设计约束(spec §4 L2 S3 / plans-l2 §4.4):
//   - **pass 按声明序执行**:`passes()` 的顺序恒等于声明顺序
//     (RenderGraph.PassesAreInDeclarationOrder)。声明表本身不做自动重排 ——
//     `passes()` 恒等于 `add_pass` 的调用序。
//   - **附件读写构成依赖图**:每个 pass 用 `AttachmentRef` 声明它**读**(输入)与
//     **写**(输出)的附件。所以"先离屏再贴图"(B4)能表达成:
//     pass A 写一块离屏 target → pass B 把它当输入。
//   - **N1 裁决**:`AttachmentRef::PassOutput` 只记 producer 下标还不够 ——
//     回放时得拿到那个 `IRenderTarget*` 才能录 `begin_pass`。因此:
//       * `PassDesc::own_target` 让一个 pass 声明"我输出的那块 target 是谁";
//       * `IRenderGraph::resolve(ref)` 把任意 `AttachmentRef` 解析成**具体指针**。
//     `validate()` 检查 `resolve()` 结果非空;`record()` 阶段只信任 `validate()` 过。
//   - **validate() 幂等**:连续两次都 Ok,且不改任何可观测状态
//     (RenderGraph.ValidateIsIdempotent)。
//   - **创建入口在本文件里**:`create_render_graph()` 与 `IRenderGraph` 同层可见。
//     它原先只声明在 `src/scene/scene_internal.h`,于是"只 include 公共头"的
//     上层代码根本构造不出图(编译期 `error C2039: create_render_graph 不是
//     magicblocks::scene 的成员`)—— 「跑 RenderGraph」这条抽象链是断的。
//     工厂放在公共头的理由与 `create_recorder()` 完全一致:接口公开了、造不出来
//     等于没公开。**实现仍在 src/scene/**,所以本头不含任何后端/`Vk*` 类型(G3)。
//   - **先写后读**:读一个还没被任何 pass 写过的附件 = 非法(RejectsReadBeforeWrite);
//     引用不存在的 producer、前向引用(读后面的 pass 的输出)同样非法。
//
// ------------------------------------------------------------------ DAG 分析层
//
// 上面那些是**合法性**约束。本文件另外提供一层**只读分析**(`analyze()`),
// 它不改变执行序,只回答"这张图的结构是什么":
//   - 每个 pass 的真实前驱/后继(二部图:pass ↔ 资源)
//   - 每个资源的首读/末读 pass 下标(生命周期)
//   - 可裁剪的 pass 集合(从没人读其输出的末端整条反向传播)
//   - 环检测(Kahn)
//
// ------------------------------------------------------------------ 执行层(录制)
//
// `analyze()` 给出的依赖序**就是**录制序:见下面 `ExecutionOrder` / `RecordPlan`。
//
// 三条贯穿全仓的工程规则在这里怎么落地(改本文件前先读完):
//
//   **R1 同步与异步:执行入口是"录制",不是"执行"。**
//     渲染路径上除销毁外禁止任何形式的 waitidle。所以本层**只提供**
//     `plan_record()`(纯算顺序)与 `record()`(把 pass 边界录进 ICommandList)。
//     提交与呈现交给既有的异步帧环;本头里**没有**、也**不得加** `execute()`
//     这种"等全部 pass 完成"的入口 —— 它会变成一个每帧一次的同步点。
//     同一理由:本层不碰 IFrameSync::wait_slot / IRenderDevice::wait_idle。
//
//   **R2 in-flight:持久化中间资源必须按槽位数分配 N 份。**
//     `RecordPlan::in_flight_slots` 就是这个 N(来自 DeviceDesc::in_flight_frames,
//     ∈{2,3}),`slot_for_frame()` 是 `frame_index % N`。跨 pass 的中间目标
//     **不能**一张图多帧复用,否则在飞帧会互相串图;`validate_execution()`
//     拿着调用方给的 `slot_target(pass, slot)` 逐个槽位解析,少一份就报错。
//     注意:pass 内部自己的临时资源(需要单帧内跨 pass 存活的那种)不在本层,
//     本层只搬**指针**,不拥有任何 GPU 资源。
//
//   **R3 管线带 MSAA、不带深度。**
//     `PassDesc` 没有深度项,本层录出来的 pass 一律**不挂深度附件**
//     (`RenderPassDesc::clear_depth` 恒为 false,目标由调用方保证 `with_depth=false`)。
//     `RecordPlan::pass_render_pass_desc()` 只能由**真实目标**(IRenderTarget*)
//     派生 MSAA/格式/尺寸 —— 拿不到目标就返回 Invalid,绝不凭空猜一个采样数。
//     陷阱:`TargetDesc::with_depth` 默认是 **true**,新建离屏目标必须显式关掉,
//     否则目标带深度、管线不带,每条 vkCmdDraw 都是 VUID-vkCmdDraw-renderPass-02684,
//     而像素断言仍然绿。
//
// ------------------------------------------------------------------ 命令流哈希
//
// **为什么录制序从"声明序"改成"依赖序"是安全的**:依赖序由 Kahn 拓扑排序得出,
// 同时刻可选的 pass 一律取**声明下标最小**的那个。于是:
//   - 声明序本身合法(validate 拒绝前向引用 ⇒ 声明序恒为拓扑序)时,
//     依赖序**逐项等于**声明序 —— 既有命令流哈希一个字节都不变;
//   - 只有当图里存在"读外部目标"这类**非前向**依赖时,两者才可能不同,
//     而那种图原本的执行序就是错的(读者可能早于写者)。
// `declaration_order_is_topological` 是这个等价关系的证据字段。
#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "magicblocks/device/frame_sync.h"
#include "magicblocks/device/render_target.h"
#include "magicblocks/device/result.h"
#include "magicblocks/resources/command.h"
#include "magicblocks/scene/types.h"

namespace magicblocks::scene {

using device::Extent2D;
using device::Format;
using device::IFrameSync;
using device::IRenderTarget;
using device::Result;
using device::Status;

// ---------------------------------------------------------------- 资源身份(A)
//
// **为什么需要它**:`AttachmentRef` 原先只带 `IRenderTarget*`。指针无法区分
// "同一块 target 被两个 pass 复用"与"两个恰好同址的不同资源",也就无法回答
// "谁最后读这块资源"。把**身份**(handle)与**解析结果**(指针)分开之后,
// 生命周期分析才有依据。
//
// 设计取舍:
//   - `id` 由**声明顺序**发号,从 1 起,0 为无效哨兵。同一次构建内稳定可复现。
//   - 现有调用方(只用 `make_external` / `make_pass_output`)不受影响:
//     这两个工厂会把 `handle` 置为无效,分析层再退化为按指针归并 —— 见
//     `analyze()` 的"无身份资源"说明。**旧代码不需要改**。
struct ResourceHandle {
  enum class Kind : std::uint8_t {
    Unknown = 0,  // 未指定(旧调用方)。分析时按 raw 指针归并。
    Color = 1,
    Depth = 2,
    Buffer = 3,
  };

  Kind kind = Kind::Unknown;
  std::uint32_t id = 0;  // 0 = 无效

  bool valid() const { return id != 0; }

  static ResourceHandle make(Kind k, std::uint32_t resource_id) {
    ResourceHandle h;
    h.kind = k;
    h.id = resource_id;
    return h;
  }

  bool operator==(const ResourceHandle& o) const { return kind == o.kind && id == o.id; }
  bool operator!=(const ResourceHandle& o) const { return !(*this == o); }
};

// 附件引用。
//
// `ExternalTarget`:`external` 指向场景外部的目标(比如最终的离屏输出),
//                   由调用方在 `add_pass` 时就给好指针。
// `PassOutput`    :引用**另一个 pass 的输出**,用 `producer_pass` 记下标。
//                   实际指针由 `IRenderGraph::resolve()` 按 producer 的
//                   `own_target` 反查得到(N1)。
struct AttachmentRef {
  enum class Source : std::uint8_t {
    ExternalTarget = 0,
    PassOutput = 1,
  };

  Source source = Source::ExternalTarget;
  IRenderTarget* external = nullptr;        // source == ExternalTarget 时必填
  std::size_t producer_pass = 0;            // source == PassOutput 时有效

  // 资源身份(A 阶段新增)。默认无效 = 沿用旧行为(按指针归并)。
  ResourceHandle handle{};

  static AttachmentRef make_external(IRenderTarget* target);
  static AttachmentRef make_pass_output(std::size_t producer_pass);

  // 带身份的版本。语义与上面两个一致,只是额外声明"我指的是哪个资源"。
  static AttachmentRef make_external(IRenderTarget* target, ResourceHandle h);
  static AttachmentRef make_pass_output(std::size_t producer_pass, ResourceHandle h);
};

// 一个 pass 的声明。
struct PassDesc {
  std::string name;                 // 必填;命令流里逐字节保存(空名 → validate 失败)
  std::uint8_t layer = 0;           // 供 IRenderFeature 的 layer 匹配用(见 feature 头)
  std::uint8_t channel = 0;         // 通道号(同一 layer 内可多 pass)
  bool clear_color = true;
  float clear_color_rgba[4] = {0.0f, 0.0f, 0.0f, 1.0f};
  bool clear_depth = true;
  float clear_depth_value = 1.0f;
  // render area 的**原始调用值**(0 = 整图)。注意这里**不做** 0→extent 的解析:
  // L1 会在入流时解析掉"0 表示整图"的语义(U2),L2 必须保存原始值,
  // 否则二进制往返会把 0 抹成具体宽度(plans-l2 §4.6.1.1)。
  std::uint32_t area_x = 0;
  std::uint32_t area_y = 0;
  std::uint32_t area_width = 0;    // 0 = 整图
  std::uint32_t area_height = 0;   // 0 = 整图

  // 本 pass **写入**的附件。source == PassOutput 时表示"我转发别人的输出"。
  AttachmentRef color_output{};
  // 本 pass **读入**的附件(作为输入纹理被采样)。可以是别的 pass 的输出(B4)。
  std::vector<AttachmentRef> color_inputs;

  // **N1**:本 pass 自己的输出 target。当其它 pass 用 `make_pass_output(idx)`
  // 引用本 pass 时,`resolve()` 就返回这个指针。为空则无法被引用。
  IRenderTarget* own_target = nullptr;
};

// 校验结果:Ok 或 Invalid + 说明(带 pass 下标与名字)。
struct GraphValidation {
  Status status{};              // status.ok() 才通过
  std::size_t failing_pass = 0; // 失败时的 pass 下标(Ok 时为 0)
  std::string message;          // 人读说明
};

// ---------------------------------------------------------------- 依赖分析(B)

// 一条 pass→pass 依赖边:`from` 必须排在 `to` 之前(因为 to 读了 from 的输出)。
struct GraphEdge {
  std::size_t from = 0;
  std::size_t to = 0;
  ResourceHandle handle{};  // 该边上流动的资源(可能无效 = 旧式按指针归并)

  bool operator==(const GraphEdge& o) const {
    return from == o.from && to == o.to && handle == o.handle;
  }
};

// 一个资源的生命周期:先由 `writer` 写,由 `readers` 读。
struct ResourceLifetime {
  ResourceHandle handle{};
  std::size_t writer = 0;                // 产出该资源的 pass 下标
  std::vector<std::size_t> readers;      // 读它的 pass 下标(升序)
  std::size_t first_read = 0;            // 最小读者下标;无读者时为 writer
  std::size_t last_read = 0;             // 最大读者下标;无读者时为 writer
  bool has_readers = false;              // 无读者 ⇒ 该资源可被裁掉(连同其 writer 链)
};

// `analyze()` 的结果。**结构事实**:原样描述图,不给出执行序偏好。
struct GraphAnalysis {
  // 声明序(= `passes()` 的下标序)。只是图的一个字段,不再是执行序。
  std::vector<std::size_t> order_declared;
  // 依赖拓扑序(Kahn,同层按声明序打破平局 ⇒ 结果确定、可复现)。
  // **这就是录制序**:`RecordPlan::order == order_dependency`(见 `RecordingOrder`)。
  std::vector<std::size_t> order_dependency;

  std::vector<GraphEdge> edges;
  std::vector<ResourceLifetime> lifetimes;

  // 可从图里裁掉的 pass(没人读其输出,且不是图的汇 —— 或者其唯一的消费者也被裁了)。
  // 按声明序升序。`RecordPlan::index` 就是"声明表下标 → 执行位"的映射,
  // 被裁的 pass 不在里面(→ `kNoExecutionIndex`),于是录制层天然跳过它们。
  std::vector<std::size_t> culled_passes;

  // 环检测结果。false ⇒ 图有环(fail-loud)。
  bool acyclic = true;
  // 有环时参与环的 pass 下标(可能不全,但至少给出一处可定位的证据)。
  std::vector<std::size_t> cycle_passes;

  // 声明的顺序是否本身就是合法拓扑序。正常情况恒为 true(validate 禁止前向引用),
  // 单独暴露是为了在放开前向引用后仍能报出问题。
  //
  // 它同时是"依赖序 == 声明序"的**证据**:为 true 时 `plan_record(Declaration)`
  // 与 `plan_record(RecordingOrder)` 等价,既有命令流哈希不受影响。
  bool declaration_order_is_topological = true;
};

// ---------------------------------------------------------------- 执行层(录制)

// 执行序口径。
//
// 这是**能力级**的 opt-in 开关,不是"诊断 vs 执行"的二分:
//   - `RecordingOrder`(默认):按 `analyze().order_dependency` 录制 ——
//     依赖序真的驱动了录制顺序,裁剪也真的生效;
//   - `Declaration`:按声明序录制,且**不裁剪** —— 与改造前的行为逐字节一致。
//     给 golden / 回放对照用的逃生舱。
//
// 合流规则:本图里两个口径在**合法图**(validate 通过)上逐项相同
// (validate 拒绝前向引用 ⇒ 声明序恒为拓扑序),所以 `RecordingOrder` 是安全的默认值。
// 一旦有人放开前向引用,两个口径立刻分叉,`declaration_order_is_topological`
// 会先变 false —— 那正是该显式选口径的时刻。
enum class ExecutionOrder : std::uint8_t {
  RecordingOrder = 0,
  Declaration = 1,
};

const char* execution_order_name(ExecutionOrder order);

// push 常量:本 pass 内部唯一需要**记录位置**的绘制状态。
//
// 为什么本层要记它:命令流里 push constant 只带字节、不带"属于哪个 pass",
// 回放时按顺序重录,只要同一 pass 内的相对次序不变就还原得一模一样;
// 但 L1 的 submit_device_frame 会在每个 begin_pass 处重置 push 状态,
// 所以"这个 push 属于哪个 pass"必须有个显式出处 —— 否则回放侧的推送
// 会落到错误的 pass 上(静默错位,像素断言照样绿)。
struct PushConstantRecord {
  std::uint32_t stage_mask = 0;
  std::uint32_t offset = 0;
  std::uint32_t size_bytes = 0;
  std::vector<std::uint8_t> data;  // size_bytes 字节的原始副本(规范化,不含对齐填充)
};

// 一个被录制的 pass:执行序 + 目标 + 解析好的附件 + 该 pass 的 push 常量。
struct RecordPassPlan {
  std::size_t decl_index = 0;      // 声明表下标
  std::size_t order_index = 0;     // 在 RecordPlan::order 里的位置(0 起)
  // **R2**:这一趟录制用的是 in-flight 环的第几槽(0..in_flight_slots-1)。
  std::uint32_t slot = 0;
  // 本 pass 写入的目标。只可能是 external 目标或别的 pass 的 own_target ——
  // 两者都来自调用方,本层不拥有。
  IRenderTarget* target = nullptr;
  // 解析后的输入附件(顺序与 PassDesc::color_inputs 一致)。
  std::vector<IRenderTarget*> inputs;

  // 录制参数,从 `PassDesc` 原样搬过来(含 U2:area 保持**原始**调用值,0 = 整图)。
  bool clear_color = true;
  float clear_color_rgba[4] = {0.0f, 0.0f, 0.0f, 1.0f};
  std::uint32_t area_x = 0;
  std::uint32_t area_y = 0;
  std::uint32_t area_width = 0;
  std::uint32_t area_height = 0;

  // 该 pass 里录过的 push 常量(按录制顺序)。
  std::vector<PushConstantRecord> push_constants;

  // 本 pass 的 RenderPassDesc。target 为空 → Invalid(绝不凭空猜采样数/尺寸)。
  // 返回的 desc **恒不带深度附件**(R3)。
  Result<resources::RenderPassDesc> render_pass_desc() const;
};

// 一趟录制的完整计划。**纯值 + 纯指针**:不拥有任何 GPU 资源。
struct RecordPlan {
  // in-flight 环的大小 N(2 或 3),来自 `DeviceDesc::in_flight_frames`。
  // 派生:IMemoryAllocator::in_flight_frames / FrameSync 的帧环大小。
  // **R2**:跨 pass 的持久目标必须准备 N 份,按 `slot` 取用。
  std::uint32_t in_flight_slots = 0;
  std::uint64_t frame_index = 0;
  ExecutionOrder order_mode = ExecutionOrder::RecordingOrder;

  // 声明表下标 → 本趟执行位(0 起);被裁掉 / 有环无解的 pass 是 `kNoExecutionIndex`。
  std::vector<std::size_t> index;
  // 录制序:执行位 → 声明表下标。`order.size() == 本趟录制的 pass 数`。
  std::vector<std::size_t> order;
  // 本趟被**裁剪**掉的声明下标(升序)。
  std::vector<std::size_t> culled;

  // 本趟要录制的每一个 pass,按录制序排列(即 `order[i]` 对应的那条)。
  std::vector<RecordPassPlan> passes;

  std::size_t pass_count() const { return passes.size(); }
  // 裁剪是否生效(声明序口径下恒不裁剪)。
  bool culling_effective() const { return order_mode == ExecutionOrder::RecordingOrder; }

  static constexpr std::size_t kNoExecutionIndex = static_cast<std::size_t>(-1);
};

// 执行计划的输入。
//
// 刻意**不含** IFrameSync / IRenderDevice:本层要的是"第几槽""要不要等",
// 不是"现在等"。传 IFrameSync 进来就等于给 wait_slot 开了一扇门(R1)。
struct RecordRequest {
  std::uint32_t in_flight_slots = 0;   // **R2**:2 或 3;0 → 计划失败
  std::uint64_t frame_index = 0;
  ExecutionOrder order = ExecutionOrder::RecordingOrder;

  // 某个 pass 在某个 in-flight 槽位上的实际目标(N 份环)。
  // 返回 nullptr = 该槽没准备目标 → 计划失败(fail-loud,不回退到"槽 0 凑合")。
  // 声明序口径下也会对每个根 pass 调用一次(槽 0)做存在性检查。
  IRenderTarget* (*slot_target)(void* user, std::size_t decl_index, std::uint32_t slot) = nullptr;
  void* user = nullptr;

  // 可选:输入附件 == 本 pass 输出时,是否保留。默认裁剪(整块拼图);
  // 对"叠加到同一块目标"(LOAD 再画一层)的调用方需要打开它。
  // 注意打开就意味着该 pass 自读自写,依赖图上是一条自环,依赖序口径下会被判为
  // 有环 —— 这是刻意的:自读自写的 pass 无法靠重排消除,只能显式声明。
  bool keep_self_sampled_inputs = false;
};

// `validate_execution()` 的结论。
struct ExecutionValidation {
  Status status{};
  std::size_t failing_pass = 0;  // 失败时的声明下标(Ok 时为 0)
  std::string message;

  bool acyclic = true;
  std::vector<std::size_t> cycle_passes;
  // 依赖序与声明序是否逐项相同(= 命令流哈希是否与改造前一致)。
  bool order_matches_declaration = true;
};

class IRenderGraph {
 public:
  IRenderGraph(const IRenderGraph&) = delete;
  IRenderGraph& operator=(const IRenderGraph&) = delete;
  virtual ~IRenderGraph() = default;

  // 按声明序追加一个 pass。
  virtual void add_pass(const PassDesc& desc) = 0;

  // 清空全部 pass(含声明序)。
  virtual void clear() = 0;

  virtual std::size_t pass_count() const = 0;

  // 按声明序的 pass 列表。
  virtual const std::vector<PassDesc>& passes() const = 0;

  // 把附件引用解析成具体目标指针。无法解析时返回 nullptr ——
  // 调用方**不得**把 nullptr 传给 begin_pass(L1 会拒,但那是晚失败)。
  virtual IRenderTarget* resolve(const AttachmentRef& ref) const = 0;

  // 校验整张图。幂等、不改状态。
  virtual GraphValidation validate() const = 0;

  // 依赖分析。**幂等、不改状态**(与 validate 同口径)。
  // 调用前提:应当先 `validate()` 通过 —— 对非法图做分析会得到无意义结果,
  // 但本函数仍然不会崩(越界引用一律忽略)。
  virtual GraphAnalysis analyze() const = 0;

  // 把依赖图导出成 Graphviz DOT 文本。诊断用,失败时打印可一眼看出依赖错在哪。
  // `graph_name` 为空时用 "render_graph"。
  virtual std::string dump_graphviz(const char* graph_name = nullptr) const = 0;

  // ------------------------------------------------------------ 录制入口(R1)
  //
  // **这是执行入口**。`plan_record()` 算顺序(纯函数,幂等),`record()` 把
  // pass 边界真的录进 `ICommandList`。
  //
  // 刻意**不叫** `execute()`、也**不提供**任何"等 pass 全做完"的变体:
  // 那会是一个每帧一次的同步点(R1)。提交与呈现仍由调用方走既有的异步帧环。
  //
  // 不可录制的情形(一律返回 Invalid,并带声明下标与 pass 名):
  //   validate 失败 / 依赖图有环 / in_flight_slots ∉ {2,3} / 某槽位目标缺失 /
  //   某个 pass 解析不出目标(包括被裁剪掉却仍是别人的输入 —— 那说明裁剪判据有洞)。
  // 失败时**不写**任何 pass 边界,也不改任何成员(先算全、后录)。

  virtual Result<RecordPlan> plan_record(const RecordRequest& request) const = 0;

  // 按计划录制全部 pass 边界:begin_pass → (push 常量) → end_pass。
  //
  // 约束:
  //   - `list.in_pass()` 必须为 false(不在别人的 pass 内);**不要求**调用方
  //     先 begin 录制一帧 —— L1 在第一次 `begin_pass()` 时就会把命令列表带进
  //     录制态(vulkan_command.cpp 的 init + vkBeginCommandBuffer);
  //   - **R3**:录出来的 pass 恒不挂深度附件,采样数/格式取自真实目标;
  //   - 任一 pass 失败 → 就地返回该错误(不静默跳过,也不回滚半截命令)。
  virtual Status record(resources::ICommandList& list, const RecordPlan& plan) const = 0;

  // 只录一个 pass 的边界(给"pass 内部还要录自己的绘制命令"的调用方用):
  //
  // `order_index` 是**执行位**(0 起,即 `plan.passes` 的下标),不是声明下标。
  // begin=false 时校验"收尾的 pass 与开头的是同一个",错位就报错而不是静默录错。
  virtual Status record_pass(resources::ICommandList& list, const RecordPlan& plan,
                             std::size_t order_index, bool begin) const = 0;

  //
  //   graph.record_pass(list, plan, i, /*begin=*/true);
  //   … 在本图登记过的 pass 上录绘制 / push 常量 …
  //   graph.record_pass(list, plan, i, /*begin=*/false);
  //
  // 录进去的 push 常量落在 `active_pass_plan()->push_constants` 上,于是
  // "这个 push 属于哪个 pass"有显式出处(回放侧的定位见 `PushConstantRecord`)。
  // 必须在 `begin=true` 之前调过 `list.bind_pipeline(...)`:stage 位掩码若为 0,
  // 本层会从 `list.push_constant_stage_mask()` 取(那是管线**真正声明**的区间),
  // 取不到就拒绝 —— 不写死 V|F,否则撞 VUID-vkCmdPushConstants-offset-01795。
  virtual Status record_push_constants(resources::ICommandList& list,
                                       const std::vector<std::uint8_t>& data,
                                       std::uint32_t offset = 0,
                                       std::uint32_t stage_mask = 0) = 0;

  // 当前"正在录"的 pass 的计划(含 push 常量累积)。非录制态返回 nullptr。
  virtual RecordPassPlan* active_pass_plan() = 0;

  // ------------------------------------------------------------ 执行校验

  // 只校验、不占资源:环检测 + 顺序等价 + in-flight 槽位目标齐全。
  virtual ExecutionValidation validate_execution(const RecordRequest& request) const = 0;

  // 录制序(声明下标数组)。等价于 `plan_record().order`,但不需要 request;
  // 有环时返回空数组。
  virtual const std::vector<std::size_t>& execution_order() const = 0;

 protected:
  IRenderGraph() = default;
};

// ---------------------------------------------------------------- 工厂(公共入口)
//
// 造一张空的渲染图。返回的对象由调用方持有;`add_pass()` 之前不可用于录制。
//
// 拿到之后,上层只靠**这一个头**就能完整跑通:
//
//   #include "magicblocks/scene/render_graph.h"   // 不碰 src/scene/**
//   auto graph = scene::create_render_graph();
//   graph->add_pass(desc);                         // 声明
//   auto v = graph->validate();                    // 校验
//   auto plan = graph->plan_record(request);       // 算录制序(R1:不是"执行")
//   graph->record(list, plan.take());              // 把 pass 边界录进命令列表
//
// 注意最后两步就是**执行入口**:本层只录制,不提交、不等待。不存在、也不得新增
// 一个"等全部 pass 完成"的 `execute()` —— 那会变成每帧一次的同步点(R1)。
// 提交与呈现交给调用方既有的异步帧环。
//
// `std::unique_ptr` 的删除器在头文件里就完整可见(默认 delete),所以调用方
// 持有它不需要另外知道任何实现细节。
std::unique_ptr<IRenderGraph> create_render_graph();

}  // namespace magicblocks::scene
