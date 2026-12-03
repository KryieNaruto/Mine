#version 450
// MagicBlocks L3 —— 移动端 PBR 顶点着色器
//
// 与 l3_scene.vert 的顶点/实例布局**逐字节一致**(l3_scene.vert 的注释里写了
// 每个 location 的来源),这样同一个网格、同一份实例缓冲在两套着色器之间可以
// 互换使用 —— 这是"切换材质"能只换管线、不换几何的前提。
//
// 相比 l3_scene.vert 多出来的东西只有三样,都是为了片元的 PBR:
//   1. 世界空间**切线近似**:移动端不为每个网格生成切线缓冲(内存翻倍),
//      而是在这里由法线 + 世界基轴正交化出一个稳定的切线。
//      对球/立方体/圆柱这类 L3 会遇到的几何足够;真正需要各向异性的场景
//      才需要逐顶点切线(见 L3_DELIVERY.md 的"已知简化")。
//   2. 把视线方向与世界位置传到片元(镜面项需要 V 与 N)。
//   3. 法线用 normal_matrix(逆转置)变换 —— 非等比缩放时直接用 model 会歪。
//
// G1:只有 VS/FS 两个 stage。G2:不做任何"几何展开",只按 gl_VertexIndex 取顶点。

// ---- binding 0：每顶点（与 mesh.h 的 Vertex 布局严格一致，48 字节）----
layout(location = 0) in vec3 inPosition;   // offset 0
layout(location = 1) in vec3 inNormal;     // offset 16
layout(location = 2) in vec4 inColor;      // offset 32 (ubyte4 归一化)
layout(location = 3) in vec2 inUv;         // offset 36

// ---- binding 1：每实例（与 batch.h 的 InstanceAttribs 严格一致）----
layout(location = 4) in vec4 inModel0;      // 列 0
layout(location = 5) in vec4 inModel1;      // 列 1
layout(location = 6) in vec4 inModel2;      // 列 2
layout(location = 7) in vec4 inModel3;      // 列 3（平移在 xyz）
layout(location = 8) in vec4 inBaseColor;   // 线性 RGB + alpha
layout(location = 9) in vec4 inMaterial;    // xyz = emissive, w = roughness
layout(location = 10) in vec4 inMaterial2;  // x = metallic

layout(location = 0) out vec3 vNormal;
layout(location = 1) out vec3 vWorldPos;
layout(location = 2) out vec4 vColor;
layout(location = 3) out vec2 vUv;
layout(location = 4) flat out float vRoughness;
layout(location = 5) flat out float vMetallic;
layout(location = 6) out vec3 vEmissive;
// ---- PBR 额外输出：切线 + 手性（片元用它做切空间基，虽然本版未用各向异性，
//      但输出它可以让未来的法线贴图通路零成本接上；同时校验正交化是对的）----
layout(location = 7) out vec3 vTangent;
layout(location = 8) out vec3 vBitangent;
// 材质的线性基色（不经顶点色调制）。片元靠它拿到 albedo —— 见 pbr_scene.frag
// 的 albedo_from_vertex_color 里那段"为什么顶点色不能参与 PBR 着色"的长注释。
layout(location = 9) flat out vec4 vBaseColor;
// 注意：这里曾经有一个 `const float kFaceLabelTail = 2.0;` 的"面标签哨兵"。
// 它**不成立**，已删除：顶点色是 normalized ubyte4（上界 1.0），2.0 存不进去。
// 现在的做法是 C++ 侧为 PBR 单独准备一份 48 字节、顶点色纯白的顶点缓冲
// （scene_renderer.cpp 的 build_pbr_face_label_vertices）。

