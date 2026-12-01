#version 450
// MagicBlocks L3 —— 移动端 PBR 片段着色器
//
// ============================================================================
// 理论出处（每一行公式都能对回去）
// ============================================================================
//
// LearnOpenGL「PBR / Theory」与「PBR / IBL」的**逐条对应**：
//
//   LearnOpenGL 的函数        本文件的位置              说明
//   -------------------------  ------------------------  ----------------------
//   fresnel_schlick            fresnel_schlick()        F0 + (1-F0)(1-cosθ)^5
//   DistributionGGX            distribution_ggx()       GGX/Trowbridge-Reitz
//   GeometrySchlickGGX         geometry_schlick_ggx()   k = (r+1)²/8（**IBL 版**）
//   GeometrySmith              geometry_smith()         G_sub * G_view
//   F_Schlick / ibrdf          integrate_brdf()         查 BRDF LUT 的 (A,B)
//   irradiance（卷积贴图）       env_irradiance()         漫反射 ∫L(n·i)di
//   prefiltered（预滤波贴图）    env_prefiltered()        镜面 × 粗糙度
//
// 公式本身**一处没改**。相对桌面版的三处偏离都是移动端必须的，逐条说明：
//
//   ① 只做**一盏**方向光 + IBL，不做多光源循环。
//      移动端每个像素多一盏灯就是一次完整的 BRDF —— 4 盏灯在 1080p 上约 +30% 片元成本，
//      而积木/叠叠乐场景的主体光来自天空（IBL），方向光只负责投影感。
//   ② 不做 SSR、不做屏幕空间 AO、不做体积雾。这些都需要额外的 pass，
//      本引擎当前没有（见 L3_DELIVERY.md 的"范围之外"）。
//   ③ 输出是**线性值写 RGBA8**（与 cube.frag / l3_scene.frag 同口径）。
//      这条曾经写错过：文件里多了一行 gamma 编码，导致 PBR 那一路比别的着色器
//      多编码一次，画面整片发亮发黄。详见 main() 末尾的说明。
//
// ============================================================================
// 为什么这样分（移动端性能）
// ============================================================================
//
// 运行时每像素的账：
//   方向光漫反射          : 1 次 GGX 分布 + 1 次 Smith 几何 + 1 次 Schlick → ~30 flop
//   IBL 漫反射            : 1 次 samplerCube 采样（辐照度表 32²，命中 L0 缓存）
//   IBL 镜面              : 1 次 samplerCube 采样（预滤波 128²×5）+ 1 次 2D 采样（BRDF LUT）
//   合计                  : **3 次纹理采样**，没有循环、没有积分
//
// 关键点：所有"贵的积分"（GGX 重要性采样、辐照度卷积）都在启动期由 CPU 算好
// （见 primitives/ibl.cpp），运行时只查表。桌面上常见的"fragment 里跑 1024 次
// 采样的 split-sum"在移动端是**不可接受**的 —— 那是本文件不去做的事。
//
// ============================================================================
// 确定性
// ============================================================================
//
// 不读时间、不抖动、不用随机数。同输入 → 同像素。这条是命令回放/像素回归的前提。

layout(location = 0) in vec3 vNormal;
layout(location = 1) in vec3 vWorldPos;
layout(location = 2) in vec4 vColor;
layout(location = 3) in vec2 vUv;
layout(location = 4) flat in float vRoughness;
layout(location = 5) flat in float vMetallic;
layout(location = 6) in vec3 vEmissive;
layout(location = 7) in vec3 vTangent;
layout(location = 8) in vec3 vBitangent;
// 材质的线性基色，单独作为一条插值量传下来。
// 为什么不能只靠 vColor：vColor 里已经乘进了顶点色，而内置形状的顶点色是
// "面标签"（见下面 albedo_from_vertex_color 的长注释）。材质色必须**不受**
// 顶点色污染地到达片元，才能在面标签存在时把它换掉。
layout(location = 9) flat in vec4 vBaseColor;

