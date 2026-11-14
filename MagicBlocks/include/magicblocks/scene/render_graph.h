// MagicBlocks SDK —— L2 S3 `IRenderGraph`:渲染图与附件依赖
//
// 设计约束(spec §4 L2 S3 / plans-l2 §4.4):
//   - **pass 按声明序执行**:`passes()` 的顺序恒等于声明顺序
//     (RenderGraph.PassesAreInDeclarationOrder)。渲染图不做自动重排 ——
//     重排会让命令流哈希随实现漂移。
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
// **为什么分析自动、执行仍按声明序**:命令流哈希是 L2 硬契约,golden 与回放都依赖它。
// 让依赖图决定执行序会打破该契约。所以 `ExecutionOrder::DependencySorted` 只作为
// **诊断输出**给出(`order_dependency`),当前**不**被任何执行路径消费。
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "magicblocks/device/render_target.h"
#include "magicblocks/device/result.h"
#include "magicblocks/scene/types.h"

namespace magicblocks::scene {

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

// `analyze()` 的结果。**纯诊断**:任何字段都不影响执行序。
struct GraphAnalysis {
  // 声明序(即实际执行序)。与 `order_dependency` 相等时说明声明序本身就是拓扑序。
  std::vector<std::size_t> order_declared;
  // 依赖拓扑序(Kahn,同层按声明序打破平局 ⇒ 结果确定、可复现)。
  // **仅供诊断**:执行路径不消费它,见文件头"为什么分析自动、执行仍按声明序"。
  std::vector<std::size_t> order_dependency;

  std::vector<GraphEdge> edges;
  std::vector<ResourceLifetime> lifetimes;

  // 可从图里裁掉的 pass(没人读其输出,且不是图的汇 —— 或者其唯一的消费者也被裁了)。
  // 按声明序升序。**裁剪尚未生效**,当前只报告。
  std::vector<std::size_t> culled_passes;

  // 环检测结果。false ⇒ 图有环(fail-loud)。
  bool acyclic = true;
  // 有环时参与环的 pass 下标(可能不全,但至少给出一处可定位的证据)。
  std::vector<std::size_t> cycle_passes;

  // 声明的顺序是否本身就是合法拓扑序。正常情况恒为 true(validate 禁止前向引用),
  // 单独暴露是为了在放开前向引用后仍能报出问题。
  bool declaration_order_is_topological = true;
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

 protected:
  IRenderGraph() = default;
};

}  // namespace magicblocks::scene
