// MagicBlocks L3 primitives —— Image Based Lighting 的 CPU 侧预计算
//
// ============================================================================
// 它是什么 / 为什么在 L3
// ============================================================================
//
// PBR 的两项环境光(漫反射辐照度 / 镜面反射)需要三张**与场景无关、只与环境贴图有关**
// 的表。它们是渲染器的通用原语(与相机/网格/材质/天空同一级别),不是某个玩法的
// 内容 —— 所以住 L3 primitives,由上层决定要不要生成、贴哪张环境贴图。
// **L0–L2 不引用本头**(G3/G7 门控口径不变:本文件里没有任何玩法名)。
//
// ============================================================================
// 三张表分别解决什么(理论出处:LearnOpenGL「PBR / IBL」)
// ============================================================================
//
//   表                 | 输入                  | 输出            | 用途
//   -------------------|-----------------------|-----------------|------------------
//   辐照度卷积贴图      | 环境立方体的方向采样   | 32² 立方体      | 漫反射项 ∫ L(i)(n·i)di
//   镜面预滤波贴图      | 环境立方体 + 粗糙度    | 128² 立方体×5mip| 镜面项按 GGX 重要性采样
//   BRDF LUT           | 无(纯解析)            | 256² ×2D        | 镜面 BRDF 的 (A,B) 积分表
//
// 三张表**全部与视角无关**:辐照度/预滤波只依赖法线方向与粗糙度,BRDF LUT 只依赖
// (n·v, roughness)。所以它们可以在启动时**算一次**、整场复用 —— 这正是移动端
// 能承受 PBR 的原因:运行时每个像素只剩下"查三次表 + 一次乘加"。
//
// ============================================================================
// 确定性(命令流/像素回归的硬要求)
// ============================================================================
//
//   - **不用任何随机数**:GGX 重要性采样用的低差异序列是 Hammersley(纯解析),
//     同样的参数两次生成 → 逐字节相同的输出。
//   - **不用浮点超越函数的差异路径**:cos/sin/pow 全部走 <cmath> 的 double 重载,
//     结果按 IEEE754 最近偶数舍入到 float,同平台逐字节可复现。
//   - 输出统一 RGBA8(HDR 环境亮度先做一次固定指数的编码,见 kEncode));解码规则
//     与 shader 侧**逐字对应**,改一处必须改另一处(见 pbr_scene.frag 的注释)。
//
// ============================================================================
// 典型用法
// ============================================================================
//
//   auto env = create_cube_map_from_faces(device, dir, "river_alcove_1k");
//   // ① 读出六面像素(CPU 侧,只在上传前后各读一次,不是热路径)
//   IblEnvironment src = read_environment(*env);
//   // ② 预计算三张表(纯 CPU,不碰 GPU;可在工作线程跑)
//   IblMaps maps = build_ibl_maps(src, kIblDefaultConfig);
//   // ③ 上传成 GPU 资源
//   auto irr = upload_ibl_cube(*device, maps.irradiance);
//   auto pre = upload_ibl_cube(*device, maps.prefiltered);
//   auto lut = upload_ibl_texture(*device, maps.brdf_lut);
#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "magicblocks/device/render_device.h"
#include "magicblocks/device/result.h"
#include "magicblocks/primitives/types.h"
#include "magicblocks/resources/texture.h"