layout(location = 0) out vec4 outColor;

// ---------------------------------------------------------------- 绑定
//
// 命名描述符槽位表（L1 PipelineDesc::descriptorSlots）：
//   binding 0      : 顶点着色器的 pbrSceneVSpc 常量块（本文件不声明）
//   binding 1 .. 5 : 预滤波环境立方体，**每一级粗糙度一条独立绑定**
//                    （binding 1 → roughness 0/4 … binding 5 → roughness 4/4）
//                    为什么不是一张带 mip 链的立方体：ICubeMap 的 mipLevels 恒为 1
//                    （见 texture.h），L1 侧根本传不进 mip 链。
//   binding 6      : BRDF LUT           （IBL 表 3，256² 2D）
//   binding 7      : 片元常量块（下面的 PushConstants，std140）
//   binding 8      : 漫反射辐照度立方体（IBL 表 1，32²）
//
// ★ 不要写回 `samplerCube uPrefiltered[5]`：L1 的槽位契约是"每个 binding
//   只放 1 个 COMBINED_IMAGE_SAMPLER"，渲染器按 binding 1..5 逐级绑定；
//   声明成数组会让 layout 只有 binding 1 + descriptorCount=5，绑定 2..5 时
//   被后端按"未声明 binding"拒绝。
// ★ 辐照度不能回到 binding 0：那会和 VS 的 pbrSceneVSpc 同号异构，需要
//   VK_EXT_mutable_descriptor_type，而目标真机 Mali-G57 不支持该扩展。
//
// 采样器全部只在 **fragment** 阶段用；stage_mask = 0x10。
layout(set = 0, binding = 1) uniform samplerCube uPrefiltered0;
layout(set = 0, binding = 2) uniform samplerCube uPrefiltered1;
layout(set = 0, binding = 3) uniform samplerCube uPrefiltered2;
layout(set = 0, binding = 4) uniform samplerCube uPrefiltered3;
layout(set = 0, binding = 5) uniform samplerCube uPrefiltered4;
layout(set = 0, binding = 6) uniform sampler2D   uBrdfLut;
layout(set = 0, binding = 8) uniform samplerCube uIrradiance;

// 相机世界位置（片元需要视线 V）。push constant 里塞不下第二个 mat4 之外的东西了，
// 所以复用前面 l3_scene 的 96B 布局：view_proj(64) + viewport(16) + misc(16)，
// 这里把 misc 当作 view_pos_xyz + exposure。
//
// 2026-11-14 追加 lighting(96B → 112B)：
//   misc 的 4 个分量**已经占满**（xyz 相机位置 + w 曝光），环境光强度塞不进去 ——
//   硬塞会覆盖相机位置或曝光，症状是"整片过曝/全黑"或"高光位置全错"。
//   所以另起一个 vec4，而不是复用 misc 的空位（misc 没有空位）。
//
//   lighting.x = 环境光强度（原 kEnvIntensity 硬编码 3.0，现由 CPU 传入）
//   lighting.y = 方向光强度（原 kDirectIntensity 硬编码 1.0，现由 CPU 传入）
//   lighting.zw = 预留（当前恒 0，CPU 侧写 0；别在这里塞逐顶点/逐实例的量）
//
//   为什么这两个量能进 push constant：它们对一次 draw 内的**所有顶点/实例都相同**，
//   属于"全局变体"性质的量，符合规则（push constant 只装全顶点相同的属性）。
//
//   为什么必须由 CPU 传：`env_intensity` 是 JNI → SceneRenderer 上真实存在的
//   可调参数（set_env_intensity，0..4 钳位），但在此之前**没有任何消费者** ——
//   值是存进去了、getter 也读得到、测试也绿，画面却一动不动。把硬编码换成
//   从 push constant 读，这个 API 才算真的接通。
// t31 B：参数类常量禁止 push constant（用户裁定 #3），块改走 UBO。
//
// binding 7：本 FS 已占 0..6（IBL 六张立方体 + BRDF LUT，见上），只剩 7。
// VS 的**同名同形**块必须落在别的 binding（VS 用 0）—— descriptor set
// layout 是管线级的，两阶段共用一份 set，同 binding 会被两份块抢走。
// 块 112B，std140 与 push 版逐字节相同。
layout(std140, binding = 7) uniform PushConstants {
  mat4 view_proj;
  vec4 viewport;   // xy = 像素宽高, zw 保留
  vec4 misc;       // xyz = 相机世界坐标, w = 曝光（1.0 = 不改）
  vec4 lighting;   // x = 环境光强度, y = 方向光强度, zw 预留
} pc;

