// 由 MagicBlocks/tools/mb_glsl2slang 自动生成，请勿手改。
//
// 模块：scene.slang
// 渲染风格：L3 实例化 3D 图元（48B 顶点流 + 112B 实例流）
//
// 一个 .slang = 一条渲染风格管线：本文件里同时包含该管线的 VS 与 FS 入口点，
// 用 [shader("vertex")] / [shader("fragment")] 区分。这样 VS 输出与 FS 输入
// 的 Varying 契约在同一编译单元内，编译器能直接查匹配。
//
// 转换规则见 tools/mb_glsl2slang.cpp 的文件头（规则 M / A / S / B / P / E / G / I / L / V）。
// **只做语法翻译，不改算式**：矩阵乘法按规则 M 映射成 mul()（两个操作数对调，
// 因为 slangc 的 mul 把第一个实参当右操作数 —— 实测见 EmitMul 注释），内建函数只改名不换参。

#include "common/types.slang"

// GLSL 的 matN(M) 是"取左上 N×N 子矩阵"；Slang 里不能直接构造，
// 这里逐列取前 N 个分量 —— 与 GLSL 的定义逐位一致。
float3x3 MBMat3From(float4x4 m) {
    return float3x3(m[0].xyz, m[1].xyz, m[2].xyz);
}


struct l3SceneVSMBVertexStream {
    [[vk::location(0)]] float3 inPosition;
    [[vk::location(1)]] float3 inNormal;
    [[vk::location(2)]] float4 inColor;
    [[vk::location(3)]] float2 inUv;
};

struct l3SceneVSMBInstanceStream {
    [[vk::location(4)]] float4 inModel0;
    [[vk::location(5)]] float4 inModel1;
    [[vk::location(6)]] float4 inModel2;
    [[vk::location(7)]] float4 inModel3;
    [[vk::location(8)]] float4 inBaseColor;
    [[vk::location(9)]] float4 inMaterial;
    [[vk::location(10)]] float4 inMaterial2;
};

struct l3SceneVSMBVertexOutput {
    float4 position : SV_Position;
    [[vk::location(0)]] float3 vNormal;
    [[vk::location(1)]] float3 vWorldPos;
    [[vk::location(2)]] float4 vColor;
    [[vk::location(3)]] float2 vUv;
    [[vk::location(4)]] nointerpolation float vRoughness;
    [[vk::location(5)]] nointerpolation float vMetallic;
    [[vk::location(6)]] float3 vEmissive;
};

struct l3SceneVSPushConstants {
    float4x4 view_proj;
    float4x4 normal_matrix;
};
[[vk::binding(0, 0)]] ConstantBuffer<l3SceneVSPushConstants> l3SceneVSpc;

// ---- 入口：GLSL 的 main() → Slang 的 [shader("vertex")] l3SceneVS（源 l3_scene.vert）
[shader("vertex")]
l3SceneVSMBVertexOutput l3SceneVS(l3SceneVSMBVertexStream v, l3SceneVSMBInstanceStream i) {
    l3SceneVSMBVertexOutput output;
    float4x4 model = float4x4(i.inModel0, i.inModel1, i.inModel2, i.inModel3);
    float4 world = mul(float4(v.inPosition, 1.0), model);
    output.vWorldPos = world.xyz;
    output.vNormal = mul(v.inNormal, MBMat3From(l3SceneVSpc.normal_matrix));
    output.vColor = v.inColor * i.inBaseColor;
    output.vUv = v.inUv;
    output.vRoughness = i.inMaterial.w;
    output.vMetallic = i.inMaterial2.x;
    output.vEmissive = i.inMaterial.xyz;
    output.position = mul(world, l3SceneVSpc.view_proj);
    return output;
}

