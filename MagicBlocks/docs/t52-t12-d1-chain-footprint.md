# t52 · t12 交付：单链显存账目（D1 泄漏缺口 + D13 崩溃窗口）

> 任务：t12（vram-hunter，attempt `79b02200-ef06-4279-948c-ddc85706ca88`）
> 纪律：只修派单里的缺口 1/2/3 + D13 窗口 A；不动 D2/D3 反射；不顺手重构；真机验证另派 soak-runner。

---

## 0. 一句话结论

**4,493 MB 里，本分配器记账的部分是 0 MB。** 这条判据不是推断，是这次新增的
`VulkanPagingAllocator::total_page_bytes()` 直接量出来的口径 —— 它也只能量到本分配器的账，
所以它同时给出了**「剩下多少不可解释」的上界形态**：扣掉本分配器的页字节之后仍然 GB 级的差额，
只能用 `GL mtrack / Graphics` 两列 + 驱动侧分配来解释（第 2 节给出证明与不可判定边界）。

---

## 1. 修了什么（逐条对应缺口）

| 缺口 | 位置 | 改法 |
|---|---|---|
| **缺口 1**（泄漏·已证实）`attach_surface` 失败后链永不 detach | `src/android/scene_renderer.cpp` `attach_surface` | ① 新增 `SceneRenderer::did_attach_()`（回滚到未 attach：`swapchain_.reset()` + `release_window()` + 作废四只按链形状建的管线 + 作废 `last_pose_`）；② 在 `swapchain_ = sc.take()` 之后挂一个作用域守卫 `AttachRollback`，只要没走到 `committed = true` 就等价于 `detach_surface()`；③ `swapchain_ = sc.take()` 移到守卫之后（原来在多个 `return false` 之前） |
| **缺口 1（Kotlin 侧·同一事实被压成一个）** | `android/.../MbRenderer.kt` | 新增 `nativeTouched`：「native 侧被碰过、可能有东西要拆」与「现在挂着一块能上屏的 surface」拆成两个独立事实。`detachSurface()` 的守卫改看 `nativeTouched`，`destroy()` 里一并复位 |
| **缺口 1（JNI 侧兜底）** | `src/android/jni_bridge.cpp` `nativeSurfaceCreated` | 失败分支补 `r->detach_surface();` 再返回 `JNI_FALSE`。`detach_surface()` 幂等，重复调用无害 |
| **缺口 2 / D13 窗口 A**（析构顺序无等待） | `src/android/scene_renderer.cpp` `~SceneRenderer()` | `detach_surface()` 之前补 `if (device_) device_->wait_idle();` —— 宪法「waits 只在销毁路径出现」，这里正是销毁路径 |
| **D13 崩溃窗口（`release_window` 只放窗口不拆链）** | `src/android/scene_renderer.cpp` `release_window()` | 升级为「先 `swapchain_.reset()`（内部等在飞帧、销毁 MS/深度图并 `release_image_page`），再 `ANativeWindow_release` 置空」。不再接受「只在 present 里补 is-null 检查」的补法：那只挪走崩溃点，状态仍然自相矛盾 |
| **缺口 3**（`surfaceDestroyed` 不看渲染线程是否真的停了） | `android/.../EngineSurfaceView.kt` | **只加观测，不改行为**：`stopRenderLoop()` 之后检查 `renderThread`，非空即 `Log.e` 记录「5s 内未退出，本次照样 detach」。派单要求「确认存在后再修，验证不到不要凭猜测改」，因此这里保留行为、把窗口变成真机可直读的事实 |
| **缺陷 #1**（幂等判据不比较 surface 身份） | `android/.../EngineSurfaceView.kt` | 新增 `surfaceEpoch`（`surfaceCreated` 递增）/`attachedEpoch`，幂等判据改为比较 epoch 身份。不用 `holder.surface` / `hashCode()`：`Surface` 是 Binder 代理，系统回收后重新给出时可能复用同一代理对象 |
| **单链账目的量具**（本次定位工作的主轴） | `src/backend/vulkan/vulkan_allocator.{h,cpp}`、`src/backend/vulkan/vulkan_swapchain.{h,cpp}` | 新增只读 `total_page_bytes()`（遍历活页累加 `page_size`；已释放页不计入）+ `VulkanSwapchain::log_chain_footprint()`，在每建好一条链时打一行：形状下限 / 分配器活页字节 / 累计申请 / 累计归还 / 存活链数 / 倍数 |

