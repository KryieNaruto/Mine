// MagicBlocks —— Android 场景渲染器（JNI 层的 C++ 实现）
//
// 职责：把一个立方体渲染进**壳层给的 Surface**，全程零 CPU 回读。
//
// 与 cube_demo 的关键区别：
//   cube_demo：离屏目标 + readback_rgba8  → 有回读（那是 CI/golden 专用）
//   本文件  ：swapchain image + vkQueuePresentKHR → 无回读
//
// 生命周期由 Kotlin 侧驱动：
//   nativeCreate()             → 建设备/管线/缓冲
//   nativeSurfaceCreated(w)    → 建 swapchain（拿到 ANativeWindow*）
//   nativeRenderFrame(qx,qy,qz,qw,scale) → 取图 → 录制 → 提交 → 呈现
//   nativeSurfaceDestroyed()   → 拆 swapchain
//   nativeDestroy()            → 拆设备
#pragma once

#include <atomic>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "magicblocks/device/render_device.h"
#include "magicblocks/device/swapchain.h"
#include "magicblocks/primitives/camera.h"
#include "magicblocks/primitives/ibl.h"
#include "magicblocks/primitives/material.h"
#include "magicblocks/primitives/material_presets.h"
#include "magicblocks/primitives/mesh.h"
#include "magicblocks/primitives/model_catalog.h"
#include "magicblocks/primitives/sky.h"
#include "magicblocks/primitives/types.h"
#include "magicblocks/resources/buffer.h"
#include "magicblocks/resources/command.h"
#include "magicblocks/resources/pipeline.h"
#include "sketch_session.h"