struct l3SceneFSMBFragmentInput {
    [[vk::location(0)]] float3 vNormal;
    [[vk::location(1)]] float3 vWorldPos;
    [[vk::location(2)]] float4 vColor;
    [[vk::location(3)]] float2 vUv;
    [[vk::location(4)]] nointerpolation float vRoughness;
    [[vk::location(5)]] nointerpolation float vMetallic;
    [[vk::location(6)]] float3 vEmissive;
};

struct l3SceneFSMBFragmentOutput {
    [[vk::location(0)]] float4 outColor : SV_Target0;
};

static float3 l3SceneFSkLightDir = normalize(float3(0.45, 0.85, 0.30));
static float3 l3SceneFSkFillDir = normalize(float3(-0.60, -0.25, -0.50));

// ---- 入口：GLSL 的 main() → Slang 的 [shader("fragment")] l3SceneFS（源 l3_scene.frag）
[shader("fragment")]
l3SceneFSMBFragmentOutput l3SceneFS(l3SceneFSMBFragmentInput input) {
    l3SceneFSMBFragmentOutput output;
    float3 n = normalize(input.vNormal);
    float ndl = dot(n, l3SceneFSkLightDir);
    float diffuse = ndl * 0.5 + 0.5;
    diffuse = diffuse * 0.85 + 0.15;
    float fill = max(dot(n, l3SceneFSkFillDir), 0.0) * 0.25;
    float3 half_dir = normalize(l3SceneFSkLightDir + float3(0.0, 0.0, 1.0));
    float spec_power = lerp(96.0, 4.0, clamp(input.vRoughness, 0.0, 1.0));
    float spec = pow(max(dot(n, half_dir), 0.0), spec_power);
    spec *= lerp(0.45, 0.05, clamp(input.vRoughness, 0.0, 1.0));
    float3 base = input.vColor.rgb;
    float3 diffuse_color = base * (1.0 - clamp(input.vMetallic, 0.0, 1.0) * 0.7);
    float3 spec_color = lerp(float3(1.0), base, clamp(input.vMetallic, 0.0, 1.0));
    float3 lit = diffuse_color * (diffuse + fill) + spec_color * spec + input.vEmissive;
    output.outColor = float4(lit * input.vColor.a, input.vColor.a);
    return output;
}

struct l3SceneTexturedVSMBVertexStream {
    [[vk::location(0)]] float3 inPosition;
    [[vk::location(1)]] float3 inNormal;
    [[vk::location(2)]] float4 inColor;
    [[vk::location(3)]] float2 inUv;
};

struct l3SceneTexturedVSMBInstanceStream {
    [[vk::location(4)]] float4 inModel0;
    [[vk::location(5)]] float4 inModel1;
    [[vk::location(6)]] float4 inModel2;
    [[vk::location(7)]] float4 inModel3;
    [[vk::location(8)]] float4 inBaseColor;
    [[vk::location(9)]] float4 inMaterial;
    [[vk::location(10)]] float4 inMaterial2;
};

struct l3SceneTexturedVSMBVertexOutput {
    float4 position : SV_Position;
    [[vk::location(0)]] float3 vNormal;
    [[vk::location(1)]] float3 vWorldPos;
    [[vk::location(2)]] float4 vColor;
    [[vk::location(3)]] float2 vUv;
    [[vk::location(4)]] nointerpolation float vRoughness;
    [[vk::location(5)]] nointerpolation float vMetallic;
    [[vk::location(6)]] float3 vEmissive;
};

struct l3SceneTexturedVSPushConstants {
    float4x4 view_proj;
    float4x4 normal_matrix;
};
[[vk::binding(1, 0)]] ConstantBuffer<l3SceneTexturedVSPushConstants> l3SceneTexturedVSpc;

[[vk::binding(0, 0)]] Sampler2D l3SceneTexturedVSuStampTex;