namespace magicblocks::primitives {

using device::Status;
using device::u32;
using device::u64;

// ---------------------------------------------------------------- 配置

// 默认分辨率。数值来自移动端实测的"质量/成本"折中:
//   - 辐照度只需要低频(漫反射本身就是低通),32² 已足够;再大是纯浪费。
//   - 预滤波按 mip 递减(128,64,32,16,8 —— 5 级),最粗糙一级只用来填背景。
//   - BRDF LUT 256² 是 LearnOpenGL 的取值,4 万像素 × 1 次采样,启动期秒级。
//
// 全部必须 > 0 且是 2 的幂:立方体贴图的 mip 链按 2 分,非 2 的幂会让 mip 尺寸
// 出现 1px 的尾巴(采样时露出去)。
struct IblConfig {
  u32 irradiance_size = 32;
  u32 prefilter_size = 128;
  u32 prefilter_mip_levels = 5;
  u32 brdf_lut_size = 256;
  // 预滤波/辐照度的采样数。越高越平滑,启动越慢。
  // 32 是 LearnOpenGL 的辐照度取值;预滤波按 mip 递增(见 kPrefilterSamples)。
  u32 irradiance_samples = 64;
  u32 prefilter_base_samples = 64;
};

inline constexpr IblConfig kIblDefaultConfig{};

// ============================================================================
// 中性默认环境(冷启动占位,不是画质基准)
// ============================================================================
//
// 为什么需要它:没有天空盒时场景的 IBL 环境项为 0,PBR 只剩方向光,金属是
// 纯黑。用户此时拖材质滑条,看到的是"没有任何变化"—— 于是"材质切换没反应"
// 这个结论就被坐实了,而真正的成因是没有环境可反射。给了中性默认环境之后,
// **冷启动第一帧**就能看出 16 个预设 / 7 个参数的差异,不需要先去选天空盒。
//
// 与 kIblDefaultConfig 的关系是**职责分工**,不是"低配版":
//   - kIblDefaultConfig : 用户选了真实天空盒时的画质基准(128²×5 预滤波);
//   - kIblNeutralConfig : 冷启动占位,只要"材质差异可见"。
// 两者绝不能合并成同一个名字:同一个名字承担两种语义,调用方就分不清
// "我现在用的是画质档还是占位档",而这正是本项目反复踩的那类坑。
//
// 为什么可以降到 32² / 16² 而**不损失精度**:
//   中性环境是**严格常量**(六面每个像素同色,见 make_neutral_environment)。
//   对常量输入,预滤波的 GGX 积分与辐照度的余弦卷积都退化为"输入自身",
//   与分辨率无关。实测(32/64/128 三档,逐 mip 统计全部像素):
//     pre32/pre64/pre128  mip0..4  min=127 max=127 mean=127.00
//     irr8/irr16/irr32             min=214 max=214 mean=214.00
//   min 与 max 完全相等、零散布 —— 32² 与 128² 的输出**逐字节相同**。
//   所以这里写"等价"是实测结论,不是权衡;而这条等价由
//   tests/magicblocks_ibl_neutral_test.cpp 里的常量不变性用例**永久钉住**:
//   谁将来把中性环境改成带渐变(例如"顺手加个天空渐变好看些"),
//   那条用例立刻红,这里的"等价"就不会悄悄变成谎言。
//
// 成本(本机 Release 实测):irradiance 5.5ms + prefiltered 65.1ms ≈ 70ms。
// 相对 kIblDefaultConfig 的 irr+pre ≈ 1511ms,省下的 1.4 秒换不来任何画质 ——
// 常量环境的全分辨率积分结果和小分辨率逐字节一样。
inline constexpr IblConfig kIblNeutralConfig{
    /*irradiance_size=*/16,
    /*prefilter_size=*/32,
    /*prefilter_mip_levels=*/5,
    /*brdf_lut_size=*/256,  // LUT 与环境无关,内部仍是全质量(见下)
    /*irradiance_samples=*/32,
    /*prefilter_base_samples=*/32,
};

// 无天空盒时的默认环境色 = **黑**(线性亮度 0)。
//
// 为什么必须是黑:IBL 环境项对最终颜色的贡献是
//     env_intensity * irradiance * albedo
// 而常量环境经辐照度卷积后仍然等于常量本身。以前用 0.18 中性灰时,编码后
// 辐照度约 0.84,再乘默认 env_intensity = 3.0,白漆材质(反照率≈1)的 ambient
// 可达 2.5 —— 整只模型被压成**饱和的无渐变白色剪影**。环境项归零后,画面
// 只剩方向光,面与面之间的明暗差异才回到由几何与光照方向决定。
//
// 为什么仍保持"严格常量"契约:kIblNeutralConfig 的降配等价性依赖**常量输入**
// ——常量环境在任意分辨率上的积分逐字节相同。黑同样是常量,这条等价性仍然
// 成立;不要把它改成渐变(那会让降配变成有损,并破坏 ibl_neutral 的常量
// 不变性用例)。
inline constexpr float kNeutralEnvironmentLinearGray = 0.0f;

// 造一个**严格常量**的中性环境(六面、每个像素同色)。
//
// 严格常量是这个函数唯一的契约,也是 kIblNeutralConfig 能够"等价"的前提:
// 只要有一个像素与邻居不同,"分辨率不变"就不再成立,降配就变成有损。
// 实现上走 srgb 编码把线性亮度落成 8bit —— 与真实天空盒**同一条编码路径**,
// 避免中性环境与真实环境在亮度口径上分叉(那会表现为"换了天空盒物体整体
// 亮度突变",而且很难归因)。
//
// size 建议 >= 8:更低时立方体采样的面内插值会露出面边界的量化台阶。
// 失败(尺寸非法)→ InvalidArgument。
// 注意:本声明位于 IblEnvironment 定义之前,故用前置声明而非包含定义顺序。
struct IblEnvironment;
Status make_neutral_environment(u32 size, IblEnvironment* out);

// ---------------------------------------------------------------- 环境像素

// 一个立方体环境贴图的 CPU 镜像:六面各 width*height*4 字节 RGBA8。
// 面序与 resources::CubeFace 一致(+X,-X,+Y,-Y,+Z,-Z),行序自上而下。
struct IblEnvironment {
  u32 width = 0;
  u32 height = 0;
  // faces[face] 是**该面**的 RGBA8 像素(长度 = width*height*4)。
  std::vector<std::uint8_t> faces[resources::kCubeFaceCount];

