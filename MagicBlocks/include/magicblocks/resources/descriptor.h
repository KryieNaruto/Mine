// MagicBlocks SDK —— L1 **按管线形状声明的采样纹理槽**(R4 的受限扩展)
//
// ============================================================================
// 为什么要加这一层(先读这段,不要另起一套)
// ============================================================================
//
// L1 的既有裁定是 R4 / X1:纹理采样走**一条管线建 1 个描述符集、固定 set=0、
// binding = slot、最多 1 个 image-sampler**(见 resources/pipeline.h 的
// PipelineDesc::sampled_texture_slots 与 ICommandList::bind_sampled_texture)。
// 那条通路只表达得了一种纹理 —— 天空盒(samplerCube)正好够,但
//
//   PBR + 天空盒 + IBL(漫反射辐照度 + 镜面预滤波 + BRDF LUT)
//
// 一次就要 **1 个立方体 + 2 张 2D 纹理 + 1 张 2D 查找表**,共 4 张。用 x1 那套
// 只能绑 1 张,其余 3 张无处可放;而把贴图塞进 push constant 更不可能(移动端
// 128 字节,连一个 mat4 + vec4 都紧)。
//
// 于是本文件把"管线需要哪些采样纹理"从**一个数字**提升成**一张槽位表**:
//
//   DescriptorSlot { binding, kind(Cube/Texture2D), stage(bits) }
//
// 与 pipeline.h 的 x1 通路是**严格增量**关系,不是替代:
//   - 没有声明 `descriptorSlots` 的管线 → 行为与今天逐字节相同
//     (descriptor_set_count() 仍按 sampled_texture_slots 给 0 或 1,
//      既有 5 张 golden 与全部既有用例不受影响);
//   - 声明了的管线 → **恰好 1 个**描述符集(set=0),binding 取表里的值。
//     **不做** bindless / 多集 / 动态数组 / 更新后绑定(裁定见下)。
//
// 三条硬约束(与 X1 同源,只是从"1 张"放宽到"1 个集合里的几项"):
//   1. 仍然**只有 1 个** descriptor set layout(set=0);
//   2. 每个 binding 只放 **1 个** COMBINED_IMAGE_SAMPLER(不做数组/不做动态下标);
//   3. 采样器与纹理**一起绑定**(bind_sampled_texture_at),不做"采样器表"。
//
// ============================================================================
// 与 x1(`sampled_texture_slots`)的互斥规则
// ============================================================================
//
//   sampled_texture_slots == 0 且 descriptorSlots 为空  → 不建描述符集(既有默认)
//   sampled_texture_slots == 0 且 descriptorSlots 非空  → 建 1 个集,binding 按表
//   sampled_texture_slots  > 0                         → 建 1 个集,binding = 0..n-1
//                                                         (x1 通路,**不允许**再声明表)
//   两者同时非空 → 创建管线时 InvalidArgument(拒绝"两套 binding 规则打架")
//
// ============================================================================
// 图片布局
// ============================================================================
//
// 整条通路假定纹理在**绑定时**已经是 SHADER_READ_ONLY_OPTIMAL
// (x1 通路与所有 L3 离屏贴图本来就是这个布局,见 vulkan_* 的上传/刷新语义)。
// 本层**不做**运行时布局转换 —— 需要转换的调用方必须先自己转好再绑,
// 而不是在这里偷偷插一条管线屏障(那会让命令流多出一条没人预期的命令)。
#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "magicblocks/resources/handles.h"

