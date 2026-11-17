// 由 MagicBlocks/tools/mb_glsl2slang 自动生成，请勿手改。
//
// 模块：debug.slang
// 渲染风格：调试与自检管线（三条各有独立真实顶点流）
//
// 一个 .slang = 一条渲染风格管线：本文件里同时包含该管线的 VS 与 FS 入口点，
// 用 [shader("vertex")] / [shader("fragment")] 区分。这样 VS 输出与 FS 输入
// 的 Varying 契约在同一编译单元内，编译器能直接查匹配。
//
// 转换规则见 tools/mb_glsl2slang.cpp 的文件头（规则 M / A / S / B / P / E / G / I / L / V）。
// **只做语法翻译，不改算式**：矩阵乘法按规则 M 映射成 mul()（两个操作数对调，
// 因为 slangc 的 mul 把第一个实参当右操作数 —— 实测见 EmitMul 注释），内建函数只改名不换参。

// GLSL 的 matN(M) 是"取左上 N×N 子矩阵"；Slang 里不能直接构造，
// 这里逐列取前 N 个分量 —— 与 GLSL 的定义逐位一致。
float3x3 MBMat3From(float4x4 m) {
    return float3x3(m[0].xyz, m[1].xyz, m[2].xyz);
}


struct cubeVSMBVertexInput {
    [[vk::location(0)]] float3 inPosition;
    [[vk::location(1)]] float3 inNormal;
    [[vk::location(2)]] float4 inColor;
    [[vk::location(3)]] float2 inUv;
};

struct cubeVSMBVertexOutput {
    float4 position : SV_Position;
    [[vk::location(0)]] float3 vColor;
    [[vk::location(1)]] float3 vNormal;
    [[vk::location(2)]] float2 vUv;
};

struct cubeVSPush {
    float4x4 view_proj;
    float4x4 world;
};
[[vk::binding(0, 0)]] ConstantBuffer<cubeVSPush> cubeVSpc;

// ---- 入口：GLSL 的 main() → Slang 的 [shader("vertex")] cubeVS（源 cube.vert）
[shader("vertex")]
cubeVSMBVertexOutput cubeVS(cubeVSMBVertexInput v) {
    cubeVSMBVertexOutput output;
    float4 world_pos = mul(float4(v.inPosition, 1.0), cubeVSpc.world);
    output.position = mul(world_pos, cubeVSpc.view_proj);
    output.vNormal = mul(v.inNormal, MBMat3From(cubeVSpc.world));
    output.vColor = v.inColor.rgb;
    output.vUv = v.inUv;
    return output;
}

struct cubeFSMBFragmentInput {
    [[vk::location(0)]] float3 vColor;
    [[vk::location(1)]] float3 vNormal;
    [[vk::location(2)]] float2 vUv;
};

struct cubeFSMBFragmentOutput {
    [[vk::location(0)]] float4 outColor : SV_Target0;
};

// ---- 入口：GLSL 的 main() → Slang 的 [shader("fragment")] cubeFS（源 cube.frag）
[shader("fragment")]
cubeFSMBFragmentOutput cubeFS(cubeFSMBFragmentInput input) {
    cubeFSMBFragmentOutput output;
    float3 kLightDir = normalize(float3(0.45, 0.80, 0.40));
    float ndotl = max(dot(normalize(input.vNormal), kLightDir), 0.0);
    float diffuse = ndotl * 0.75 + 0.25;
    output.outColor = float4(input.vColor * diffuse, 1.0);
    return output;
}

struct pixelRegressionVSMBVertexInput {
    [[vk::location(0)]] float2 inNdc;
};

struct pixelRegressionVSMBVertexOutput {
    float4 position : SV_Position;
};

// ---- 入口：GLSL 的 main() → Slang 的 [shader("vertex")] pixelRegressionVS（源 pixel_regression.vert）
[shader("vertex")]
pixelRegressionVSMBVertexOutput pixelRegressionVS(pixelRegressionVSMBVertexInput v) {
    pixelRegressionVSMBVertexOutput output;
    output.position = float4(v.inNdc, 0.0, 1.0);
    return output;
}

struct pixelRegressionFSMBFragmentOutput {
    [[vk::location(0)]] float4 outColor : SV_Target0;
};

// ---- 入口：GLSL 的 main() → Slang 的 [shader("fragment")] pixelRegressionFS（源 pixel_regression.frag）
[shader("fragment")]
pixelRegressionFSMBFragmentOutput pixelRegressionFS() {
    pixelRegressionFSMBFragmentOutput output;
    output.outColor = float4(1.0, 0.0, 0.0, 1.0);
    return output;
}

struct solidVSMBVertexInput {
    [[vk::location(0)]] float3 inPosition;
    [[vk::location(1)]] float4 inColor;
};

struct solidVSMBVertexOutput {
    float4 position : SV_Position;
    [[vk::location(0)]] float4 vColor;
};

struct solidVSPushConstants {
    float4x4 view_proj;
};
[[vk::binding(0, 0)]] ConstantBuffer<solidVSPushConstants> solidVSpc;

// ---- 入口：GLSL 的 main() → Slang 的 [shader("vertex")] solidVS（源 solid.vert）
[shader("vertex")]
solidVSMBVertexOutput solidVS(solidVSMBVertexInput v) {
    solidVSMBVertexOutput output;
    output.vColor = v.inColor;
    output.position = mul(float4(v.inPosition, 1.0), solidVSpc.view_proj);
    return output;
}

struct solidFSMBFragmentInput {
    [[vk::location(0)]] float4 vColor;
};

struct solidFSMBFragmentOutput {
    [[vk::location(0)]] float4 outColor : SV_Target0;
};

// ---- 入口：GLSL 的 main() → Slang 的 [shader("fragment")] solidFS（源 solid.frag）
[shader("fragment")]
solidFSMBFragmentOutput solidFS(solidFSMBFragmentInput input) {
    solidFSMBFragmentOutput output;
    output.outColor = input.vColor;
    return output;
}