  // 可选：HDR 等距柱状浮点源（src_width×src_height×3，线性辐射度，已按峰值归一化）。
  // 非空时 build_ibl_* 直接对浮点源积分，绕过六面 RGBA8 的 sRGB 解码——
  // 8bit 只能表示 [0,1]，小太阳/高光会在解码那一刻被压平。
  std::uint32_t src_width = 0;
  std::uint32_t src_height = 0;
  std::vector<float> hdr_rgb;
  bool is_hdr() const { return !hdr_rgb.empty(); }

  bool valid() const;
  std::size_t face_bytes() const {
    return static_cast<std::size_t>(width) * static_cast<std::size_t>(height) * 4u;
  }
};

// ---------------------------------------------------------------- 内部工具(同层共享)
//
// 这两个函数原本是 ibl.cpp 匿名命名空间里的实现细节。等距柱状 HDR 烘焙
// (equirect.cpp)必须用**同一套**面朝向公式与亮度编码 —— 各写一份迟早漂移,
// 而漂移的表现是"天空盒背景与 IBL 反射亮度不一致",很难归因。所以提到这里。

// 立方体面内坐标 (u,v) ∈ [-1,1] → 该像素的世界方向(单位向量)。
// face 必须 < resources::kCubeFaceCount。公式与 build_ibl_* 内层循环逐字同源。
void face_pixel_direction(u32 face, float u, float v, float out_dir[3]);

// 线性 RGB → RGBA8:逐通道 Reinhard 上限钳制(kMaxLinearLuminance)+ 1/2.2 gamma,
// alpha 恒为 255。与 shader 侧的编码规则逐字对应。
void encode_linear_to_rgba8(const float rgb[3], std::uint8_t out[4]);

// 从 ICubeMap 读出六面(R1 的 ICubeMap 按契约提供 readback:见 texture.h 的说明)。
//
// ⚠️ 立方体 **不是** ITexture,接口上没有 readback_rgba8 —— 环境图是一次性输入,
// 所以这里从 CPU 侧镜像取数(调用方在创建立方体时手上就有六面像素)。
// 也就是说 IblEnvironment 由 `make_environment(w,h,faces)` 直接装配;
// 本函数只是把它拷进标准布局并做校验(不碰 GPU,失败即报错)。
Status make_environment(u32 width, u32 height,
                        const std::uint8_t* const faces[resources::kCubeFaceCount],
                        IblEnvironment* out);

// 把等距柱状浮点辐射度挂到 env 上（六面 faces 保持不变，供天空盒/显示用）。
// 内部按全图最大分量归一化到 1.0：RGBA8 只能表示 [0,1]，不归一化时
// 预滤波输出会在编码处整体饱和，高频结构全丢。
Status set_hdr_source(IblEnvironment* env, u32 width, u32 height, const float* rgb);

// ---------------------------------------------------------------- 输出表

// 一张 CPU 侧的 RGBA8 立方体贴图(带 mip 链)。
struct IblCubeMips {
  u32 base_size = 0;
  u32 mip_levels = 1;
  // levels[m][face] : 该 mip 级该面的 RGBA8 像素(尺寸 = (base>>m)²)。
  // 用一维向量是为了"一整块内存传进 upload_face",不用逐行拼。
  std::vector<std::vector<std::uint8_t>> levels[resources::kCubeFaceCount];

