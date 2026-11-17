// MagicBlocks SDK —— L2 S3 渲染图实现
//   (pass 声明序 / 附件读写 / 先写后读 / 幂等校验 + DAG 依赖分析 + graphviz 诊断
//    + **依赖序驱动的录制入口**)
//
// 零 Vulkan(G3)、零时钟(D13)、零同步等待(R1)。只操作 IRenderTarget /
// ICommandList 的公共面,不碰句柄。
//
// 四个层次:
//
//   A. 资源身份 + 合法性:`ResourceHandle`、`resolve()`、`validate()`。
//   B. 只读分析:`analyze()` —— 二部图建边 + Kahn 拓扑/环检测 + refCount 裁剪。
//   C. 诊断导出:`dump_graphviz()`。
//   D. **执行层**:`plan_record()` / `record()` / `record_pass()`。
//      把 B 的 `order_dependency` 真的当成录制序,于是:
//        * 依赖序驱动执行顺序(不再只看诊断);
//        * 裁剪真的生效(被裁的 pass 不产生任何一条命令);
//        * in-flight 环按槽位取目标(R2);
//        * 录出来的 pass 恒不挂深度附件(R3);
//        * 提交与呈现**完全不在本层**(R1:没有 execute(),没有 waitidle)。
//
// **为什么依赖序是安全的录制序**:`analyze()` 的 Kahn 用"同层取最小声明下标"打破
// 平局,而 validate() 拒绝前向引用 ⇒ 声明序本身就是拓扑序 ⇒ 依赖序逐项等于声明序。
// 于是对任何 validate 通过的图,命令流一个字节都不变;只有"读外部目标"这类
// 非前向依赖才会让两者分叉,而那种图原本的顺序就是错的。
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "scene/scene_internal.h"

namespace magicblocks::scene {

const char* execution_order_name(ExecutionOrder order) {
  switch (order) {
    case ExecutionOrder::RecordingOrder:
      return "recording_order";
    case ExecutionOrder::Declaration:
      return "declaration";
  }
  return "unknown";
}

Result<resources::RenderPassDesc> RecordPassPlan::render_pass_desc() const {
  if (target == nullptr) {
    return Status::Invalid("RecordPassPlan::render_pass_desc: target 为空(pass 未被解析成目标)");
  }
  resources::RenderPassDesc desc;
  desc.target = target;
  desc.clear_color = clear_color;
  for (int k = 0; k < 4; ++k) desc.clear_color_rgba[k] = clear_color_rgba[k];
  // **R3**:本层录出来的一律是"只有颜色"的 pass。管线按 shape{samples, has_depth=false}
  // 建,pass 也必须不带深度附件;两侧一旦不一致,每条 vkCmdDraw 都是
  // VUID-vkCmdDraw-renderPass-02684,而像素断言照样绿。
  desc.clear_depth = false;
  desc.clear_depth_value = 1.0f;
  desc.area_x = area_x;
  desc.area_y = area_y;
  // U2:area 保留**原始调用值**(0 = 整图),由 L1 入流时解析。
  desc.area_width = area_width;
  desc.area_height = area_height;
  return desc;
}

AttachmentRef AttachmentRef::make_external(IRenderTarget* target) {
  AttachmentRef ref;
  ref.source = Source::ExternalTarget;
  ref.external = target;
  ref.producer_pass = 0;
  return ref;
}

AttachmentRef AttachmentRef::make_pass_output(std::size_t producer_pass) {
  AttachmentRef ref;
  ref.source = Source::PassOutput;
  ref.external = nullptr;
  ref.producer_pass = producer_pass;
  return ref;
}

AttachmentRef AttachmentRef::make_external(IRenderTarget* target, ResourceHandle h) {
  AttachmentRef ref = make_external(target);
  ref.handle = h;
  return ref;
}

AttachmentRef AttachmentRef::make_pass_output(std::size_t producer_pass, ResourceHandle h) {
  AttachmentRef ref = make_pass_output(producer_pass);
  ref.handle = h;
  return ref;
}

namespace {

// 资源身份键。
//
// 为什么不能直接用 ResourceHandle 作键:旧调用方(只用 make_external /
// make_pass_output)根本不设 handle,所有引用都是 {Unknown, 0}。
// 若把它们全部归并成"同一个资源",分析会把互不相干的附件认成同一块,
// 得出完全错误的生命周期。所以:
//   * 有身份的 → 按 (kind,id) 归并;
//   * 无身份的 → 退化为按**解析出的指针**归并(同一块 target 即同一资源)。
// 既保持向后兼容,又让新调用方拿到精确的资源级分析。
struct ResourceKey {
  enum class By : std::uint8_t { Handle = 0, Pointer = 1 };
  By by = By::Handle;
  std::uint8_t kind = 0;
  std::uint32_t id = 0;
  const void* ptr = nullptr;