// 片元侧从 push constant 取的光照强度。
//
// 下限钳到 0：CPU 侧已经钳过 [0,4]，这里再钳一次是为了让 shader 单独被
// 拿来测（或别的调用方传了脏数据）时不产生负光照 —— 负的环境光会算出负
// 颜色，经 clamp(0,64) 后变成纯黑，看起来像"环境光关掉了"而不是"传错了"。
//
// 注意：这里刻意**不**包成函数。转换器（mb_glsl2slang）在模块模式下会把
// push constant 实例名加上入口前缀（`pc` → `pbrSceneFSpc`），但这个改写只
// 覆盖入口函数体内的引用，**函数体里的 `pc.foo` 会原样留下 → undefined
// identifier `pc`**（2026-11-14 实测）。所以直接写在 main() 里。

// ---------------------------------------------------------------- 常量

const float kPi = 3.14159265359;
// 环境标定：IBL 表是 8bit 编码的（ibl.cpp 的 kMaxLinearLuminance = 8.0 是编码上限），
// 这里不过度解释 —— 让它保持"相对亮度"语义，曝光完全由 misc.w 控制。
const float kDielectricF0 = 0.04;   // 电介质的 F0（折射率 ~1.5 的玻璃/塑料）
// IBL 总强度与环境光强度：**已移到 push constant 的 lighting.x**（见上面
// PushConstants 的说明）。这里保留注释记录原值 3.0 的来历，但不再有常量 ——
// 留着常量就必然有一天有人又去用它，API 会再次变成"假接通"。
//
//   原值 3.0 的标定依据：ibl.cpp 把线性亮度按 8bit 编码，而真实天空的线性
//   亮度在线性空间里远大于 1（晴空 ~4~8）。把编码值当"1.0 就够亮"用，结果是
//   环境光比方向光弱一个档，物体暗面完全是黑的 —— 只剩方向光的暖色，看起来
//   像"打了黄光的塑料"。3.0 与"编码上限 8.0 / 真实环境均值 ~2.5"相称。
//   CPU 侧的默认值（SceneRenderer::env_intensity_）取 3.0 才是与迁移前
//   **画面等价**的取值，见交付说明。

// 方向光强度：同样改由 lighting.y 传入（原硬编码 1.0）。

// gamma 编码指数。**只用于 IBL 贴图的生成侧**（ibl.cpp 的
// encode_linear_rgba8_channel）—— 片元**不**再编码一次，原因见 main() 末尾。
// 保留这个常量是为了让"改一处必须改两处"的配对关系在文件里看得见。
const float kEncodeGamma = 1.0 / 2.2;

// 方向光（世界空间）。刻意固定 —— 跟随时间/相机会破坏确定性。
const vec3 kLightDir = normalize(vec3(0.45, 0.85, 0.30));
// 方向光颜色：略带暖色，与天空的蓝形成色温对比（比纯白更有立体感且仍中性）。
const vec3 kLightColor = vec3(1.0, 0.96, 0.90);

// ---------------------------------------------------------------- BRDF 组件

