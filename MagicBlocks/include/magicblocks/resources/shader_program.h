// MagicBlocks SDK —— L1 **Shader 抽象**:把 VkPipelineLayout / VkDescriptorSetLayout /
// VkPipeline 三件套收进一个「描述 + 创建 + 查询」的接口,上层(L2/L3/UI)不见任何 Vk*。
//
// ============================================================================
// 这个文件**不**再开一套命令口
// ============================================================================
//
// 录制/提交面已经在 resources/command.h 里定死了:
//   bind_pipeline / bind_vertex_buffer / bind_index_buffer / draw / draw_indexed /
//   draw_instanced / push_constants / bind_sampled_texture(_at) / bind_sampled_cube /
//   sync_resources
//
// 本文件只负责三件事:
//   描述 : ShaderProgramDesc(入口 + 顶点流 + 资源布局 + 参数块 + 附件形状)
//   创建 : create_shader_program(device, desc)  /  plan_shader_program(desc, caps)
//   查询 : IShaderProgram::query() 里的那组布尔与计数
//
// 谁要是往这里加 `dispatch(...)` / `bind_xxx(...)`,就是在开第二套命令口 —— 不要。
//
// ============================================================================
// 三条不变量(每一条都对应一次真实事故,改之前先读)
// ============================================================================
//
// 【I1】参数变更是**数据变更**,绝不改管线键。
//   IPipeline::hash() 是纯函数 hash_pipeline_desc / hash_pipeline_desc_with_shape 的结果,
//   只认"结构" —— SPIR-V 指纹 + 顶点流 + 混合/深度/光栅 + 附件形状。
//   基色/粗糙度/金属度/贴图/相机矩阵**不进** key:同一份 SPIR-V + 同一份固定功能状态
//   = 一条管线。反过来做(拿"含参数值的材质哈希"当管线键)的症状是画面完全正常、
//   只有管线切换次数暴涨 —— 纯性能退化,肉眼永远发现不了。
//   ★ 与此配套的硬约束:PipelineDesc::push_constant_bytes 是**按管线一份**的 range,
//     它覆盖该管线所有阶段的声明(反射里的 max),**不是某个阶段的字段布局**。
//     本文件把"一次 push 多大"与"管线声明多大"分开表达(push_payload_bytes vs
//     push_declared_bytes),就是为了让前者随便变、后者不变。
//
// 【I2】in-flight 轮数由设备说了算,抽象里不许有"只有 1 帧在飞"的隐含假设。
//   DeviceDesc::in_flight_frames 默认 3,必须 ∈ {2,3}。
//   描述符写入(描述符集 / 参数块)必须**按槽位**来:同一份 set 在 GPU 还在读它的时候
//   被 CPU 改写,是典型的"画面有一帧串色"—— 不报错、不可复现、只在多帧并行时才出现。
//   所以本文件把周期性资源显式建模成 RingMode,并把该后端实际用了几组
//   (ProgramPlan::ring_slots / PipelineQuery::ring_slots)做成可查询的量。
//
// 【I3】t2 新增的图形管线一律**不带深度附件**。
//   ShaderProgramDesc::attachments.has_depth 必须为 false;validate/plan 见 true 直接
//   Unsupported,不替调用方猜。
//   理由:管线自带的 render pass 必须与设备帧提交时的 pass **逐项**兼容
//   (vulkan_device_frame.cpp 的 pass_compatible:has_depth / samples / 格式 / clear 标志)。
//   而 TargetDesc::with_depth 的默认值是 **true**(device/types.h)。一旦目标带深度而管线
//   不带,每条 vkCmdDraw 都是 VUID-vkCmdDraw-renderPass-02684,**像素断言照样绿** ——
//   只有校验层能发现。所以"不带深度"在这里是显式契约 + 可查询位,不是一个默认值。
//   既有实体渲染路径(l3_cli / fsk_cli / model_cli / ui_cli)的 with_depth=true 不在此列。
#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "magicblocks/device/result.h"
#include "magicblocks/device/types.h"
#include "magicblocks/resources/command.h"
#include "magicblocks/resources/descriptor.h"
#include "magicblocks/resources/handles.h"
#include "magicblocks/resources/pipeline.h"

