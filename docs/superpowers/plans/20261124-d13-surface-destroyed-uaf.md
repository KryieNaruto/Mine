# 20261124 · D13 窗口 B：surfaceDestroyed 在渲染线程未退出时仍然 detach

## 1. 复现（无头 CLI / 用例入口）

D13 是 Android Surface 生命周期缺陷，桌面 CLI 无法直接复现；已有的人工复现步骤是
真机日志（`XCD1205AF826201978`）：

```
surfaceDestroyed
  渲染线程 5s 内未退出（可能卡在 present），跳过本次重建以免双线程抢 swapchain
  ...本次照样 detach...
Fatal signal 11, fault addr 0xc
  Fence::waitForever ← BufferQueueProducer::queueBuffer ← vkQueuePresentKHR
  ← VulkanSwapchain::present_current ← SceneRenderer::render_frame
```

静态判别入口（可无头运行）：

```bash
python3 tools/check_swapchain_rebuild_single_entry.py
```

现有 R1~R4 只覆盖 `rebuildSurface()` 的“先拆后建”，**没有覆盖
`surfaceDestroyed()` / `dispose()` 在 join 超时后的 detach**。

## 2. 根因

`EngineSurfaceView.stopRenderThread()` 在 `join(5000)` 超时时**故意保留**
`renderThread` 引用（这是对的，防止双线程同时 present）。但：

- `surfaceDestroyed()` 只把 `renderThread != null` 记进日志，随后**无条件**
  `session.detachSurface()`；
- `dispose()` 同样在 `stopRenderLoop()` 之后**无条件** `session.destroy()`。

`detachSurface()` → `SceneRenderer::detach_surface()` → `swapchain_.reset()` 的析构做
`vkDeviceWaitIdle()` + `vkDestroySwapchainKHR()` + `vkDestroySurfaceKHR()` +
`ANativeWindow_release()`。`vkDeviceWaitIdle` **不等待 presentation engine**，而此刻
`mb-render` 正卡在 `vkQueuePresentKHR` 内部、用着这块 `ANativeWindow`。窗口被释放后，
present 走到 `Fence::waitForever` 就是 use-after-free —— 正是 D13 的栈。

这是 t52 报告 §1.2 “窗口 B” 点名的路径，但 P0' 只修了 `rebuildSurface()`，没有修它。

## 3. 修复方案

两条销毁路径都改成与 `rebuildSurface()` 同一契约：**线程没停干净就什么都不拆**。

1. `surfaceDestroyed()`：`renderThread != null` → 记日志后 `return`，不调用
   `session.detachSurface()`。
   - 窗口引用继续被 session 持有 ⇒ 在飞 present 看到的 `ANativeWindow` 仍有效；
   - 线程退出后的下一次 surface 事件走 `rebuildSurface()` 的“先拆后建”，
     `attach_surface()` 入口本身也会先 `swapchain_.reset()`，不会漏链。
2. `dispose()`：同样先判 `renderThread != null`，未退出则不 `session.destroy()`。
   - 代价是极端情况下会话延迟到进程退出才释放；崩溃/泄漏二选一，选不崩。

不改的边界：
- `rebuildSurface()` 已经是这个契约，不动；
- `stopRenderThread()` 的 5 s join 上限不动（无界 join 会把 UI 线程一起卡死）；
- 不在 present 里加“窗口是否有效”的补丁式判断（那只挪走崩溃点，状态仍自相矛盾）。

## 4. 回归用例（先红后绿）

**静态门控**：给 `tools/check_swapchain_rebuild_single_entry.py` 增加 R5：

> `surfaceDestroyed` / `dispose` 函数体内出现 `detachSurface(` / `destroy(`
> 时，之前必须有一个 `renderThread != null`（或 `renderThread == null`）的
> 守卫分支，且该分支内以 `return` 结束。

判别力自检：把修复回退成“无条件 detach”（旧代码）→ R5 必须 exit 1；
恢复修复 → exit 0。

运行时：`emulator-5554`（API 36 / x86_64 / swiftshader_indirect）上
`am start` → 转屏 4 次 → 切前后台 6 轮 → 60 s 浸泡，要求：
- 进程 pid 不变；
- logcat 无 `Fatal signal 11`、无 `present_current` 栈；
- 若出现 `渲染线程 5s 内未退出`，其后不得紧跟 `-dtor` / `ANativeWindow_release`。

## 5. 影响面

`EngineSurfaceView.kt` 仅两处销毁路径；不改变正常路径（join 成功）的行为，
不影响 `rebuildSurface()`、交换链创建/销毁、渲染线程循环。

## 6. 不在本次范围（如实记录）

- **spec 层的 present 完成等待**：`vkDestroySwapchainKHR` 前没有
  `VK_KHR_present_wait`，`vkDeviceWaitIdle` 覆盖不到 presentation engine。
  线程已 join 的正常重建仍存在该理论缺口；需要 `oldSwapchain` 过渡或
  present-wait 扩展，属独立改动，本机无真机可验证。
- **D15**：根因已定位为 `create_brdf_lut_once()` 的 256²×1024 积分
  （桌面 6.1 s，真机约 12 s）；修法是离线预计算资产或后台线程，需产品决策。
- **D8**：`SyncModel.UiAndSdkChannelsStayIndependent` 仍红，SDK 通道读回全 0，
  未定位。
- **D1**：维持 t19/t20 的“非我们账本”结论，未改代码。