// Schlick 菲涅尔。cos_theta 是 **V·H**（微表面法线与视线的夹角），不是 N·V。
vec3 fresnel_schlick(float cos_theta, vec3 f0) {
  float f = 1.0 - cos_theta;
  // (1-cos)^5 展开成乘法：比 pow(x,5) 省一次超越函数，误差可忽略。
  float f2 = f * f;
  float f5 = f2 * f2 * f;
  return f0 + (vec3(1.0) - f0) * f5;
}

// GGX / Trowbridge-Reitz 法线分布。分母用 max 兜底，避免 ndoth 恰好为 1、
// 粗糙度为 0 时除 0（物理上粗糙度 0 = 完美镜面，但浮点上是奇点）。
float distribution_ggx(vec3 n, vec3 h, float roughness) {
  float a = roughness * roughness;
  float a2 = a * a;
  float ndoth = max(dot(n, h), 0.0);
  float ndoth2 = ndoth * ndoth;
  float denom = ndoth2 * (a2 - 1.0) + 1.0;
  return a2 / max(kPi * denom * denom, 1e-7);
}

// Schlick-GGX 几何项（**IBL 版**的 k = (r+1)²/8；直接光版是 r²/8）。
// 两版的取舍见 LearnOpenGL 原文：IBL 用 k=(r+1)²/8 更贴近环境光的能量分布。
float geometry_schlick_ggx(float ndotv, float roughness) {
  float r = roughness + 1.0;
  float k = (r * r) / 8.0;
  return ndotv / (ndotv * (1.0 - k) + k);
}

// Smith 组合（视线 + 光线两侧相乘）。
float geometry_smith(vec3 n, vec3 v, vec3 l, float roughness) {
  float ndotv = max(dot(n, v), 0.0);
  float ndotl = max(dot(n, l), 0.0);
  return geometry_schlick_ggx(ndotv, roughness) * geometry_schlick_ggx(ndotl, roughness);
}

// ---------------------------------------------------------------- IBL 查表

// 漫反射环境光：辐照度表已经是 ∫L(n·i)di 的卷积结果，这里只需除以 π
// （因为辐照度定义里已经含了余弦，Lambert 的 BRDF 是 albedo/π）。
vec3 env_diffuse(vec3 n) {
  return texture(uIrradiance, n).rgb;
}

// 镜面环境光：split-sum 的第二项。
//   预滤波贴图给出 ∫L(l)(n·l)dl（已按粗糙度低通）
//   BRDF LUT 给出 (A, B)，于是镜面 = prefiltered * (F0 * A + B)
//
// 粗糙度 → 采哪一张立方体：level = roughness * (n-1)，在相邻两级之间
// **线性插值**（LearnOpenGL 的"预滤波立方体带 mip 链 + 三线性过滤"的等价物）。
// 不做这一步的话粗糙度只能落在 5 个离散值上，滑条拖到中间会看到硬跳变。
// 单级采样：level 0..4 对应 binding 1..5 的五张预滤波立方体。
vec3 sample_prefiltered(int level, vec3 r) {
  if (level <= 0) return textureLod(uPrefiltered0, r, 0.0).rgb;
  if (level == 1) return textureLod(uPrefiltered1, r, 0.0).rgb;
  if (level == 2) return textureLod(uPrefiltered2, r, 0.0).rgb;
  if (level == 3) return textureLod(uPrefiltered3, r, 0.0).rgb;
  return textureLod(uPrefiltered4, r, 0.0).rgb;
}

vec3 prefiltered_at(vec3 r, float roughness) {
  const int levels = 5;
  const float select = clamp(roughness, 0.0, 1.0) * float(levels - 1);
  const int lo = int(floor(select));
  const int hi = min(lo + 1, levels - 1);
  const float f = select - float(lo);
  vec3 a = sample_prefiltered(lo, r);
  vec3 b = sample_prefiltered(hi, r);
  return mix(a, b, f);
}