  bool operator==(const ResourceKey& o) const {
    if (by != o.by) return false;
    if (by == By::Handle) return kind == o.kind && id == o.id;
    return ptr == o.ptr;
  }
};

struct ResourceKeyHash {
  std::size_t operator()(const ResourceKey& k) const {
    std::size_t h = static_cast<std::size_t>(k.by) * 1000003u;
    if (k.by == ResourceKey::By::Handle) {
      h ^= static_cast<std::size_t>(k.kind) * 7919u;
      h ^= static_cast<std::size_t>(k.id) * 104729u;
    } else {
      h ^= reinterpret_cast<std::size_t>(k.ptr) * 31u;
    }
    return h;
  }
};

class RenderGraphImpl final : public IRenderGraph {
 public:
  void add_pass(const PassDesc& desc) override { passes_.push_back(desc); }

  void clear() override {
    passes_.clear();
    active_ = RecordPassPlan{};
    active_valid_ = false;
  }

  std::size_t pass_count() const override { return passes_.size(); }

  const std::vector<PassDesc>& passes() const override { return passes_; }

  IRenderTarget* resolve(const AttachmentRef& ref) const override {
    switch (ref.source) {
      case AttachmentRef::Source::ExternalTarget:
        return ref.external;
      case AttachmentRef::Source::PassOutput:
        // N1:反向查 producer 的 own_target。找不到/为空 → nullptr(调用方必须当成错误)。
        if (ref.producer_pass >= passes_.size()) return nullptr;
        return passes_[ref.producer_pass].own_target;
    }
    return nullptr;
  }

  // 幂等:只读 passes_,不缓存也不修改任何成员。
  GraphValidation validate() const override {
    GraphValidation out;
    out.status = Status::Ok_();
    out.failing_pass = 0;
    out.message.clear();

    for (std::size_t k = 0; k < passes_.size(); ++k) {
      const PassDesc& pass = passes_[k];
      const std::string where = where_of(k, pass);

      if (pass.name.empty()) {
        return fail(out, k, where + "name 为空(pass 名要进命令流,必须显式给)");
      }

      // 规则 1:输出附件必须可解析。
      if (resolve(pass.color_output) == nullptr) {
        return fail(out, k, where +
                                 "color_output 无法解析(外部目标为空,或 producer 的 "
                                 "own_target 未设置)");
      }

      // 规则 2:输出 source == PassOutput 时,producer 必须**已经**在本 pass 之前声明
      //         (不允许前向引用),且 producer 自己必须有 own_target。
      if (pass.color_output.source == AttachmentRef::Source::PassOutput) {
        if (pass.color_output.producer_pass >= k) {
          return fail(out, k, where + "color_output 前向引用/自引用 producer[" +
                                   std::to_string(pass.color_output.producer_pass) +
                                   "](必须引用更早声明的 pass)");
        }
        if (passes_[pass.color_output.producer_pass].own_target == nullptr) {
          return fail(out, k, where + "color_output 的 producer[" +
                                   std::to_string(pass.color_output.producer_pass) +
                                   "] 没有 own_target,无处取值");
        }
      }

      // 规则 3:每个输入附件都必须可解析(先写后读)。
      for (std::size_t in = 0; in < pass.color_inputs.size(); ++in) {
        const AttachmentRef& ref = pass.color_inputs[in];
        if (resolve(ref) == nullptr) {
          return fail(out, k, where + "color_inputs[" + std::to_string(in) + "] 无法解析");
        }
        if (ref.source == AttachmentRef::Source::PassOutput &&
            ref.producer_pass >= k) {
          return fail(out, k,
                      where + "color_inputs[" + std::to_string(in) + "] 读尚未写入的附件:" +
                          " producer[" + std::to_string(ref.producer_pass) +
                          "] 不在本 pass 之前(先离屏再贴图要求 producer 先声明)");
        }
      }
    }

    return out;
  }

  // ---------------------------------------------------------------- analyze(B)
  //
  // 幂等、不改状态。对非法图也不崩:越界/不可解析的引用一律跳过。
  //
  // 分层:analyze_full() 建**全部的**附件边;filter_edges() 按口径筛掉
  // "不真正驱动执行"的那些(见 DependencyMode)。默认口径 = DrivesExecution,
  // 因此 analyze().order_dependency **就是**录制序(plan_record() 用的同一份)。
  GraphAnalysis analyze() const override {
    return filter_edges(analyze_full(), DependencyMode::DrivesExecution);
  }

