#version 450
// MagicBlocks t26 探针 —— 片元侧直接把**从 uniform buffer 读到的**常数写出去。
//
// 这一支的输出是测试断言的全部依据,所以刻意做成"常数搬运":不做光照、不做混合、
// 不读纹理、不碰时间。任何像素值的偏差都只能来自"UBO 里的数没读对"。
//
// 为什么乘 1.0 再输出:让编译器**不能**把 base_color 折进常量表。GLSL 本身允许
// 直接 `outColor = params.base_color;`,但测试要证明的是"值确实经 descriptor 到达",
// 而不是"编译器把值内联进了 SPIR-V"。

layout(std140, binding = 0) uniform ProbeParams {
  vec4 base_color;
  vec4 tint_offset;
} params;

layout(location = 0) out vec4 outColor;

void main() {
  // base_color * 1.0 + 0:tint_offset 只在 VS 里用(几何偏移),这里刻意不参与,
  // 这样"片元颜色"与"顶点位置"两个断言互不掩盖。
  outColor = params.base_color * 1.0 + vec4(0.0);
}
