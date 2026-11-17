#version 450
// MagicBlocks —— 立方体 demo 顶点着色器
//
// 顶点布局 —— 与 primitives::Vertex（include/magicblocks/primitives/mesh.h）
// 逐字节对应，共 48 字节 / 4 个属性:
//   location 0 : 位置      vec3         offset 0
//   location 1 : 法线      vec3         offset 16
//   location 2 : 颜色      归一化 RGBA8 offset 32
//   location 3 : 纹理坐标  vec2         offset 36
//
// 颜色在这里声明成 vec4, 是因为 CPU 端那 4 个字节是归一化 RGBA8, 着色器里要按
// 0..1 的 vec4 用; 装配器按什么格式解码由**管线的顶点布局**决定
// (reflected_vertex_layout 与 struct Vertex 对账), 不由这里的 vec4 决定。
//
// ★ 四个属性必须**都被真的用到**, 一个都不能省。这不是洁癖:
//   Slang 在 -O2 下会把"没有影响到输出"的顶点输入整个删掉 —— 产物里连
//   OpName 都不生成, 于是这条顶点流的 stride 从 48 掉到 40, 而模型/PBR 管线
//   吃的是同一份 48 字节顶点缓冲, 从第二个顶点起全错位, 且 Vulkan 零报错。
//   实测踩过的写法（都会被优化掉）:
//     · 声明了但不读                       → 输入消失
//     · `+ vec3(inUv, 1.0) * 0.0`          → 常量折叠, 输入消失
//     · `* kCubeUvScale`（全局 const 0）   → 常量折叠, 输入消失
//     · `* pc.world[0][0] * 0.0`           → 常量折叠, 输入消失
//   唯一稳的写法是把 inUv **真的传给一个 out varying**（见下面的 vUv）。
//   立方体不贴图, 所以 cube.frag 收到 vUv 后不用它 —— 它在片元侧被忽略是
//   正常且安全的（out varying 不参与数量对账）。

layout(location = 0) in vec3 inPosition;
layout(location = 1) in vec3 inNormal;
layout(location = 2) in vec4 inColor;
layout(location = 3) in vec2 inUv;

layout(location = 0) out vec3 vColor;
layout(location = 1) out vec3 vNormal;
layout(location = 2) out vec2 vUv;

// 参数块走 set=0 binding=0 的 UBO，**不是** push constant。
//
// 全项目的参数类数据都迁到了 UBO（push constant 只留给真正高频变的数据，而
// view_proj / world 是每帧每对象的参数）。cube.vert 曾是唯一残留的
// `layout(push_constant)` —— 于是 cubeVS 的反射结果是 push 128B、binding 表
// 为空，而 cube_pipeline_desc 又照 t34 B 的约定设 desc.push_constant_bytes=0
// 并且去 descriptorSlots 里找 set=0 binding=0 的常量块。两边对不上：
// 布局里没有 UBO 槽 → 建管线时那块数据既不走 push 也没绑定，读不到。
layout(set = 0, binding = 0, std140) uniform Push {
  mat4 view_proj;
  mat4 world;
} pc;

void main() {
  vec4 world_pos = pc.world * vec4(inPosition, 1.0);
  gl_Position = pc.view_proj * world_pos;

  // 只有旋转/等比缩放时可直接用 mat3(world) 变换法线;
  // 本 demo 不做非等比缩放,故不需要逆转置矩阵。
  vNormal = mat3(pc.world) * inNormal;
  vColor = inColor.rgb;
  vUv = inUv;
}