  // 全量附件图(不做驱动性过滤)。给诊断工具 / 需要"看到每一块资源"的调用方用。
  GraphAnalysis analyze_full() const {
    GraphAnalysis a;
    const std::size_t n = passes_.size();
    a.order_declared.resize(n);
    for (std::size_t k = 0; k < n; ++k) a.order_declared[k] = k;

    // --- 1. 建二部图:pass --写/读--> 资源。
    std::unordered_map<ResourceKey, std::size_t, ResourceKeyHash> writer_of;
    std::unordered_map<ResourceKey, std::size_t, ResourceKeyHash> lifetime_index;

    // 1a. 先登记所有 writer。必须早于读边,否则"writer 在后面声明"的图会被漏边。
    for (std::size_t k = 0; k < n; ++k) {
      const PassDesc& pass = passes_[k];
      const std::optional<ResourceKey> wkey = make_key(pass.color_output);
      if (!wkey.has_value()) continue;
      const bool seen = lifetime_index.find(*wkey) != lifetime_index.end();
      writer_of[*wkey] = k;  // 多次写:以最后一次写为准。
      if (!seen) {
        ResourceLifetime lt;
        lt.handle = pass.color_output.handle;
        lt.writer = k;
        lifetime_index[*wkey] = a.lifetimes.size();
        a.lifetimes.push_back(lt);
      } else {
        a.lifetimes[lifetime_index[*wkey]].writer = k;
      }
    }

    // 1b. 再连读边。
    for (std::size_t k = 0; k < n; ++k) {
      const PassDesc& pass = passes_[k];
      for (const AttachmentRef& ref : pass.color_inputs) {
        const std::optional<ResourceKey> rkey = make_key(ref);
        if (!rkey.has_value()) continue;
        const auto wit = writer_of.find(*rkey);
        if (wit == writer_of.end()) continue;  // 没有 writer:非法图,忽略(validate 会报)
        const std::size_t producer = wit->second;

        GraphEdge e;
        e.from = producer;
        e.to = k;
        e.handle = ref.handle;
        if (std::find(a.edges.begin(), a.edges.end(), e) == a.edges.end()) {
          a.edges.push_back(e);
        }

        const auto lit = lifetime_index.find(*rkey);
        if (lit != lifetime_index.end()) {
          a.lifetimes[lit->second].readers.push_back(k);
        }
      }
    }

    // 1c. 收尾生命周期字段。
    for (ResourceLifetime& lt : a.lifetimes) {
      std::sort(lt.readers.begin(), lt.readers.end());
      lt.readers.erase(std::unique(lt.readers.begin(), lt.readers.end()), lt.readers.end());
      lt.has_readers = !lt.readers.empty();
      lt.first_read = lt.has_readers ? lt.readers.front() : lt.writer;
      lt.last_read = lt.has_readers ? lt.readers.back() : lt.writer;
    }

    // --- 2. Kahn 拓扑排序 + 环检测(全量边口径;驱动口径在 filter_edges 里再排一次)。
    topo_sort(a, n);

    // --- 3. refCount 反向传播裁剪(照 Filament cull(),DependencyGraph.cpp:104-142)。
    prune_dead_chain(a, n);

    return a;
  }

  // ---------------------------------------------------------------- dump_graphviz(C)
  std::string dump_graphviz(const char* graph_name) const override {
    std::string out;
    out += "digraph \"";
    out += (graph_name != nullptr && graph_name[0] != '\0') ? graph_name : "render_graph";
    out += "\" {\n";
    out += "  rankdir=LR;\n";
    out += "  node [shape=box, style=rounded];\n";

    for (std::size_t k = 0; k < passes_.size(); ++k) {
      out += "  p" + std::to_string(k) + " [label=\"[" + std::to_string(k) + "] " +
             escape(passes_[k].name) + "\"];\n";
    }

    const GraphAnalysis a = analyze();
    // 边直接画成 pass→pass,资源名当标签 —— 比二部图紧凑,人读更快。
    for (const GraphEdge& e : a.edges) {
      out += "  p" + std::to_string(e.from) + " -> p" + std::to_string(e.to);
      const std::string label = describe_handle(e.handle);
      if (!label.empty()) out += " [label=\"" + label + "\"]";
      out += ";\n";
    }

    if (!a.culled_passes.empty()) {
      out += "  { node [shape=box, style=\"rounded,dashed\", color=gray];\n";
      for (const std::size_t k : a.culled_passes) {
        out += "    p" + std::to_string(k) + " [color=gray, fontcolor=gray];\n";
      }
      out += "  }\n";
    }
    if (!a.acyclic) {
      out += "  // WARNING: graph is CYCLIC, passes:";
      for (const std::size_t k : a.cycle_passes) out += " " + std::to_string(k);
      out += "\n";
    }
    out += "}\n";
    return out;
  }

  // ---------------------------------------------------------------- 执行层(D)
  //
  // 公开的录制入口。逻辑在类外(RenderGraphImpl::xxx,见本文件后段)。

  Result<RecordPlan> plan_record(const RecordRequest& request) const override;

  Status record(resources::ICommandList& list, const RecordPlan& plan) const override;

  Status record_pass(resources::ICommandList& list, const RecordPlan& plan,
                     std::size_t order_index, bool begin) const override;

  Status record_push_constants(resources::ICommandList& list,
                               const std::vector<std::uint8_t>& data, std::uint32_t offset,
                               std::uint32_t stage_mask) override;

  RecordPassPlan* active_pass_plan() override { return active_valid_ ? &active_ : nullptr; }

  ExecutionValidation validate_execution(const RecordRequest& request) const override;

  const std::vector<std::size_t>& execution_order() const override;

 private:
  // ---------------------------------------------------------------- 分析/执行共用工具

  std::string where_of(std::size_t index, const PassDesc& pass) const {
    return "pass[" + std::to_string(index) + "] \"" + pass.name + "\": ";
  }