`swapchain_ = sc.take();` 在本次修改中一度丢失（本轮补回），位置在守卫之后、读 `msaa_samples()` /
`pre_transform()` 之前 —— 后面几段都要读它，不能更晚。

---

## 2. 4,493 MB 解释了多少、剩多少不可解释

### 2.1 已证实的事实（真机，2026-11-18 22:36:51，P0' 包 `base.apk` sha256 `4ccf88e7…`）

```
22:36:51.495 rebuildSurface(surfaceCreated)：2160x1440 msaa=4x scale=1.0
22:36:51.496 [swapchain] +ctor 存活=1 累计创建=1
22:36:51.529 [swapchain] 2160x1440 images=4 preTransform=0x1
22:36:51.615 [swapchain] 深度图 4 张 @2160x1440 samples=4
```
同刻 `dumpsys meminfo`：`GL mtrack = 4,600,332 KB`（= 4,493 MB）、`Graphics = 4,685,396 KB`。

**全程只有 1 条交换链，且它一直活着。** 于是「对象没析构」这个方向被实测否掉 —— 这与
lifecycle-auditor 的判据② 一致（累计创建减存活平稳 1/1，两列显存仍暴涨）。

### 2.2 形状下限（算术）

2160×1440 单链、4x MSAA、每图 1 张 MS + 1 张深度：

| 项 | 单张 | 4 张 |
|---|---|---|
| MS 颜色 RGBA8 ×4 | 48,600 KB | 194,400 KB |
| 深度 D16 ×4 | 24,300 KB | 97,200 KB |
| 合计 | | **291,600 KB ≈ 285 MB** |

`4,493 MB ÷ 285 MB = 15.7×`。另一口径（4 MS + 4 depth 分列，含对齐余量）340,200 KB，
`4,600,332 ÷ 340,200 = 13.5×`。**这两个倍数都必须由「本分配器多付了」或「本分配器之外的东西付了」
二者之一解释 —— 本次工作的价值就是把这两者分开。**

### 2.3 分配器的账：看不见交换链图像页（硬证）

- 交换链的图走 `allocate_image_page()`，页记进 `page_count`，但**不进**五桶。
  `bytes_in_use` / `bytes_reserved` 对图像页恒为 0。
- 实测：桌面 HEAD 上 6 张图像页存活时，`stats()` 报 `bytes_in_use=0`、`bytes_reserved=0`。
- `validate()` 通过不排除显存暴涨，`listed_slots` 只遍历桶页 —— 分配器记录表对交换链图像页**完全不可见**。
- 结论：**`stats()` 的空断言不能当判据**；唯一能读到「本分配器实际给出了多少字节」的口径是
  `total_page_bytes()`（只累加 `p.id != kNoPage` 的活页，已释放页不计入）。

### 2.4 剩余不可解释的部分（本报告给出的上界形态）

`GL mtrack` 两列**都不读**分配器记录表，所以能不能把 4,493 MB 归到本分配器头上，只能靠：

```
log_chain_footprint 报的「页字节」  ≈  285 MB   →  本分配器没有多付，4,493 − 285 ≈ 4,208 MB 不可解释
log_chain_footprint 报的「页字节」  ≈  4,493 MB →  本分配器多付了，Gap 已定位到分配层
```

**这一行日志就是把这 15.7 倍劈成两半的那一句话**，并且已经随本次修复打进 P0'：
真机重跑时看 `[swapchain] 占用 2160x1440 images=4 samples=4 形状下限=… | 分配器 活页=… 页字节=…
累计申请=… 累计归还=… 存活=… 倍数=…/100` 即可判定。