// ---- 入口：GLSL 的 main() → Slang 的 [shader("vertex")] l3SceneTexturedVS（源 l3_scene_textured.vert）
[shader("vertex")]
l3SceneTexturedVSMBVertexOutput l3SceneTexturedVS(l3SceneTexturedVSMBVertexStream v, l3SceneTexturedVSMBInstanceStream i) {
    l3SceneTexturedVSMBVertexOutput output;
    float4x4 model = float4x4(i.inModel0, i.inModel1, i.inModel2, i.inModel3);
    float relief = l3SceneTexturedVSuStampTex.SampleLevel(v.inUv, 0.0).g * max(i.inMaterial2.y, 0.0);
    float3 up = model[2].xyz;
    float up_len = length(up);
    float3 relief_dir = up_len > 1e-6 ? up / up_len : float3(0.0, 0.0, 1.0);
    float4 world = mul(float4(v.inPosition, 1.0), model);
    world.xyz += relief_dir * relief;
    output.vWorldPos = world.xyz;
    output.vNormal = mul(v.inNormal, MBMat3From(l3SceneTexturedVSpc.normal_matrix));
    output.vColor = v.inColor * i.inBaseColor;
    output.vUv = v.inUv;
    output.vRoughness = i.inMaterial.w;
    output.vMetallic = i.inMaterial2.x;
    output.vEmissive = i.inMaterial.xyz;
    output.position = mul(world, l3SceneTexturedVSpc.view_proj);
    return output;
}

struct l3SceneTexturedFSMBFragmentInput {
    [[vk::location(0)]] float3 vNormal;
    [[vk::location(1)]] float3 vWorldPos;
    [[vk::location(2)]] float4 vColor;
    [[vk::location(3)]] float2 vUv;
    [[vk::location(4)]] nointerpolation float vRoughness;
    [[vk::location(5)]] nointerpolation float vMetallic;
    [[vk::location(6)]] float3 vEmissive;
};

struct l3SceneTexturedFSMBFragmentOutput {
    [[vk::location(0)]] float4 outColor : SV_Target0;
};

[[vk::binding(0, 0)]] Sampler2D l3SceneTexturedFSuStampTex;

static float3 l3SceneTexturedFSkLightDir = normalize(float3(0.45, 0.85, 0.30));
static float3 l3SceneTexturedFSkFillDir = normalize(float3(-0.60, -0.25, -0.50));

// ---- 入口：GLSL 的 main() → Slang 的 [shader("fragment")] l3SceneTexturedFS（源 l3_scene_textured.frag）
[shader("fragment")]
l3SceneTexturedFSMBFragmentOutput l3SceneTexturedFS(l3SceneTexturedFSMBFragmentInput input) {
    l3SceneTexturedFSMBFragmentOutput output;
    float3 n = normalize(input.vNormal);
    float ndl = dot(n, l3SceneTexturedFSkLightDir);
    float diffuse = ndl * 0.5 + 0.5;
    diffuse = diffuse * 0.85 + 0.15;
    float fill = max(dot(n, l3SceneTexturedFSkFillDir), 0.0) * 0.25;
    float3 half_dir = normalize(l3SceneTexturedFSkLightDir + float3(0.0, 0.0, 1.0));
    float spec_power = lerp(96.0, 4.0, clamp(input.vRoughness, 0.0, 1.0));
    float spec = pow(max(dot(n, half_dir), 0.0), spec_power);
    spec *= lerp(0.45, 0.05, clamp(input.vRoughness, 0.0, 1.0));
    float stampR = l3SceneTexturedFSuStampTex.Sample(input.vUv).r;
    float3 base = input.vColor.rgb * float3(stampR);
    float3 diffuse_color = base * (1.0 - clamp(input.vMetallic, 0.0, 1.0) * 0.7);
    float3 spec_color = lerp(float3(1.0), base, clamp(input.vMetallic, 0.0, 1.0));
    float3 lit = diffuse_color * (diffuse + fill) + spec_color * spec + input.vEmissive;
    output.outColor = float4(lit * input.vColor.a, input.vColor.a);
    return output;
}
