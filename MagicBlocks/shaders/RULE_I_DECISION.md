# 裁决记录：规则 I 的索引载体（用户 2026-11-14 17:57 裁定）

> **本文件优先级高于 `shaders/CONVENTIONS.md` 第三节「唯一可行解：顶点索引走 push constant」。**
> 那一节描述的是**已被推翻的历史方案**，不是有效契约。

---

## 用户裁定原文

> 禁用 push constant 参与顶点相关属性，push_constant 只能用于全局着色器的变体等全顶点相同的属性

## 落地解释（不是引申，是这条裁定的直接后果）

push constant 是**每次 draw 一份**的常量块。它天然无法表达"每个顶点不同"或"每个实例不同"的值：

- `gl_VertexIndex` 在一次 draw 内要取 `0,1,2,3`（四边形四个角）；
- `gl_InstanceIndex` 在一次 draw 内要对每条实例取不同值。

把这两个塞进 push constant，结果是**一次 drawcall 内所有顶点读到同一对索引** ⇒ 四个顶点全部塌缩到同一个位置、所有实例读到同一条数据。唯一"能用"的办法是拆成 `N × 4` 次 draw，每次 push 一对索引——这会摧毁合批，正是本项目要消灭的东西。

所以规则 I 的载体**只能是顶点属性**（或 builtin，但 builtin 被 SwiftShader 拒收，见下）。

## 有效方案

```slang
struct uiOverlayVSMBVertexInput {
    [[vk::location(0)]] uint gl_VertexIndex;
    [[vk::location(1)]] uint gl_InstanceIndex;
};
```

- 类型必须 `uint`，vk 格式必须 `VK_FORMAT_R32_UINT`；
- 调用方**必须**绑定一个真实的、逐顶点/逐实例递增的载体缓冲；
- 载体内容见下节"正确的载体布局"。

## 为什么不能用 builtin（历史验证，仍然有效）

SwiftShader 报 `UNSUPPORTED: Unsupported capability 4427`。以下选项**全部无效**，已逐一实测：
`-profile glsl_450`、`-capability spirv_1_3`、`-restrictive-capability-check`、
`-fvk-use-gl-layout`、`-fvk-use-dx-layout`、`-emit-spirv-via-glsl`、`-ignore-capabilities`。
手工删 `OpCapability DrawParameters` 会让 `spirv-val` 硬报错（capability 与 `BuiltIn BaseVertex` 强绑定）。

## 正确的载体布局（这条是实战踩出来的，不是推导的）

载体元素 `{vertexIndex, instanceIndex}`，**8 字节**，共 `顶点数 × 实例数` 个元素：

| 顶点数 | 每个实例的 4 个元素值 |
|---|---|
| 4（`TRIANGLE_STRIP`，如 UI 四边形） | `(0,n) (1,n) (2,n) (3,n)` |
| 6（`TRIANGLE_LIST`，如全屏网格） | `(0,n) (1,n) (2,n) (0,n) (1,n) (2,n)` |

**关键：顶点序号必须落在 shader 的角点表范围内，不能写成 `0,1,2,...,顶点数-1`。**

- UI 的 `kCorners[4]` 是 `{(0,0),(1,0),(0,1),(1,1)}`，strip 顺序正好 4 项 ⇒ 用 `0,1,2,3`；
- 全屏的 `kCorners` 只有 **6 项**且是 `{(-1,-1),(1,-1),(1,1),(-1,-1),(1,1),(-1,1)}`（两个三角形拼合）⇒ 必须用 `0,1,2,0,1,2`。

写成 `0..5` 会越界读角点表，**而且不报错**，症状是画面整体走形（实测 golden 差异从 0 变成 39780 字节）。

另一条等价事故：载体内容恒为 `{0,0}`（当初的理由是"索引恒从 0 起，只要绑定合法就行"）⇒
四个顶点全落在 `kCorners[0]` ⇒ 退化三角形 ⇒ **整张图空白，校验层零报错**。

## 对全仓库的影响（按此裁决必须做的事）

1. `shaders/CONVENTIONS.md` 第三节须改写：把"顶点索引走 push constant"整段替换为本文件的有效方案，
   保留"builtin 不可用"的验证记录（那部分结论仍然成立）。
2. 任何 shader 的 push constant 里**不得**再出现 `vertexIndex` / `instanceIndex` 字段。
   现有 `MbDrawParams{vertexIndex, instanceIndex}` 必须移除。
3. 由此产生的 **push constant 尺寸契约变化**：`sky.vert` 4B、`fullscreen.vert` 8B 等"注入增量"
   全部归零。凡是以"含规则 I 注入"为前提写死的期望尺寸，都要按真实声明重算。
4. 已报的 `VUID-vkCmdPushConstants-offset-01796`（46 次）与 push constant 越界
   `[0,96) vs [0,16)` 属同一根因的下游症状，按本条消除，**不要在 push range 上打补丁**。

## 与 golden 的关系

用户同时裁定：**先修完所有真 bug，最后一次性重生成 golden**。
因此现阶段**禁止**更新任何 `tests/data/golden_*.png`，也不许放宽逐字节断言。