namespace magicblocks::android {

namespace dev = magicblocks::device;
namespace res = magicblocks::resources;
namespace prim = magicblocks::primitives;

// 立方体/模型两条管线共用的 push constant 布局（128 字节 = 两个 mat4）。
//
// 【字段必须同时满足两个 shader，不能只满足一个】
//
//   kCubeVS    : +0 view_proj : float4x4 / +64 world         : float4x4
//   kL3SceneVS : +0 view_proj : float4x4 / +64 normal_matrix : float4x4
//
// 两条 shader 的**字节形状完全一致**（0/64 各 64B），只有第二个字段的语义不同。
// 所以这里不能叫 world，也不能叫 normal_matrix —— 叫任何一个名字都会让只读
// 另一条管线的人以为那是它的字段。按语义它是"作用到顶点/法线上的那个矩阵"：
// 立方体拿它算 pos*M，模型拿它算 n*M（MBMat3From 取左上 3×3）。
//
// 曾经这里是 view_proj + world，而 model_pipeline_desc 继承的是 cube 的字节码
// （kCubeVS/kCubeFS），所以两个字段都对得上 —— 那种"对得上"是巧合，代价是
// 模型管线压根没跑 l3SceneVS。详见 model_pipeline_desc 处关于 07904 的说明。
struct PushConstants {
  float view_proj[16];     // offset 0：两条 shader 都有，语义相同
  float vertex_xform[16];  // offset 64：kCubeVS=world / kL3SceneVS=normal_matrix
};
static_assert(sizeof(PushConstants) == 128, "push constant 必须是 128 字节");

// PBR 管线的 push constant 布局（与 shaders/pbr_scene.frag 的声明逐字段对应）。
//
// 与上面的 PushConstants 不同：PBR 的片元需要**相机世界位置**（算视线 V）
// 和曝光，而移动端的 push constant 上限是 128 字节 —— 两个 mat4 就占满了。
// 所以 PBR 用 shader_library.h 里既定的 96 字节布局：
//
//   offset  0 : mat4 view_proj   (64B)  VS 用
//   offset 64 : vec4 viewport    (16B)  xy = 像素宽高；zw 保留
//   offset 80 : vec4 misc        (16B)  xyz = 相机世界坐标；w = 曝光
//   offset 96 : vec4 lighting    (16B)  x = 环境光强度；y = 方向光强度；zw 预留
//
// 法线矩阵不在这里：PBR 的几何都是**等比归一化**过的（模型加载时归一化到
// 单位球，立方体是单位立方体），此时 model 矩阵恒为单位阵（见 record_into），
// 法线直接就是世界法线 —— 少一个 mat4 正好换来相机位置。
//
// lighting 为什么单独起一块而不是塞进 misc（2026-11-14）：
//   misc 的 4 个分量已经占满（xyz 相机位置 + w 曝光），没有空位。硬塞会覆盖
//   相机位置或曝光，症状是"整片过曝/全黑"或"高光位置全错"。
//
// lighting 为什么能进 push constant：它对一次 draw 内的**所有顶点/实例都相同**，
// 属于全局变体性质的量 —— 正是 push constant 该装的东西。
//
// 从此 env_intensity_ 才有真正的消费者（lighting.y 方向光强度目前恒为 CPU
// 侧的 1.0，与原硬编码 kDirectIntensity 一致，暂不开放为可调项）。在此之前
// set_env_intensity() 是个**假 API**：JNI 能调、值能存、getter 能读、
// 单测验证钳位也全绿，但 shader 里写死 kEnvIntensity = 3.0，画面纹丝不动。
// 那种"看起来能用"比"没做"更有害。
struct PbrPushConstants {
  float view_proj[16];  // offset 0
  float viewport[4];    // offset 64
  float misc[4];        // offset 80：xyz = 相机世界坐标，w = 曝光
  float lighting[4];    // offset 96：x = 环境光强度，y = 方向光强度，zw 预留
};
static_assert(sizeof(PbrPushConstants) == 112, "PBR push constant 必须是 112 字节");

// ---------------------------------------------------------------- PBR 描述符槽位
//
// 与 shaders/pbr_scene.frag 的 layout(set = 0, binding = N) 逐项对应。
// **这些编号是契约**：shader 里写死 binding，这里必须一字不差。
// 曾经踩过的坑：shader 里 binding 写 0/1/2、C++ 里按 1/2/3 声明，编译期完全
// 看不出来，运行时要么描述符写失败、要么采到别的表 —— 画面是"颜色不对但能跑"。
// 辐照度立方体：binding 8（**必须**和 VS 的 pbrSceneVSpc=0 分开）。
//
// 曾经和 VS UBO 共用 binding 0、靠 VK_EXT_mutable_descriptor_type 表达
// "同号两类型"。但目标真机 Mali-G57 MC2 的设备扩展列表里没有这个扩展
// （`adb shell cmd gpu vkjson` 实测），于是 PBR 管线根本建不出来 ——
// 选天空盒时 UI 报"加载失败"，而 IBL 已经算完。
// 现在 0..8 全部是"一个 binding 一种类型"：
//   0 = VS 的 pbrSceneVSpc，1..5 = 预滤波五级，6 = BRDF LUT，
//   7 = FS 的 pbrSceneFSpc，8 = 辐照度立方体。
inline constexpr res::u32 kPbrBindingIrradiance = 8;
// 预滤波立方体：**每一级粗糙度占一条独立 binding**（1..5）。
// 不能像桌面版那样用一张带 mip 链的立方体 —— ICubeMap 的 mipLevels 恒为 1
// （见 texture.h），索引进 set 里反而是唯一能表达"按粗糙度低通"的形式。
// 也**不要**写成 `samplerCube uPrefiltered[5]`：L1 的槽位契约是"每个 binding
// 只放 1 个采样器"，数组声明会让 layout 只有 binding 1 + descriptorCount=5，
// 而渲染器按 1..5 逐级绑定时会因"未声明 binding"被拒绝。
inline constexpr res::u32 kPbrBindingPrefilteredBase = 1;
inline constexpr res::u32 kPbrPrefilterLevels = 5;
inline constexpr res::u32 kPbrBindingBrdfLut = kPbrBindingPrefilteredBase + kPbrPrefilterLevels;
static_assert(kPbrBindingBrdfLut < res::kMaxDescriptorSlotsPerSet,
              "PBR 的 9 个描述符槽位超过了 L1 单集上限");
static_assert(kPbrBindingIrradiance < res::kMaxDescriptorSlotsPerSet,
              "PBR 辐照度槽位超过了 L1 单集上限");
// 顶点缓冲 binding 号：0 = 逐顶点（48B Vertex），1 = 逐实例（InstanceAttribs）。
inline constexpr res::u32 kPbrBindingPerVertex = 0;
inline constexpr res::u32 kPbrBindingPerInstance = 1;

// ---------------------------------------------------------------- t34 B：UBO 槽位
//
// push constant 全量迁到 UBO 后，各管线被迁走的块落在这些 binding 上。
// 数字与 shaders/*.slang 里的 `[[vk::binding(N,0)]]` 逐项对应，
// 并由 pbr_pipeline_desc / model_pipeline_desc 用反射逐条对账（对不上 abort）。
//
// 场景/model/cube 三条：块在 binding 0（它们在此之前没有任何描述符槽位）。
inline constexpr res::u32 kSceneUboBinding = 0;
// PBR 的**两个**块必须分居不同 binding：descriptor set layout 是管线级的，
// VS 与 FS 共用同一份 set，同号会被两个不同块抢占。
//   VS 的 pbrSceneVSpc —— binding 0（VS 侧此前无槽位）
inline constexpr res::u32 kPbrVsUboBinding = 0;
//   FS 的 pbrSceneFSpc —— binding 7（0..6 已被 IBL 三组表占满）
inline constexpr res::u32 kPbrFsUboBinding = kPbrBindingBrdfLut + 1;
static_assert(kPbrFsUboBinding < res::kMaxDescriptorSlotsPerSet,
              "PBR 片元的 UBO 槽位超过了 L1 单集上限");

// 内置立方体的顶点结构：一个面 4 个顶点，6 面共 24 个；每面独立
// 颜色/法线 → 六面明暗不同。
//
// ★ 2026-11-17：**cube 已统一到 primitives::Vertex（48B / 4 属性）**。
//
//   这份结构体现在是 prim::Vertex 的别名，不再是独立的 36B 草稿。原因：
//   项目只保留**一种**顶点格式，cube 与 model/PBR 吃同一份 48 字节顶点。
//
//   【这次为什么要改】
//   shaders/cube.vert 早已被改成 4 个输入（position/normal/color(RGBA8)/uv），
//   debug.slang 的 cubeVS 也随之声明 4 属性 —— 也就是说**顶点格式由 shader
//   决定**这一条从未变过，变的是 shader。旧的 36B 结构体是"shader 还只有 3
//   属性"那个时代的遗留；shader 改成 4 属性后，36B 数据喂进去必然对不上。
//
//   【顺序：shader 与 C++ 必须同时改，不能只改一边】
//   36B↔48B 的错配是这个项目最难查的一类缺陷：
//     · 「48B 数据 + 36B 布局」→ 从第二个顶点起每个字段错位，三角形炸成尖刺，
//       Vulkan 一条 validation 消息都没有（2026-11-14 真实踩过）；
//     · 「36B 数据 + 48B 布局」→ 同一类错位，只是方向相反。
//   所以这里与 build_vertices() 的产出、cube.vert 的声明三者必须同一步长，
//   static_assert 把 C++ 侧钉死，反射对账把 shader 侧钉死。
//
//   location 分配（与 prim::Vertex 一致）：
//     0 = position(float3)  1 = normal(float3)
//     2 = color(ubyte4norm) 3 = uv(float2)
using Vertex = prim::Vertex;
static_assert(sizeof(Vertex) == sizeof(prim::Vertex),
              "cube 顶点流必须与 primitives::Vertex 同一步长（全项目只有一种顶点格式）");
static_assert(sizeof(Vertex) == 48, "cube 顶点流应为 48 字节，与 kCubeVS 的 4 属性反射契约一致");

// ---------------------------------------------------------------- 面标签（历史遗留）
//
// 内置立方体的顶点色曾是**面标签**（每面一个饱和色，给 cube.frag 区分朝向用），
// 不是反照率。PBR 的 albedo 必须来自材质实例，两者相乘的后果是"16 个材质预设
// 看起来完全一样"（数学上被面标签压低、染色了）。
//
// ---- 曾经的做法（已废弃，保留说明防止回退）----
// ① 想把面标签的 G 通道顶到 2.0，让片元用"G > 1"识别并忽略顶点色。
//    **这条路不成立**：顶点色是 normalized ubyte4，上界就是 1.0，2.0 在 8bit
//    里存不进去（被钳到 1.0 或回绕），判据永远不会触发。
// ② 给 PBR 单造一份"48B + 白顶点色"的专用缓冲（build_pbr_face_label_vertices）。
//    **这条路也已删除**：它让几何有两份来源、两套步长，正是 36B/48B 那个
//    bug 的温床。现在内置立方体与预设 OBJ 走**同一条** 48B 顶点流，
//    顶点色统一为白，albedo 全部来自材质实例。
//
// 这个常量只为兼容既有测试的引用而保留，实际渲染路径**不再使用**。
inline constexpr float kPbrFaceLabelSentinelG = 2.0f;

// ---------------------------------------------------------------- 管线描述
//
// 这两条管线描述**对外开放**（不是 scene_renderer.cpp 里的匿名 namespace），
// 原因是它们编码了一份"看不见的契约"，而违反它的症状极难从画面上倒推：
//
//   内置立方体的顶点是 36 字节（pos3 + nrm3 + col3，全 float）；
//   预设 OBJ 模型的顶点是 48 字节（pos3+pad / nrm3+pad / RGBA8 + uv2 + pad，
//   见 primitives/mesh.h）。两条管线一旦合并成一条 36 字节步长的，
//   GPU 从第二个顶点起每个字段都读在错位的字节上 —— 每个三角形三个角各自
//   飞走，就是用户说的"三角面片全炸"，而且**不报任何错**。
//
// 所以布局必须能被测试逐字段断言（tests/magicblocks_android_scene_renderer_test.cpp）。
// samples 必须与交换链真实生效的采样数一致，两个函数都原样透传。
//
// with_depth 必须与**本次 pass 的实际深度附件**同口径（调用方传
// swapchain_has_depth_）：管线声明了深度、pass 却没有深度附件（或反过来）
// 时 Vulkan 会把绘制命令静默丢弃 —— 不报错、不崩溃，只有一张清屏色。
res::PipelineDesc cube_pipeline_desc(res::u32 samples, bool with_depth);
res::PipelineDesc model_pipeline_desc(res::u32 samples, bool with_depth);
// PBR 管线：顶点布局同 model_pipeline_desc，另加逐实例属性（binding 1）
// 与 3 个命名描述符槽位（IBL 三张表）。transparent=true 时 alpha 混合 + 不写深度。
res::PipelineDesc pbr_pipeline_desc(res::u32 samples, bool with_depth, bool transparent);

// 内置立方体的顶点流（24 个顶点，每面 4 个，面序 +X,-X,+Y,-Y,+Z,-Z）。
//
// 【为什么对外暴露】t52-D9 的缺陷描述里"黄褐色"三个字直接来自这份数据的
// 顶点色（改之前 +Z 面是 0.95/0.80/0.20、-Z 面是 0.95/0.55/0.15，都是黄褐系）。
// 那是**兜底通路 cube.frag 真正读的数据**，必须能被用例量出来，否则任何人
// 再改一次配色都只能靠肉眼在 pad 上"看着像不像"。
//
// 这不是为了测试方便而开的洞：这份顶点流是"内置立方体长什么样"的唯一来源，
// 它的可见契约（顶点格式 36B、面法线朝向、面朝向系数）本来就该被断言。
std::vector<Vertex> cube_vertices_for_test();

// ---------------------------------------------------------------- 场景 item
//
// 一个要画的东西 = **几何 + 材质 + 变换** 三件套绑在一起。
//
// 为什么把这三样放进同一个结构体，而不是像以前那样各留一个单值成员：
//   以前是 `model_`（几何）+ `material_`（材质）两个成员并行维护，于是
//   "换材质"和"换模型"是两条互不知情的链路。多物体场景下这个模型直接失效
//   —— 只能靠"每帧改一次单值成员然后重画一遍"来伪造多材质，那就是
//   N 次 set_material + N 次 draw。用户说的"model 和 material 的抽象无法联动"
//   指的就是这个：不是某一个 bug，是**这两件事从来没有被表达成同一件事**。
//
// 于是"Model 绑定 Material 即可更新渲染效果"在这里变成字面意思：
// 改 `item.material` 槽位 → 下一帧该物体就用新材质，不需要任何额外调用。
struct SceneItem {
  // 几何来源。**渲染器不持有它**，只存裸指针（见 set_scene_items 的生命周期契约）。
  //
  // 为什么是 ILoadedModel 而不是 IMesh：IMesh 按约定**不拥有缓冲**
  // （mesh.h:119），它的 vertex_buffer/index_buffer 由别人持有。只拿 IMesh*
  // 等于把一个对象劈成两半，任何一半先释放都是悬垂 —— 而悬垂的表现是花屏，
  // 不是崩溃。ILoadedModel 同时拥有 mesh 与两个缓冲（model_catalog.h:129-130），
  // 生命周期天然自洽。
  //
  // 也不自造带 generation 的句柄：primitives 层没有这个类型（只有 MeshId，
  // 而 0 号是 kInvalidMeshId、在稀疏表里又要求"合法但全 0"），造一个等于
  // 新开一层资源管理。写明契约 + Release 下逐项检查是当下成本最低的 fail-loud。
  const prim::ILoadedModel* model = nullptr;

