// MagicBlocks SDK —— L1 命令列表(R3)
//
// 设计约束(spec R3 / §5.2 / §6.3 / G5, plans-l1 §3):
//   - **R3 的 11 类核心命令** + **P0 的 1 个纹理采样绑定(裁定 X1,共 12 个方法)**:
//     bind_pipeline / bind_vertex_buffer / bind_index_buffer /
//     draw / draw_indexed / draw_instanced / push_constants / set_viewport /
//     set_scissor / begin_pass / end_pass,加上第 12 个 bind_sampled_texture。
//     R3 列的 11 个是**能力**;X1 裁定把"绑定采样器"作为 bindPipeline 职责的
//     自然扩展加进来(纹理是逐 draw 的,塞进 RenderPassDesc 会埋坑)。
//     除这 12 个之外,多余的便捷命令一律不加 —— 每多一条就要在 L2 命令流
//     格式里多一个 op 编号。
//
//   ★ t26 起了第 13 个:bind_uniform_buffer(见该方法的契约注释)。这个文件
//     自己的"一律不加"和"参数类禁止 push constant"(用户裁定 #3)撞上了 ——
//     不加,参数类数据就没有合法的上传通道。加的时候做了两个选择,下一个人
//     必须知道:
//
//     1) **按资源种类各一条**,不是一条通用的 bind_buffer(binding, usage)。
//        理由:这一轮要证明的是"参数能经 UBO 到 GPU",不是设计 descriptor
//        通用模型;通用模型需要真实第二个消费者的形状才能设计对,而 UBO 是
//        第一个。SSBO 虽然已有描述符种类,却没有任何公开绑定入口
//        (vulkan_ui_overlay.cpp:689 是手写的 VkDescriptorBufferInfo,绕过去)
//        —— 也就是说 "通用抽象" 的真需求今天还不成形。
//     2) 因此**留下了明确的债**:SSBO 绑定入口若将来要加,现在是"复制
//        bind_uniform_buffer 改一个 DescriptorKind + 一个 CommandOp",不是
//        复用。复制到第二条时就该抽象了:届时把两条合并成
//        bind_buffer(binding) + 由管线声明的 DescriptorKind 决定语义(调用方
//        本来就不需要知道种类 —— 种类是 shader 的属性,不是绑定方的选择)。
//        判据:什么时候调用方会因为"我拿到的是 IBuffer 但不确定它该当 UBO 还是
//        SSBO"而写分支,什么时候就该抽象。
//   - **命令流记录偏移而不是指针(M3 / spec §5.2)**:每个接受资源的命令都收
//     ResourceId(值语义),录制层把它压成紧凑整数存进命令流,回放时同一
//     page_id/offset 指向同一片内存。
//   - **单队列单线程录制(G5)**:不做命令缓冲并发录制保护;跨帧复用由
//     IFrameSync 的槽位 fence 负责。
//   - begin_pass / end_pass 的 render area 必须落在 IRenderTarget 的附件内,
//     越界 → InvalidArgument(离屏是 golden 的唯一来源,不允许"画到边界外"被静默裁剪)。
#pragma once

#include <cstdint>

#include "magicblocks/device/render_target.h"
#include "magicblocks/device/result.h"
#include "magicblocks/device/types.h"
#include "magicblocks/resources/descriptor.h"
#include "magicblocks/resources/handles.h"

namespace magicblocks::resources {

using device::Extent2D;
using device::Format;
using device::IRenderTarget;
using device::Result;
using device::Status;
using device::u32;
using device::u64;

class IBuffer;
class ICommandList;
class IPipeline;

// ---------------------------------------------------------------- 附件与 pass(R3)

// 一次 pass 要写哪些附件。clear=false 时保留目标已有内容(离屏叠加/合成常用),
// clear=true 且 clear_color_rgba 有效时先清色。
struct RenderPassDesc {
  IRenderTarget* target = nullptr;          // 必填;nullptr → InvalidArgument
  bool clear_color = true;
  float clear_color_rgba[4] = {0.0f, 0.0f, 0.0f, 1.0f};
  bool clear_depth = true;
  float clear_depth_value = 1.0f;
  // 只画目标的一个矩形区域(默认整图)。空矩形会被当成整图。
  // 越出 target->extent() → InvalidArgument。
  u32 area_x = 0;
  u32 area_y = 0;
  u32 area_width = 0;    // 0 = 用 target->extent().width
  u32 area_height = 0;   // 0 = 用 target->extent().height
};

// ---------------------------------------------------------------- 绘制参数

// 视口:像素坐标(原点左上),depth 区间 [min_depth, max_depth]。
struct Viewport {
  float x = 0.0f;
  float y = 0.0f;
  float width = 0.0f;
  float height = 0.0f;
  float min_depth = 0.0f;
  float max_depth = 1.0f;
};

// 裁剪矩形(像素坐标)。
struct ScissorRect {
  u32 x = 0;
  u32 y = 0;
  u32 width = 0;
  u32 height = 0;
};

// draw / draw_indexed / draw_instanced 共用的计数参数。
// instance_count = 1 时是普通绘制;> 1 即 G2 的实例化路径。
struct DrawArgs {
  u32 vertex_count = 0;
  u32 index_count = 0;
  u32 instance_count = 1;
  u32 first_vertex = 0;
  u32 first_index = 0;
  std::int32_t vertex_offset = 0;  // 索引相对顶点缓冲的基址偏移(有符号)
  u32 first_instance = 0;
};

// 索引缓冲的索引宽度。
enum class IndexFormat : std::uint8_t {
  UInt16 = 0,
  UInt32 = 1,
};

// ---------------------------------------------------------------- 接口(R3)

class ICommandList {
 public:
  ICommandList(const ICommandList&) = delete;
  ICommandList& operator=(const ICommandList&) = delete;
  virtual ~ICommandList() = default;

