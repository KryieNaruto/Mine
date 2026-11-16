// 由 MagicBlocks/tools/mb_glsl2slang 自动生成，请勿手改。
//
// 模块：ubo_probe.slang
// 渲染风格：t26 探针:参数类常数经 uniform buffer 到达 GPU(零 push constant)
//
// 一个 .slang = 一条渲染风格管线：本文件里同时包含该管线的 VS 与 FS 入口点，
// 用 [shader("vertex")] / [shader("fragment")] 区分。这样 VS 输出与 FS 输入
// 的 Varying 契约在同一编译单元内，编译器能直接查匹配。
//
// 转换规则见 tools/mb_glsl2slang.cpp 的文件头（规则 M / A / S / B / P / E / G / I / L / V）。
// **只做语法翻译，不改算式**：矩阵乘法按规则 M 映射成 mul()（两个操作数对调，
// 因为 slangc 的 mul 把第一个实参当右操作数 —— 实测见 EmitMul 注释），内建函数只改名不换参。


struct uboProbeVSMBVertexInput {
    [[vk::location(0)]] float2 inPosition;
};

struct uboProbeVSMBVertexOutput {
    float4 position : SV_Position;
};

struct uboProbeVSProbeParams {
    float4 base_color;
    float4 tint_offset;
};
[[vk::binding(0, 0)]] ConstantBuffer<uboProbeVSProbeParams> uboProbeVSparams;

// ---- 入口：GLSL 的 main() → Slang 的 [shader("vertex")] uboProbeVS（源 ubo_probe.vert）
[shader("vertex")]
uboProbeVSMBVertexOutput uboProbeVS(uboProbeVSMBVertexInput v) {
    uboProbeVSMBVertexOutput output;
    output.position = float4(v.inPosition + uboProbeVSparams.tint_offset.xy, 0.0, 1.0);
    return output;
}

struct uboProbeFSMBFragmentOutput {
    [[vk::location(0)]] float4 outColor : SV_Target0;
};

struct uboProbeFSProbeParams {
    float4 base_color;
    float4 tint_offset;
};
[[vk::binding(0, 0)]] ConstantBuffer<uboProbeFSProbeParams> uboProbeFSparams;

// ---- 入口：GLSL 的 main() → Slang 的 [shader("fragment")] uboProbeFS（源 ubo_probe.frag）
[shader("fragment")]
uboProbeFSMBFragmentOutput uboProbeFS() {
    uboProbeFSMBFragmentOutput output;
    output.outColor = uboProbeFSparams.base_color * 1.0 + float4(0.0);
    return output;
}