  // 材质表槽位（IMaterialTable::intern 的返回值）。渲染器按它去表里取
  // StandardParams 填实例属性。
  prim::MaterialSlot material = prim::kDefaultMaterialSlot;

  // 世界矩阵（列主序，与 InstanceAttribs::model[16] 同序，可直接 memcpy）。
  prim::Mat4 world{};
};

// 一帧里最多几个 PBR 实例。
//
// 【约束来源，别只调大这个数字】实例属性缓冲是**每帧整块重传**的
// （upload_material_instance 没有增量上传路径），112B × 256 = 28KB 是移动端
// 单次 staging 拷贝的舒适区。调到 1024 就是 112KB/帧；而用户拖材质滑条时
// pbr_instance_dirty_ 每帧为真，等于每帧一次 vkCmdCopyBuffer + submit 等待，
// 直接把帧率打下去。
// 真要支持更多实例，正确做法是**加增量上传**，而不是把这个上限改大。
inline constexpr std::size_t kMaxPbrInstances = 256;

class SceneRenderer {
 public:
  SceneRenderer() = default;
  ~SceneRenderer();

  SceneRenderer(const SceneRenderer&) = delete;
  SceneRenderer& operator=(const SceneRenderer&) = delete;

  // 建设备与资源。device 用**真实 GPU**（pad 上的 Mali）。
  bool init(std::string* err);

  // 壳层 Surface 就绪：建 swapchain。window 是 ANativeWindow*。
  bool attach_surface(void* window, int width, int height, std::string* err);
  void detach_surface();

  // 同一块 surface 上只重建交换链（保留 VkSurfaceKHR / ANativeWindow）。
  // MSAA / 上屏缩放 / 同 surface 尺寸变化都走这里，禁止 detach→attach。
  bool reconfigure_surface(int width, int height, std::string* err);

  // 最近一帧的拆分耗时（微秒）：acquire_us = acquire 等待（上屏侧背压），
  // cpu_us = 录制 + 提交（不含 acquire 等待、不含 present），total_us = 整帧。
  std::uint64_t last_frame_acquire_us() const { return last_frame_acquire_us_; }
  std::uint64_t last_frame_cpu_us() const { return last_frame_cpu_us_; }
  std::uint64_t last_frame_total_us() const { return last_frame_total_us_; }

  // 渲染一帧并直接呈现到 Surface。全程无 CPU 回读。
  //
  // 相机约定（见 record_into 里的说明）：
  //   **姿态是一个单位四元数 (qx,qy,qz,qw)**，表示相机（机体系 → 世界系）。
  //   Kotlin 侧每帧右乘三个增量：
  //       q ← normalize( q * Rx(上下拖动角) * Ry(左右拖动角) * Rz(滚转角) )
  //   右乘 = 绕机体轴，所以：
  //       左右拖永远绕**当前相机自己的 up**；
  //       上下拖永远绕**当前相机自己的 right**；
  //       双指拧永远绕**当前相机自己的 back**。
  //   四元数没有欧拉角那种万向节奇点，360° 无死角，且**不做任何夹取**。
  //   scale     : 缩放（双指捏合）。
  //   pan_x/y   : 平移（双指拖动），世界空间偏移量。
  bool render_frame(float qx, float qy, float qz, float qw, float scale, float pan_x,
                    float pan_y, std::string* err);

  bool surface_ready() const { return swapchain_ != nullptr; }

  // ---------------------------------------------------------------- 离屏（t52 D9）
  //
  // **这里不会渲染出图，而是明确拒绝** —— 见 .cpp 里 run_offscreen_frame 的
  // 能力边界说明：离屏目标与上屏交换链在 Vulkan 提交路径上不是同一类目标
  // （present 布局），复用上屏录制去渲离屏会直接崩在 submit_device_frame。
  // 明知会崩还留一个"能调用"的函数比没有更糟，所以它在没有 surface 时
  // 返回 false 并把原因说全。
  //
  // 这条声明保留的意义：它是 D9 定位过程中**验证过并写下的边界**，
  // 而不是"本来想做但没做完"。将来若真需要离屏出图，正确做法是给后端加一条
  // 按 AttachmentShape::from_swapchain=false 的独立提交通道，而不是在这里
  // 复用上屏那一条。
  bool run_offscreen_frame(int width, int height, float qx, float qy, float qz, float qw,
                           float scale, float pan_x, float pan_y,
                           std::vector<std::uint8_t>* out_rgba8, std::string* err);

  // 本渲染器当前持有的设备（只读借用，用于诊断/探针）。
  //
  // 存在的理由：离屏验收要量"这块像素是不是被 PBR 画的"，就得问设备要同一个
  // 分配器/能力表；重新 create_render_device() 会造出第二块设备，量到的不是
  // 同一份状态。返回 nullptr 表示尚未 init 成功。
  dev::IRenderDevice* device() const { return device_.get(); }

  // ---------------------------------------------------------------- 预设模型
  //
  // 场景里的物体默认是内置立方体；Kotlin 侧从列表里选中某个预设 OBJ 后，
  // 后续每一帧都画它（覆盖内置立方体）。"画哪一层"由这里决定，Kotlin 只给路径。

  // 切到 `path` 指定的 OBJ。成功返回 true；失败返回 false 且**保持原状**
  // （不静默切回立方体，也不留半成品网格）。`name` 只用于日志/状态文本。
  //
  // 必须在 UI 线程调用（与 render_frame 同一个线程）：内部要建 GPU 缓冲。
  bool load_model(const std::string& path, const std::string& name, std::string* err);

  // 切回内置立方体（释放已加载的模型）。
  void clear_model();

  bool has_model() const { return model_ != nullptr; }

  // MSAA 采样数（1=关闭）。必须在 attach_window **之前**设置 ——
  // 采样数决定交换链建几张什么规格的 MS 图，也决定管线按几采样建。
  // 设备不支持时不会失败，会退回 1x 并打日志说明原因。
  void set_msaa_samples(std::uint32_t n) { msaa_samples_ = n == 0 ? 1u : n; }
  std::uint32_t msaa_samples() const { return msaa_samples_; }
  // 实际生效的采样数（可能因设备不支持而低于请求值）。
  std::uint32_t effective_msaa_samples() const { return effective_msaa_samples_; }

  // ---------------------------------------------------------------- 上屏分辨率缩放
  //
  // 交换链按 `scale` 倍的尺寸建（0.25 ~ 1.0），合成器再把这张小图放大铺满屏幕。
  // 分辨率是**填充率**的第一决定因素：2160x1440 @ MSAA4 的整屏写是本场景
  // 15.5ms/帧的大头，降到 50% 就是 1/4 的像素量。
  //
  // 必须在 attach_surface **之前**设置（尺寸决定交换链建多大）；运行中改
  // 会走 detach→attach 由 Kotlin 侧触发重建。
  void set_render_scale(float scale);
  float render_scale() const { return render_scale_; }
  // 当前交换链的**实际**像素尺寸（已按 scale 缩放且取整）。
  int render_width() const { return width_; }
  int render_height() const { return height_; }
  // 设备**报告支持**的采样数列表（升序，例如 {1,4,8}）。
  //
  // 为什么要问设备而不是在 UI 里写死 {1,4,8}：不同手机的 GPU 支持面差异很大
  // （有的只到 4x，有的到 16x），把 8x 写死在按钮上会出现"点了 8x 却悄悄退回
  // 4x"的假象 —— 这台 pad 上就真的验证过这种静默降级，所以必须由设备说了算。
  std::vector<std::uint32_t> supported_msaa_levels() const;

  // 调试信息（Kotlin 侧打日志用）
  std::string status_text() const;