  // 从错误信息里抠出 "pass[N]" 的 N(失败定位)。抠不到就返回 0。
  static std::size_t failing_pass_in(const std::string& message) {
    const std::size_t at = message.find("pass[");
    if (at == std::string::npos) return 0;
    const std::size_t b = at + 5;
    std::size_t e = b;
    while (e < message.size() && message[e] >= '0' && message[e] <= '9') ++e;
    if (e == b) return 0;
    try {
      return static_cast<std::size_t>(std::stoul(message.substr(b, e - b)));
    } catch (...) {
      return 0;
    }
  }

  // 帧序号 → in-flight 槽位。与 IFrameSync::slot_for_frame 同口径
  // (`frame_index % in_flight_count()`),本层自己算一遍是为了不把 IFrameSync
  // 拖进 plan 的入参(R1:那里有 wait_slot)。
  static std::uint32_t frame_slot_of(std::uint64_t frame_index, std::uint32_t n) {
    return static_cast<std::uint32_t>(frame_index % static_cast<std::uint64_t>(n));
  }

  // 一个 pass 在本槽位上的目标。
  //   - 调用方给了 slot_target → 以它为准(这就是"持久写目标按槽分配 N 份");
  //     它返回 nullptr 时**不回退到槽 0**:那等于一张图多帧复用(R2)。
  //     只有"自己转发别人输出"的 pass 例外 —— 它的目标本来就是 producer 的,
  //     跟着 producer 的槽位走。
  //   - 没给 slot_target → 退化为图里声明的那一个指针(每帧复用同一块)。
  //     单帧 / 离屏 golden 这类串行用法才安全;多帧在飞时必须给。
  IRenderTarget* target_for(const RecordRequest& request, std::size_t index,
                            std::uint32_t slot) const {
    const AttachmentRef& out = passes_[index].color_output;
    if (request.slot_target == nullptr) return resolve(out);

    // 给了 slot_target 就以它为准,**绝不**回退到图里那个指针:
    // 回落等于"这张图多帧复用同一块目标"(R2 直接失效),而且它是**静默**的
    // —— 画面看着对、只在换帧时才串图。nullptr 一路传上去由 plan_record 报错。
    if (out.source == AttachmentRef::Source::PassOutput) {
      const std::size_t producer = out.producer_pass;
      if (producer >= passes_.size()) return nullptr;
      return request.slot_target(request.user, producer, slot);
    }
    if (out.external == nullptr) return resolve(out);  // 不写颜色,没有槽位概念
    return request.slot_target(request.user, index, slot);
  }

  // 一个输入附件在本槽位上的实际目标。
  //   - PassOutput:跟着 producer 的槽位走(否则会读到别的在飞帧的内容);
  //   - External:图外给的目标没有槽位概念,原样返回。
  IRenderTarget* input_of(const RecordRequest& request, std::uint32_t slot,
                          const AttachmentRef& ref) const {
    IRenderTarget* base = resolve(ref);
    if (base == nullptr) return nullptr;
    if (request.slot_target == nullptr) return base;
    if (ref.source != AttachmentRef::Source::PassOutput) return base;
    if (ref.producer_pass >= passes_.size()) return base;
    IRenderTarget* t = request.slot_target(request.user, ref.producer_pass, slot);
    return t != nullptr ? t : base;
  }

  // 依赖边的两种口径。
  //
  // 一条 pass→pass 边只有在"下游**真的**要等上游写完"时才驱动执行顺序:
  //   * 上游是本 pass 之后的声明(非前向依赖 —— validate 对 PassOutput 已拒绝,
  //     所以这类只可能来自 ExternalTarget 的指针归并);
  //   * **或者**下游把这个附件当**输入采样**(color_inputs)—— 采样要等写完。
  //
  // 只写同一块外部目标的"写后写"边(叠层 UI、多个 pass 先后往同一个 backbuffer 上画)
  // 不构成顺序约束:这种情况下需要的语义是 LOAD 而不是重排,重排反而会破坏
  // "先铺底再叠层"的书写意图。所以它不进拓扑序,只在诊断口径里可见。
  enum class DependencyMode : std::uint8_t {
    DrivesExecution = 0,
    AllResources = 1,
  };

  GraphAnalysis filter_edges(const GraphAnalysis& full, DependencyMode mode) const {
    if (mode == DependencyMode::AllResources) return full;

    GraphAnalysis a;
    a.order_declared = full.order_declared;
    a.culled_passes = full.culled_passes;
    a.lifetimes = full.lifetimes;
    a.declaration_order_is_topological = full.declaration_order_is_topological;

    const std::size_t n = passes_.size();
    std::vector<bool> sampled(n, false);
    for (const GraphEdge& e : full.edges) {
      if (e.from < n && e.to < n && is_sampled_input(e.to, e.from)) sampled[e.from] = true;
    }
    for (const GraphEdge& e : full.edges) {
      if (e.from >= n || e.to >= n) continue;
      if (e.from == e.to) continue;
      if (e.to < e.from || sampled[e.from]) a.edges.push_back(e);
    }
    topo_sort(a, n);
    return a;
  }