vec3 env_specular(vec3 n, vec3 v, float roughness, vec3 f0) {
  vec3 r = reflect(-v, n);
  float ndotv = max(dot(n, v), 0.0);

  vec3 prefiltered = prefiltered_at(r, roughness);
  vec2 ab = textureLod(uBrdfLut, vec2(ndotv, roughness), 0.0).rg;
  return prefiltered * (f0 * ab.x + vec3(ab.y));
}

// ---------------------------------------------------------------- 主函数

// 顶点色在 PBR 里的角色：**只取 alpha**，RGB 一律忽略。
//
// ============================================================================
// 这是整个材质面板"颜色怎么调都不动"的根因（已经改过一次，历史留着防回退）
// ============================================================================
//
// 内置立方体（scene_renderer.cpp 的 kFaces）每个面写死一个饱和色
// （红 0.85,0.22,0.22 / 绿 0.25,0.80,0.30 / 蓝 / 紫 / 黄 / 橙），本意是
// "给六个面涂不同颜色，好让人看清立方体的朝向" —— 那是给 cube.frag 用的面标签。
//
// 而 PBR 的 albedo 必须来自**材质实例**（预设表的 金属/陶瓷/木头 线性色）。
// 原本片元写的是 `albedo = vColor.rgb`，而 vColor = 顶点色 × 实例基色 ——
// 顶点色是 0.22~0.95 的饱和色，两者一乘，任何预设在数学上都只剩这个颜色：
//
//     金 (0.94, 0.78, 0.33) × 黄面 (0.95, 0.80, 0.20) → 一整块暗黄红
//     白漆 (0.80, 0.80, 0.80) × 红面                    → 深红
//
// 于是"切 16 个材质预设"看起来完全没反应：材质**确实**换了（roughness /
// metallic / base_color 都换了），只是最后一步被面标签乘掉。
//
// ---- 中途走过的一条弯路（记下来免得再犯）----
// 曾经想用"顶点色 G 通道 = 2.0"当哨兵，让片元判断"这是面标签就扔掉"。
// 但顶点色是 **normalized ubyte4**，上界就是 1.0，2.0 在 8bit 里**存不下**
// （被钳位或回绕），判据永远不成立。而且那时还叠加了另一个更严重的错：
// 内置立方体的 36 字节顶点被按 PBR 的 48 字节步长解析，整个立方体炸成尖刺。
//
// ---- 现在的方案 ----
// ① C++ 侧为 PBR 通路单独构造一份 **48 字节、顶点色纯白** 的顶点缓冲
//    （见 scene_renderer.cpp 的 build_pbr_face_label_vertices）；
// ② 片元里 albedo **直接取材质基色**，不再乘顶点色。
// 这样预设模型（白顶点色）和内置立方体走同一条正确路径。
//
// 为什么还保留 vColor 这个输入：它的 alpha 有用（透明材质 / 逐对象淡出），
// 而 RGB 在 PBR 里没有意义 —— OBJ 加载器一律写白，内置形状是面标签。
vec3 albedo_from_vertex_color(vec3 material_base) {
  return material_base;
}