  // ---------------------------------------------------------------- 玩法
  //
  // 玩法 id 由 Kotlin 的 PlayMode 给（"none" / "sketch" / ...）。这里只认
  // 已经接好的那一个，其余一律返回 false 且**不改变**当前状态 ——
  // 宁可明确失败，也不要悄悄切到一个没实现的玩法上。
  //
  // 必须在 UI 线程调用（与 render_frame 同一个线程）：内部可能建 GPU 资源。
  bool set_play_mode(const std::string& mode_id, std::string* err);
  std::string play_mode() const { return play_mode_; }

  // ---- 魔法涂鸦：触摸输入 ----
  //
  // px/py 是**屏幕像素**（原点左上、y 向下），与 device::InputEvent 同口径。
  // kind: 0=Begin 1=Move 2=End 3=Cancel（与 primitives::StrokeEventKind 同值）。
  //
  // 返回 true 表示**文档多了一笔**（调用方据此知道画面变了）；
  // Move 一律返回 false —— 拖动过程零 GPU 工作。
  //
  // 【只入队，不碰 GPU】这一层只在 UI 线程上改文档；真正的网格重建与缓冲上传
  // 发生在渲染线程的下一帧里（见 consume_pending_stroke）。原因见 .cpp 的长注释：
  // 在这里同步 rebuild 会持着 mutex_ 做几十毫秒的几何构建，把渲染线程卡在
  // acquire 之后、submit 之前，几帧就把 BufferQueue 耗干 —— 表现为
  // "dequeueBuffer timed out" + 画面永久卡死。
  bool sketch_input(float px, float py, int kind, std::string* err);

  // ---- 魔法涂鸦：3D 检视态 ----
  //
  // 为 true 时 sketch_input 一律忽略输入、返回 false —— 此时用户是在**看**
  // 挤出体（转视角、缩放），不是在画。2D 画布自己会隐藏，但 SurfaceView 仍在
  // 底下接收触摸，所以"画笔失效"必须在这里落闸，不能只靠 UI 层藏控件。
  // 只影响逐点手绘路径；push_polyline 是"画完导出"的一次性提交，不受此开关约束。
  void set_sketch_inspect(bool on);
  bool sketch_inspect() const { return sketch_inspect_; }
  // 撤销 / 清空涂鸦笔画。同样只改文档 + 标记脏；GPU 重建留给渲染线程。
  bool sketch_undo(std::string* err);
  bool sketch_clear(std::string* err);
  // 当前涂鸦笔画数（0 = 空画布）。
  std::size_t sketch_stroke_count();

  // ---- 魔法涂鸦：整条折线提交（2D 画布 → 3D 挤出）----
  //
  // 与上面的 sketch_input 是**同一份文档**的两条写入路径，区别只在一次给多少点：
  //   sketch_input    : 手写时的逐点流（Begin/Move/End）；
  //   push_polyline   : 画布画完之后整条交过来，一次建一笔，不必走点流状态机。
  //
  // points 是**归一化**坐标（0..1，原点 = 画布左上角），长度 = 2*点数。
  // width_ratio 是笔宽相对画布高度的比例（引擎按画布高度换算成世界单位）。
  //
  // 返回 false = 参数非法（点数不足 2 / start_push 未调用 / 尺寸不是偶数），
  // 此时**整批丢弃**，不会留下半份文档 —— 这一点与 featsketch::build_meshes
  // 的 all-or-nothing 一致，宁可一笔都不加，也不要画布和引擎里的笔迹对不上。
  //
  // 用法：begin_push_strokes() → 若干次 push_stroke() → end_push_strokes()。
  // 三段式是为了让 Kotlin 侧能一次传 N 笔而**只触发一次**网格重建。
  bool begin_push_strokes(std::string* err);
  bool push_stroke(const float* points, std::size_t point_count, float width_ratio,
                   const float rgba[4], std::string* err);
  bool end_push_strokes(std::string* err);

  // ---------------------------------------------------------------- 材质（PBR）
  //
  // 三件事：① 切换当前材质（内置预设或自定义）；② 改单个参数；③ 查询当前值。
  //
  // 数据流：材质 = primitives::MaterialDesc（值）→ **intern 进材质表**得到槽位
  // → SceneItem::material 指向该槽位 → 每帧按槽位取 StandardParams 写进实例属性。
  // PBR 参数走逐实例，不重推 push constant，也不多发 draw（见 material.h 的设计表）。
  //
  // 【为什么不再有一个 material_ 成员】
  //   以前渲染器自己存一份"当前材质"值，那是"材质"的**第二份来源**。
  //   两份来源必然在某个用例上分叉，而且分叉的表现是"换材质没反应"，
  //   没有任何报错。现在唯一来源是材质表 + SceneItem 的槽位。
  //
  // 这里的三个 setter 改的是**场景里所有 item 的材质**（UI 的语义是"当前材质"，
  // 而当前场景就是那一个物体）。要逐物体不同材质请直接用 set_scene_items。
  //
  // 全部必须在 UI 线程调用（与 render_frame 同线程）。

  // 用内置预设（按 id）。id 不存在 → false 且**不改变**当前材质。
  bool set_material_preset(std::uint32_t preset_id, std::string* err);
  // 直接给一个完整材质描述（自定义）。desc 非法（越界/NaN/透明标志不一致）→
  // false 且不改变当前材质。校验口径与 material_presets 的 validate_material_desc 一致。
  bool set_material(const prim::MaterialDesc& desc, std::string* err);
  // 改当前材质的单个参数。字段名见 MaterialParam（与 UI 滑条一一对应）。
  // 值越界 → false 且不改（不钳制：用户拖到 1.5 应当看到报错，而不是"拖到头了"）。
  //
  // 【t52-D2】编号入口保留给既有滑条（Kotlin `MaterialParam` 按编号签好了）。但编号
  // 到参数的映射现在是查 `kMaterialParamSpecs`，不是枚举 —— 枚举只是前 7 行的别名。
  // 新代码请用下面的按名字入口：名字不认识就是明确失败，没有隐含上限。
  bool set_material_param(prim::MaterialParamId param, float value, std::string* err);
  bool set_material_param_by_name(const char* name_en, float value, std::string* err);

  // ---------------------------------------------------------------- 场景 item
  //
  // 一次性给出"这一帧要画哪些东西"。这是 Model+Material 联动的唯一入口。
  //
  // 契约（违反一律返回 false + 明确原因，**不静默纠正**）：
  //   - `items.size() <= kMaxPbrInstances`，超了报错（不无界增长，见该常量的说明）；
  //   - 每个 `model` 非空，且 `model->mesh()` / 两个 buffer 都非空
  //     （为空时后面 bind_vertex_buffer(nullptr->id()) 是直接崩，崩前没有信息）；
  //   - 每个 `material` 能被材质表命中（`desc_of()` 返回非空），否则报错。
  //     静默换成默认材质的后果是"这个物体的材质没生效"，而这正是要消灭的症状；
  //   - **生命周期**：每个 `ILoadedModel` 必须比本渲染器或下一次 set_scene_items
  //     活得久。渲染器只存裸指针**不持有**它们（与 model_ 的既有约定一致）。
  //     调用方销毁模型前必须先把它从场景里摘掉；
  //   - 顶点流必须与该材质所用 shader 的反射要求一致。**当前这条校验对真实
  //     mesh 一律返回 Unsupported**，原因见 .cpp 里的说明 —— 这是暂时的，
  //     等 ShaderKey→反射入口的映射落地后启用。
  //
  // 失败时**不改变**当前场景（不做半个场景：改一半再报错，画面会自相矛盾）。
  bool set_scene_items(const std::vector<SceneItem>& items, std::string* err);
  const std::vector<SceneItem>& scene_items() const { return scene_items_; }

  // 材质表（借用，不持有）。渲染器只**读**它（按槽位取参数）；set_material* 会调
  // intern 注册新材质。必须先于 set_scene_items 设定，否则槽位校验无处可查。
  //
  // 为什么是"先设定再注入 item"而不是"set_scene_items 时一并给"：材质表是跨帧
  // 存活的（intern 的槽位不回收），而场景每帧都可能变。把它们绑在一起会逼出
  // "每帧重建材质表"的写法，每帧几百次 intern 会让槽位号无法复现。
  void set_material_table(prim::IMaterialTable* table) { material_table_ = table; }
  prim::IMaterialTable* material_table() const { return material_table_; }

