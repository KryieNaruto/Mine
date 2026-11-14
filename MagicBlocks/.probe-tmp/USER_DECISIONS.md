# 用户决策记录（2026-11-14 18:00）

> 本文件记录用户在本轮明确下达、且**改变既定计划**的决策。与其它文档冲突时以本文件为准。

---

## 决策 1：批准 B-4 与 B-5

**B-4**：`SceneItem` 增加逐件 `transparent` 字段。
**B-5**：`IWorld` 接入渲染器（ECS 数据直接驱动渲染）。

### 背景（为什么必须做）

`scene_renderer.cpp:2332` 原来是 `const bool scene_transparent = material_cache_.transparent;`
——**全场景一个值**。而透明/不透明在本项目是**两条独立管线**（blend 与 depthWrite 烘焙在管线里，
运行时不可改）。于是同一帧里既有透明又有不透明材质时，只能整体降级成其中一种，
**而且不报错**。静默画错是本项目明令要消灭的缺陷类型（D8 fail-loud）。

这与用户的核心诉求直接冲突：「模型绑定 Material 即可更新渲染效果」。
只要透明性还是全局的，用户给某件物品换上玻璃材质就会污染整个场景的管线选择。

### 落地要求

1. `SceneItem` 加 `bool transparent`，来源是它自己绑定的材质，**不是**全局 `material_cache_`。
2. `build_item_groups` 以 `(model, transparent)` 为分组键 —— 透明性作为**第二个分组键**。
3. 绘制顺序：**不透明组先画，透明组后画**（透明要看到后面的不透明结果，这是 PBR 透明渲染的通行做法）。
4. `pbr_ready()` 与 `record_pbr_scene` 必须**同源**判断透明性（当前已抽出 `scene_transparent_from_items()`，继续保持）。
5. 上线后，"跨材质混用即 `fail()`"的兜底**不再是终态** —— 混用应当能正确渲染出来。

### 对验证的影响

验收标准从「混用应当报错」变为「混用应当正确渲染」。verifier 需按新标准复验。

---

## 决策 2：Android 最低 Vulkan 版本 = **Vulkan 1.3 / SPIR-V 1.6**

此前长期悬置（slang-toolchain 被此卡住），现定为 **1.3 / 1.6**。

- Slang 编译目标应设 `spirv_1_6`（或与之兼容的 profile）。
- 验证环境（AVD / 驱动）必须满足 Vulkan 1.3，不满足要立即上报。
- 注意：本项目此前在 SwiftShader 上验证过 `spirv_1_3` 相关内容，**切换目标后需重新确认 SwiftShader 兼容性**，
  历史上曾因 `DrawParameters` capability 被 SwiftShader 拒收（`Unsupported capability 4427`）。
  若 1.6 目标引入 SwiftShader 不支持的能力，需及时暴露而不是默默降级。

---

## 决策 3：重构原则 —— 自底向上

用户原话：

> **必须自底向上重构修复！底座完成后，上层抽象应用，最上层消费返回错误后，自上而下汇报错误修复底层**

拆解为可执行的三段：

1. **底座先行**：先修 L0/L1（device / resources）的真实缺陷，再往上接 L2（scene）/ L3（primitives）/ L4（features）。
2. **上层如实暴露**：上层不得为迁就下层而写兜底、不得改写传入数据去"适配"错误的底层行为（违反 D8）。
3. **错误自顶向下追溯**：最上层（UI / 消费侧）报错时，**沿依赖链往下追到底层的真实原因，修底层**，
   而不是在上层加 catch 或改上层逻辑绕过。

### 这条原则的反例（已经发生过，用于说明边界）

- ❌ 为了让数据通过 `make_descriptor_slots` 的 `count == 1` 约束，把 `samplerCube uPrefiltered[5]`
  （单 binding 1 + count=5）**展开成 binding 1..5** 写进反射表 → 用实现倒推事实，表与源脱节。
  正确做法是修消费侧的约束。
- ❌ 看到 push constant 越界就去**扩大 range** 迁就错误增量。
  正确做法是查清增量为什么算错（实际根因是 stageFlags 失配，与 range 无关）。

---

## 决策 4（同日更早）：规则 I 载体

> 禁用 push constant 参与顶点相关属性，push_constant 只能用于全局着色器的变体等全顶点相同的属性

详见 `shaders/RULE_I_DECISION.md`。

## 决策 5（同日更早）：golden 策略

> 先修完所有真 bug，最后一次性重生成 golden

因此**现阶段禁止**更新 `tests/data/golden_*.png`，也不许放宽逐字节断言。
golden 变红是预期内的，不是回归。
