# MagicBlocks 最终任务规划

> 生成时间：2026-11-14 17:52
> 作者：captain（基于工作区实测，非回忆）
> 本文档把「此前未完成的任务」与「新增的抽象审计 + RenderGraph」合并成一份可执行的最终计划。

---

## 零、先说清楚一个事实：当前状态是"半修好"，不是"接近完成"

我（captain）在 17:29 误执行 `git checkout -- src/backend/vulkan/vulkan_pipeline.cpp`，
把该文件一批**未提交**的会话内改动回滚了。已确认丢失并临时补回的有：

| # | 丢失的东西 | 现状 |
|---|---|---|
| 1 | `VulkanPipeline::descriptor_slot()` 整段实现 | 我按头文件注释重建，**未经 review** |
| 2 | `to_vk_vertex_format` 的 `VertexFormat::UInt` 分支 | 我补了 `R32_UINT` |
| 3 | 顶点/计算管线 `pName = "main"` 硬编码 | 我改成取 `entry_point` |
| 4 | `write_sampled_texture` 的新描述符模型分支 | **仍缺失**，已派 slang-toolchain |
| 5 | `descriptor_slots_` 成员的消费逻辑 | **仍缺失**，已派 slang-toolchain |

**结论：在 T0 完成前，任何"全量绿"的结论都不可信。** 这不是保守，是今天已经被
"测试绿了但跑的是旧二进制/旧代码"骗过三次的教训。

---

## 一、资产盘点（实测，非推测）

### 已落地
- **Slang 迁移**：7 个模块（`scene` `pbr` `sky` `overlay` `screen` `debug` + `types`），
  24 个 VS/FS 入口全部由 slangc 编译 + 反射，产物内嵌进 `magicblocks_shaders.h`。
- **反射表**：`magicblocks_shader_reflection.h`（工具生成，带 SPIR-V 字节指针）与
  `shader_reflection_table.h`（91 行适配层）已统一，不再是两张互相矛盾的真相。
- **PBR**：`pbr.slang` 2 入口 + `scene_renderer.cpp:449` 接入。
- **天空盒**：`sky.slang` 2 入口 + `src/primitives/sky.cpp`。
- **材质预设**：`material_presets.h` 16 个 `MaterialPresetId`。
- **ECS 世界**：`primitives/world.h` 32KB，`IWorld` + `EntityId` + SOA。
- **规则 I**：`gl_VertexIndex`/`gl_InstanceIndex` 走注入顶点属性（Location 0/1, R32_UINT）。

### 缺失 / 待建
- **RenderGraph / DAG**：全仓 0 处相关代码。
- **Material → DescriptorSet 的底层直通**：`MaterialDesc` 只有 `StandardParams`（粗糙度/金属度/
  自发光/色表槽），**没有 descriptor slot 概念**。材质参数目前走逐实例顶点属性，
  不走 descriptor set。
- **Model 绑定 Material 即生效**：`batch.h:37` 注释明说 "IWorld 不持有材质表，算不出真正的
  管线键，只能填这个哨兵" —— 这是一处已知断线，被写进了注释而不是被修掉。
- **`features/` 只有 3 个玩法**（blocks/sketch/stack），sky/pbr 直接躺在 `android/scene_renderer.cpp`
  里，没有对应的 feature 封装。

---

## 二、最终任务分解

按**依赖顺序**排列。每条都标了：谁做、依赖谁、验收硬指标、为什么这件事不能省。

### 阶段 0：止血（阻塞一切）

**T0. 恢复 `vulkan_pipeline.cpp` 丢失的改动** — slang-toolchain
- 依赖：无
- 内容：补回新描述符模型分支（`write_sampled_texture` 双模型 + `DescriptorKind` 校验 +
  cube 分支）、`descriptor_slots_` 的全部消费点。
- 验收：`ShaderReflection.*:ReflectionReconcile.*:L1Descriptor.*` 全绿且无 `LNK2019`。
- **为什么不能省**：这是 t1/t6 的交付物，不回滚它是当前最大的技术债。

**T0b. 顶点 location 口径的独立核验** — l1-reflect
- 依赖：无（可与 T0 并行）
- 内容：用 `spirv-dis` 反汇编真实字节，核验"location 只需不重复、不需连续"这条裁定；
  补 `InstanceAttribs` 的 `offsetof` 断言。
- 验收：24 个入口的真实 location 集合清单 + 无重复证明。
- **为什么不能省**：这条口径今天被推翻两次（v1 全局连续、v2 流内连续都错），
  第三次不能再凭推理定，必须用 SPIR-V 字节作独立真值。

### 阶段 1：收口原任务的四条要求

**T1. 像素/UI 路径收口** — captain（正在进行）
- 依赖：T0
- 内容：`vulkan_ui_overlay.cpp` 顶点输入反射化（已做）+ 索引载体（已做）+
  `overlay.slang` 的 `RWStructuredBuffer` → `StructuredBuffer`（已做，需重新生成产物）。
