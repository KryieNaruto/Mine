# T52 / D10 —— 用例断言口径 + 裁定六 —— 删掉那条用例

> 缺陷报告条目：D10（用例口径，P2）
> 用户裁定六：删除 `MsaaSwapchain.UnsupportedLevelRejectedAtSwapchain`
> 落点：`tests/magicblocks_msaa_test.cpp`

---

## 第一部分：D10（用例断言口径）

### 一、缺陷

`MsaaSwapchain.MsaaPagesReleasedOnRebuild` 在 rebuild 之后断言 MSAA 采样数：

```cpp
EXPECT_EQ(chain->msaa_samples(), 4u) << "rebuild 后 MSAA 被降级了";   // 修前
```

同一个用例的**前面**（:562 / :579）却是用变量：

```cpp
const unsigned msaa = chain->msaa_samples();   // 设备当前最佳档位
```

**同一个断言对象，同一份用例，两种口径。** 后果：设备的最佳档位不是 4x 时（比如驱动在
这个格式上只报 2x，或只报 8x），rebuild 本身完全正确，用例却假红 —— 报"MSAA 被降级了"，
而真相是"这台机器本来就不是 4x"。

假红比漏测更贵：它会训练人忽略红灯。

### 二、修复

```cpp
// 2026-11-17(t52 D10)：原为硬编码 `4u`，与上面 :562/:579 用变量 msaa 的口径不一致，
// 设备最佳档位不是 4x 时会假红。改用变量。
EXPECT_EQ(chain->msaa_samples(), msaa) << "rebuild 后 MSAA 被降级了";   // 修后
```

口径统一为「**rebuild 前后自比**」，而不是「和写死的 4 比」。
这才是这个用例真正想守的东西：**rebuild 不得降级**。「等于 4」根本不是它的命题。

> 该修复已随 `58c42e2` 落地。P2 批不再重做，只在此记录口径理由。

### 三、推广到本批其余用例的口径原则

D9 取证用例（`tests/magicblocks_android_scene_offscreen_test.cpp`）全程遵守同一条原则：
**不要拿"某个具体数值"当断言，要拿"这条公式必须成立的关系"当断言。**

| 反面（写死值） | 正面（关系） |
|---|---|
| 辐照度 == 196 | 辐照度 min == max（它必须是常量，具体多少是配置） |
| MSAA == 4 | rebuild 前后自比相等 |
| 可见面数 == 3 | 可见面数 == 正面朝相机的面数（由法线算） |
| 亮度 == 0.587 | 最亮/最暗 ≥ 2.0 且同色相 |

写死值在换设备、换配置时必然假红；关系式在实现改进后仍然有效。

---

## 第二部分：裁定六 —— 删掉那条用例

### 四、用户裁定

> 用户裁定（六）：删除整条 `MsaaSwapchain.UnsupportedLevelRejectedAtSwapchain`。

本批执行。以下记录"为什么删是合法的"，以及"它原本该守的东西现在由谁守"。

### 五、那条用例到底在守什么

它 2026-11-11 被改写成：**请求结构性非法的采样数 3x，要求交换链退回 1x**。

问题在于 3x **不是 2 的幂**，`vkCreateImage` 的 `samples` 字段压根不认识它。任何设备都
建不出这张 MS 图 —— 驱动会直接拒绝。所以这条用例实际验的是：

> "非法值会被拒绝" —— 一个恒真命题。

它**没有**在守原来那个真实缺陷：

> 真缺陷：`B8G8R8A8_UNORM` 上请求 8x 时，驱动**静默**返回一个更低的采样数，
> 代码没有察觉、照建不误 ⇒ 后续管线按 8x 建、实际图是别的档位 ⇒ 各种不匹配。

真缺陷在 **P0** 已修：`collect_msaa` 改成**逐格式询问驱动 `sampleCounts`**，
不再假设"我请求几就是几"。这个修复由 `MsaaSwapchain` 其余用例覆盖
（`SupportedLevelsFromCaps`、`DefaultIsSingleSample`、`RejectsNonPowerOfTwo`、
`RejectsUnsupportedLevel`、`EdgesActuallySmooth`）。

### 六、它的剩余分支为什么也不能留

那条用例里剩下的分支是"2/4/8/16 逐个验退回"。这段与下列用例重叠，并且**与 WSI 约束
正面冲突**：

> 一个 HWND 同一时刻只能挂一张交换链。循环里再建第二张必然拿到
> `VK_ERROR_NATIVE_WINDOW_IN_USE_KHR`。

要"修好"它，只能每轮单独建/销 surface —— 而那正是
`MsaaSwapchain.WholeObjectRecreateReleasesVram`（t52 D1）已经在做的事，
且做得更彻底（它验的是整对象重建时显存回到基线）。

**所以它既守不住真缺陷、又和真实约束打架、又有更好的用例接管了它想守的全部内容。**

### 七、删的是什么，没删什么

| | |
|---|---|
| 删的 | **一条用例** `MsaaSwapchain.UnsupportedLevelRejectedAtSwapchain` |
| 保留 | `tests/magicblocks_msaa_test.cpp` **整个文件** |
| 保留 | 文件仍在 `magicblocks_test` 的登记里 |

文件里仍在用的四条：

- `MsaaSwapchain.PerImageMsaaBuffers`
- `MsaaSwapchain.MsaaPagesReleasedOnRebuild`
- `MsaaSwapchain.WholeObjectRecreateReleasesVram`（t52 D1）
- `MsaaSwapchain.CurrentTargetFollowsAcquiredImage`

原位置留了一段 tombstone 注释（`tests/magicblocks_msaa_test.cpp` 末尾 §裁定六），
指向本文档 —— 免得后来者看到 diff 里的 74 行删除以为是被误删，又照原样加回来。

### 八、登记表的变化（必须回答的三个问题）

| 问题 | 回答 |
|---|---|
| **原来几条？** | 45 条（`tools/test_registry_baseline.json`） |
| **现在几条？** | 46 条 |
| **少的去哪了？** | **一条都没少。** 裁定六删的是一条 gtest **用例**（case），不是用例**文件**；`check_test_registry.py` 按**文件**粒度登记，文件还在，所以登记数不降。**多的那 1 条**是 D9 新增的 `tests/magicblocks_android_scene_offscreen_test.cpp`（`PbrFlatBlockD9`，7 条用例），它守的是"默认取景只看得见一个面 / 六面同色相 / 中性 IBL 是常量 / 方向光三面都受光 / 顶点流不塌陷"这五件事 —— 也就是 D9 那个黄褐色平块的成因链。 |

`python tools/check_test_registry.py --root MagicBlocks` 复验：

```
[G-TESTREG] OK 测试登记表与基线一致: 46 条(基线 46 条),无消失、无幽灵、无注水、无过期、无缩水
```

---

## 九、验证留痕

| 项 | 结果 |
|---|---|
| `MsaaSwapchain` 用例数 | 删前 5 条 → 删后 4 条（`UnsupportedLevelRejectedAtSwapchain` 移除） |
| `Msaa` 用例数 | 5 条，未动 |
| 全量 gtest（排除 `SceneRenderer*Pipeline.*`） | 923 条 / 910 通过 / 1 跳过 / 12 失败 |
| 12 条失败 vs pristine HEAD | **逐条相同**，全是本批之前就红的；唯一差值 = 裁定六删掉的那 1 条 ⇒ 零新增失败 |

> 「12 条失败」不是本批引入的。它们是离屏 golden、命令录制、稳态分配等既有债，
> 已在缺陷报告 §八 之外另行登记，不属于 P2 范围。本批只保证**不新增**。
