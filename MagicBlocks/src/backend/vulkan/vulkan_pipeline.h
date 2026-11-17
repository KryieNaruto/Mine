// MagicBlocks —— Vulkan 后端:L1 管线(R2 / R4 / G1 / P12)
//
// spec R2 / R4 / C4 / G1 / P12 的落地(plans-l1 §3):
//   - **默认只建 push constant range,不建描述符集布局(R4)**:
//     PipelineDesc::sampled_texture_slots == 0(默认)时 pSetLayouts / setLayoutCount
//     恒为 0,descriptor_set_count() 恒返回 0 —— 这是 Pipeline.UsesPushConstantsOnly
//     的断言点,也是 P0-1「既有 5 张 golden 逐字节不变」的结构性保证。
//   - **P0 纹理采样(裁定 X1)**:sampled_texture_slots > 0 时额外建**恰好 1 个**
//     VkDescriptorSetLayout(single combined image sampler，
//     descriptorCount = sampled_texture_slots),set=0 / binding=slot;
//     并配一个 VkDescriptorPool + 1 个 VkDescriptorSet,由
//     ICommandList::bind_sampled_texture 写入并 vkCmdBindDescriptorSets。
//     **不做** bindless / 纹理数组 / 多集。sampled_texture_slots == 0 的管线
//     不建 pool/set,资源占用与历史完全一致。
//   - **命名槽位表(descriptorSlots,加法扩展)**:PipelineDesc::descriptorSlots 非空
//     时,改为按表建那**同样一个** set=0:每个 DescriptorSlot 一个 binding
//     (descriptorCount 恒 1),descriptorType 一律 COMBINED_IMAGE_SAMPLER,
//     stageFlags 取自槽位的 stage_mask。物理上 cube 与 2D 是同一种描述符类型,
//     区别只在 VkImageView 的种类 + 采样器的 CUBE_COMPATIBLE 位,所以布局不需要
//     为"是不是立方体贴图"分叉 —— 分叉只发生在写入(view 种类校验)这一侧。
//     PBR/IBL 需要"天空盒 cube + 辐照度 cube + 预滤波 cube + BRDF LUT 2D"
//     四个不同用途的槽,单 binding 纹理数组表达不了它们的采样器差异。
//     descriptorSlots 与 sampled_texture_slots **同时非空 → InvalidArgument**:
//     两套语义会把同一个 set 的 layout 说成两种样子,是调用方的 bug,不静默择一。
//   - **polygonMode 恒 VK_POLYGON_MODE_FILL**:RasterState 里根本没有 polygon_mode
//     字段,线框模式既不可表达也不可传进来(R2 明文不支持)。
//   - **无几何/细分着色器**:ShaderStage 只有 Vertex/Fragment/Compute,创建时按
//     "图形/计算"两条互斥规则校验,不需要也不存在"拒绝几何着色器"的分支(G1 结构性保证)。
//   - **P12 全深度状态**:depthTest/depthWrite/depthOp/depthConstWrite 全部落到
//     VkPipelineDepthStencilStateCreateInfo(depthConstWrite 通过 depthBoundsTest +
//     depthBounds 表达"整片恒定深度写入")。
//   - **VkRenderPass 兼容性**:PipelineDesc 里没有附件格式字段(那是 RenderPassDesc
//     的事),因此本类按"L1 的 pass 形状"建一张**兼容的**(compatible)VkRenderPass,
//     供 vkCmdBeginRenderPass 使用;附件格式与 MSAA 在可表达时取自一个可选的
//     AttachmentShape 参数,未给出则用 1 采样 RGBA8 颜色附件(与 L0 离屏目标一致)。
//
// 纯软件态(不给 ctx):做全部参数校验并给出 hash,不建任何 Vk 对象 —— 校验逻辑
// 因此可以在无 Vulkan 设备的 ctest 里被完整覆盖。
#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "backend/vulkan/vk_common.h"
#include "magicblocks/device/result.h"
#include "magicblocks/resources/pipeline.h"
// VulkanContext / backend::Status 别名(见 vulkan_buffer.h 的同一条注释)。
#include "backend/vulkan/vulkan_target.h"

