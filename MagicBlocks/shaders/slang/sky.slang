// 由 MagicBlocks/tools/mb_glsl2slang 自动生成，请勿手改。
//
// 模块：sky.slang
// 渲染风格：方向背景 / 天空盒（零顶点输入，几何程序化生成）
//
// 一个 .slang = 一条渲染风格管线：本文件里同时包含该管线的 VS 与 FS 入口点，
// 用 [shader("vertex")] / [shader("fragment")] 区分。这样 VS 输出与 FS 输入
// 的 Varying 契约在同一编译单元内，编译器能直接查匹配。
//
// 转换规则见 tools/mb_glsl2slang.cpp 的文件头（规则 M / A / S / B / P / E / G / I / L / V）。
// **只做语法翻译，不改算式**：矩阵乘法按规则 M 映射成 mul()（两个操作数对调，
// 因为 slangc 的 mul 把第一个实参当右操作数 —— 实测见 EmitMul 注释），内建函数只改名不换参。


struct skyVSMBVertexInput {
    [[vk::location(0)]] uint gl_VertexIndex;
};

struct skyVSMBVertexOutput {
    float4 position : SV_Position;
    [[vk::location(0)]] float2 vNdc;
};

// ---- 入口：GLSL 的 main() → Slang 的 [shader("vertex")] skyVS（源 sky.vert）
[shader("vertex")]
skyVSMBVertexOutput skyVS(skyVSMBVertexInput v) {
    skyVSMBVertexOutput output;
    float2 pos = float2((v.gl_VertexIndex << 1) & 2, v.gl_VertexIndex & 2) * 2.0 - 1.0;
    output.vNdc = pos;
    output.position = float4(pos, 1.0, 1.0);
    return output;
}

struct skyFSMBFragmentInput {
    [[vk::location(0)]] float2 vNdc;
};

struct skyFSMBFragmentOutput {
    [[vk::location(0)]] float4 outColor : SV_Target0;
};

struct skyFSPushConstants {
    float4x4 inv_proj_rot;
};
[[vk::push_constant]] ConstantBuffer<skyFSPushConstants> skyFSpc;

[[vk::binding(0, 0)]] SamplerCube skyFSuSkyCube;

// ---- 入口：GLSL 的 main() → Slang 的 [shader("fragment")] skyFS（源 sky.frag）
[shader("fragment")]
skyFSMBFragmentOutput skyFS(skyFSMBFragmentInput input) {
    skyFSMBFragmentOutput output;
    float4 far_point = mul(float4(input.vNdc, 1.0, 1.0), skyFSpc.inv_proj_rot);
    float3 dir = normalize(far_point.xyz / far_point.w);
    output.outColor = float4(skyFSuSkyCube.Sample(dir).rgb, 1.0);
    return output;
}
