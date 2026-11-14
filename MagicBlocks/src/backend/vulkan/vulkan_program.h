// MagicBlocks —— Vulkan 后端:L1 ShaderProgram 抽象的设备态落点
//
// 与 resources/shader_program.h 的分工:
//   resources/shader_program.h        纯值描述 / 校验 / 计划 / 反射构建器(零 Vk*,G3 扫)
//   backend/vulkan/vulkan_program.cpp ← 唯一把描述落成
//                                      VkDescriptorSetLayout + VkPipelineLayout + VkPipeline
//                                      的地方(本头只暴露**不透明**入口)
//
// 本头**不**把 IShaderProgram 的实现类暴露出来:上层只能拿 resources::IShaderProgram*。
// 唯一对外的两件事:
//   1) create_shader_program(device, desc) 的 Vulkan 实现(供 register_shader_program_factory 注入);
//   2) shader_program_hash(desc, plan) —— 纯函数键(与实现共用同一个 hash 函数,供单测/缓存)。
#pragma once

#include <cstdint>
#include <memory>

#include "magicblocks/resources/shader_program.h"

namespace magicblocks::backend {

class VulkanRenderDevice;

// ⚠️ 本头**不**在 backend 命名空间里引入任何 using(既没有 `using device::u64`,
//    也没有 `using device::Result`)。backend 的既有头(vulkan_allocator.h:42 /
//    vulkan_pipeline.h:71)已经各自 using 过 u64,再多一次就是 C2874 重复声明,
//    而错误会报到**那两个头的每一行成员上** —— 症状看起来像是它们坏了。
//    所以下面的签名一律写全限定名。

// 纯函数:把值描述翻成 PipelineDesc 后走 hash_pipeline_desc_with_shape。
//
// 与设备无关,所以可以在没有 Vulkan 设备的 ctest 里钉住 I1:
// "参数值(push_payload_bytes)变化**不**换键,只有反射声明/fixed-function 状态/形状变化才换键"。
// 翻译失败(入口在反射表里查不到)返回 0 —— 调用方拿到 0 必须当失败处理。
std::uint64_t shader_program_hash(const resources::ShaderProgramDesc& desc,
                                  const resources::ProgramPlan& plan);

// Vulkan 实现的创建入口。
//
// 只接收 IRenderDevice&:内部按 backend() 与设备真值校验,非 Vulkan 设备返回 Unsupported。
// 由设备工厂经 resources::register_shader_program_factory() 注入,
// 所以调用方通常不直接调它 —— 用 resources::create_shader_program(device, desc)。
device::Result<std::unique_ptr<resources::IShaderProgram>> vulkan_create_shader_program(
    device::IRenderDevice& device, const resources::ShaderProgramDesc& desc);

}  // namespace magicblocks::backend