// R4 描述符策略：push constant 放 view_proj + viewport + misc + lighting
// （112B，见 scene_renderer.h 的 PbrPushConstants）。**没有**独立的法线矩阵：
//   - 模型矩阵只含旋转（"旋转模型"模式绕模型中心转；"环绕"模式为单位阵），
//     所以 mat3(model) 本身就等于逆转置，VS 里直接乘即可。
//   - 若将来引入非均匀缩放，这里必须改成 transpose(inverse(mat3(model)))。
//   - 省下的 64B 正好放片元要的"相机世界坐标 + 曝光"。
//
// lighting 这一块 VS **一个字段都不读**，但必须声明：VS 与 FS 在同一个
// VkPipelineLayout 下共用一条 VkPushConstantRange，两阶段的结构体尺寸
// 不一致会让 vkCmdPushConstants 的范围对不上（范围取两者并集，VS 端
// 结构体偏小只会让验证层在写 lighting 时报越界）。
// t31 B：参数类常量禁止 push constant（用户裁定 #3），块改走 UBO。
//
// binding 0：VS 自己没有别的描述符，但**必须与 FS 用不同的 binding** ——
// descriptor set layout 是管线级的，两阶段共用同一份 set。FS 已占 0..6
// （IBL 六张立方体 + BRDF LUT），所以 FS 的块落 7，VS 的落 0。
// 块 112B，std140 与 push 版逐字节相同（末成员是 vec4，尾部已对齐）。
layout(std140, binding = 0) uniform PushConstants {
  mat4 view_proj;   // 相机视图投影（已含 Y 翻转，见 ICamera）
  vec4 viewport;    // xy = 像素宽高，zw 保留
  vec4 misc;        // xyz = 相机世界坐标，w = 曝光（VS 不用，但块必须与 FS 逐字段一致）
  vec4 lighting;    // x = 环境光强度, y = 方向光强度, zw 预留（VS 不用，同上）
} pc;

// 由法线正交化出一个稳定的切线。
//
// 为什么要"稳定"：如果直接取任意基轴叉乘，当法线接近该基轴时结果退化成 0，
// 切线会在相邻像素间跳变 —— 表现为边缘一圈噪点。
// 做法：选与法线**最不平行的**基轴（即 |n| 三个分量里最小的那个轴），
// 这样 cross 的模至少是 1/sqrt(3) ≈ 0.577，永远不会退化。
vec3 orthonormal_tangent(vec3 n) {
  // 用绝对值比较：对 n 与 -n 给出相同结果（面朝向翻转不影响切线方向）。
  vec3 a = abs(n);
  vec3 helper;
  if (a.x <= a.y && a.x <= a.z) {
    helper = vec3(1.0, 0.0, 0.0);   // x 最小 → 用 x 轴
  } else if (a.y <= a.z) {
    helper = vec3(0.0, 1.0, 0.0);   // y 最小 → 用 y 轴
  } else {
    helper = vec3(0.0, 0.0, 1.0);   // z 最小 → 用 z 轴
  }
  vec3 t = cross(helper, n);
  float len = length(t);
  // 理论上 len ≥ 0.577，但浮点误差仍可能给出近零向量，兜底一个安全的基。
  if (len < 1e-5) {
    return vec3(1.0, 0.0, 0.0);
  }
  return t / len;
}

void main() {
  // 列主序重建世界矩阵（Mat4 的 m[col*4+row] 与这里逐列传入的顺序一致）
  mat4 model = mat4(inModel0, inModel1, inModel2, inModel3);

  vec4 world = model * vec4(inPosition, 1.0);
  vWorldPos = world.xyz;

  // 法线必须跟模型一起转到世界空间。曾经这里假设"物体不转、世界矩阵恒等"，
  // 但"旋转模型"模式会给出非单位旋转矩阵：只转位置不转法线，会让背光面
  // 被当成受光面点亮（亮面过曝），环境反射方向也跟着模型走、与天空错位。
  // model 是纯旋转，mat3(model) 即逆转置；非均匀缩放时必须改用
  // transpose(inverse(mat3(model)))。
  // 仍要归一化 —— OBJ 的法线不保证单位长（导出器常见），不归一化会让
  // GGX 的 ndoth 超过 1，分布函数的奇点被触发，出现一块死白亮斑。
  vec3 n = normalize(mat3(model) * inNormal);
  // 法线为 0 的网格（纯色平面/没有法线的 loader 结果）兜底成 +Z，
  // 否则 normalize(0) 得到 NaN，整块面会变黑。
  if (length(inNormal) < 1e-8) n = vec3(0.0, 0.0, 1.0);
  vNormal = n;

  // 切线/副切线（世界空间）
  vec3 t = orthonormal_tangent(n);
  vTangent = t;
  vBitangent = cross(n, t);

  // 顶点色（通常为白）× 实例基色 = 最终基色。
  vColor = inColor * inBaseColor;
  // 材质基色原样传下去（不经顶点色调制）。片元在"顶点色是面标签"时会改用
  // 它。见 pbr_scene.frag 的 albedo_from_vertex_color。
  vBaseColor = inBaseColor;

  vUv = inUv;
  vRoughness = inMaterial.w;
  vMetallic = inMaterial2.x;
  vEmissive = inMaterial.xyz;

  gl_Position = pc.view_proj * world;
}