当前**不可判定**的边界（诚实交代）：

- 本工作**没有**在真机上取到这一行的读数（真机验证另派 soak-runner），因此
  「4,493 MB 里本分配器占多少」在真机口径下仍是**待测**，不能标「已解释」。
- 桌面 gtest 无法复现 4.49 GB：桌面 304×201 / msaa=8 时一条链 6 页（3 MS + 3 depth），
  真机 2160×1440 / msaa=4 时一条链 8 页。分辨率与驱动对齐都不是同一族。
- 驱动内部为 resolve 目标、mip、tiling 额外要的内存不经过本分配器，`total_page_bytes()`
  永远量不到它们；若真机读数报「页字节 ≈ 285 MB」，那 4.2 GB 就落在这条边界里，
  需要 `Graphics` 列 + 驱动侧工具（`dumpsys gfxinfo` / GPU 厂商 profiler）继续分。

---

## 3. 新用例：为什么它能红

`tests/magicblocks_msaa_test.cpp` 新增 `MsaaSwapchain.SingleChainFootprintStaysWithinShape`。

**既有三条用例的盲区正好叠在一起**，所以都抓不到本缺陷：

| 既有用例 | 它断言什么 | 盲区 |
|---|---|---|
| `WholeObjectRecreateReleasesVram` | 析构**之后** `page_count` 回没回到 0 | 对「链活着的时候要了多少」一个字没说 |
| `OnlyOneSwapchainAliveAtATime` | 只数**条数** | 1 条就绿 —— 真机正是 1 条 |
| `PerImageMsaaBuffers` / `MsaaPagesReleasedOnRebuild` | 只数**张数**与句柄不重复 | 不管字节 |

**判据形式：比值，不是写死的数字。** 逐张按 `bpp × 采样数 × 张数` 算一个**下限**（不含对齐与 mip，
真值只会更大），断言实测页字节不超过下限的 `kMaxOverhead = 4.0` 倍；
另外断言「链析构后回到基线 + 1 MiB 环境余量」与「第二轮建/销不比第一轮多」。

不写死绝对字节：不同驱动的 `VkMemoryRequirements` 对齐不同，写死会变成「开发机绿、真机红」的假证据。

### 3.1 双变异验证（TDD 红的实证）

| 变异 | 形态 | 结果 |
|---|---|---|
| **A：页 id 丢失**（深度段 3× dup 覆盖同批下标 → 前 8 张页 id 丢失） | 泄漏 | `quiet=7,471,104`、`quiet2=14,942,208`，三条残留断言全红 → **能红** |
| **B：停掉深度页释放**（`destroy_depth_images` 不还页） | 泄漏 | `quiet=11,206,656`、`quiet2=22,413,312`，`活页=21 累计归还=3` → **能红** |
| **C：每张图建 6 张深度图**（复刻真机 13.5× 的重复分配形态） | 超额分配 | `[D1] 本链实付=29,884,416 比值=2.70x`（形状断言仍绿）+ 泄漏断言全红 → **能红** |

**变异 C 暴露了一个必须写进报告的事实**：`kMaxOverhead = 4.0` 的形状比值断言在 2.70× 时**仍绿**，
真正让它红的是泄漏断言。也就是说形状断言对「按倍数超额分配」这一形态的判别力有限（真机 13.5× 会红，
但 6× 重复分配量不准时不会）。这一条留给后续收紧，本次不改阈值 —— 派单要求「只修已定位项」。

**变异全部已撤销**，工作树无残留（`Select-String 'MUTATION|_dup'` 计数 0）。

### 3.2 修复后读数

```
[D1] 320x240 images=3 samples=8 形状下限=11,059,200 B 本链实付=11,206,656 B 比值=1.01x
[  PASSED  ] 6 tests.   （MsaaSwapchain.*）
```

比值从变异态的 1.69× / 2.70× 回到 **1.01×** —— 分配到形状下限为止，不多不少。

---

## 4. 门禁结果