namespace magicblocks::resources {

using device::u32;

// ---------------------------------------------------------------- 槽位种类

// 绑定时**必须**与声明的种类一致:给 Cube 槽位绑一张 2D 纹理时,硬件上的
// VkImageView 类型(root view 的 dimensionality)是固定的 —— 采样结果不是
// "看起来不对劲",而是未定义行为。所以这里在 CPU 侧就拒绝(InvalidArgument)。
//
// StorageBuffer 为什么必须在这里(而不是"以后再说"):
//   `overlay.slang` 的 `uiOverlayVS` 用一个 `StructuredBuffer<float4>` 装 UI
//   实例矩形+颜色(`layout(std430,binding=0) readonly buffer`),每帧一次整块绑定。
//   反射表如实记成 descriptor_type=7(STORAGE_BUFFER)。若这里表达不了它,
//   t2 的 Shader 管线就**永远建不出 UI 覆盖层那条管线** —— 而 UI 面板正是
//   t5 的消费方。悄悄退回"当作 Texture2D"更糟:后端会建出一个
//   COMBINED_IMAGE_SAMPLER 的 binding,校验层立刻报
//     VUID-VkGraphicsPipelineCreateInfo-layout-07988
//   且 vkCreateGraphicsPipelines 依然返回成功(详见 vulkan_program.cpp 里的记录),
//   于是"管线建成了、画出来是空的"。
//
// 三条约束照旧适用于它:仍然只有 1 个 set;每个 binding 只用 1 个缓冲描述符
// (不做 bindless / 不做数组);绑定时种类必须一致(见 ICommandList 的绑定入口)。
// UniformBuffer 为什么在这里（t26）：
//
//   用户裁定 #3：**只允许频繁更改的数据使用 pushConstant，参数类禁止**。
//   参数类（view_proj / normal_matrix / lighting 这类随场景、材质、配置变化的
//   常数）必须搬进 uniform buffer。而"搬进去"这件事在语言层早就成立 ——
//   Slang 的 `ConstantBuffer<T>` 去掉 `[[vk::push_constant]]` 就是一个普通 UBO，
//   字段一个都不用动；反射工具也已经把它翻成 descriptor_type=6。
//
//   卡住的**只有 L1 这一个枚举**：没有 UniformBuffer 这一项，
//   make_descriptor_slots 就只能回 Unsupported，整条链路到此为止。
//
//   与 StorageBuffer 的关键差别（实现时容易踩）：
//     - SSBO 是**只读结构化缓冲**，写入走 `StructuredBuffer<T>` 的原始字节；
//     - UBO 是 `ConstantBuffer<T>`，其大小必须 >= 着色器里块的大小，
//       且绑定时 `VkBuffer` 的 offset 必须满足 minUniformBufferOffsetAlignment。
//
// 三条约束照旧适用于它：仍然只有 1 个 set；每个 binding 只用 1 个缓冲描述符
// （不做 bindless / 不做数组）；绑定时种类必须一致（见 ICommandList 的绑定入口）。
enum class DescriptorKind : std::uint8_t {
  Texture2D = 0,      // ITexture(Sampled 用途)
  Cube = 1,           // ICubeMap(六面立方体)
  StorageBuffer = 2,  // IBuffer(Storage 用途,只读结构化缓冲)
  UniformBuffer = 3,  // IBuffer(Uniform 用途,ConstantBuffer<T>)
};

// 着色器阶段位。取值与 device 层的 ShaderStage 位掩码同口径:
//   Vertex = 0x1, Fragment = 0x10(见 sky.cpp 里的 kStageVertex/kStageFragment)。
inline constexpr u32 kDescriptorStageVertex = 0x1u;
inline constexpr u32 kDescriptorStageFragment = 0x10u;

// 一个槽位声明。
struct DescriptorSlot {
  // 描述符集编号。默认 0 让既有构造点零改动。
  //
  // ★ 推论（改动这里之前必须读）：`{set=1,binding=0}` 与 `{set=0,binding=0}`
  //   是**两个不同的槽位**。所以任何拿 DescriptorSlot 当 key / 做去重的地方，
  //   语义都从"按 binding 唯一"变成"按 (set,binding) 唯一"。
  //   已核实：当前代码里没有 set/map 以 DescriptorSlot 为键（唯一的相关逻辑是
  //   validate_descriptor_slots 与 find_descriptor_slot，两者都已按 set 分组处理）。
  //   新增此类容器时，必须把 set 一起放进 key，否则 set0.b0 会吞掉 set1.b0。
  u32 set = 0;
  u32 binding = 0;  // 该 set 内的 binding 号
  DescriptorKind kind = DescriptorKind::Texture2D;
  // 哪些阶段能看到这个 binding(上面的位掩码)。只给真正用到它的阶段,
  // 移动端驱动对"阶段可见性"敏感到可以把无用 binding 从常量表里剔掉。
  u32 stage_mask = kDescriptorStageFragment;

  // ★ 数组长度。**必须**保留反射里的事实,不能靠"展开成多个槽位"来近似。
  //
  //   反射说 `uPrefiltered[5]` 是 binding=1 + count=5,而 Vulkan 的
  //   VkDescriptorSetLayoutBinding 里 descriptorCount 必须 >= 5:
  //     VUID-VkGraphicsPipelineCreateInfo-layout-07991
  //     "binding 1 ... has an array size of 5 in the SPIR-V but
  //      VkDescriptorSetLayoutBinding::descriptorCount of 1"
  //
  //   曾经的做法是把数组展开成 binding 1..5 这 5 个独立槽位 —— 那等于
  //   **改写了 shader 的事实**(把"一个 5 元素数组"声明的管线说成"5 个独立
  //   binding"),vulkan_program.cpp 里按 binding 分组后每条 count 都成了 1,
  //   于是校验层照样报 07991,**而 vkCreateGraphicsPipelines 依然返回成功**。
  //   症状:采样 pbrSceneFSuPrefiltered[1..4] 得到垃圾值,画面只是暗了一点。
  //
  //   现在的模型:
  //     * 一种 kind(binding 号)在表里**只出现一次**,count 记录数组长度;
  //     * 绑定某一张数组元素用 bind_sampled_texture_at(..., index),
  //       index ∈ [0, count);
  //     * 跨数组越界 = InvalidArgument(不同 binding 的元素不能互相顶替)。
  u32 count = 1;