namespace magicblocks::backend {

// L1 VertexFormat → VkFormat。
//
// 公开的理由：UI overlay 那条管线是**手搓** VkGraphicsPipelineCreateInfo 的
// （它不经过 VulkanGraphicsPipeline，为了能在同一个 render pass 里与场景合成），
// 于是享受不到本文件里反射驱动的顶点输入构造。它照样要声明 uiOverlayVS 的
// Location 0/1 索引载体，格式必须与这里**同一份映射**——两处各抄一份 switch，
// 迟早分叉成"L1 管线对、overlay 管线错"这种只在一半路径上发作的畸形 bug。
VkFormat to_vk_vertex_format(resources::VertexFormat f);

using resources::CullMode;
using resources::DepthState;
using resources::FrontFace;
using resources::IPipeline;
using resources::PipelineDesc;
using resources::PrimitiveType;
using resources::ShaderModule;
using resources::ShaderStage;
using resources::u32;
using resources::u64;

// 管线兼容的附件形状(必需,不再有"默认值")。
//
// 历史(2026-11-11 修):这里曾经是 `has_depth = false` 的默认值,而
// `create_pipeline(desc)` 走的正是这个默认构造 → **管线自带 pass 永远没有深度附件**。
// 后果(t2 报告 §3.3.1):
//   1) 任何带深度的目标都与管线 pass 不兼容 → 每帧都退回 create_pass(),
//      `PipelineDesc.samples` 对 render pass 完全无效;
//   2) L1 的 `clear_depth` 标志被静默丢弃;
//   3) 交换链一旦走到复用分支,`finalLayout` 又不是 PRESENT_SRC_KHR → present 全坏。
// 现在形状**必须由调用方按目标真实形状派生**,并在 init() 里做一致性校验;
// 不再有任何"猜一个默认值"的路径。
// 2026-11-11 (t13/g8): the shape value now lives in the public L1 header
// (resources::AttachmentShape) so that L3 can derive shaped pipelines without
// including any backend header. This alias keeps every existing backend call site
// source-compatible; the two definitions are **identical field for field**.
using AttachmentShape = resources::AttachmentShape;

// 图形管线的哈希/生命周期缓存由调用方(设备层)负责;本类只负责"一个 desc → 一个管线"。
class VulkanPipeline final : public IPipeline {
 public:
  // 纯软件态。
  explicit VulkanPipeline(const PipelineDesc& desc);
  // 设备态(建真实 VkPipeline;compute=true 时建计算管线)。
  VulkanPipeline(const VulkanContext& ctx, const PipelineDesc& desc);
  VulkanPipeline(const VulkanContext& ctx, const PipelineDesc& desc,
                 const AttachmentShape& shape);

  ~VulkanPipeline() override;

  VulkanPipeline(const VulkanPipeline&) = delete;
  VulkanPipeline& operator=(const VulkanPipeline&) = delete;

  device::Status init();

  // ------------------------------------------------------------ IPipeline(R2)
  const PipelineDesc& desc() const override { return desc_; }
  bool is_compute() const override { return desc_.compute; }
  // R4 / P0:sampleset 恒不超过 1(本轮不做多集)。
  // 只有"声明了槽位且已经建出布局"才是 1;声明了但尚未 init 是 0。
  u32 descriptor_set_count() const override { return set_layouts_ ? 1u : 0u; }
  u32 sampled_texture_slots() const override { return desc_.sampled_texture_slots; }
  // 槽位总数:旧模型 = sampled_texture_slots;命名槽位表 = 表里声明的槽位数。
  // 基类已有同一份默认实现,这里显式覆写只是为了让"本实现到底走哪条规则"
  // 在头文件里一眼可见(判定逻辑与基类逐字一致)。
  u32 declared_texture_slots() const override {
    return desc_.descriptorSlots.empty() ? desc_.sampled_texture_slots
                                         : static_cast<u32>(desc_.descriptorSlots.size());
  }
  // 实际生效的 push constant 字节数(validate() 失败时保持 0)。
  u32 push_constant_bytes() const override { return push_constant_bytes_; }
  u64 hash() const override { return hash_; }