namespace magicblocks::device {
class IRenderDevice;
struct DeviceCaps;
}  // namespace magicblocks::device

namespace magicblocks::resources {

using device::Format;
using device::Result;
using device::Status;
using device::u32;
using device::u64;

class IPipeline;

// 从嵌入符号取一份着色器字节码 —— 本抽象只让调用方给入口**名字**
// (ShaderEntry::entry_point),由实现把它变成 (SPIR-V 指针, 长度, OpEntryPoint 名)
// 三者同源的一份模块。
//
// ⚠️ 为什么必须**由调用方把字节码交进来**:SPIR-V 是 `shaders/generated/` 里
//    `magicblocks::shaders::kXxx[]` 形式的 C++ 数组,只能在**链接期**按符号名取到;
//    runtime 里没有"按字符串查符号"的手段(那需要 dlsym/GetProcAddress + 导出装饰名,
//    而且静态库链接时未引用的符号会被直接丢掉)。所以解析顺序是固定的:
//     符号名(反射表) → 调用方查生成的 SPIR-V 表 → 交给本函数
//   本函数负责把**另外两环**补上并从反射表复核:长度(字×4)与 OpEntryPoint 名。
//   symbol 与 entry 都由反射表给出,于是"字节码 ↔ 入口名"不会再各说各话
//   (pName-00707 的成因)。
//
// 任何一环对不上 → 返回 entry_point == nullptr 的模块,**绝不**退回 "main"。
ShaderModule make_shader_module_for_entry(const char* embedded_symbol, const std::uint32_t* words,
                                          std::size_t word_count);

// ---------------------------------------------------------------- 入口

// 一个着色器入口:**阶段 + OpEntryPoint 名字**。
//
// 为什么只给名字、不给 SPIR-V 指针:反射表(magicblocks_shader_reflection.h)里
// 一条入口同时握着 (模块, 入口名, 阶段, C++ 符号) 四元组,SPIR-V 字节由符号直接
// 取到。让调用方自己 reinterpret_cast 字节数组,等于把"符号名 ↔ OpEntryPoint 名"
// 再手抄一遍 —— 抄错一个字母就被校验层判 pName-00707(entry point not found),
// 而真正的错在调用点、不在管线创建。
struct ShaderEntry {
  ShaderStage stage = ShaderStage::Vertex;
  // OpEntryPoint 名字,如 "l3SceneVS" / "pbrSceneFS"。空 → Invalid(不退回 "main")。
  std::string entry_point;

  bool operator==(const ShaderEntry& o) const {
    return stage == o.stage && entry_point == o.entry_point;
  }
  bool operator!=(const ShaderEntry& o) const { return !(*this == o); }
};

// ---------------------------------------------------------------- 参数块
//
// 为什么不把参数塞进 push constant:移动端只保证 128 字节,而 PbrPushConstants
// 已经是 **112 字节**,只剩 16 字节余量。再往里塞材质/环境参数,第一台换手机的
// 设备就会读到未声明的区间(VUID-vkCmdPushConstants-offset-01796 那一族),
// 症状只是"颜色/光照不对"。
//
// 所以参数(材质、逐帧相机、逐对象数据)走**内存块**:本描述只声明"这块内存
// 长什么样、分几段(ring)",不创建 buffer —— buffer 归 IBuffer / 上传路径。
struct ParameterBlockDesc {
  // 一段的字节数。描述里给了参数块(has_parameter_buffer=true)时**必须** > 0,
  // 且必须是 4 的倍数(与 push constant / 顶点属性的对齐要求同口径)。
  u32 stride_bytes = 0;
  // 可见阶段位(与 kDescriptorStageVertex / kDescriptorStageFragment 同口径)。
  u32 stage_mask = kDescriptorStageFragment;