  // t26:UniformBuffer 槽位的**着色器块大小**(字节),来自反射。
  //
  // 为什么必须带着它一起走:UBO 与采样器最大的不同是"buffer 是有长度的"。
  // 绑一块比块大小还短的 buffer,着色器读到块尾之外 —— **不报错**,只是值不对,
  // 于是表现为"物体位置偏了半格"或"颜色不对",极难反推到"buffer 开小了"。
  // 所以后端在写描述符时拿它做 range 的下限校验(见 VulkanPipeline::write_uniform_buffer)。
  //
  // 非 UniformBuffer 槽一律为 0(不参与比较,见下面的 operator==)。
  u32 uniform_block_bytes = 0;

  // 五个字段全部参与比较。set 一旦漏掉，set0.b0 与 set1.b0 会被判等，
  // 而它们指向不同的资源 —— 这种"看起来相等"是最难查的一类。
  // count 也一样：`Cube[1]` 与 `Cube[5]` 建出来的 layout 不同，
  // 漏掉它会让两份不同布局算出同一个键。
  //
  // t26 加入 uniform_block_bytes 后是**六个**:同样是"两份不同布局不能算出同一个键"
  // —— 块大小 64 与块大小 256 的 UBO 槽建出来的驱动侧要求不同。
  bool operator==(const DescriptorSlot& o) const {
    return set == o.set && binding == o.binding && kind == o.kind &&
           stage_mask == o.stage_mask && count == o.count &&
           uniform_block_bytes == o.uniform_block_bytes;
  }
  bool operator!=(const DescriptorSlot& o) const { return !(*this == o); }
};

// 校验一组槽位声明。规则(全部返回明确原因的 InvalidArgument,不降级):
//   - 空表 → true(合法:表示"不走这张表");
//   - binding 必须 < kMaxDescriptorSlotsPerSet;
//   - binding 去重(同一 binding 出现两次 = 两套布局打架);
//   - count 必须 >= 1,且 binding + count 不得越过 kMaxDescriptorSlotsPerSet
//     (数组占掉的是它覆盖的那几个 binding 号,后续标量 binding 要接在数组之后);
//   - kind 必须是枚举里的合法值(防止 static_cast 出来的野值);
//   - stage_mask 不得为 0(没有任何阶段能看到的绑定是死代码)。
bool validate_descriptor_slots(const std::vector<DescriptorSlot>& slots, std::string* why);

// 上限:一个 descriptor set 里最多几项。
//
// 2026-12-01 从 8 抬到 9:PBR 的九条槽位是 0(VS 常量块)/1..5(预滤波五级)
// /6(BRDF LUT)/7(FS 常量块)/8(辐照度)。辐照度**不能**留在 binding 0 ——
// 那会和 VS 常量块同号异构,要求 VK_EXT_mutable_descriptor_type,而目标真机
// Mali-G57 MC2 不支持该扩展(设备 vkjson 实测)。再大就该考虑"分多个 pass /
// 预烘焙成一张图",而不是把 set 撑大。
inline constexpr u32 kMaxDescriptorSlotsPerSet = 9;

// 表里是否声明了该 (set, binding)（给命令列表做录制期校验）。
//
// ★ 为什么必须带 set：一旦表里出现 set0.b0 与 set1.b0，只按 binding 查会
//   **随机命中先出现的那个**。调用方拿错槽位的 kind 去比对，结果是
//   "声明为 Cube 但绑的是 Texture2D" 的误报，或者放过一个真错的绑定。
//   Vulkan 本身不报错，画面表现是纹理花屏/采样到别的资源。
const DescriptorSlot* find_descriptor_slot_in_set(const std::vector<DescriptorSlot>& slots, u32 set,
                                                  u32 binding);

// 旧的单参数入口：**只在整张表都不含非 0 set 时才可用**。
//
// 刻意**不**转发到 set=0。理由：静默转发等于给未来埋一个必然踩的坑 ——
// 谁加了 set1 却忘了改调用点，这里会安静地返回一个可能错的结果。
// 改成断言后，今天（表里只有 set0）永远不会触发；一旦触发就精确说明
// "有人加了 set 却没改调用点"，那正是要抓住的那一刻。
// 返回 nullptr 表示"查不到"；若表含多 set 属于调用错误，同样返回 nullptr 并通过 why 说明。
const DescriptorSlot* find_descriptor_slot(const std::vector<DescriptorSlot>& slots, u32 binding,
                                           std::string* why = nullptr);

}  // namespace magicblocks::resources