  // 该 pass 是否把 `producer` 的输出当输入采样。
  bool is_sampled_input(std::size_t consumer, std::size_t producer) const {
    if (consumer >= passes_.size() || producer >= passes_.size()) return false;
    if (consumer == producer) return false;
    const PassDesc& pass = passes_[consumer];
    const PassDesc& src = passes_[producer];
    for (const AttachmentRef& ref : pass.color_inputs) {
      if (ref.source == AttachmentRef::Source::PassOutput && ref.producer_pass == producer) {
        return true;
      }
      // 按指针归并的旧写法:输入是不是就是 producer 写的那块。
      const IRenderTarget* p = resolve(ref);
      if (p == nullptr) continue;
      if (p == src.own_target) return true;
    }
    return false;
  }

  // Kahn:同层按声明下标最小取,输出确定、可复现,且合法图下逐项等于声明序。
  void topo_sort(GraphAnalysis& a, std::size_t n) const {
    std::vector<std::size_t> indeg(n, 0);
    std::vector<std::vector<std::size_t>> succ(n);
    for (const GraphEdge& e : a.edges) {
      if (e.from >= n || e.to >= n) continue;
      if (e.from == e.to) continue;  // 自环由 validate 负责
      succ[e.from].push_back(e.to);
      indeg[e.to]++;
    }
    for (auto& v : succ) {
      std::sort(v.begin(), v.end());
      v.erase(std::unique(v.begin(), v.end()), v.end());
    }

    std::vector<std::size_t> ready;
    for (std::size_t k = 0; k < n; ++k) {
      if (indeg[k] == 0) ready.push_back(k);
    }
    while (!ready.empty()) {
      const auto minIt = std::min_element(ready.begin(), ready.end());
      const std::size_t cur = *minIt;
      ready.erase(minIt);
      a.order_dependency.push_back(cur);
      for (const std::size_t next : succ[cur]) {
        if (--indeg[next] == 0) ready.push_back(next);
      }
    }

    if (a.order_dependency.size() != n) {
      a.acyclic = false;
      for (std::size_t k = 0; k < n; ++k) {
        if (indeg[k] != 0) a.cycle_passes.push_back(k);
      }
    }

    // 声明序是否本身即拓扑序:每条边都满足 from < to。
    a.declaration_order_is_topological = true;
    for (const GraphEdge& e : a.edges) {
      if (e.to <= e.from) {
        a.declaration_order_is_topological = false;
        break;
      }
    }
  }

  // refCount 反向传播裁剪(照 Filament cull(),DependencyGraph.cpp:104-142)。
  //
  // 判据:一个 pass 若**没有任何下游消费者**(没人读它的输出),它连同
  // "只被它自己消费、且因此也不再被需要"的上游一起,构成整条死链。
  void prune_dead_chain(GraphAnalysis& a, std::size_t n) const {
    std::vector<std::size_t> consumers(n, 0);
    for (const GraphEdge& e : a.edges) {
      if (e.from < n) consumers[e.from]++;
    }

    // 图外的消费者。一个 pass 写出到"图外可见的目标"(交换链、外部离屏目标、
    // 测试里 readback 的目标)时,它的输出在图内没人读,但**绝不能**当成死代码。
    // Filament 用 Resource::isExternal() 区分;这里对应的判据是
    // "color_output 是 make_external() 出来的"。
    //
    // 为什么必须算上:present/最终拷贝没有下游 reader,若被剔除,
    // 用户看到的就是一张空帧 —— 这正是"测试全绿但画面什么都没有"那一类缺陷。
    //
    // 关键:**不能**把它并进 consumers 计数器。计数器会被下面的反向传播 `--`
    // 消耗掉,而"写外部目标"是一个恒久的保留理由,不该被任何上游裁剪推导削弱。
    std::vector<bool> pinned(n, false);
    for (std::size_t k = 0; k < n; ++k) {
      const AttachmentRef& out = passes_[k].color_output;
      // 必须同时要求 external != nullptr:空的 color_output 默认就是
      // Source::ExternalTarget + external == nullptr(表示"不写颜色"),
      // 它不是图外消费者,否则死代码永远剔不掉。
      if (out.source == AttachmentRef::Source::ExternalTarget && out.external != nullptr) {
        pinned[k] = true;  // 有图外消费者,该 pass 恒保留
      }
    }

    std::vector<bool> culled(n, false);
    std::vector<std::size_t> stack;
    for (std::size_t k = 0; k < n; ++k) {
      if (consumers[k] == 0 && !pinned[k]) {
        culled[k] = true;
        stack.push_back(k);
      }
    }
    while (!stack.empty()) {
      const std::size_t cur = stack.back();
      stack.pop_back();
      // cur 被裁 ⇒ 它读过的上游若因此不再有别的消费者,也一并裁掉。
      for (const GraphEdge& e : a.edges) {
        if (e.to != cur || e.from >= n) continue;
        if (culled[e.from] || pinned[e.from]) continue;
        if (--consumers[e.from] == 0) {
          culled[e.from] = true;
          stack.push_back(e.from);
        }
      }
    }
    for (std::size_t k = 0; k < n; ++k) {
      if (culled[k]) a.culled_passes.push_back(k);
    }
  }

