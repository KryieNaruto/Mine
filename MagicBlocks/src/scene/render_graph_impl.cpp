// MagicBlocks SDK —— L2 S3 渲染图实现
//   (pass 声明序 / 附件读写 / 先写后读 / 幂等校验 + DAG 依赖分析 + graphviz 诊断)
//
// 零 Vulkan(G3)、零时钟(D13)。只操作 IRenderTarget 的公共面,不碰句柄。
//
// 本文件在原有"合法性校验"之上,新增三个纯**只读**的分析能力(阶段 A/B/C):
//   A. 资源身份化:`ResourceHandle` 让附件从"裸指针"升级成"有身份的资源",
//      指针只作为解析结果。旧调用方(不设 handle)退化为按指针归并,行为不变。
//   B. `analyze()`:二部图建边 + Kahn 拓扑/环检测 + refCount 反向传播裁剪。
//   C. `dump_graphviz()`:把依赖图导出成 DOT,诊断时人眼可读。
//
// **执行序仍严格等于声明序**——见 render_graph.h 文件头的说明。
// `analyze().order_dependency` 只是诊断输出,不被任何执行路径消费。
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

#include "scene/scene_internal.h"

namespace magicblocks::scene {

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

  void clear() override { passes_.clear(); }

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

    // 逐个 pass 校验。
    for (std::size_t k = 0; k < passes_.size(); ++k) {
      const PassDesc& pass = passes_[k];
      const std::string where = "pass[" + std::to_string(k) + "] \"" + pass.name + "\": ";

      if (pass.name.empty()) {
        return fail(out, k, where + "name 为空(pass 名要进命令流,必须显式给)");
      }

      // 规则 1:输出附件必须可解析。
      if (resolve(pass.color_output) == nullptr) {
        return fail(out, k, where + "color_output 无法解析(外部目标为空,或 producer 的 "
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
        if (ref.source == AttachmentRef::Source::PassOutput) {
          if (ref.producer_pass >= k) {
            return fail(out, k, where + "color_inputs[" + std::to_string(in) + "] 读尚未写入的附件:"
                                     " producer[" + std::to_string(ref.producer_pass) +
                                     "] 不在本 pass 之前(先离屏再贴图要求 producer 先声明)");
          }
        }
      }
    }

    return out;
  }

  // ---------------------------------------------------------------- analyze(B)
  //
  // 幂等、不改状态。对非法图也不崩:越界/不可解析的引用一律跳过。
  GraphAnalysis analyze() const override {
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

    // --- 2. Kahn 拓扑排序 + 环检测。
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

    // 同层按声明序取最小下标 —— 输出确定,不依赖哈希遍历顺序。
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

    // --- 3. refCount 反向传播裁剪(照 Filament cull(),DependencyGraph.cpp:104-142)。
    //
    // 判据:一个 pass 若**没有任何下游消费者**(没人读它的输出),它连同
    // "只被它自己消费、且因此也不再被需要"的上游一起,构成整条死链。
    {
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
      // 上一版就是在这里写成 consumers[k] = 1,结果 p0 被下游减一次就归零、被误剔除。
      std::vector<bool> pinned(n, false);
      for (std::size_t k = 0; k < n; ++k) {
        const AttachmentRef& out = passes_[k].color_output;
        // 必须同时要求 external != nullptr:空的 color_output 默认就是
        // Source::ExternalTarget + external == nullptr(表示"不写颜色"),
        // 它不是图外消费者,否则死代码永远剔不掉。
        if (out.source == AttachmentRef::Source::ExternalTarget &&
            out.external != nullptr) {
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

 private:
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
};

}  // namespace

std::unique_ptr<IRenderGraph> create_render_graph() {
  return std::make_unique<RenderGraphImpl>();
}

}  // namespace magicblocks::scene