  // 把材质槽位解析成**管线键**（= IMaterial::pipeline_key()）。
  //
  // 这是 world_render.h 里那句「合批前必须由渲染器改写」的落点：
  // DrawRequest::pipeline_hash 由 world 侧填 kUnresolvedPipelineHash(=0)，
  // 必须在这里改成真值，否则 BatchStats::pipeline_switches 恒为 0 ——
  // 而它是 §4.1 的门控指标（≤16），恒 0 等于永远显示完美、指标失效。
  //
  // 为什么用 IMaterial::pipeline_key() 而不是自己再算一遍：那个值只含
  // ShaderKey + RasterState（**不含**基色/粗糙度等参数值），所以 16 个预设
  // 只落进 2 个管线键（15 个不透明 + 1 个玻璃）。换成含参数值的哈希会让
  // 每种颜色都变成一次管线切换，批次数与 pipeline_switches 一起炸掉，
  // 而画面看不出任何异常 —— 纯性能退化，最难发现。
  //
  // 失败时返回 kUnresolvedPipelineHash 并在 err 里说明原因；
  // 调用方必须据此 fail-loud，**不可**拿哨兵值继续往下画。
  dev::u64 resolve_pipeline_hash(prim::MaterialSlot slot, std::string* err) const;

  // 场景里第一个 item 的材质（值拷贝）。场景为空时返回默认材质的 desc。
  const prim::MaterialDesc& material() const { return material_cache_; }
  std::uint32_t material_preset_id() const { return material_preset_id_; }

  // ---- 只读探针：实例缓冲**实际**上传了多少次 ----
  //
  // 【为什么需要它】pbr_instance_dirty_ 是 private 且不暴露，而"改材质后实例
  // 数据重传了没有"是 model/material 联动的关键一跳 —— 漏了这一跳的表现是
  // "拖材质滑条画面不动"，但它**不报任何错**，只能靠观察上传次数来判断。
  //
  // 【为什么是计数而不是 getter 脏标志】脏标志只说明"打算传"，不说明"真传了"；
  // 计数是已经发生的事实。改了材质但计数没涨，就是链接断了。
  //
  // 【用法】断言要写**相对增量**，不要写绝对值：一次上传可能因为缓冲重建
  // 而走多条路径，绝对值是实现细节，写死了以后动上传逻辑就会假红。
  // 正确写法：记一帧 → base；再记一帧不动 → 增量应为 0；
  //          改材质 → 再记一帧 → 增量应 > 0。
  std::uint64_t instance_upload_count() const { return instance_upload_count_; }

  // ---- 只读：场景 item 的透明性分布 ----
  //
  // 【为什么公开】"同一帧里混用透明与不透明会在录制时 fail"是一条**对调用方
  // 可见的行为契约**，UI 需要在提交场景前就知道（否则用户选了玻璃材质，
  // 得到的是整帧黑屏 + 一条错误）。把它藏成私有实现细节，调用方就只能靠
  // "渲染一帧看看有没有报错"来探路。
  //
  // 【它回答什么、不回答什么】
  //   item_count()   —— 场景里有几件；
  //   transparent_item_count() —— 其中几件的材质是透明的；
  //   两者都取自**每件自己的材质槽位**（item.material → 材质表），
  //   与 record_pbr_scene 的判定同源，**不看** material_cache_。
  //   它不做校验、不报错 —— 校验只在录制阶段做一次，不在这里重复。
  std::size_t transparent_item_count() const;

  // ---- 每帧的 PBR 参数（来自场景，不是来自 UI）----
  //
  // 环境光强度（0..4）。这是"IBL 有多亮"的总开关，不是预设的一部分：
  // 同一个材质在不同环境亮度下应当看起来不同，这是物理正确的。
  //
  // 默认值 3.0 不是随手取的：迁移前 shader 里硬编码 `const float kEnvIntensity = 3.0`
  // （见 pbr_scene.frag 里那段标定说明 —— IBL 表按 8bit 编码，晴空线性亮度 ~4~8，
  // 3.0 才让环境光与方向光同一量级）。接通 push constant 时若沿用原来的 1.0，
  // 首帧环境光会暗掉三分之二，表现是"物体暗面全黑、只剩方向光"——
  // 这正是这个常量当初要解决的问题。取 3.0 保证**接通前后画面等价**。
  void set_env_intensity(float v) { env_intensity_ = v < 0.f ? 0.f : (v > 4.f ? 4.f : v); }
  float env_intensity() const { return env_intensity_; }
  // 曝光（0.1..8）。线性乘在最终颜色上，编码前。
  void set_exposure(float v) { exposure_ = v < 0.1f ? 0.1f : (v > 8.f ? 8.f : v); }
  float exposure() const { return exposure_; }

  // ---------------------------------------------------------------- 天空盒
  //
  // 天空盒 = 方向背景（primitives::ISkyPass + resources::ICubeMap）。
  // 它同时是 IBL 的**环境光源**：从同一张立方体图生成辐照度/预滤波/BRDF LUT，
  // 于是"背景看到的天空"和"物体反射到的天空"必然一致 —— 两者不一致时
  // 金属会反射出一片与背景无关的颜色，这是最容易被一眼看穿的假。
  //
  // 必须在 attach_surface **之后**调用（要先有设备与交换链形状来建管线）。

  // 从 cubeMap 目录加载 `base_name` 这一组六面图，设成天空盒并重建 IBL。
  // 失败 → false 且**保持原来的天空盒不变**（不会变成"没天空"）。
  bool set_sky_box(const std::string& cube_map_dir, const std::string& base_name,
                   std::string* err);
  // 关掉天空盒：回到中性默认环境（有环境光、无天空背景、清屏色背景）。
  // 注意：这不是"降级"，是明确的选择 —— 环境光仍在（中性灰），
  // 只是没有具体天空可看、也没有具体环境可反射。
  void clear_sky_box();
  // 用户是否选了**真实天空盒**。中性默认环境不算 —— UI 拿它决定"天空盒"
  // 一行显示什么名字，中性环境下必须显示"无"，否则用户会看到一个自己没选过的名字。
  bool has_sky_box() const { return sky_cube_ != nullptr; }
  // 当前 IBL 是否来自中性默认环境（而非用户天空盒）。
  //
  // 存在的理由：日志/UI 要能说清"现在这些材质是在什么环境下看的"。
  // 中性环境是占位，真实天空盒是画质基准，两者不可混为一谈 —— 用户报告
  // "金属看起来不对"时，第一个要确认的就是这个。
  bool using_neutral_ibl() const { return neutral_ibl_active_; }
  // 当前天空盒的名字（空 = 没有）。中性环境下为空。
  const std::string& sky_box_name() const { return sky_box_name_; }

  // 可选天空盒列表（扫描 cubeMap 目录下"六面齐全"的子目录/前缀）。UI 用它填下拉框。
  // 纯文件名扫描，失败返回空表（不报错 —— 目录不存在是合法状态）。
  static std::vector<std::string> list_sky_boxes(const std::string& cube_map_dir);

  // 相机公式的**单一来源**（record_into 与离屏路径共用）。
  //
  // 【为什么是 public】t52-D9 的取证用例必须能用"生产那一份"相机去算"哪个面
  // 在屏幕上朝上、哪几个面可见"。让测试自己乘一遍 Ry(yaw)*Rx(pitch) 是错的：
  // 生产路径 build 的是 make_look_at(eye = dist*back, target = 0, up = R 列1)，
  // 相机基在世界里的朝向是 **-back**，自推差一个符号，于是测试会为看不见的
  // 那一面写满断言还全绿。这不是"为了方便暴露内部"，而是**证据可迁移**：
  // 离屏图/数值断言要能代表 pad 上那一帧，就必须与上屏路径用同一份计算。
  //
  // aspect 是**屏幕上实际呈现**的宽高比（见 record_into 里对 ROTATE_90 的说明），
  // 离屏路径传的是离屏图自己的宽高比 —— 那也是同一台 pad 在 2160x1440 交换链
  // 上的宽高比（1.5），所以两边看到的是同一帧几何。
  prim::Mat4 camera_view_proj(float qx, float qy, float qz, float qw, float scale,
                              float pan_x, float pan_y, float aspect, prim::Mat4* view_out) const;