  // 把 AttachmentRef 归一成资源键。不可解析时返回 nullopt。
  std::optional<ResourceKey> make_key(const AttachmentRef& ref) const {
    ResourceKey key;
    if (ref.handle.valid()) {
      key.by = ResourceKey::By::Handle;
      key.kind = static_cast<std::uint8_t>(ref.handle.kind);
      key.id = ref.handle.id;
      return key;
    }
    const IRenderTarget* p = resolve(ref);
    if (p == nullptr) return std::nullopt;
    key.by = ResourceKey::By::Pointer;
    key.ptr = p;
    return key;
  }

  static std::string escape(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (const char c : s) {
      if (c == '"' || c == '\\') out += '\\';
      out += c;
    }
    return out;
  }

  static std::string describe_handle(const ResourceHandle& h) {
    if (!h.valid()) return {};
    switch (h.kind) {
      case ResourceHandle::Kind::Color:
        return "color#" + std::to_string(h.id);
      case ResourceHandle::Kind::Depth:
        return "depth#" + std::to_string(h.id);
      case ResourceHandle::Kind::Buffer:
        return "buffer#" + std::to_string(h.id);
      case ResourceHandle::Kind::Unknown:
      default:
        return "res#" + std::to_string(h.id);
    }
  }

  static GraphValidation fail(GraphValidation& out, std::size_t index,
                              const std::string& message) {
    out.status = Status::Invalid(message);
    out.failing_pass = index;
    out.message = message;
    return out;
  }

  std::vector<PassDesc> passes_;

  // ---- 录制期状态。刻意是 mutable:record()/record_pass() 在接口上是 const 的
  // (它们不改变**图**,只改变"这一帧录到哪儿了"),但录制必然要写这几个字段。
  // 它们不参与任何 GPU 状态,也不影响 validate()/analyze() 的幂等性。
  mutable RecordPassPlan active_{};
  mutable bool active_valid_ = false;