  // ------------------------------------------------------------ 后端查询(gtest 用)
  bool has_vk_pipeline() const { return vk_pipeline_ != VK_NULL_HANDLE; }
  VkPipeline vk_pipeline() const { return vk_pipeline_; }
  VkPipelineLayout vk_pipeline_layout() const { return vk_layout_; }
  VkRenderPass vk_render_pass() const { return vk_render_pass_; }
  // polygonMode 实测值(恒 VK_POLYGON_MODE_FILL;R2 的"不支持线框"由它断言)。
  static VkPolygonMode polygon_mode() { return VK_POLYGON_MODE_FILL; }
  // 创建时用的附件形状(默认值见 AttachmentShape)。
  const AttachmentShape& attachment_shape() const { return shape_; }
  // 深度状态是否与 desc().depth 完全一致(设备态才会落进 VkPipelineDepthStencilState;
  // 纯软件态恒等于 desc().depth 的规范化结果,便于单测两种态同口径)。
  const DepthState& effective_depth_state() const { return effective_depth_; }
  // R4 的结构性证据:管线布局创建时用的 stage 位。
  u32 push_constant_stage_mask() const { return push_stage_mask_; }
  // 管线的顶点绑定数（来自 desc().vertexLayout.bindings）。
  //
  // 供设备层回放 draw 时判断"这条管线是否需要 binding 0 有缓冲"：
  // 规则 I 之后 gl_VertexIndex/gl_InstanceIndex 是真正的顶点属性，Vulkan 要求
  // 入口引用到的 binding 必须有绑定（VUID-vkCmdDraw-None-04007）。为 0 表示这条
  // 管线不吃顶点输入（例如纯计算式全屏绘制的老形态），无需补绑。
  u32 vertex_binding_count() const {
    return static_cast<u32>(desc_.vertexLayout.bindings.size());
  }

  // ------------------------------------------------------------ P0 描述符集(X1)
  // 设备态且声明了槽位时非空;否则全是 VK_NULL_HANDLE。
  VkDescriptorSetLayout vk_set_layout() const { return set_layouts_; }
  VkDescriptorPool vk_descriptor_pool() const { return desc_pool_; }

  // ---- t15:描述符集按 in-flight 槽位分份 ----
  //
  // 【为什么必须分份】改造前这里只有**一份** VkDescriptorSet(dpci.maxSets=1),却在
  // 录制期直接 vkUpdateDescriptorSets。而提交是异步的(见 submit_device_frame):
  // 第 f 帧提交后 GPU 可能还在跑,第 f+1 帧绑一张**不同的贴图**就会把那一份 set
  // 改写 —— 校验层不报、画面"偶发一帧串色",属于纯未定义行为。
  //
  // 【现在】set 的数量 = 设备的 in-flight 槽位数 N(DeviceDesc::in_flight_frames,
  // 默认 3,合法值 {2,3};取自 IFrameSync::in_flight_count() 这个真源,不新起常量)。
  // 写入与绑定都按**当前槽位**选那一份,在飞的 N 帧各自持有自己的 set,互不覆盖。
  //
  // 槽位数在**第一次需要建描述符对象时**从设备解析并固定。解析不出来(设备未就绪 /
  // 环数不是 {2,3})时按 1 申请 —— 这不是"降级成单份继续跑",因为下面
  // write_sampled_texture()/descriptor_set_for_slot() 会 fail-loud 拒绝越界槽位,
  // 单份 set 永远不会被当成"N 份都在"来用。
  u32 descriptor_ring_slots() const {
    return desc_sets_.empty() ? 0u : static_cast<u32>(desc_sets_.size());
  }
  // 槽位 → 那一份 VkDescriptorSet。越界返回 VK_NULL_HANDLE(不静默夹到 0 号)。
  VkDescriptorSet descriptor_set_for_slot(u32 slot) const {
    return slot < desc_sets_.size() ? desc_sets_[slot] : VK_NULL_HANDLE;
  }
  // 0 号槽的 set(兼容既有调用方:纯软件态/未建 set 时为 VK_NULL_HANDLE)。
  //
  // ⚠️ **不要**在录制/回放路径用它来绑描述符集 —— 那正是 t15 修掉的 bug 形态
  // (永远绑 0 号槽,而写入可能落在别的槽)。录制/回放必须走
  // descriptor_set_for_slot(当前槽位)。
  VkDescriptorSet vk_descriptor_set() const { return descriptor_set_for_slot(0); }
  bool has_descriptor_set() const { return !desc_sets_.empty() && desc_sets_[0] != VK_NULL_HANDLE; }