  // R3 命令 1:绑定管线。绑定前 draw → InvalidArgument(R3 的"录制期校验")。
  virtual Status bind_pipeline(IPipeline* pipeline, u64 pipeline_hash) = 0;

  // R3 命令 2 / 3:绑定顶点/索引缓冲,参数是句柄(偏移)而不是指针(M3)。
  virtual Status bind_vertex_buffer(const ResourceId& buffer, u32 binding = 0,
                                    u64 offset = 0) = 0;
  virtual Status bind_index_buffer(const ResourceId& buffer, IndexFormat format,
                                   u64 offset = 0) = 0;

  // R3 命令 4 / 5 / 6:绘制。
  virtual Status draw(const DrawArgs& args) = 0;
  virtual Status draw_indexed(const DrawArgs& args) = 0;
  virtual Status draw_instanced(const DrawArgs& args) = 0;

  // R3 命令 7:push constant 更新(R4 的描述符策略是 push constant 优先)。
  // stage_mask 只允许 ShaderStage 的位组合;本轮只支持 Vertex/Fragment。
  // offset + size 超出管线 push_constant_bytes → InvalidArgument。
  virtual Status push_constants(u32 stage_mask, u32 offset, u32 size_bytes,
                                const void* data) = 0;

  // 当前绑定管线**真正声明了** push constant 块的阶段位掩码。
  //
  // 为什么需要它(而不是让调用方写死 V|F):push constant range 是按**管线**一份,
  // 各入口声明的块大小本来可以不同(l3SceneVS=128 / l3SceneFS=0 是合法的一对)。
  // 若提交时无条件带上 FRAGMENT 位,而该管线的 FS 根本没声明 push 块,
  // 校验层会逐帧报 VUID-vkCmdPushConstants-offset-01795 —— 我们实测吃过 54 次。
  //
  // 正确用法:调用方把 push_constants() 的 stage_mask 取自本函数,而不是硬编码。
  // 未绑定管线时返回 0。
  virtual u32 push_constant_stage_mask() const = 0;

  // R3 命令 8 / 9:视口与裁剪。
  virtual Status set_viewport(const Viewport& viewport) = 0;
  virtual Status set_scissor(const ScissorRect& rect) = 0;

  // P0 命令 12(X1 裁定):把一张可采样 2D 纹理连同它的采样器绑到 slot。
  //
  // 契约:
  //   - 当前绑定的管线必须声明过 PipelineDesc::sampled_texture_slots > slot,
  //     否则 → InvalidArgument(不静默丢弃,否则画面"没纹理"且不报错)。
  //   - 未 bind_pipeline 就调用 → InvalidArgument;不在 pass 内 → InvalidArgument。
  //   - texture 必须是 TextureUsage::Sampled 的 2D 纹理;sampler 必须是采样器句柄。
  //     句柄非法/类型不对 → InvalidArgument。
  //   - **计入 command_count()**(与 bind_pipeline 同口径,见 command_count 的注释)。
  //   - 描述符集布局固定 set=0 / binding=slot。
  virtual Status bind_sampled_texture(const ResourceId& texture, const ResourceId& sampler,
                                      u32 slot) = 0;

  // P0 命令 12 的**重新同步**(R1 扩展,立方体贴图落地时补上)。
  //
  // 为什么要这条:句柄 → 指针的反查表在命令列表创建时就固化了,而资源可能是
  // **之后**才创建的(典型顺序:create_command_list() → create_texture() →
  // bind_sampled_texture)或者由别的会话归属。没有这条,设备态只能报
  // "未登记该纹理/采样器对象",调用方被迫去调 backend 私有入口 —— 那条路
  // L3 根本看不到。
  //
  // 契约:
  //   - 只对**本设备**创建的资源生效(按设备的登记表刷新);纯软件态是空操作;
  //   - 不改变命令流(不是一条命令,不计入 command_count),可以在任意时刻调用;
  //   - 设备实现可以自动在 begin_pass() 时调用一次(本轮就是这样),
  //     所以普通调用方**通常不需要**显式调它。
  virtual Status sync_resources() = 0;