  bool operator==(const ParameterBlockDesc& o) const {
    return stride_bytes == o.stride_bytes && stage_mask == o.stage_mask;
  }
  bool operator!=(const ParameterBlockDesc& o) const { return !(*this == o); }
};

// 周期性资源的复制粒度。
enum class RingMode : std::uint8_t {
  Static = 0,    // 全帧共用一份(启动期写一次的只读常量)
  PerFrame = 1,  // 每帧/每槽一份(GPU 可能还在读上一帧那一份;见 I2)
};

// ---------------------------------------------------------------- 顶点流
//
// 顶点流是**着色器的原样形状**(来自反射),不是材质/网格的具体数据:一次绘制
// 用哪个缓冲是命令面(bind_vertex_buffer)的事。
//
// 为什么还要它在描述里:管线必须按着色器声明的 binding/stride/属性建,
// 否则"36 字节步长读 48 字节顶点"这类错位会静默炸开(2026-11-14 的真实事故)。
// 真正的布局只能经 make_declared_vertex_streams(entry, caps) 从反射生成,
// 手写 stride/offset 这条路在这里是封闭的(见文件末尾的构造器)。
struct DeclaredVertexStreams {
  // 顶点布局(resources/pipeline.h 的 VertexLayout;着色器形状,非数据)。
  VertexLayout layout;
  // 说明性来源:哪个入口产生了这份布局(错误信息与对账用)。
  std::string source_entry;
  // 是否已经过反射产出(只有 true 的流会被接受)。
  bool reflected = false;
};

// ---------------------------------------------------------------- 描述

struct ShaderProgramDesc {
  // 名字:只进日志/错误信息/查询结果。**不参与**管线键(见 I1)。
  std::string name;

  // 入口:图形管线要 Vertex+Fragment,计算管线只要 Compute。
  std::vector<ShaderEntry> entries;

  // 顶点流(图形管线;计算管线必须为空 = reflected=false 且 layout 为空)。
  DeclaredVertexStreams vertex_streams{};

  // 资源布局:声明了哪些采样纹理槽位(复用 descriptor.h 的 DescriptorSlot)。
  // 空 = 不建描述符集(descriptor_set_count()==0,与 R4/X1 的既有行为一致)。
  // 与 PipelineDesc::descriptorSlots 同一套语义,一行不改地转过去。
  std::vector<DescriptorSlot> descriptors;
  RingMode descriptors_ring = RingMode::PerFrame;

  // 参数块(可选;不用就保持 has_parameter_buffer=false 与全零)。
  ParameterBlockDesc parameter_buffer{};
  bool has_parameter_buffer = false;

  // 附件形状:颜色格式 + 采样数。**has_depth 必须是 false**(I3)。
  // 采样数必须等于该形状真实生效的采样数(后端、目标、管线三者同口径)。
  AttachmentShape attachments{};

  // 一次 push 的数据量(字节)。**可变**;它不是管线声明,进不了 key。
  u32 push_payload_bytes = 0;

  // 固定功能状态:它们**是**管线键的一部分。
  BlendState blend{};
  DepthState depth{};
  RasterState raster{};
  PrimitiveType primitive = PrimitiveType::TriangleList;

  bool compute() const {
    return entries.size() == 1 && entries[0].stage == ShaderStage::Compute;
  }

  // 该描述声明的采样纹理槽数(0 = 不建描述符集)。
  u32 declared_texture_slots() const { return static_cast<u32>(descriptors.size()); }
};

// ---------------------------------------------------------------- 计划/查询

// 一个描述在给定能力下会变成什么 —— **纯函数**的预测,不碰设备。
//
// 存在的理由:上层(L3 的 IShaderLibrary / UI 材质面板)要在真正建管线之前就知道
// "这条管线要不要描述符集、声明多少 push、用几组环",而不是建完再猜;单测也可以
// 在无 Vulkan 设备的 ctest 里直接钉住它。create_shader_program 建完会断言
// query() 与 plan 一致 —— 预测与实现不允许分叉。
struct ProgramPlan {
  bool compute = false;
  // 采样纹理槽(与 desc.descriptors 同序;legacy 槽位由后端按 sampled_texture_slots 合成)。
  u32 texture_slots = 0;
  // 描述符集数:0 或 1(L1 的上限,见 descriptor.h)。
  u32 descriptor_set_count = 0;
  // 该布局用了几组周期性资源 = 后端 in-flight 槽位数(2 或 3)。★ 不是 1(见 I2)。
  u32 ring_slots = 0;
  // 一次 push 的数据量(>0 时后端保证会建 push constant range)。
  u32 push_payload_bytes = 0;
  // 管线**声明**的 push constant range 字节数(反射里各阶段声明的最大值)。
  u32 push_declared_bytes = 0;
  // 声明了 push 块的阶段位(不声明就不该有这一位,否则 vkCmdPushConstants-offset-01795)。
  u32 push_stage_mask = 0;
  // 参数块(无参数块时全 0)。
  u32 parameter_stride_bytes = 0;
  u32 parameter_ring_slots = 0;