 private:
  // 把"文档变了"这件事落到 GPU 网格上。**只能在渲染线程、且已持 mutex_ 时**调用。
  void rebuild_sketch_mesh_locked();
  bool create_resources(std::string* err);
  void release_window();
  // 【t52 #3】attach_surface 的失败回滚（等价于 detach_surface()）。
  // 单独成为成员只为让 attach_surface 里的作用域守卫能碰到私有状态。
  void did_attach_();
  bool rebuild_pipeline_for_swapchain(std::string* err);
  // 最近一帧的拆分耗时（微秒）：
  //   acquire_us_ = acquire 等待（上屏侧的背压，不是引擎开销）；
  //   cpu_us_     = 录制 + 提交（不含 acquire 等待、不含 present）；
  //   total_us_   = 整帧（acquire + 录制 + 提交 + present）。
  std::uint64_t last_frame_acquire_us_ = 0;
  std::uint64_t last_frame_cpu_us_ = 0;
  std::uint64_t last_frame_total_us_ = 0;
  bool record_into(dev::IRenderTarget* target, float qx, float qy, float qz, float qw,
                   float scale, float pan_x, float pan_y, std::string* err);

  // 上传三张 IBL 表（CPU 预计算已在调用方的不持锁段落完成）。
  // 失败时**不改动成员**（调用方可安全丢弃）。
  //
  // 为什么这里不再顺带做 CPU 预计算：那十几秒必须在 mutex_ 之外跑，
  // 而本函数按约定是在锁内被调用的（它只碰设备和成员）。拆分见 set_sky_box
  // 里"第一段 / 第二段"的注释。
  bool upload_ibl_resources(const prim::IblMaps& maps,
                            std::unique_ptr<res::ICubeMap>* irradiance,
                            std::vector<std::unique_ptr<res::ICubeMap>>* prefiltered,
                            std::string* err);
  // 建中性默认环境(严格常量 + kIblNeutralConfig)并上传辐照度/预滤波。
  //
  // **必须在 attach_surface 之前调用**：rebuild_pbr_pipelines() 在 IBL 表为空时
  // 直接 return true 而不建管线，于是第一次 attach 时 PBR 管线根本不存在 ——
  // record_into 落到 cube.frag 老路径，画面看起来"默认环境没生效"。
  // 这个失败形态不报错，所以约束只能靠调用位置保证（见 init 末尾）。
  //
  // 失败 → false 且**不改动成员**（调用方决定是否 fatally 失败还是继续无环境）。
  bool create_neutral_ibl(std::string* err);
  // BRDF LUT 的一次性创建(与环境无关)。init 里调一次,之后终身复用。
  bool create_brdf_lut_once(std::string* err);
  // 读六张面 PNG → CPU 侧环境（IBL 的输入，也是立方体贴图的来源，保证两者同源）。
  bool load_cube_faces_to_environment(const std::string& cube_map_dir,
                                      const std::string& base_name,
                                      prim::IblEnvironment* out, std::string* err);
  // 建/重建天空盒通道与 PBR 管线（依赖交换链形状，所以要在 attach 之后）。
  //
  // `force=false` 时若当前管线的形状三元组（颜色格式 / has_depth / samples /
  // from_swapchain）与请求的完全一致，**直接返回不打** —— 形状相同则新管线
  // 逐字节等价，而 4x MSAA 下建一份约 1 秒，离屏诊断要逐帧出图，付不起。
  // `force=true` 无条件重建（attach_surface 用它，保证换面之后一定是新管线）。
  bool rebuild_pbr_pipelines(std::string* err, bool force = true);
  // 材质校验 + 落值到**场景里所有 item** 的公共实现。**只能在已持 mutex_ 时**调用。
  // 它把 desc intern 进材质表拿槽位，再改写每个 item 的 material。
  bool set_material_locked(const prim::MaterialDesc& desc, std::string* err);
  // 把场景 item 的材质参数写进实例属性缓冲。每帧在提交前调用，但只有
  // 场景/材质变化后（pbr_instance_dirty_）才真正上传。
  bool upload_material_instance(std::string* err);
  // 建/重传模型管线的实例流（t31）。内容恒为"单位阵 + 默认材质"，建一次即可；
  // 设备重建后 model_instance_buffer_ 会失效，那时重传。
  // **只能在已持 mutex_ 时**调用。
  bool ensure_model_instance(std::string* err);
  // 校验一个 item 的顶点流与它材质所用 shader 的反射要求是否一致。
  // 走 ShaderKey → 反射入口 → validate_vertex_layout 的完整链路，见 .cpp 里的说明。
  bool check_item_vertex_contract(const SceneItem& item, std::string* err) const;
  // 建材质表 + 内置立方体 PBR 网格，并装入默认场景 item（只应在 init 调一次）。
  bool init_material_and_scene(std::string* err);
  // 按当前物体（model_ 或 default_cube_model_）与 preview_material_slot_ 重建
  // scene_items_。auto_scene_ 为 false 时是空操作。调用方必须已持 mutex_（或处于 init）。
  void refresh_auto_scene_item();
  // 按 (模型指针, 首次出现序) 排好序的分组。见 .cpp 里"为什么不用 IMesh::id()"。
  struct ItemGroup {
    const prim::ILoadedModel* model = nullptr;
    std::uint32_t first_instance = 0;  // 组内首条实例在实例缓冲里的下标
    std::uint32_t instance_count = 0;
    std::uint32_t index_count = 0;
  };
  std::vector<ItemGroup> build_item_groups() const;
  // 渲染一段 PBR 场景（天空盒 → 模型/立方体）。record_into 在 PBR 可用时调它。
  bool record_pbr_scene(res::ICommandList* cmd, dev::IRenderTarget* target,
                        const prim::Mat4& view_proj, const prim::Mat4& view,
                        float qx, float qy, float qz, float qw, float scale,
                        float pan_x, float pan_y, bool static_frame, std::string* err);
  // PBR 是否可用（有材质 + 有 IBL + 管线建好了）。不可用时 record_into 回落到
  // 旧的 l3_scene 通路 —— 这不是"静默降级"，因为 clear_sky_box() 是显式的用户选择。
  bool pbr_ready() const;
  // 场景 item 里是否有任何一件走透明管线（只看材质槽位，不校验、不报错）。
  // 与 record_pbr_scene 里的判定同源，避免门控与实际录制各看一套。
  bool scene_transparent_from_items() const;

  // 本帧画面相对上一帧是否**完全没变**（用来跳过整屏 clear，见 record_into）。
  // 只有姿态 + 构图 + 玩法画面三样都没变才返回 true。
  // 必须在 record_into 里、真正录制之前调用 —— 它内部会更新"上一帧"的记录。
  bool content_unchanged(float qx, float qy, float qz, float qw, float scale,
                         float pan_x, float pan_y);

  // 上一帧的相机姿态 + 构图（用于 content_unchanged 比较）。
  //
  // 只比姿态是不够的：切模型、换 MSAA 档、改上屏分辨率、画一笔，这些都不改
  // 姿态但画面必须变。漏掉任何一项，用户会看到"操作了但画面不动"。
  struct LastPose {
    float qx = 0.f, qy = 0.f, qz = 0.f, qw = 0.f;
    float scale = 0.f, pan_x = 0.f, pan_y = 0.f;
    std::uint64_t play_revision = 0;
    int width = 0;
    int height = 0;
    std::uint32_t samples = 0;
    std::string play_mode;
    bool valid = false;
  };
  // **按交换链图分别记**。交换链有 N 张图时，"屏幕上还留着上一帧画的"这件事
  // 是每张图各自的属性：跳过整屏 clear 时若只记一份，会把 0 号图的内容当成
  // 2 号图的内容，于是 2 号图残留两帧前的画面被显示出来。
  //
  // 8 张足够覆盖任何真实交换链（Android 通常 3~4 张）；索引超出就退化成
  // 每帧都 clear —— 宁可慢，不可错帧。
  static constexpr std::size_t kMaxTrackedImages = 8;
  LastPose last_pose_[kMaxTrackedImages];
  // 上一次真正用了哪张图（detach 时作废用）。
  std::uint32_t last_image_key_ = 0;