  // ---------------------------------------------------------------- 按形状声明的槽位表
  //
  // 为 PipelineDesc::descriptorSlots 声明的那些槽位绑定**任意**纹理(2D 或立方体)。
  // 这是 PBR/IBL 用的那条路:PBR 管线一次要 1 个立方体 + 2 张 2D + 1 张 LUT。
  //
  // 契约:
  //   - 当前管线**没有**声明这个 binding → InvalidArgument(不静默丢弃);
  //   - 声明的是 Texture2D 槽位却绑立方体(或反之)→ InvalidArgument
  //     (VkImageView 的 dimensionality 固定,错绑不是"看着不对"而是未定义行为);
  //   - 未 bind_pipeline / 不在 pass 内 → InvalidArgument;
  //   - 计入 command_count()(与 bind_sampled_texture 同口径);
  //   - 允许重复绑定同一 binding(后一次覆盖前一次),不需要在 pass 之间解绑。
  virtual Status bind_sampled_cube(const ResourceId& cube, const ResourceId& sampler,
                                   u32 binding) = 0;
  virtual Status bind_sampled_texture_at(const ResourceId& texture, const ResourceId& sampler,
                                         u32 binding) = 0;
  // ---------------------------------------------------------------- t26:uniform buffer
  //
  // 把参数类常数送进 GPU 的那条路。用户裁定 #3:**只允许频繁更改的数据用 push
  // constant,参数类禁止** —— 于是 view_proj / normal_matrix / lighting 这类
  // 随场景·材质·配置变化的常数必须走 uniform buffer,由这条命令绑定。
  //
  // 为什么长成这个形状(而不是一条通用的 bind_buffer(binding, usage)):
  // 见本文件末尾"第 13 个"的说明 —— 这一轮按**资源种类各设一条入口**的既有做法
  // 追加,不引入通用抽象。将来加 SSBO 绑定入口时,这里是第一个该被重新考虑的点。
  //
  // 契约:
  //   - 当前管线在 `binding` 上**声明为 DescriptorKind::UniformBuffer** 才成立,
  //     否则 → InvalidArgument。绑到采样器/SSBO 槽位上,描述符类型与 layout 不符
  //     (VUID-VkWriteDescriptorSet-descriptorType-00324),而 vkCmdBindDescriptorSets
  //     常常照样"成功",读出来是垃圾 —— 这类错最难从画面反推。
  //   - 未 bind_pipeline 就调用 → InvalidArgument;不在 pass 内 → InvalidArgument。
  //   - buffer 必须是 BufferUsage::Uniform 的句柄;句柄非法/用途不符 → InvalidArgument。
  //   - buffer 的大小必须 >= 该槽位着色器块的大小。小块**不报错**,着色器读越界
  //     部分是未定义值,所以后端在建 layout 时用反射出的块大小做下限校验。
  //   - **计入 command_count()**(与 bind_sampled_texture 同口径)。
  //   - 描述符集固定 set=0 / binding=该 binding 号。
  virtual Status bind_uniform_buffer(const ResourceId& buffer, u32 binding) = 0;
  // 形状表的查询(录制期校验 + 测试断言用):该管线是否声明了 binding。
  // 未 bind_pipeline 或未声明 → false 且不写 kind_out。
  virtual bool descriptor_slot_kind(u32 binding, DescriptorKind* kind_out) = 0;

  // R3 命令 10 / 11:pass 边界。未在 pass 内录制绘制命令 → InvalidArgument;
  // 未 end_pass 就 submit → InvalidArgument(录制期校验,不放过半个 pass)。
  virtual Status begin_pass(const RenderPassDesc& pass) = 0;
  virtual Status end_pass() = 0;

  // 录制状态查询(用于 Command.RecordsAllOps 的命令计数断言)。
  virtual bool recording() const = 0;
  virtual bool in_pass() const = 0;
  // 已录制的命令条数。口径:上面 12 类命令每成功调用一次即 +1
  // (含 begin_pass/end_pass;录制失败的命令不计)。
  // bind_sampled_texture **计入**(与 bind_pipeline 同口径,裁定 X1)。
  virtual u32 command_count() const = 0;

  // 复位:丢弃所有已录制命令并回到录制初态。
  virtual void reset() = 0;

  // 提交本命令列表到单队列并等待完成(G5 单队列;离屏 CI 路径要确定性的完成语义)。
  // 未 end_pass → InvalidArgument。提交后命令列表回到可复用状态。
  virtual Status submit_and_wait() = 0;

 protected:
  ICommandList() = default;
};

}  // namespace magicblocks::resources
