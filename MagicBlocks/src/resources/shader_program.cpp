// MagicBlocks SDK —— L1 Shader 抽象的纯逻辑部分(校验 / 计划 / 契约构建器)
//
// 本文件**不**建任何 Vulkan 对象,也**不**碰设备:它只把「描述」翻译成「计划」,
// 把「反射」翻译成「契约形状」。真正的管线创建在 backend/vulkan/vulkan_program.cpp
// (那是唯一允许出现 Vk* 的地方,见 G3)。
//
// 为什么要把这一半单独放在 resources/:
//   1) G3 门控规定 backend 之外不得出现 Vk*,而"描述是否合法"这件事与后端无关;
//   2) 上层(L3 的 IShaderLibrary、UI 的材质面板)需要在**建管线之前**知道
//      "要不要描述符集 / 声明多少 push / 用几组环",而不是建完再猜;
//   3) 单测可以在没有 Vulkan 设备的 ctest 里直接钉住这些规则。
//
// 与 backend 的接缝只有三条:
//   * Result<ProgramPlan> plan_shader_program(desc, caps)   —— 纯函数(本文件);
//   * register_shader_program_factory(fn)                    —— 后端初始化时注入(本文件);
//   * create_shader_program(device, desc)                     —— 声明在公共头,定义也在本文件,
//     内部**只**经由上面注入的解析器转给后端。这样"创建"这个公共入口在 L1 有且只有一处,
//     而它自身零 Vk* —— 与 pipeline_factory_table.cpp 对 IPipelineFactory 的处理同构。
#include "magicblocks/resources/shader_program.h"

#include <algorithm>
#include <set>
#include <string>

#include "magicblocks/device/render_device.h"
#include "magicblocks/resources/shader_reflection.h"