  std::unique_ptr<dev::IRenderDevice> device_;
  std::unique_ptr<dev::ISwapchain> swapchain_;
  std::uint32_t msaa_samples_ = 1;
  std::uint32_t effective_msaa_samples_ = 1;
  // 上屏分辨率缩放比（0.25~1.0）。见 set_render_scale。
  float render_scale_ = 1.0f;
  // 内置立方体的顶点/索引缓冲（36B 顶点流，见 build_cube_vertices）。
  // 顶点格式由 kCubeVS 的反射契约决定；**不是** prim::Vertex 的 48B。
  std::unique_ptr<res::IBuffer> vertex_buffer_;
  std::unique_ptr<res::IBuffer> index_buffer_;
  std::unique_ptr<res::IPipeline> pipeline_;
  std::uint64_t pipeline_hash_ = 0;
  // 模型管线：顶点布局是 48 字节的 primitives::Vertex。
  // **现在内置立方体也是 48 字节**（同一份 create_mesh 出来的顶点流），
  // 所以这条管线与 PBR 管线只差实例属性与 IBL 描述符槽位。
  // 以前这里写着"cube 是 36 字节所以不能共用" —— 那份 36 字节布局已删除，
  // 留着它的后果见 Vertex 的注释（三角形炸开且零 validation 消息）。
  std::unique_ptr<res::IPipeline> model_pipeline_;
  std::uint64_t model_pipeline_hash_ = 0;
  std::uint32_t index_count_ = 0;

  // ---- PBR 状态 ----
  //
  // 材质**不再**存在这里（曾经是 material_ = MaterialDesc）。
  // 唯一来源是 material_table_ + SceneItem::material（见 set_scene_items 的注释）。
  // material_cache_ 只在上面声明了一份供 UI 回读，不参与渲染。
  std::uint32_t material_preset_id_ = prim::kMaterialPresetDefault;
  float env_intensity_ = 3.0f;
  float exposure_ = 1.0f;

  // PBR 管线（按透明/不透明分别缓存：同 ShaderKey 不同 raster → 不同管线）。
  std::unique_ptr<res::IPipeline> pbr_pipeline_;
  std::uint64_t pbr_pipeline_hash_ = 0;
  std::unique_ptr<res::IPipeline> pbr_pipeline_blend_;
  std::uint64_t pbr_pipeline_blend_hash_ = 0;

  // ---- IBL 资源 ----
  //
  // 这里有**两种 IBL 来源**，语义不同，不能混为一谈：
  //
  //   ① 中性默认环境(neutral_ibl_)：进程启动时建一次，**永远存在**。
  //      它的作用是让冷启动第一帧就能看出 16 预设 / 7 参数的差异，
  //      否则没有环境可反射 → 金属纯黑 → 用户以为"材质切换没反应"。
  //      用 kIblNeutralConfig(16²/32²×5) + 严格常量环境，成本 ~70ms。
  //
  //   ② 用户选的天空盒(sky_cube_ + 三张全质量 IBL 表)：选了才有。
  //      背景与反射同源，用 kIblDefaultConfig 全质量档。
  //
  // 当前生效的是哪一个由 neutral_ibl_active_ 决定，而**不是**看指针是否为空：
  // "指针非空"既可能是用户天空盒也可能是中性环境，用它当判据会让
  // has_sky_box() 在中性环境下错误地返回 true(UI 会显示一个不存在的天空盒名)。
  //
  // 三张 IBL 表由**当前生效的环境**派生。全为 null 表示"连中性环境都没有"
  // (只可能发生在 init 失败时)。
  std::unique_ptr<res::ICubeMap> sky_cube_;
  std::string sky_box_name_;
  std::unique_ptr<res::ISampler> sky_sampler_;
  std::unique_ptr<res::ICubeMap> ibl_irradiance_;
  // 预滤波：ICubeMap 没有 mip 链（见 ibl.h / vulkan_cubemap.cpp），
  // 所以每个粗糙度级别单独一张。索引 = 粗糙度级别（0 最光滑）。
  std::vector<std::unique_ptr<res::ICubeMap>> ibl_prefiltered_;
  // BRDF LUT：**与环境无关**（build_ibl_brdf_lut 的签名里就没有 env），
  // 所以进程生命周期内只算一次、终身复用，见 init 里的说明。
  std::unique_ptr<res::ITexture> ibl_brdf_lut_;
  std::unique_ptr<res::ISampler> ibl_cube_sampler_;
  // 备用 2D 采样器槽位。目前 BRDF LUT 复用 ibl_cube_sampler_（两者都是
  // Linear + ClampToEdge，参数可以共用），这个成员从未被创建过 —— 保留声明
  // 只为不在本次改动里扩大范围，见交付报告里记录的待清理项。
  std::unique_ptr<res::ISampler> ibl_2d_sampler_;
  // 当前生效的是否为中性默认环境(true) 还是用户天空盒(false)。
  //
  // 它与 sky_cube_ 的关系：中性环境下 sky_cube_ 为 null(没有可显示的天空背景,
  // 画面保持清屏色)，但 IBL 三张表**非空**。这正是"有环境光但没有天空背景"的
  // 合法状态，在此之前这个状态根本无法表达(有 IBL 就必然有天空盒)。
  bool neutral_ibl_active_ = false;
  // 天空盒通道（ISkyPass：全屏三角形 + 逆投影旋转，不随平移变化）。
  std::unique_ptr<prim::ISkyPass> sky_pass_;

  // 实例属性缓冲：场景 item 数变化时重设尺寸，材质变化时重传内容。
  // 容量上限 kMaxPbrInstances（见该常量的说明：约束来自"每帧整块重传"）。
  //
  // 空场景条件下限 1 条：设备帧在单实例时不绑实例缓冲（见 sketch_session.cpp
  // 的 kMinInstances 注释），缓冲不能是 0 字节。
  std::unique_ptr<res::IBuffer> pbr_instance_buffer_;

  // pbr_instance_buffer_ 当前能装几条 InstanceAttribs。
  // 场景 item 数变多时必须重建缓冲，否则 upload() 会写越界
  // （越界在 Vulkan 上是未定义行为，visual 表现是别处的数据被踩坏）。
  std::size_t pbr_instance_capacity_ = 0;

  // 实例缓冲是否与当前场景/材质一致。**不要每帧无脑上传**：一次设备页上传要走
  // vkCmdCopyBuffer + 一次 submit 等待，代价远高于本帧的绘制量，而且每帧都吃
  // 一个 Staging 槽位（曾因此把 Staging 桶耗干，见 vulkan_buffer.cpp 的注释）。
  // 材质参数或场景一变就把这里置脏，下一帧重传一次。
  bool pbr_instance_dirty_ = true;
  // instance_upload_count() 背后的计数器：只在 upload_material_instance
  // **真正写完缓冲之后**加一（不是进入函数就算），见那里的注释。
  std::uint64_t instance_upload_count_ = 0;

  // ---------------------------------------------------------------- 模型管线的实例流（t31）
  //
  // 只有一个实例（用户选中的预设模型），内容恒为"单位阵 + 默认材质"，建一次
  // 就不再变 —— 每帧重传纯属浪费（与 pbr_instance_buffer_ 的按需重传不同）。
  //
  // 【为什么非有不可】
  //
  // l3SceneVS(MeshVert v, InstAttr i) **无条件**用 i.* 拼 model 矩阵、算颜色
  // （scene.slang:42-54）。只要绑 kL3SceneVS，SPIR-V 就必然声明 location 8..14。
  // 而管线布局若不含这些 location，校验层逐条报
  //   VUID-VkGraphicsPipelineCreateInfo-Input-07904
  // 反过来，布局若声明了 8..14 却没有真绑实例缓冲，draw 时驱动读未定义内存。
  //
  // 两条路都错，所以结论是唯一的：**声明就必须绑**。t31 之前这里用
  // single_binding_only=true 把实例流从布局里剥掉，同时又（错着）用 kCubeVS
  // 的字节码 —— 两者互相掩护，07904 只在顶点流那 4 个 location 上报出来。
  //
  // 为什么不是"给 model 单独写一个不用实例参数的 shader"：那要改 .slang，
  // 而用户裁定 shader 是权威。这里复用的是 PBR 已经在用的同一份
  // prim::InstanceAttribs（112B）与同一条 bind_vertex_buffer(…, 1, 0)。
  std::unique_ptr<res::IBuffer> model_instance_buffer_;
  // t34 B：push constant 迁到 UBO 后的每帧常量容器（cube / model / pbr VS / pbr FS）。
  // 命令流只记句柄，这些缓冲必须活到 submit 之后，所以挂在渲染器上而不是局部变量。
  std::unique_ptr<res::IBuffer> cube_ubo_;
  std::unique_ptr<res::IBuffer> model_ubo_;
  std::unique_ptr<res::IBuffer> pbr_vs_ubo_;
  std::unique_ptr<res::IBuffer> pbr_fs_ubo_;