  // 描述符集一致性探针(测试用):最近一次**写入**落在哪个槽位上。
  // 返回 -1 表示从未写过。它让"两帧在飞各自写自己那份"这件事可观测、可断言 ——
  // 否则只能靠"画面看起来对",而那正是假绿的来源。
  std::int32_t last_written_slot() const { return last_written_slot_; }
  // 写入失败(fail-loud)的次数。测试用它证明探针真的会红。
  std::uint32_t descriptor_write_failures() const { return desc_write_failures_; }
  // 写某个 slot 的 combined image sampler。set 必须是本管线 set_layouts_ 的子集,
  // slot 必须 < sampled_texture_slots(越界 → InvalidArgument)。
  // 注意:VkDescriptorSet 的写入**不要求**命令缓冲处于录制态,但本后端统一由
  // VulkanCommandList 在提交前调用,保证"一帧内最后一次绑定生效"。
  //
  // 两种描述符模型共用这一个函数:
  //   - 旧模型(X1,sampled_texture_slots > 0):`slot` 是**数组下标**,
  //     dstBinding 恒为 0,dstArrayElement = slot;
  //   - 新模型(descriptorSlots 非空):`slot` 是**binding 号**,
  //     dstBinding = slot,dstArrayElement 恒为 0(每个 binding 的
  //     descriptorCount 都是 1)。
  // 两种映射的唯一真相是 descriptor_slots_ 是否为空。
  //
  // cube_compatible(V1 立方体贴图):view 是 VIEW_TYPE_CUBE 时,描述符里的采样器
  // 必须带 VK_SAMPLER_CREATE_FLAG_CUBE_COMPATIBLE_BIT,否则是校验层 ERROR、
  // 采样行为未定义。采样器对象由调用方提供(见 backend::cube_sampler_for),
  // 这里只做"带了该位"的事后校验 —— 不静默替换成一个调用方没要的对象。
  // 同理,新模型下还会校验"绑的东西和布局里声明的 DescriptorKind 一致"
  // (把 samplerCube 绑到 Texture2D 槽 → InvalidArgument,而不是让驱动采样出垃圾)。
  //
  // 【t15:ring_slot】目标 set 由它选(第 ring_slot 份)。越界 ⇒ InvalidArgument,
  // 绝不夹到 0 号 —— "夹到 0"会让两帧同时写同一份 set,而那正是要修的 bug。
  device::Status write_sampled_texture(u32 slot, VkImageView view, VkSampler sampler,
                                       bool cube_compatible = false, u32 ring_slot = 0);

  // t26:把一个 VkBuffer 写成 binding 上的 uniform buffer 描述符。
  //
  // 契约:
  //   - binding 声明必须是 DescriptorKind::UniformBuffer,否则 InvalidArgument
  //     (写到采样器/SSBO 槽上 = VUID-VkWriteDescriptorSet-descriptorType-00324);
  //   - offset 必须是 minUniformBufferOffsetAlignment 的整数倍。这条**必须在这里
  //     校验**:不满足时是校验层 ERROR(VUID-VkWriteDescriptorSet-descriptorType-00315
  //     系列的 offset 要求),而某些驱动会照样接受并读错位置;
  //   - range 必须 >= 该 binding 着色器块的大小(block_bytes_for_binding)。小于块大小时
  //     着色器读越界部分是未定义值,**画面只是"颜色不对"**,极难反推 —— 所以硬失败;
  //   - range == 0 表示"用整块 buffer",此时按 buffer 大小判上一条。
  //
  // data_offset_in_buffer / bytes_used 的命名保持直白:前者是描述符里写的 offset,
  // 后者是描述符里写的 range。两者分离是为了让"写错偏移"这种注入能被单独打靶。
  device::Status write_uniform_buffer(u32 slot, VkBuffer buffer, std::uint64_t data_offset,
                                      std::uint64_t bytes_used, u32 ring_slot = 0);

  // 该 binding 的着色器**块大小**(字节),由反射带来。非 UniformBuffer 槽返回 0。
  // 用于上面 range 下限校验,以及给调用方一个"buffer 该开多大"的真源。
  u32 uniform_block_bytes(u32 binding) const;

