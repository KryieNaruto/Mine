#version 450
// MagicBlocks t26 探针 —— 参数类常数走 **uniform buffer**(不是 push constant)。
//
// 这支 shader 不服务任何真实渲染路径,它的唯一职责是让"参数 → UBO → GPU"这条
// 通道变成**可断言的事实**。用户裁定 #3 规定参数类常数禁止放进 push constant,
// 于是必须有一条真正跑得通的 UBO 通路;而"能编译""layout 建出来了"都不算证据,
// 只有"写进 buffer 的数在像素上读出来还是那个数"才算。
//
// 为什么用**加法**而不是乘法或直接输出:
//   - 直接输出 base_color 的话,任何一次"什么都没绑 / 绑错偏移"都可能刚好读 0,
//     而 0 又被某些驱动初始化为 0 —— 红不红取决于运气;
//   - 加法里 base_color=(0.25,0.50,0.75) 三项**互不相等**,一次读错任一通道都会
//     把某个分量推到另一个通道的值上,断言能精确指出"读的是不是这一个字段";
//   - tint_offset 是**第二个字段**,专门用来抓"偏移算错"这类注入:只读对第一个
//     字段而偏移错了的话,base_color 会变成 tint_offset 的值 —— 颜色明显跑偏。
//
// 块布局(std140):base_color @0(16B) + tint_offset @16(16B) = 32B 块。
// 后端会拿反射出的 32 字节做 range 下限校验。

layout(std140, binding = 0) uniform ProbeParams {
  vec4 base_color;
  vec4 tint_offset;
} params;

// 顶点只用一个全屏裁剪空间的四边形(见测试里的顶点数据),没有 push constant。
layout(location = 0) in vec2 inPosition;

void main() {
  // 直接把裁剪空间坐标透传:测试要的是"颜色对不对",不是几何。
  gl_Position = vec4(inPosition + params.tint_offset.xy, 0.0, 1.0);
}