  // ---- PBR 场景接线（2026-12-01）----
  //
  // 材质表：set_material_* / set_scene_items 都依赖它。以前从未创建，于是
  // 材质 setter 全部返回 false、scene_items_ 恒空 → PBR/天空盒通路从不执行。
  std::unique_ptr<prim::IMaterialTable> material_table_owner_;
  // 内置立方体的 PBR 版本（48B primitives::Vertex）的缓冲与模型包装。
  // ProceduralModel 只持有 IMesh，不持有缓冲，所以缓冲必须由本类持有。
  std::unique_ptr<res::IBuffer> default_cube_vb_;
  std::unique_ptr<res::IBuffer> default_cube_ib_;
  std::unique_ptr<prim::ILoadedModel> default_cube_model_;
  // 当前编辑/预览材质的槽位（set_material_* intern 的结果）。
  prim::MaterialSlot preview_material_slot_ = prim::kDefaultMaterialSlot;
  // 场景是否由渲染器自动管理（单物体：内置立方体或已加载模型）。
  // 外部调用 set_scene_items 后置 false，材质改动不再自动改写场景。
  bool auto_scene_ = true;

  // 场景：几何 + 材质 + 变换。空 = 没有 PBR 物体可画（**不回落任何默认材质**）。
  std::vector<SceneItem> scene_items_;

  // 材质表的**借用**指针（不持有）。null 时 set_scene_items 无法校验槽位 → 报错。
  // 材质表。渲染器**只读**它（按槽位取参数），但 set_material* 需要
  // `intern()` 注册新材质 —— 那是**非 const** 方法（它插入槽位）。
  //
  // 注意调用时机：intern 只允许出现在 set_material* 这类"用户改材质"的路径上，
  // **绝不出现在 record_frame / upload_material_instance 这些每帧路径里**。
  // intern 每次可能新增槽位（槽位不回收，见 material.h 规则 5），
  // 在渲染循环里调它 = 每帧往材质表里塞新材质，几秒钟就把表撑爆，
  // 而且槽位号不停变化会让命令流回放不可复现。
  prim::IMaterialTable* material_table_ = nullptr;

  // 当前材质的值拷贝，只供 material() 查询（UI 回读用）。
  // 权威来源是材质表 + item 槽位，这里**不参与渲染** —— 它刻意不是 std::optional，
  // 因为"没有材质"在 UI 上要显示点什么，而渲染路径根本不读它。
  prim::MaterialDesc material_cache_ = prim::default_material_preset().desc;

  // 内置立方体**不再**包成 ILoadedModel（cube_model_ 已删除）。
  //
  // 它曾经存在，但创建之后从未被任何绘制路径读过：cube 的兜底通路走
  // pipeline_（cube_pipeline_desc → kCubeVS/kCubeFS），模型通路走 model_。
  // 而它唯一的副作用是把顶点数据摊成 48B 的 prim::Vertex，逼 vertex_buffer_
  // 按 48B 分配，导致只要 36B 的 kCubeVS 永远喂不进去。
  // 删掉它，cube 的顶点流才回到 shader 要求的 36B —— 详见
  // scene_renderer.cpp 里 create_resources 中删除处的注释。

  // 当前选中的预设模型（null = 画内置立方体）。所有权归这里：加载成功才替换，
  // 失败时旧模型原样保留 —— 用户点了列表里一个坏文件，画面不该跟着变黑。
  std::unique_ptr<prim::ILoadedModel> model_;
  std::string model_name_;

  // 当前玩法（"none" = 立方体/模型演示；"sketch" = 魔法涂鸦）。
  //
  // 玩法语义**只在** src/features/ 里，这里只是"把哪一套录进帧"的选择器，
  // 不含任何涂鸦算法（G3：L0-L3 与壳层都不许出现玩法名）。
  std::string play_mode_ = "none";
  bool sketch_inspect_ = false;
  // 涂鸦会话。null = 还没切到涂鸦玩法（切过去时才会建 GPU 缓冲）。
  std::unique_ptr<SketchSession> sketch_;
  // 玩法管线（实例化 3D 图元）。null = 还没建。
  std::unique_ptr<res::IPipeline> play_pipeline_;
  std::uint64_t play_pipeline_hash_ = 0;
  // 当前交换链是否真的带深度附件（决定玩法管线的深度开关，见 pipeline_desc）。
  bool swapchain_has_depth_ = false;
  // PBR 管线是按**哪个附件形状**建的（t52 D9 引入"按形状重建"的通道时顺手记下）。
  //
  // ⚠️ 这四个字段**不参与"要不要重建"的判定** —— 那种早退曾经让 sky_pass_ 的
  //   后续重建被吞掉（见 rebuild_pbr_pipelines 里那段教训）。它们只用于状态自述
  //   与诊断，让"当前这份管线是按什么形状建的"这个问题可查。
  bool pbr_pipeline_shape_valid_ = false;
  device::Format pbr_pipeline_shape_color_ = device::Format::RGBA8_UNORM;
  bool pbr_pipeline_shape_depth_ = false;
  std::uint32_t pbr_pipeline_shape_samples_ = 1;
  bool pbr_pipeline_shape_from_swapchain_ = false;
  // 当前管线的形状是离屏目标给的（而不是交换链）。只用于状态自述，不参与判定。
  bool offscreen_pipeline_in_use_ = false;
  // 涂鸦文档改过、但 GPU 网格还是旧的。
  // UI 线程改文档时只置这个标志，重建留给渲染线程的下一帧 —— 否则 UI 线程会
  // 一边持锁一边做几十毫秒的几何构建 + 缓冲上传，渲染线程排队等锁，
  // 已经 acquire 出来的那张图迟迟不提交，几帧就把 BufferQueue 耗干。
  bool sketch_dirty_ = false;
  // begin_push_strokes ~ end_push_strokes 之间为 true；期间 push_stroke 收笔迹。
  // 结束（或失败）时统一置脏一次，避免每笔都重建一遍网格。
  bool push_pending_ = false;
  // 玩法画面的版本号：笔画增删/清空等**影响像素**的操作每次 +1。
  // content_unchanged() 靠它判断"玩法画面变了没有"——只看姿态不够，
  // 用户画了一笔但相机没动时画面必须重画（而且要重新 clear，否则新旧笔画叠加）。
  std::uint64_t play_revision_ = 0;
  // 最近一次渲染用的姿态，供"按下鼠标时求交"复用（与画面同一个相机）。
  float last_q_[4] = {0.f, 0.f, 0.f, 1.f};
  float last_scale_ = 1.f;
  float last_pan_[2] = {0.f, 0.f};

  // ANativeWindow 引用：attach 时持有，detach 时释放（引用由 JNI 层的
  // ANativeWindow_fromSurface 产生，见 jni_bridge.cpp）。
  void* native_window_ = nullptr;

  // 交换链的**像素**尺寸（= surface 尺寸 × render_scale_）。
  // viewport / scissor / 自建目标都用它。
  int width_ = 0;
  int height_ = 0;
  // Surface 的**真实**尺寸（未缩放）。只有它才能用来算宽高比与触摸映射 ——
  // 缩放是把整幅图等比放大铺满，不改变屏幕上的宽高比。
  int surface_width_ = 0;
  int surface_height_ = 0;

  // 屏幕相对 swapchain image 的旋转（度：0/90/180/270）。
  //
  // pad 是横屏应用但面板物理竖置，SurfaceFlinger 合成时把 image 旋转 90° 铺满屏幕。
  // 这带来两个后果，必须一起处理：
  //   1) 宽高比：屏幕上看到的是 image 高/宽，投影必须取倒数，否则正方体被拉成 1.5:1；
  //   2) 手势方向：手指在屏幕上左右滑，对应的其实是 image 空间里的上下，
  //      不补偿就会出现"左右拖像上下转"。
  // 取值来自 swapchain 的 VkSurfaceTransformFlagBitsKHR；取不到时为 0。
  std::uint32_t pre_transform_ = 0;
  int rotation_deg_ = 0;

  std::uint64_t frame_count_ = 0;
  std::string last_error_;
  std::mutex mutex_;  // Kotlin 的 UI 线程只有一条，加锁是为了防 life-cycle 竞态
};

}  // namespace magicblocks::android