  // t15:一次描述符写入的**目标槽位**登记(供 VulkanCommandList 在写入前后
  // 做一致性断言,见 mark_descriptor_slot_held / confirm_descriptor_slot_released)。
  //
  // 为什么要它:pending_slot_ 是"这一次写入打算落哪一份";它必须与
  // descriptor_slot_held(ring_slot) 的检查配对使用 ——
  //   - 检查放在写入**之前**(违反 → fail-loud 返回 Status,不静默覆盖);
  //   - 记账放在提交成功**之后**(GPU 真的开始用它了)。
  // 两者分开是因为"写进 set"本身还不构成 GPU 持有(VkDescriptorSet 的写入不需要
  // 命令缓冲处于录制态);只有 vkQueueSubmit 发出后那一份 set 才可能正在被读。
  void set_pending_descriptor_slot(u32 slot) { pending_desc_slot_ = slot; }
  u32 pending_descriptor_slot() const { return pending_desc_slot_; }
  // 槽位当前是否"被 GPU 持有"(该槽已提交且 fence 尚未确认)。
  // 越界返回 false(越界本身由 write_sampled_texture 报 Invalid)。
  bool descriptor_slot_held(u32 slot) const;
  // 提交成功后调用:把那一位标成"GPU 持有",直到该槽 fence 确认(由 VulkanSyncCore
  // 在 begin_frame / wait_slot_fence / drain 里清)。**必须在 vkQueueSubmit 之后调**,
  // 之前调等于谎报(那一份 set 当时还没有任何 GPU 工作在用)。
  void mark_descriptor_slot_submitted(u32 slot);

  // 【t35】把"这一槽被 GPU 持有"的陈腐标记就地清掉,并把结论回报给调用方。
  //
  // 背景:holds_gpu_data 只在 submit 时置位,只在**该槽**的 fence 被确认时清除
  // (begin_frame / wait_slot_fence / drain)。而设备帧提交路径
  // (submit_command_list → submit_device_frame)自己不复位、不逐帧等待,
  // 于是"上一帧提交完、这一帧还没轮到该槽"的窗口里标记会一直为 true。
  //
  // 这里做的是**探一次**而不是"无条件放行":判据只有一个 —— 该槽的 fence 是否
  // 已经 signaled(vkGetFenceStatus)或压根没有 fence。真还在跑的槽一律返回
  // false,调用方必须换一份写。绝不在这里 vkWaitForFences 长等:那会把
  // CPU/GPU 重叠吃掉,等于退回每帧 waitIdle(R1 禁止)。
  //
  // 返回 true 表示"该槽当前不持有 GPU 数据,可以安全改写"。
  bool try_confirm_slot_released(u32 slot);

  // 该 binding 声明的资源种类。
  //
  // 两种模型都有答案，不是"旧模型一律 nullptr"：
  //   - 新模型：直接查 desc_.descriptorSlots 里声明的那个；
  //   - 旧模型：按 sampled_texture_slots 合成 N 个 Texture2D 槽（见下方
  //     descriptor_slots_ 成员上的说明）。旧模型同样要能被转述成
  //     DescriptorKind —— vulkan_command.cpp 的旧模型路径也走这个函数。
  // 真正返回 nullptr 的只有"该 binding 既没声明也不在合成范围内"。
  const resources::DescriptorSlot* descriptor_slot(u32 binding) const;

  // 这条 binding 在 layout 里是否为 MUTABLE_EXT（= 同号 binding 被多个阶段
  // 用不同类型声明过，见 VulkanContext::mutable_slots）。写描述符时要报
  // MUTABLE_EXT 本身，不能报实际类型。
  bool mutable_binding(u32 binding) const;

  // 校验 PipelineDesc。单测可直接调以拿到具体错误码与 message:
  //   stages 空 → InvalidArgument;图形管线缺 Vertex/Fragment → InvalidArgument;
  //   图形管线混入 Compute → InvalidArgument;计算管线混入 Vertex/Fragment → InvalidArgument;
  //   push_constant_bytes 超限 → Unsupported;samples 非法 → Unsupported。
  // max_push_constant_size == 0 表示"未探测到能力值",此时按 128(移动端下限)判。
  static device::Status validate(const PipelineDesc& desc, u32 max_push_constant_size,
                                 u32 supported_samples_bitmask);

 private:
  struct StageModule {
    ShaderStage stage = ShaderStage::Vertex;
    const std::uint8_t* spirv = nullptr;
    std::size_t size_bytes = 0;
  };

  device::Status build_graphics();
  device::Status build_compute();
  device::Status create_render_pass();