- 验收：`magicblocks-ui-cli render` 的 `vk-ERROR` = 0、`not consumed` = 0、
  `does not have a Location` = 0，且 1x/4x 输出**不同**（MSAA 真的生效）。

**T2. `draw_selftest_grid` 规则 I 索引流** — renderer-integrator（已派）
- 依赖：T0
- 验收：`*Selftest*` 全部通过；`does not have a Location` 计数 = 0。

**T3. 全量失败归因** — verifier（已派）
- 依赖：T0
- 验收：`.probe-tmp/failure-triage.md`，每类给出可复现的最小 `--gtest_filter`。

**T4. 实际状态快照** — shader-migrator（已派）
- 依赖：无
- 验收：`.probe-tmp/actual-state.md`，含构建产物过期检测。

### 阶段 2：抽象重构（新增，用户明确追加）

**T5. Model/Material 抽象审计与补齐** — 需新派
- 依赖：T0、T4
- 要回答的三问：
  1. `Model`/`Material`/`Scene`/`Light` 是否足够抽象？
  2. **Material 实质是 Shader 的 DescriptorSet 集合** —— 这个自下而上的设计是否成立？
  3. 从 ECS 视角看是否健壮？
- 关键判据：**Model 绑定 Material 即更新渲染效果**，不需要 N 次 `set_material_preset`
  + N 次 draw。
- 已知断点：`batch.h:37` 的哨兵（IWorld 算不出管线键）。
- 交付：审计报告 + 具体改造方案（先报方案再动手，这是大改动）。

**T6. Material → DescriptorSet 直通** — 需新派
- 依赖：T5 批准
- 内容：让 `MaterialDesc` 能表达"这个材质的某个 slot 指向哪个 descriptor"，
  并与反射出的 `DescriptorSpec` 对齐校验。
- 验收：同一帧 ≥2 个模型、各自不同材质贴图，**一个 draw 批次内**正确切换。

### 阶段 3：RenderGraph（新增，高难度）

**T7. RenderGraph 方案选型** — 需新派 subagent
- 依赖：T5
- 内容：研究 Filament 的 FrameGraph、以及高星开源实现（Bgfx/DiligentEngine/The-Forge/
  Vulkan-Samples 的 rendergraph），给出：
  - 许可证是否可商用（硬性）
  - 是否适配移动端（无 geometry shader、无 raw allocation）
  - 与本项目 L0-L4 分层如何对齐
- 交付：`.probe-tmp/rendergraph-research.md`（**上一轮 t9 就是因为这份文档不存在而失败的**）

**T8. DAG 资源依赖图 + RenderGraph 落地** — 需新派
- 依赖：T7
- 内容：pass 声明读写资源 → 自动推导 barrier/布局转换 → 按依赖拓扑排序。
- 验收：至少把现有 5 条渲染路径（scene/pbr/sky/overlay/screen）接入并出图一致。

### 阶段 4：收尾
**T9. Android AVD 端到端证据** — verifier
- 依赖：T1~T8
- 载体：`dsh-verify-api36`（`swiftshader_indirect`，API 36），**不是真机**
- 交付：截图 + `vkCreateGraphicsPipelines` 零 ERROR 的 logcat 证据

**T10. 文档与提交** — captain
- 依赖：全部
- `docs/L3_DELIVERY.md`、`ARCHITECTURE.md`、`UI_CONSUMER.md`、`shaders/CONVENTIONS.md`
- 提交（git root `E:\workspace\myspace\Mine`），`mb_glsl2slang.cpp` 必须入库

---

## 三、纪律（今天已经各自害过我们一次）

1. **`#deps 0`**：改头文件后必须清 obj。判据看**头文件** mtime。构建目录 `build-integrate`。
2. **反射自证反射不是证据**。任何"反射表说 X 所以 X 对"的断言一律不接受；
   必须用 SPIR-V 字节 / 驱动校验层原始输出作第三方真值。
3. **不许删用例、不许放宽阈值、不许 `GTEST_SKIP`**。
4. **先报方案再动手**：涉及 IWorld 接入渲染器、RenderGraph 落地这类大改动。
5. **非零退出码 ≠ 失败**：`magicblocks_test.exe` 因校验层往 stderr 写而返回非零是正常的，
   只有 `[  FAILED  ]` 算失败。用 `cmd /c "... > log 2>&1"` 落盘再解析。
6. 注释/文档一律中文，术语保留英文。

---

## 四、我需要用户裁决的两件事

1. **Android 最低 Vulkan 版本**：决定 `spirv_1_3` 还是 1.4+ 目标环境。当前卡在 t1 的未决项。
2. **T5/T6 是否批准**：Material 改成 descriptor set 集合是**破坏性重构**，
   会动 `material.h`/`batch.h`/`world.h` 三处公开头。我倾向"先做 T5 审计、出方案再定"。