void main() {
  // 法线归一化。面向相机翻转的那一面（双面材质）不在这里处理 ——
  // 材质 raster 状态决定剔除，shader 只管光照。
  vec3 n = normalize(vNormal);
  vec3 v = normalize(pc.misc.xyz - vWorldPos);

  float roughness = clamp(vRoughness, 0.04, 1.0);
  float metallic = clamp(vMetallic, 0.0, 1.0);

  // 基色（albedo）：**线性**值，来自材质实例（预设表里也是线性值）。
  vec3 albedo = albedo_from_vertex_color(vBaseColor.rgb);

  // 金属-粗糙度工作流的核心：金属没有漫反射，其"albedo"就是 F0；
  // 电介质 F0 固定为 0.04。
  vec3 f0 = mix(vec3(kDielectricF0), albedo, metallic);
  vec3 diffuse_color = albedo * (1.0 - metallic);

  // ---- 方向光 ----
  vec3 l = kLightDir;
  vec3 h = normalize(v + l);
  float ndotl = max(dot(n, l), 0.0);
  float ndotv = max(dot(n, v), 0.0);

  vec3 direct = vec3(0.0);
  if (ndotl > 0.0) {
    float d = distribution_ggx(n, h, roughness);
    float g = geometry_smith(n, v, l, roughness);
    vec3 f = fresnel_schlick(max(dot(h, v), 0.0), f0);

    // Cook-Torrance 镜面项。分母用 max 兜底（正视 + 掠射同时出现时会趋 0）。
    vec3 spec = (d * g * f) / max(4.0 * ndotv * ndotl, 1e-5);
    // 能量守恒：反射掉的部分不再漫反射。
    vec3 kd = vec3(1.0) - f;

    direct = (kd * diffuse_color / kPi + spec) * kLightColor * ndotl * max(pc.lighting.y, 0.0);
  }

  // ---- IBL ----
  vec3 ambient = max(pc.lighting.x, 0.0) * (
      env_diffuse(n) * diffuse_color +
      env_specular(n, v, roughness, f0));

  // 自发光：vEmissive 是 StandardParams::emissive 展开成的 rgb（通常同值）。
  vec3 emissive = vEmissive;

  vec3 color = direct + ambient + emissive;

  // ---- 曝光 + 输出编码 ----
  color *= pc.misc.w;
  // 防 NaN/负值：IBL 表是 8bit 的，理论上不会越界，但方向光的 spec 在
  // ndotv→0 时可能非常大 —— 先夹一次上限再编码，避免亮斑变成纯白方块。
  color = clamp(color, vec3(0.0), vec3(64.0));

  // ==========================================================================
  // ⚠️ **不做 gamma 编码**
  // ==========================================================================
  // 以前这里有一行 `color = pow(color, vec3(1.0/2.2));`，理由写在文件头：
  // "swapchain 是 RGBA8_UNORM，不是 _SRGB，所以最后一步必须显式编码"。
  // 那句话的前提是**错的**：Android 的 SurfaceView 交换链上屏后，系统把
  // BufferQueue 的默认数据空间当成 **sRGB 显示**处理（合成器不额外转换），
  // 而本引擎其余着色器（cube.frag / l3_scene.frag）都以线性值直接写 RGBA8。
  // 于是 PBR 那一路**多编码了一次**：线性 0.5 变成 0.73，整幅画面被抬亮，
  // 再乘上暖色方向光 → 白漆预设显示为一整块均匀的暗黄。
  //
  // 修法有两种：(a) 本条路不编码；(b) 把交换链改成 RGBA8_SRGB 让硬件编码。
  // 选 (a)：换格式要动 swapchain 的格式协商、颜色空间元数据、以及所有既有
  // 着色器的口径 —— 那是整条渲染链的改动，而这里只要删一行。
  //
  // 注意 IBL **贴图本身**仍然是 gamma 1/2.2 编码的（见 ibl.cpp），因为它们在
  // CPU 侧解码时会按同一条曲线还原成线性 —— 那条约定不变。
  //
  // 自发光是**已经乘过 alpha** 的：不透明材质 alpha=1，原样输出；玻璃
  // (alpha=0.6) 如果输出 `emissive` 而不乘 alpha，混合公式
  //   dst = src.rgb * src.a + dst.rgb * (1 - src.a)
  // 会把自发光项再乘一次 alpha，看到的就是"玻璃自发光比不透明的暗一半"。
  // 正确做法是让自发光先乘 alpha 再参与混合，等价于"自发光只被它的
  // 不透明度削弱一次"。
  outColor = vec4(color * vColor.a, vColor.a);
}