namespace magicblocks::resources {

namespace {

const char* stage_word(ShaderStage s) {
  switch (s) {
    case ShaderStage::Vertex:
      return "vertex";
    case ShaderStage::Fragment:
      return "fragment";
    case ShaderStage::Compute:
      return "compute";
  }
  return "?";
}

bool is_power_of_two(u32 v) { return v != 0 && (v & (v - 1)) == 0; }

// in-flight 槽位数:DeviceDesc 的承诺是 ∈ {2,3}。这里按"传进来的数字"判,
// 不在这里替设备兜默认值 —— 兜了就等于把"抽象里必须有 N 帧在飞"这件事重新藏起来。
bool valid_ring_slots(u32 n) { return n == 2 || n == 3; }

}  // namespace

// ---------------------------------------------------------------- 校验

Status validate_shader_program_desc(const ShaderProgramDesc& desc) {
  const std::string where = "ShaderProgramDesc(" + (desc.name.empty() ? "<未命名>" : desc.name) + ")";

  if (desc.entries.empty()) {
    return Status::Invalid(where + ": entries 为空(图形管线要 Vertex+Fragment,计算管线要 Compute)");
  }

  // ---- 入口 ----
  std::set<int> seen;
  bool has_vs = false, has_fs = false, has_cs = false;
  for (const ShaderEntry& e : desc.entries) {
    switch (e.stage) {
      case ShaderStage::Vertex:
        has_vs = true;
        break;
      case ShaderStage::Fragment:
        has_fs = true;
        break;
      case ShaderStage::Compute:
        has_cs = true;
        break;
      default:
        return Status::Invalid(where + ": 入口阶段不是 ShaderStage 的合法取值(" +
                               std::to_string(static_cast<int>(e.stage)) + ")");
    }
    if (!seen.insert(static_cast<int>(e.stage)).second) {
      return Status::Invalid(where + ": 阶段 '" + std::string(stage_word(e.stage)) + "' 重复出现");
    }
    if (e.entry_point.empty()) {
      // 退回 "main" 是本仓库吃过两次的亏(见 pipeline.h 的 ShaderModule::entry_point):
      // 漏填在编译期无声,运行期变成 pName-00707 或直接崩。
      return Status::Invalid(where + ": " + stage_word(e.stage) +
                             " 入口名为空 —— 必须填反射表里的 OpEntryPoint 名(如 \"l3SceneVS\"),"
                             "不能留空、也不能写 \"main\"");
    }
    if (e.entry_point == "main") {
      return Status::Invalid(where + ": " + stage_word(e.stage) +
                             " 入口写成了 \"main\"。Slang 多入口模块的产物里入口叫 "
                             "l3SceneVS/pbrSceneFS 这类名字,传 \"main\" 会被校验层判 "
                             "VUID-VkPipelineShaderStageCreateInfo-pName-00707");
    }
    // 入口必须在反射表里存在:否则后端既拿不到它的 SPIR-V,也无法校验 push 契约。
    // 这里提前拦住,错误信息能直接指出是哪个入口(而不是在 vkCreateGraphicsPipelines 里炸)。
    auto push = reflect::find_push_constants_by_entry(e.entry_point.c_str());
    if (!push.ok()) {
      return Status::Invalid(where + ": " + stage_word(e.stage) + " 入口 '" + e.entry_point +
                             "' 不在反射表里 —— " + push.status().message);
    }
  }

  const bool compute = has_cs;
  if (compute) {
    if (!has_vs && !has_fs && desc.entries.size() == 1) {
      // 正常形态:只有 Compute。
    } else {
      return Status::Invalid(where + ": compute 管线只允许一个 Compute 入口,不得混入 Vertex/Fragment");
    }
  } else {
    if (!has_vs) return Status::Invalid(where + ": 图形管线缺少 Vertex 入口");
    if (!has_fs) return Status::Invalid(where + ": 图形管线缺少 Fragment 入口");
  }

  // ---- 顶点流(与反射对账)----
  const bool has_streams = !desc.vertex_streams.layout.bindings.empty() ||
                           !desc.vertex_streams.layout.attributes.empty();
  if (compute && has_streams) {
    return Status::Invalid(where + ": 计算管线不消费顶点流,却声明了 vertex_streams");
  }
  if (has_streams && !desc.vertex_streams.reflected) {
    // 手写顶点布局是 2026-11-14 "实例流整体从 4 平移到 8、零报错空图"的成因。
    // 这里把那条路封死:形状只能来自 reflect::make_vertex_layout。
    return Status::Invalid(where +
                           ": vertex_streams 不是反射产出的(reflected=false)。"
                           "手写 stride/location 无法与 shader 产物对账 —— "
                           "请用 make_declared_vertex_streams() 从反射生成");
  }
  if (has_streams) {
    Status s = reflect::validate_vertex_layout_shape(desc.vertex_streams.layout,
                                                     where.c_str());
    if (!s.ok()) return s;
  }

  // ---- 描述符槽位 ----
  std::string why;
  if (!validate_descriptor_slots(desc.descriptors, &why)) {
    return Status::Invalid(where + ": descriptors: " + why);
  }
  // L1 当前只建 set=0(descriptor.h 的三条硬约束)。出现别的 set 说明调用方按多集合
  // 写了描述,而 layout/pool/分配都还没跟上 —— 明确报错,不静默塞进 set0。
  for (const DescriptorSlot& s : desc.descriptors) {
    if (s.set != 0) {
      return Status::Unsupported(where + ": descriptors 里出现 set=" + std::to_string(s.set) +
                                 " 的槽位;t2 的抽象只支持 set=0(一个描述符集)");
    }
  }

  // ---- 参数块 ----
  if (desc.has_parameter_buffer) {
    if (desc.parameter_buffer.stride_bytes == 0) {
      return Status::Invalid(where + ": 声明了参数块但 stride_bytes == 0");
    }
    if (desc.parameter_buffer.stride_bytes % 4 != 0) {
      return Status::Invalid(where + ": 参数块 stride_bytes=" +
                             std::to_string(desc.parameter_buffer.stride_bytes) +
                             " 不是 4 的倍数");
    }
    if (desc.parameter_buffer.stage_mask == 0) {
      return Status::Invalid(where + ": 参数块 stage_mask == 0(没有任何阶段能读到它)");
    }
    const u32 known = kDescriptorStageVertex | kDescriptorStageFragment;
    if ((desc.parameter_buffer.stage_mask & ~known) != 0) {
      return Status::Invalid(where + ": 参数块 stage_mask=0x" +
                             std::to_string(desc.parameter_buffer.stage_mask) +
                             " 含未知阶段位(只允许 Vertex=0x1 / Fragment=0x10)");
    }
  } else if (desc.parameter_buffer.stride_bytes != 0) {
    // 半填状态:调用方以为自己声明了参数块,而后端按 has_parameter_buffer=false
    // 不建 —— 症状是"参数读了但没生效"。
    //
    // ⚠️ 判据只能用 stride_bytes,不能用 stage_mask:ParameterBlockDesc::stage_mask
    // 的默认值就是 kDescriptorStageFragment(见 shader_program.h),于是"没声明参数块"
    // 的调用方身上 stage_mask 恒非 0。早先这里把 stage_mask 也当半填证据,结果
    // **每一条**不带参数块的描述都被拒 —— 41 条用例一次红 29 条。默认值不是"填了值"。
    return Status::Invalid(where + ": has_parameter_buffer=false 但 parameter_buffer.stride_bytes=" +
                           std::to_string(desc.parameter_buffer.stride_bytes) +
                           " 非 0 —— 要么把 has_parameter_buffer 置 true,要么把参数块清空");
  }

  // ---- push ----
  if (desc.push_payload_bytes % 4 != 0) {
    return Status::Invalid(where + ": push_payload_bytes=" + std::to_string(desc.push_payload_bytes) +
                           " 不是 4 的倍数");
  }

  // ---- 附件形状(I3)----
  if (desc.attachments.has_depth) {
    return Status::Unsupported(
        where + ": attachments.has_depth=true —— t2 新增的图形管线一律不带深度附件。"
                "目标带深度而管线不带时,每条 vkCmdDraw 都是 VUID-vkCmdDraw-renderPass-02684,"
                "而像素断言照样绿(只有校验层能发现)。既有实体渲染路径请继续走 create_pipeline_for_shape");
  }
  if (desc.attachments.samples == 0 || !is_power_of_two(desc.attachments.samples)) {
    return Status::Unsupported(where + ": attachments.samples=" +
                               std::to_string(desc.attachments.samples) + " 不是 2 的幂");
  }
  if (desc.attachments.color_format == Format::Unknown) {
    return Status::Invalid(where + ": attachments.color_format 未填(Unknown)");
  }

  return Status::Ok_();
}

// ---------------------------------------------------------------- 计划

namespace {

// ProgramPlan 的纯计算体。ring 由调用方给:
//   * 设备态 → program_ring_slots(device)(真值);
//   * 纯计划(default_program_ring_slots())→ DeviceDesc 的默认 3。
// 两条路径共用同一段逻辑,所以单测钉住的规则与设备态逐条相同。
Result<ProgramPlan> plan_with_ring(const ShaderProgramDesc& desc, const device::DeviceCaps& caps,
                                   u32 ring) {
  Status s = validate_shader_program_desc(desc);
  if (!s.ok()) return s;

  ProgramPlan plan;
  plan.compute = desc.compute();

  // 采样数必须在设备支持的档位里。caps 为空(纯软件态/未探测)时按"不限"处理 ——
  // 这与 backend 的 VulkanPipeline::validate 口径一致(它把 sample_mask==0 当不限制)。
  if (!caps.supported_msaa_levels.empty()) {
    const bool ok = std::find(caps.supported_msaa_levels.begin(), caps.supported_msaa_levels.end(),
                              desc.attachments.samples) != caps.supported_msaa_levels.end();
    if (!ok) {
      std::string list;
      for (u32 v : caps.supported_msaa_levels) {
        if (!list.empty()) list += ",";
        list += std::to_string(v);
      }
      return Status::Unsupported("ShaderProgramDesc(" + desc.name + "): attachments.samples=" +
                                 std::to_string(desc.attachments.samples) +
                                 " 不在设备支持列表 {" + list + "} 里");
    }
  }

  plan.texture_slots = desc.declared_texture_slots();
  plan.descriptor_set_count = plan.texture_slots > 0 ? 1u : 0u;

  // 环数 = 后端 in-flight 槽位数(2 或 3)。★ 不是 1(见 I2)。
  // 传进来的是 0 或非 {2,3} 一律拒绝:那是"设备没探测到 / 配置被改坏"，
  // 不能拿 1 或某个默认值顶上去 —— 1 会被上层读成"只有一帧在飞"。
  if (!valid_ring_slots(ring)) {
    return Status::Invalid("ShaderProgramDesc(" + desc.name + "): in-flight 槽位数=" +
                           std::to_string(ring) +
                           " 非法(必须 ∈ {2,3};0 表示设备/同步核心未就绪)");
  }
  plan.ring_slots = ring;

  // push 声明:管线级 range 取各入口声明的**最大值**,而 stage 位只给
  // "真的声明了非空 push 块"的阶段(否则 vkCmdPushConstants-offset-01795)。
  plan.push_payload_bytes = desc.push_payload_bytes;
  plan.push_declared_bytes = 0;
  plan.push_stage_mask = 0;
  const u32 max_push = caps.max_push_constant_size != 0 ? caps.max_push_constant_size : 128u;
  for (const ShaderEntry& e : desc.entries) {
    auto push = reflect::find_push_constants_by_entry(e.entry_point.c_str());
    if (!push.ok()) {
      // validate 已经拦过一遍;走到这里说明反射表在两次查询之间变了 —— 仍按失败处理。
      return Status::Invalid("ShaderProgramDesc(" + desc.name + "): " + push.status().message);
    }
    const reflect::PushConstantSpec* pc = push.value();
    if (pc->size_bytes > plan.push_declared_bytes) plan.push_declared_bytes = pc->size_bytes;
    if (pc->size_bytes > 0) {
      const u32 bit = e.stage == ShaderStage::Vertex
                          ? kDescriptorStageVertex
                          : (e.stage == ShaderStage::Fragment ? kDescriptorStageFragment : 0u);
      plan.push_stage_mask |= bit;
    }
  }
  // 管线声明的 range 必须覆盖"一次要推的数据量",否则该阶段读到未声明的区间。
  // 取两者较大者:payload <= 声明时只声明不扩;payload > 声明时扩到 payload。
  if (desc.push_payload_bytes > plan.push_declared_bytes) {
    plan.push_declared_bytes = desc.push_payload_bytes;
  }
  if (plan.push_declared_bytes > max_push) {
    return Status::Unsupported("ShaderProgramDesc(" + desc.name + "): 需要声明的 push constant=" +
                               std::to_string(plan.push_declared_bytes) + "B,超过设备上限 " +
                               std::to_string(max_push) + "B");
  }
  // 需要推数据,却没有任何阶段声明 push 块 → 自相矛盾(建出来的 range stageFlags 会是 0,
  // VUID-VkPushConstantRange-stageFlags-requiredbitmask)。不替调用方兜成 V|F。
  if (desc.push_payload_bytes != 0 && plan.push_stage_mask == 0) {
    return Status::Invalid("ShaderProgramDesc(" + desc.name + "): push_payload_bytes=" +
                           std::to_string(desc.push_payload_bytes) +
                           " 但所有入口反射出的 push 块都是 0 —— 没有阶段会读它,不该推");
  }

  if (desc.has_parameter_buffer) {
    plan.parameter_stride_bytes = desc.parameter_buffer.stride_bytes;
    plan.parameter_ring_slots = ring;
  } else {
    plan.parameter_stride_bytes = 0;
    plan.parameter_ring_slots = 0;
  }
  return plan;
}

}  // namespace

u32 default_program_ring_slots() {
  // DeviceDesc::in_flight_frames 的默认值(device/types.h)。它**不是**"1 帧在飞"的
  // 退路:纯计划路径只有在拿不到设备时才会用到它,而真值永远来自 program_ring_slots()。
  return device::DeviceDesc{}.in_flight_frames;
}

Result<ProgramPlan> plan_shader_program(const ShaderProgramDesc& desc,
                                        const device::DeviceCaps& caps) {
  return plan_with_ring(desc, caps, default_program_ring_slots());
}

Result<ProgramPlan> plan_shader_program(const ShaderProgramDesc& desc,
                                        const device::DeviceCaps& caps, u32 ring_slots) {
  return plan_with_ring(desc, caps, ring_slots);
}

// ---------------------------------------------------------------- 契约构建器

Result<DeclaredVertexStreams> make_declared_vertex_streams(const char* module, const char* entry,
                                                           const char* stage) {
  const reflect::EntryKey key{module, entry, stage};
  auto layout = reflect::make_vertex_layout(key);
  if (!layout.ok()) return layout.status();
  DeclaredVertexStreams out;
  out.layout = layout.take();
  out.source_entry = reflect::describe_key(key);
  out.reflected = true;
  return out;
}

Result<std::vector<DescriptorSlot>> make_declared_descriptors(const char* module, const char* entry,
                                                              const char* stage) {
  const reflect::EntryKey key{module, entry, stage};
  return reflect::make_descriptor_slots(key);
}

Result<std::vector<DescriptorSlot>> reflect_declared_pipeline_slots(
    const char* module, const std::vector<ShaderEntry>& entries) {
  // 逐入口取反射槽位，按 (set,binding) 并成管线级一张表。
  //
  // 为什么必须是**管线级并集**而不是某个阶段的表：descriptor set layout 由
  // VkPipelineLayout 决定，VS 与 FS 共用同一份。只取 FS 的话，VS 声明在
  // binding 0 的常量块（例如 pbrSceneVSpc）就不在 layout 里 ——
  // VUID-VkGraphicsPipelineCreateInfo-layout-07988，而
  // vkCreateGraphicsPipelines **照样返回成功**，运行时那块常量读到全 0。
  std::vector<DescriptorSlot> merged;
  if (entries.empty()) return merged;

  const char* mod = module != nullptr ? module : "";
  for (const ShaderEntry& e : entries) {
    const char* stage = nullptr;
    switch (e.stage) {
      case ShaderStage::Vertex:
        stage = "vertex";
        break;
      case ShaderStage::Fragment:
        stage = "fragment";
        break;
      case ShaderStage::Compute:
        stage = "compute";
        break;
    }
    if (stage == nullptr) {
      return Status::Invalid(std::string("reflect_declared_pipeline_slots(") + mod +
                             "): 入口 " + e.entry_point + " 的阶段没有对应的反射阶段名");
    }
    auto one = reflect::make_descriptor_slots(reflect::EntryKey{mod, e.entry_point.c_str(), stage});
    if (!one.ok()) return Status(one.status().code, one.status().message);
    for (const DescriptorSlot& s : one.value()) {
      // 找同 (set,binding,kind) 的那条；找不到再看同 (set,binding) 的别的 kind。
      //
      // ★ 键里必须带 kind：Vulkan 允许**不同阶段**对同一 set/binding 声明
      //   不同类型，t34 B 之后 pbr 就是这种形态 ——
      //       pbrSceneVS: set=0 binding=0 = pbrSceneVSpc (UNIFORM_BUFFER, 112B)
      //       pbrSceneFS: set=0 binding=0 = uIrradiance  (COMBINED_IMAGE_SAMPLER)
      //   把它们当成"同一槽位的两种说法"会让 pbr 程序根本建不出来。
      //   VkDescriptorSetLayout 只允许一个 binding 号出现一次，所以最终表里
      //   **同一 (set,binding) 只留一条**，kind 取 UniformBuffer（常量块是
      //   range 下限校验的对象，采样器没有这条约束）。
      const auto same_kind = std::find_if(
          merged.begin(), merged.end(), [&s](const DescriptorSlot& m) {
            return m.set == s.set && m.binding == s.binding && m.kind == s.kind;
          });
      if (same_kind != merged.end()) {
        // 同一描述符被多个阶段看到：数组长度 / 块大小必须一致，否则是 shader
        // 自己自相矛盾；stage_mask 取并集（漏一位就是 07988）。
        if (same_kind->count != s.count ||
            same_kind->uniform_block_bytes != s.uniform_block_bytes) {
          return Status::Invalid(
              std::string("reflect_declared_pipeline_slots(") + mod + "): set " +
              std::to_string(s.set) + " 的 binding " + std::to_string(s.binding) +
              " 在多个入口里被声明成了不同形态 —— kind " +
              std::to_string(static_cast<int>(same_kind->kind)) + "/" +
              std::to_string(static_cast<int>(s.kind)) + "，count " +
              std::to_string(same_kind->count) + "/" + std::to_string(s.count) +
              "，块大小 " + std::to_string(same_kind->uniform_block_bytes) + "/" +
              std::to_string(s.uniform_block_bytes) + "。这不是合并，是两份互相矛盾的声明");
        }
        same_kind->stage_mask |= s.stage_mask;
        continue;
      }

      const auto same_binding = std::find_if(
          merged.begin(), merged.end(), [&s](const DescriptorSlot& m) {
            return m.set == s.set && m.binding == s.binding;
          });
      if (same_binding == merged.end()) {
        merged.push_back(s);
        continue;
      }
      // 同一 binding 上的**另一个描述符**（不同阶段各自读各自的变量）。
      // layout 里只有一条 binding，所以只并阶段位；kind 若换成 UniformBuffer，
      // 顺带把块大小（常量块下限校验要用）带过来。
      same_binding->stage_mask |= s.stage_mask;
      if (s.kind == DescriptorKind::UniformBuffer) {
        same_binding->kind = DescriptorKind::UniformBuffer;
        same_binding->uniform_block_bytes = s.uniform_block_bytes;
        same_binding->count = s.count;
      }
    }
  }
  std::string why;
  if (!validate_descriptor_slots(merged, &why)) {
    return Status::Invalid(std::string("reflect_declared_pipeline_slots(") + mod + "): " + why);
  }
  return merged;
}

Result<std::vector<DescriptorSlot>> make_declared_descriptors(
    const char* module, const std::vector<ShaderEntry>& entries) {
  // 空的 entries 是合法形态(没有阶段的程序由 validate_shader_program_desc 单独拒绝),
  // 这里只回答"要声明哪些描述符":没有入口 → 没有绑定。
  std::vector<DescriptorSlot> merged;
  if (entries.empty()) return merged;

  const char* mod = module != nullptr ? module : "";
  for (const ShaderEntry& e : entries) {
    const char* stage = nullptr;
    switch (e.stage) {
      case ShaderStage::Vertex:
        stage = "vertex";
        break;
      case ShaderStage::Fragment:
        stage = "fragment";
        break;
      case ShaderStage::Compute:
        stage = "compute";
        break;
    }
    if (stage == nullptr) {
      return Status::Invalid(std::string("make_declared_descriptors(") + mod +
                             "): 入口 " + e.entry_point + " 的阶段没有对应的反射阶段名");
    }
    auto one = reflect::make_descriptor_slots(reflect::EntryKey{mod, e.entry_point.c_str(), stage});
    if (!one.ok()) {
      // 单个入口的契约有问题就整体失败:漏掉一个入口的绑定 = 建出一条**少了
      // binding 的 layout**,校验层报 07988 而 vkCreateGraphicsPipelines 照样成功。
      return Status(one.status().code, one.status().message);
    }
    for (const DescriptorSlot& s : one.value()) {
      const auto it = std::find_if(merged.begin(), merged.end(), [&s](const DescriptorSlot& m) {
        return m.set == s.set && m.binding == s.binding;
      });
      if (it == merged.end()) {
        merged.push_back(s);
        continue;
      }
      // 同 (set,binding) 可能被多个阶段看到:种类必须一致,stage_mask 取并集。
      if (it->kind != s.kind) {
        return Status::Invalid(
            std::string("make_declared_descriptors(") + mod + "): set " + std::to_string(s.set) +
            " 的 binding " + std::to_string(s.binding) +
            " 在不同入口里被声明成了不同种类 —— 这不是合并,是两份互相矛盾的声明");
      }
      it->stage_mask |= s.stage_mask;
    }
  }

  // 合并后立刻自检(数组展开已经在 reflect 侧做过,这里只需再查一遍 stage_mask
  // 并集与 binding 上限)。错误信息与 reflect 侧保持同一口径。
  std::string why;
  if (!validate_descriptor_slots(merged, &why)) {
    return Status::Invalid(std::string("make_declared_descriptors(") + mod + "): " + why);
  }
  return merged;
}

ShaderModule make_shader_module_for_entry(const char* embedded_symbol, const std::uint32_t* words,
                                          std::size_t word_count) {
  // 三者**同源**:符号 → 反射条目 → 入口名/阶段;字节码由调用方按同一个 symbol 取。
  // 任何一环缺失都返回 entry_point == nullptr 的模块,让后端的 fail-loud 报出真实原因,
  // 而不是悄悄用 "main" 去撞 pName-00707,也不是拿一段对不上的字节码硬建。
  ShaderModule m{};
  if (embedded_symbol == nullptr || embedded_symbol[0] == '\0') return m;
  if (words == nullptr || word_count == 0) return m;
  for (u32 i = 0; i < reflect::entry_count(); ++i) {
    auto e = reflect::entry_at(i);
    if (!e.ok()) break;
    const reflect::ShaderEntrySpec* spec = e.value();
    if (spec->symbol == nullptr || std::string(spec->symbol) != embedded_symbol) continue;
    if (spec->key.entry == nullptr || spec->key.entry[0] == '\0') return ShaderModule{};
    if (spec->key.stage == nullptr) return ShaderModule{};
    m.spirv = reinterpret_cast<const std::uint8_t*>(words);
    m.size_bytes = word_count * sizeof(std::uint32_t);
    m.entry_point = spec->key.entry;
    const std::string stage(spec->key.stage);
    if (stage == "vertex") {
      m.stage = ShaderStage::Vertex;
    } else if (stage == "fragment") {
      m.stage = ShaderStage::Fragment;
    } else if (stage == "compute") {
      m.stage = ShaderStage::Compute;
    } else {
      return ShaderModule{};  // 表里出现未知阶段:当失败处理,不猜
    }
    return m;
  }
  // 符号没登记:返回空模块(entry_point 为 nullptr)。**不做兜底**。
  return ShaderModule{};
}

// ---------------------------------------------------------------- 环数

u32 program_ring_slots(device::IRenderDevice& device) {
  // 走公共面:L0 的帧同步给出本设备登记的 N 槽环大小。
  // 这与 DeviceDesc::in_flight_frames 是同一个数(见 vulkan_frame_sync.h 的
  // in_flight_count() 注释:"与 VulkanSyncCore::in_flight_ **同值**(同一个真源)")。
  device::IFrameSync* sync = device.frame_sync();
  if (sync == nullptr) return 0;
  const u32 n = sync->in_flight_count();
  return valid_ring_slots(n) ? n : 0;
}

// ---------------------------------------------------------------- 创建(后端注入)

namespace {

// 后端解析器:接收 (device, desc),返回该 device 的 IShaderProgram 实现。
// 与 pipeline_factory_table.cpp 的 g_resolver 同构 —— 存函数指针,不存对象,
// 于是本 TU 静态初始化期没有任何构造顺序问题。
ShaderProgramResolveFn g_program_resolver = nullptr;

}  // namespace

void register_shader_program_factory(ShaderProgramResolveFn fn) { g_program_resolver = fn; }

Result<std::unique_ptr<IShaderProgram>> create_shader_program(device::IRenderDevice& device,
                                                              const ShaderProgramDesc& desc) {
  // 先做**与后端无关**的校验:非法描述在任何后端上都该拿到同一条消息,
  // 也让"没有后端接管"不会掩盖掉"描述本身不合法"。
  Status s = validate_shader_program_desc(desc);
  if (!s.ok()) return s;

  if (g_program_resolver == nullptr) {
    return Status::Unsupported(
        "create_shader_program: 当前进程没有注册 ShaderProgram 的后端实现"
        "(backend/vulkan/vulkan_program.cpp 在设备 init 时经 register_shader_program_factory 注入)。"
        "纯软件态/未初始化的设备无法建管线 —— 不降级为空程序");
  }
  return g_program_resolver(device, desc);
}

}  // namespace magicblocks::resources