  // execution_order() 返回引用的持有者。每次调用重新算一遍(图只有几十个 pass,
  // 这点开销远小于"缓存失效没跟上 add_pass"带来的错序风险)。
  mutable std::vector<std::size_t> order_cache_;
};

// ---------------------------------------------------------------------------
// 执行层(D)的实现。类里只有声明,逻辑写在类外 —— 这样"录制入口"整段在一处。
// ---------------------------------------------------------------------------

// ---------------------------------------------------------------------------
// 顺序规划(纯函数:不改任何成员,失败时调用方拿不到半成品)
// ---------------------------------------------------------------------------
Result<RecordPlan> RenderGraphImpl::plan_record(const RecordRequest& request) const {
  // 0. 图本身必须合法。非法图上的"顺序"没有意义,绝不半推半就。
  {
    const GraphValidation gv = validate();
    if (!gv.status.ok()) {
      return Status::Invalid("plan_record: 渲染图校验失败(先修图): " + gv.message);
    }
  }
  // 1. R2:in-flight 环大小必须是 2 或 3(与 DeviceDesc::in_flight_frames 同口径)。
  if (request.in_flight_slots != 2 && request.in_flight_slots != 3) {
    return Status::Invalid(
        "plan_record: in_flight_slots 必须是 2 或 3(当前 " +
        std::to_string(request.in_flight_slots) +
        ")。跨 pass 的中间目标必须按帧环槽位数分配 N 份,一张图多帧复用会串图");
  }

  const std::size_t n = passes_.size();
  const GraphAnalysis a = analyze();
  if (!a.acyclic) {
    std::string where;
    for (const std::size_t k : a.cycle_passes) where += " " + std::to_string(k);
    return Status::Invalid("plan_record: 依赖图有环,拒绝录制(参与环的 pass:" + where +
                           ")。有环的图没有合法录制序 —— 只能改写图,不能靠重排消掉");
  }

  RecordPlan plan;
  plan.in_flight_slots = request.in_flight_slots;
  plan.frame_index = request.frame_index;
  plan.order_mode = request.order;
  plan.index.assign(n, RecordPlan::kNoExecutionIndex);

  // 2. 执行序 + 裁剪。
  //
  // 声明序口径是"双保险":顺序取 0..n-1,**且不裁剪**(裁剪在语义上等于重排,
  // 与"逐字节对齐改造前行为"相冲突,两个口径不能混着开)。
  std::vector<bool> keep(n, true);
  if (request.order == ExecutionOrder::Declaration) {
    for (std::size_t k = 0; k < n; ++k) plan.order.push_back(k);
  } else {
    for (const std::size_t k : a.culled_passes) {
      if (k < n) keep[k] = false;
    }
    for (const std::size_t k : a.order_dependency) {
      if (k < n && keep[k]) plan.order.push_back(k);
    }
    plan.culled = a.culled_passes;
  }

  // 3. 被裁掉的 pass 绝不能是"还在录的 pass 的输入" —— 那是裁剪判据有洞。
  //    静默裁掉会让画面少一层而没人报错(典型的"测试全绿但画面不对")。
  for (const std::size_t k : plan.order) {
    const PassDesc& pass = passes_[k];
    const std::string where = where_of(k, pass);
    for (std::size_t in = 0; in < pass.color_inputs.size(); ++in) {
      const AttachmentRef& ref = pass.color_inputs[in];
      if (ref.source != AttachmentRef::Source::PassOutput) continue;
      if (ref.producer_pass >= n) {
        return Status::Invalid(where + "color_inputs[" + std::to_string(in) + "] 的 producer[" +
                               std::to_string(ref.producer_pass) + "] 越界");
      }
      if (keep[ref.producer_pass]) continue;
      return Status::Invalid(where + "读 pass[" + std::to_string(ref.producer_pass) +
                             "] 的输出,但后者被依赖裁剪剔除 —— 裁剪判据有洞,拒绝录制"
                             "(不得静默少画一层)");
    }
  }

  // 4. 逐个执行位解析目标(R2:按槽位取;R3:目标不能带深度)。
  const std::uint32_t slot = frame_slot_of(request.frame_index, request.in_flight_slots);
  plan.passes.reserve(plan.order.size());
  for (std::size_t i = 0; i < plan.order.size(); ++i) {
    const std::size_t k = plan.order[i];
    const PassDesc& pass = passes_[k];
    const std::string where = where_of(k, pass);

    RecordPassPlan rp;
    rp.decl_index = k;
    rp.order_index = i;
    rp.slot = slot;
    rp.clear_color = pass.clear_color;
    // 刻意**不**搬 PassDesc::clear_depth:录出来的 pass 恒不挂深度(R3),
    // render_pass_desc() 里已经把 clear_depth 钉成 false。
    for (int c = 0; c < 4; ++c) rp.clear_color_rgba[c] = pass.clear_color_rgba[c];
    rp.area_x = pass.area_x;
    rp.area_y = pass.area_y;
    rp.area_width = pass.area_width;
    rp.area_height = pass.area_height;

    rp.target = target_for(request, k, slot);
    if (rp.target == nullptr) {
      return Status::Invalid(where + "在 in-flight 槽 " + std::to_string(slot) +
                             " 上解析不到目标(检查 RecordRequest::slot_target:"
                             "帧环每个槽位都要有一份,不能一张图多帧复用)");
    }
    if (rp.target->extent().width == 0 || rp.target->extent().height == 0) {
      return Status::Invalid(where + "的目标尺寸为 0,无法录制 pass");
    }
    // R3 自检:目标带深度而本层录的 pass 不带 —— 那条路上每条 vkCmdDraw 都是
    // VUID-vkCmdDraw-renderPass-02684(像素断言照样绿)。这里直接拒绝,
    // 让"忘了 with_depth=false"在录之前就炸,而不是靠验证层日志事后去捞。
    if (rp.target->depth_attachment().valid) {
      return Status::Invalid(where + "的目标带深度附件,但渲染图录制的 pass 一律不挂深度(R3)。"
                             "离屏中间目标必须显式 TargetDesc::with_depth=false"
                             "(它的默认值是 true,这正是坑所在)");
    }

    for (std::size_t in = 0; in < pass.color_inputs.size(); ++in) {
      IRenderTarget* src = input_of(request, slot, pass.color_inputs[in]);
      if (src == nullptr) continue;  // 空输入(未写颜色)不是错误
      if (src == rp.target && !request.keep_self_sampled_inputs) continue;
      rp.inputs.push_back(src);
    }

    plan.index[k] = i;
    plan.passes.push_back(std::move(rp));
  }

  return plan;
}

// ---------------------------------------------------------------------------
// 录制
// ---------------------------------------------------------------------------

// 整趟录制:按计划的执行序逐 pass 开/关。
//
// 这里**只**录 pass 边界,不录绘制命令 —— 每个 pass 内部要画什么由调用方在
// `record_pass(begin=true)` 与 `record_pass(begin=false)` 之间自己录。
Status RenderGraphImpl::record(resources::ICommandList& list, const RecordPlan& plan) const {
  // 同样不要求调用方先 begin:第一条 begin_pass 会把列表带进录制态(L1 的契约)。
  if (list.in_pass()) {
    return Status::Invalid("record: 命令列表还在某个 pass 内(先 end_pass)");
  }
  if (!plan.index.empty() && plan.index.size() != passes_.size()) {
    return Status::Invalid("record: 计划的 index 长度与当前图中的 pass 数不一致"
                           "(计划是旧图算的?重新 plan_record)");
  }
  for (std::size_t i = 0; i < plan.passes.size(); ++i) {
    const Status b = record_pass(list, plan, i, true);
    if (!b.ok()) return b;
    const Status e = record_pass(list, plan, i, false);
    if (!e.ok()) return e;
  }
  return Status::Ok_();
}

Status RenderGraphImpl::record_pass(resources::ICommandList& list, const RecordPlan& plan,
                                    std::size_t order_index, bool begin) const {
  if (begin) {
    // 命令列表的"进入录制态"由 L1 在**第一次 begin_pass** 时完成
    // (vulkan_command.cpp:607-626:!recording_ → init() 并 vkBeginCommandBuffer)。
    // 所以这里**不**要求调用方先自己 begin 一帧 —— 那会把"图的第一条命令"
    // 变成调用方的责任,而 record() 本来就是"这张图的整趟录制"。
    // 唯一的前置状态是"不在别人的 pass 里"。
    if (list.in_pass()) {
      return Status::Invalid("record_pass: 上一个 pass 还没 end(漏了一次 begin=false)");
    }
    if (order_index >= plan.passes.size()) {
      return Status::Invalid("record_pass: order_index " + std::to_string(order_index) +
                             " 越界(本趟只有 " + std::to_string(plan.passes.size()) + " 个 pass)");
    }
    active_ = plan.passes[order_index];
    active_valid_ = true;
    const Result<resources::RenderPassDesc> desc = active_.render_pass_desc();
    if (!desc.ok()) {
      active_valid_ = false;
      return desc.status();
    }
    const Status s = list.begin_pass(desc.value());
    if (!s.ok()) active_valid_ = false;
    return s;
  }

  // 收尾。
  if (!active_valid_) {
    return Status::Invalid("record_pass: 没有正在录制的 pass(begin=false 之前必须 begin=true)");
  }
  if (order_index >= plan.passes.size() ||
      plan.passes[order_index].decl_index != active_.decl_index) {
    const std::string got =
        order_index < plan.passes.size() ? std::to_string(plan.passes[order_index].decl_index)
                                         : std::string("<越界>");
    return Status::Invalid("record_pass: 收尾的 pass 与开头的 pass 不是同一个(声明下标 " +
                           std::to_string(active_.decl_index) + " vs " + got + ")");
  }
  const Status es = list.end_pass();
  active_valid_ = false;
  return es;
}

Status RenderGraphImpl::record_push_constants(resources::ICommandList& list,
                                              const std::vector<std::uint8_t>& data,
                                              std::uint32_t offset, std::uint32_t stage_mask) {
  if (!active_valid_) {
    return Status::Invalid("record_push_constants: 不在 pass 内(先 record_pass(begin=true))");
  }
  if (data.empty()) {
    return Status::Invalid("record_push_constants: data 为空");
  }
  // stage 位掩码必须来自管线**真正声明**的区间。写死 V|F 会在"FS 没声明 push 块"
  // 的管线上逐帧撞 VUID-vkCmdPushConstants-offset-01795(实测 54 次)。
  // 传 0 时退回当前绑定管线声明的那一段(那是唯一正确的出处)。
  std::uint32_t mask = stage_mask;
  if (mask == 0) mask = list.push_constant_stage_mask();
  if (mask == 0) {
    return Status::Invalid(
        "record_push_constants: stage_mask 为 0 且当前管线没有声明 push 区间。"
        "正确做法是先 list.bind_pipeline(...),再把 list.push_constant_stage_mask() 传进来,"
        "不要写死 V|F");
  }
  PushConstantRecord rec;
  rec.stage_mask = mask;
  rec.offset = offset;
  rec.size_bytes = static_cast<std::uint32_t>(data.size());
  rec.data = data;
  active_.push_constants.push_back(std::move(rec));
  return Status::Ok_();
}

// ---------------------------------------------------------------------------
// 校验 / 录制序查询
// ---------------------------------------------------------------------------

// 校验的**唯一实现**是 plan_record():它把环 / 槽位 / 裁剪洞 / 深度全查一遍,
// 失败信息里已经带上了声明下标与 pass 名。这里只负责把结论摊平。
ExecutionValidation RenderGraphImpl::validate_execution(const RecordRequest& request) const {
  ExecutionValidation out;
  const GraphAnalysis a = analyze();
  out.acyclic = a.acyclic;
  out.cycle_passes = a.cycle_passes;
  out.order_matches_declaration = a.order_dependency == a.order_declared;

  const Result<RecordPlan> planned = plan_record(request);
  if (planned.ok()) {
    out.status = Status::Ok_();
    out.failing_pass = 0;
    out.message.clear();
    return out;
  }
  out.status = planned.status();
  out.message = planned.status().message;
  out.failing_pass = failing_pass_in(out.message);
  return out;
}

// 录制序 = analyze() 的依赖序。有环时 order_dependency 装不满,直接给空数组:
// "有环的图没有录制序",而不是返回半截顺序让调用方误用。
const std::vector<std::size_t>& RenderGraphImpl::execution_order() const {
  const GraphAnalysis a = analyze();
  if (!a.acyclic) {
    order_cache_.clear();
    return order_cache_;
  }
  order_cache_ = a.order_dependency;
  return order_cache_;
}

}  // namespace

// 工厂。**声明在公共头** magicblocks/scene/render_graph.h 里(与 IRenderGraph
// 同层),所以只 include 公共头的上层代码能直接构造并驱动本类 —— 原先这个
// 声明只在 src/scene/scene_internal.h,于是"接口公开、实现造不出来"。
//
// 返回具体实现的 unique_ptr 不会把 RenderGraphImpl 泄漏给调用方:删除器是
// 默认 delete,在构造 unique_ptr 的这一刻就已经绑到 IRenderGraph 上,调用方
// 即使只看到 IRenderGraph 的虚析构也能正确销毁。
std::unique_ptr<IRenderGraph> create_render_graph() {
  return std::unique_ptr<IRenderGraph>(new RenderGraphImpl());
}

}  // namespace magicblocks::scene