  bool operator==(const ProgramPlan& o) const {
    return compute == o.compute && texture_slots == o.texture_slots &&
           descriptor_set_count == o.descriptor_set_count && ring_slots == o.ring_slots &&
           push_payload_bytes == o.push_payload_bytes &&
           push_declared_bytes == o.push_declared_bytes &&
           push_stage_mask == o.push_stage_mask &&
           parameter_stride_bytes == o.parameter_stride_bytes &&
           parameter_ring_slots == o.parameter_ring_slots;
  }
  bool operator!=(const ProgramPlan& o) const { return !(*this == o); }
};

// 从管线取回"它到底长什么样",供上层做校验与诊断(UI 的材质面板也要这份数据)。
// 全部是值类型,零 Vk*。
struct PipelineQuery {
  std::string name;
  bool compute = false;

  // ---- 采样纹理槽 ----
  std::vector<DescriptorSlot> texture_slots;
  u32 descriptor_set_count = 0;
  // ★ 该布局实际用了几组周期性资源(= 后端 in-flight 槽位数,2/3)。
  u32 ring_slots = 0;

  // ---- 参数块 ----
  bool has_parameter_buffer = false;
  u32 parameter_stride_bytes = 0;
  u32 parameter_ring_slots = 0;
  u32 parameter_stage_mask = 0;

  // ---- push constant(range 是管线一份)----
  u32 push_payload_bytes = 0;
  u32 push_declared_bytes = 0;
  u32 push_stage_mask = 0;

  // ---- 附件形状(后端按**建出来的 pass** 如实报告)----
  Format color_format = Format::RGBA8_UNORM;
  // ★ t2 的管线恒为 false(I3)。查询位存在的意义就是让"不小心带了深度"可被断言抓到。
  bool has_depth = false;
  u32 samples = 1;

  // 管线键(纯函数 hash_pipeline_desc_with_shape 的结果;见 I1)。
  u64 hash = 0;
};

// ---------------------------------------------------------------- 接口

class IShaderProgram {
 public:
  IShaderProgram(const IShaderProgram&) = delete;
  IShaderProgram& operator=(const IShaderProgram&) = delete;
  virtual ~IShaderProgram() = default;

  // 录制命令面要的管线对象(见 command.h 的 bind_pipeline)。
  // 本类**不**提供自己的 bind/draw —— 命令面只有一套。
  virtual IPipeline* pipeline() const = 0;

  // 管线键(= pipeline()->hash())。同一个键永远指向"同一份 SPIR-V + 同一份结构状态";
  // 描述符布局(descriptors)变了会换键,而参数**值**变了不会(见 I1)。
  virtual u64 pipeline_key() const = 0;

  // 校验"这条管线能不能录进这个目标形状":颜色格式 / 采样数 / 是否带深度逐项比较。
  // 不匹配 → Invalid,消息里列出双方逐项差异(光栅器要求逐项相等,否则 vkCmdDraw
  // 被静默丢弃,只留一张清屏色)。
  virtual Status check_target(const AttachmentShape& target) const = 0;

  // 描述 + 创建 + 查询 里的"查询"部分。
  virtual const PipelineQuery& query() const = 0;

  // 预测(与 query() 的期望值同源)。建管线前就能问"要不要描述符集 / 声明多少 push / 几组环"。
  virtual const ProgramPlan& plan() const = 0;

  // 描述符组在第 slot 个槽位上**是否会被 CPU 改写**。
  // Static 布局任何槽位都不可写(只读常量);PerFrame 在 slot < ring_slots 时可写。
  virtual bool descriptor_ring_writable(u32 slot) const = 0;