  VulkanContext ctx_{};
  bool has_ctx_ = false;
  PipelineDesc desc_{};
  AttachmentShape shape_{};

  u32 push_constant_bytes_ = 0;
  u32 push_stage_mask_ = 0;
  // 注意：这里曾经有 warn_push_mask_fallback_。它只服务于那条已被删除的
  // "V|F 退回"分支（见 vulkan_pipeline.cpp 里 init() 的说明），分支没了就不再需要。
  u64 hash_ = 0;
  DepthState effective_depth_{};

  VkPipeline vk_pipeline_ = VK_NULL_HANDLE;
  VkPipelineLayout vk_layout_ = VK_NULL_HANDLE;
  VkRenderPass vk_render_pass_ = VK_NULL_HANDLE;
  std::vector<VkShaderModule> vk_modules_;

  // P0(X1):sampled_texture_slots > 0 时才建。set=0,binding=0..slots-1。
  VkDescriptorSetLayout set_layouts_ = VK_NULL_HANDLE;
  VkDescriptorPool desc_pool_ = VK_NULL_HANDLE;
  // 按 in-flight 槽位分份的描述符集(见上方 descriptor_ring_slots 的长注释)。
  std::vector<VkDescriptorSet> desc_sets_;
  std::int32_t last_written_slot_ = -1;
  std::uint32_t desc_write_failures_ = 0;
  // 最近一次写入的目标槽位(0 也是合法值,所以用 "已提交过" 之外的方式区分:
  // has_pending_desc_slot_ 才是"有没有登记过")。
  u32 pending_desc_slot_ = 0;
  bool has_pending_desc_slot_ = false;
  // 生效的描述符槽位表(两份来源互斥,见 create_descriptor_objects):
  //   - desc_.descriptorSlots 非空 → 原样拷一份到这里;
  //   - 否则按 sampled_texture_slots 合成 N 个 Texture2D 槽(binding=i, stage=VF)。
  // 空 = 本管线不声明任何描述符(不建 set)。
  std::vector<resources::DescriptorSlot> descriptor_slots_;

  // t26 变异证明支撑:把 UBO 描述符的 descriptorType 故意写成 STORAGE_BUFFER。
  //
  // 为什么以成员形式存在而不是让测试改源码:阴性对照要能**单独跑一次**、
  // 每次都留下原始输出,而不是改一处源码、重建、再改回来 —— 那种做法里
  // "到底跑的是哪个版本"无法自证。
  //
  // 默认 false,正常路径一字不差;仅测试显式打开。
  bool uniform_write_uses_storage_type_ = false;

 public:
  // 仅供测试的注入点(见上一条成员的说明)。生产代码不得调用。
  void set_uniform_write_uses_storage_type_for_test(bool v) { uniform_write_uses_storage_type_ = v; }

 private:
  // 建描述符集的对象(顺序与销毁相反)。
  device::Status create_descriptor_objects();
  // 描述符环的槽位数 N(= 设备的 in-flight 槽位数,取自 VulkanSyncCore 这个真源)。
  // 解析不到时返回 1(纯软件态 / 设备未就绪:那种情况下没有异步提交,1 份就是对的)。
  u32 resolve_descriptor_ring_slots() const;

  // 纯软件态下"已创建"的标记(hash/校验通过即为 true)。
  bool soft_ready_ = false;
};

// 把 desc 算成一个稳定的 64 位哈希(命令流按它去重;纯函数,单测可直接调)。
u64 hash_pipeline_desc(const PipelineDesc& desc);

// 把 desc + 附件形状算成哈希。**基础哈希仍是 hash_pipeline_desc(desc)**,
// 附件形状只作为附加信息混合进来 —— 即"同一 desc 不同附件形状"得到不同 hash,
// 而"同一 desc 且形状为默认值"保持与历史 hash 完全一致(不破坏既有命令流 golden)。
//
// 为什么需要:VkPipeline 与 VkRenderPass 必须兼容。L1 的 create_pipeline(desc) 用
// 默认形状 {RGBA8, 无深度} 建 pass,管线就绑不进"带深度附件"的 pass。
// L3 的渲染器要画 3D(深度),所以必须让管线按目标形状建 pass。
u64 hash_pipeline_desc_with_shape(const PipelineDesc& desc, const AttachmentShape& shape);

}  // namespace magicblocks::backend