  u32 level_size(u32 level) const;
  std::size_t level_face_bytes(u32 level) const;
};

// 一张 2D RGBA8 纹理(BRDF LUT,单 mip)。
struct IblTexture2D {
  u32 width = 0;
  u32 height = 0;
  std::vector<std::uint8_t> pixels;
};

struct IblMaps {
  IblCubeMips irradiance{};
  IblCubeMips prefiltered{};
  IblTexture2D brdf_lut{};
  // 生成耗时(毫秒,仅用于日志;**不参与**任何像素判定)。
  double build_ms = 0.0;
};

// ---------------------------------------------------------------- 生成

// 预计算三张表(纯 CPU)。env 非法 / config 非法 → InvalidArgument(带原因)。
//
// 这是**唯一**的公开入口:三张表必须由同一次调用产出,因为它们共享同一份
// 环境采样器与同一套亮度编码 —— 分开生成会出现"辐照度与预滤波亮度不一致"
// 这种只能靠肉眼发现的问题。
Status build_ibl_maps(const IblEnvironment& env, const IblConfig& config, IblMaps* out);

// 逐阶段预计算。**给"要出进度、要分帧做"的调用方用**（Android 就是这种）。
//
// 为什么必须有这三个分开的入口：整条 `build_ibl_maps` 在手机上实测 **19.7 秒**
// （BRDF LUT 的 256²×1024 次积分是绝对大头），一次性调用会让切换天空盒时
// 界面冻死近 20 秒。拆开之后调用方可以：
//   ① 在**同一条工作线程**上依次调用（分段），每段之间报一次进度；
//   ② 把三段的结果拼进同一个 IblMaps，再用 upload_ibl_* 上传。
//
// ⚠️ 三段**必须用同一份 env**：它们共享环境采样器与同一套亮度编码，混用两份
// 环境会出现"辐照度与预滤波亮度不一致"这种只能靠肉眼发现的问题。
// 这个不变量由调用方负责，函数本身无从校验（env 是值，比对不便宜）。
Status build_ibl_irradiance(const IblEnvironment& env, const IblConfig& config,
                            IblCubeMips* out);
Status build_ibl_prefiltered(const IblEnvironment& env, const IblConfig& config,
                             IblCubeMips* out);
Status build_ibl_brdf_lut(const IblConfig& config, IblTexture2D* out);

// ---------------------------------------------------------------- 可分帧的切片
//
// 为什么还需要这一组：上面三个入口是"一口气算完"。哪怕拆成三段，单段
// （BRDF LUT）在手机上仍是**秒级**，而 init 是在**主线程、第一帧之前**跑的 ——
// 也就是说启动画面会卡住这么久。规矩是"不许用 waitidle 等烘焙完成"，同理
// 也不该让主线程干等 CPU 烘焙。
//
// 所以把 LUT 的积分**按行切片**：调用方每帧给一个 CPU 时间预算（微秒），
// 算到预算用完就返回 NotReady，下一帧接着算，直到 Done。全程不阻塞 GPU、
// 不等待任何 fence —— 与渲染并行。
//
// 语义：
//   - 调用方负责在两次调用之间**持有** BrdfLutCook（它是纯 CPU 状态）；
//   - 每次调用沿用 cook 里记下的 config 与进度，传进来的 config 只在第一次
//     （或进度为 0）时被采纳；中途换 config 会被拒绝（返回 Invalid），
//     否则会拼出"上半块用旧参数、下半块用新参数"的表；
//   - budget_us == 0 表示"不设预算，算完为止"（等价于 build_ibl_brdf_lut）；
//   - 返回 Done 时 out 里是完整可上传的表，且**逐字节等于**
//     build_ibl_brdf_lut 的结果（切片只改"什么时候算"，不改"算什么"）。
enum class CookState { NotReady, Done };

struct BrdfLutCook {
  IblConfig config{};
  bool started = false;
  u32 next_row = 0;      // 下一次要算的行
  u32 samples = 0;       // 本次烘焙使用的样本数(已解析)
  IblTexture2D lut{};    // 逐步填满的输出
  // 采样序列缓存：Hammersley 与方位角 (sin,cos) 只依赖 i，跨调用复用。
  std::vector<float> xi_table;
  std::vector<float> sc_table;
};

Status cook_ibl_brdf_lut(BrdfLutCook* cook, const IblConfig& config, u32 budget_us,
                         IblTexture2D* out, CookState* state);

// 同理，预滤波也切片（按 面 × 行）。它是"换天空盒"时的真实代价
// （桌面 Release 实测约 0.5 秒，真机约 8.7 秒），必须能分帧。
struct PrefilterCook {
  IblConfig config{};
  bool started = false;
  IblCubeMips cube{};
  u32 next_mip = 0;   // 当前 mip 级
  u32 next_face = 0;  // 当前面
  u32 next_row = 0;   // 当前面内行
  // 每个 mip 级的采样序列缓存(每个 mip 的样本数不同)。
  std::vector<float> xi_table;
  std::vector<float> sc_table;
};

Status cook_ibl_prefiltered(PrefilterCook* cook, const IblEnvironment& env,
                            const IblConfig& config, u32 budget_us, IblCubeMips* out,
                            CookState* state);

// ---------------------------------------------------------------- 上传

// 把 IblCubeMips 传成一个可采样的 R1 立方体贴图(格式 RGBA8_UNORM,mip 链完整)。
// 失败即释放已建的半成品,不返回"部分上传"的对象。
Result<std::unique_ptr<resources::ICubeMap>> upload_ibl_cube(device::IRenderDevice& device,
                                                             const IblCubeMips& cube);

// 把 IblTexture2D 传成一张可采样的 R1 2D 纹理。
Result<std::unique_ptr<resources::ITexture>> upload_ibl_texture(device::IRenderDevice& device,
                                                                const IblTexture2D& tex);

}  // namespace magicblocks::primitives