 protected:
  IShaderProgram() = default;
};

// ---------------------------------------------------------------- 校验 / 计划 / 创建

// 纯校验:不碰设备、不建管线,只按描述本身判合法性。
//   - 入口为空 / 阶段重复 / 图形管线缺 VS 或 FS / 计算管线混入其它阶段 → Invalid
//   - 入口名形如 "main" 或空 → Invalid(必须用反射表里的 OpEntryPoint 名)
//   - attachments.has_depth → Unsupported(I3:t2 的图形管线不带深度)
//   - samples 为 0 / 不是 2 的幂 → Unsupported
//   - 顶点流没有经过反射产出、或计算管线带了顶点流 → Invalid
//   - descriptors 非法(见 validate_descriptor_slots)→ Invalid
//   - 参数块给了但不是 4 的倍数 / stride 为 0 / stage_mask 为 0 → Invalid
//   - push_payload_bytes 不是 4 的倍数 → Invalid
Status validate_shader_program_desc(const ShaderProgramDesc& desc);

// 纯计划:校验通过后,按设备能力算出 ProgramPlan(不碰设备、不建管线)。
//
// 环数(in-flight 槽位数)是唯一需要外部回答的量:
//   * 三参数版由调用方**显式**给(设备态给 program_ring_slots(device) 的真值);
//   * 两参数版用 default_program_ring_slots()(= DeviceDesc 的默认值 3),供
//     "还没有设备"的预检/单测使用 —— 它**不是**"1 帧在飞"的退路。
// 传入 0 / 非 {2,3} 一律 Invalid:不拿默认值顶替,更不允许悄悄变成 1(见 I2)。
Result<ProgramPlan> plan_shader_program(const ShaderProgramDesc& desc, const device::DeviceCaps& caps);
Result<ProgramPlan> plan_shader_program(const ShaderProgramDesc& desc, const device::DeviceCaps& caps,
                                        u32 ring_slots);

// 两参数版 plan_shader_program 用的环数 = DeviceDesc{} 的 in_flight_frames(默认 3)。
u32 default_program_ring_slots();

// 按描述建一个 ShaderProgram。
//
// 不在这里 waitidle(见 R1):管线创建是一次性动作,但它与在飞的 N 帧**并行**。
// N 槽 fence 环保证"新管线最早在第 N+1 帧被用上,那时前 N 帧已经录完并提交"。
// 所以创建路径**不等待任何 fence**,也不许为此新增"等全部帧完成"的同步点。
// 销毁路径归 IPipeline 的析构(它等的是 wait_device_frames_idle —— 排空本设备
// 登记过的提交,不是 vkDeviceWaitIdle)。
//
// 失败必须是明确原因(D8):缺入口 / 反射表里没有 / samples 不支持 / 带深度 /
// push 超限 / 描述符槽位非法 / 参数块不可表达 —— 一律不降级。
Result<std::unique_ptr<IShaderProgram>> create_shader_program(device::IRenderDevice& device,
                                                              const ShaderProgramDesc& desc);

// ---------------------------------------------------------------- 契约构建器

// 从**反射**生成顶点流形状。
//
// vertex_entry 必须形如 (模块, 入口名, 阶段),例如
//   ShaderEntryRef{"scene", "l3SceneVS", "vertex"}
// 布局由 reflect::make_vertex_layout 产出(它内部会过 validate_vertex_layout_shape)。
//
// 为什么没有"手写布局"的重载:反射是唯一权威,手写 stride/location 正是
// 2026-11-14 "实例流整体从 4 平移到 8、零报错空图"的成因。想造形状,请改 shader。
Result<DeclaredVertexStreams> make_declared_vertex_streams(const char* module, const char* entry,
                                                           const char* stage);

// 从反射生成描述符槽位表(采样纹理 + 只读结构化缓冲)。语义见
// reflect::make_descriptor_slots:只接受 set 连续从 0 起、COMBINED_IMAGE_SAMPLER
// 或 STORAGE_BUFFER 的绑定;cube / 2D / SSBO 分槽;数组绑定按 count 展开成 N 个独立槽位。
//
// ⚠ 单入口版本**只回答一个入口**需要什么。**整条管线**的需要见下面的重载 ——
// 一条管线的 layout 必须覆盖它所有阶段用到的全部绑定,而每个阶段只反射得出自己的那部分
// (pbr 的 7 个采样槽全在 FS、uiOverlay 的 SSBO 全在 VS)。拿单入口的表去建 layout,
// 校验层会报
//   VUID-VkGraphicsPipelineCreateInfo-layout-07988
// ("uses descriptor ... but the binding was not declared"),
// 而 vkCreateGraphicsPipelines **照样返回成功** —— 只在画面上表现为"纹理是黑的/UI 是空的"。
Result<std::vector<DescriptorSlot>> make_declared_descriptors(const char* module, const char* entry,
                                                              const char* stage);

// 从反射生成**整条管线**的描述符槽位表:把 entries 里每个入口的绑定并起来。
//
// 合并规则(不是简单拼接):
//   - 按 (set, binding) 去重 —— 两个阶段看到同一个 binding 时**只保留一份**;
//   - 同一 (set, binding) 上各阶段的 stage_mask 取**并集**:VS 与 FS 都读的槽位,
//     layout 里的 stageFlags 必须同时包含两者,否则另一阶段读到的是未声明绑定;
//   - 同一 (set, binding) 上种类冲突(Cube vs Texture2D vs StorageBuffer)直接
//     InvalidArgument —— 那不是"合并",是两份互相矛盾的声明,建出来必然错一个;
//   - 空 entries → 空表(合法:没有描述符的管线)。
//
// entries 是 (阶段, 入口名) 的列表,模块由 module 给出(过渡期模块=文件名)。
Result<std::vector<DescriptorSlot>> make_declared_descriptors(
    const char* module, const std::vector<ShaderEntry>& entries);

// 从反射生成**整条管线**的槽位表,口径与 make_declared_descriptors 相同,但
// **逐项核对** kind / count / uniform_block_bytes,而不是只比 kind。
//
// t34 B(push constant 全量迁 UBO)之后,常量块从"管线级的 push range"变成了
// "set=0 的某条 binding"。它出现在 layout 里的唯一途径就是这张表 —— 而漏掉的
// 后果是 VUID-VkGraphicsPipelineCreateInfo-layout-07988:
// vkCreateGraphicsPipelines **照样返回成功**,运行时那块常量读到全 0
// (相机不动、IBL 全黑),没有任何报错。所以这条路径不能慢慢漂移。
//
// 与 make_declared_descriptors 的差别只有一处:同 (set,binding) 被多个阶段看到时,
// 除了 kind 还要比 count(数组长度)与 uniform_block_bytes(块大小);对不上直接
// InvalidArgument,不替任何一方兜底。
Result<std::vector<DescriptorSlot>> reflect_declared_pipeline_slots(
    const char* module, const std::vector<ShaderEntry>& entries);

// 设备侧的"这个着色器程序 / 这条管线用了几组周期性资源"。
//
// 实现口径:后端 in-flight 槽位数(来自 DeviceDesc::in_flight_frames,2 或 3),
// 经 L0 的 IFrameSync::in_flight_count() 读出(与 VulkanSyncCore::in_flight_ 同值)。
// **绝不允许**返回 1 来"表示静态" —— 1 会被上层读成"只有一帧在飞",那正是 I2
// 要防的隐含假设。静态布局用 RingMode::Static 表达,不靠环数。
// 设备/同步核心未就绪 → 0(调用方必须当失败处理,不能拿默认值顶替)。
u32 program_ring_slots(device::IRenderDevice& device);

// ---------------------------------------------------------------- 后端注入(L0 → L1 单向)

// 后端实现 create_shader_program 的函数指针类型。
//
// 分层方向与 IPipelineFactory 完全一致:本头只声明"形状",后端在设备 init 时把自己的
// 实现交进来(resources::register_shader_program_factory),create_shader_program 内部
// 只经由这个指针转发。于是:
//   * 公共面(本头)与 src/resources/shader_program.cpp **零** Vk*(G3 扫得过);
//   * "创建"这个入口在 L1 有且只有一处,后端不存在第二个 create_shader_program;
//   * 没有后端接管时返回 Unsupported,**不**降级为空程序。
using ShaderProgramResolveFn = Result<std::unique_ptr<IShaderProgram>> (*)(
    device::IRenderDevice&, const ShaderProgramDesc&);

// 注册后端解析器(设备初始化时调用一次;传 nullptr 撤销)。
void register_shader_program_factory(ShaderProgramResolveFn fn);

}  // namespace magicblocks::resources