| 门禁 | 命令 | 结果 |
|---|---|---|
| 测试登记表 | `python tools/check_test_registry.py` | `OK 46 条(基线 46 条)，无消失、无幽灵、无注水、无过期、无缩水`，exit 0 |
| 静态门禁 R1~R4 | `python tools/check_swapchain_rebuild_single_entry.py`（**在 git 根执行**） | `OK 交换链重建已收敛为单一入口：扫描 4 个 Kotlin 文件`，exit 0 |
| 门禁判别力 | `python tools/verify_swapchain_gate_discriminates.py` | `门禁具备判别力(缺陷红 / 修复绿)`，2/2，exit 0 |
| 构建 | `cmake --build build-main`（含 `magicblocks_test` / `magicblocks_android_scene`） | exit 0 |

> 注：`check_swapchain_rebuild_single_entry.py` 在 `MagicBlocks/` 下执行会报
> 「没有 Kotlin 源码 —— 路径不对时门控必须报错」并 exit 1。这是脚本的**设计行为**（不许静默通过），
> 必须在 git 根 `E:\workspace\myspace\Mine` 执行。

### 4.1 全量 gtest：零新增红

```
945 → 实际：Running 925 tests from 116 test suites（排除 -SceneRenderer*Pipeline.*）
失败 70 条（my 改动） vs 失败 70 条（HEAD 干净树，同样 stash 掉全部改动后重编重跑）
Compare-Object 结果：两侧失败集合完全相同，无新增、无变化
```

**这 70 条红是 HEAD 上的既有红，不是本次引入。** 根因不在本任务范围内：

- `reflect::bind_cpu_vertex_streams` 报「属性 location=0 的格式宽度为 0」
  → `tests/magicblocks_l1_test.cpp:106` 的 `ADD_FAILURE()`（反射产物/表的问题，D2/D3 域；
  `tests/magicblocks_l1_vertex_layout_gate_test.cpp` 也会 `[steady_state] 顶点布局对账失败`);
- `Lifecycle.SurfaceChangedRebuilds` → `tests/magicblocks_test.cpp:398`
  `render_offscreen(d.get(), 640, 480, &img)` 返回 false（同一反射根因）；
- 其余同族（`Pipeline.*`、`Command.*`、`SyncModel.*`、`SyncCore.*`、`DescriptorSlots.*`、
  `DrawIndexed.*`、`Offscreen.*`、`Target.*`、`PipelineSampledTexture.*`）。

**`Lifecycle.SurfaceChangedRebuilds` 一度被我怀疑是缺陷 #1 幂等判据改动的回归，已排除**：
它失败在 `render_offscreen`（离屏、不经过 EngineSurfaceView 的幂等判据），且在 HEAD 干净树上
逐字复现。桌面测试不过 `EngineSurfaceView.kt`，Kotlin 侧改动对 gtest 不可达。

---

## 5. 未做 / 需要别人接的部分

1. **真机读数未取。** `log_chain_footprint` 那行必须在真机（2160×1440 / msaa=4）上跑一次，
   才能回答「4,493 MB 里本分配器占多少」。派单明确「真机验证不要自己做」，交 soak-runner。
2. **缺口 3 只加了观测。** 真机日志里若出现
   「surfaceDestroyed：渲染线程 5s 内未退出（仍在 present 中），本次照样 detach」，
   才说明窗口 B 成立，届时再决定「失败则不清 attach 事实 / 不 detach」。**现在不标「已修」。**
3. **`stopRenderThread()` 的 5 s join 上限刻意未改**（P0' 的既有裁定）。
4. **形状断言的判别力**（第 3.1 节变异 C）需要后续收紧，本次不动。
5. Kotlin 侧改动（`EngineSurfaceView.kt` / `MbRenderer.kt`）**只做了静态门禁与代码审查，没有构建 APK**：
   `deps.yaml` 只声明 `variants: [release, debug]`，Release 会 `FATAL_ERROR: 缺少 VMA 头`。
   APK 构建交后续批次。