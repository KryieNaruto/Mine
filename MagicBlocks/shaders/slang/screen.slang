// 由 MagicBlocks/tools/mb_glsl2slang 自动生成，请勿手改。
//
// 模块：screen.slang
// 渲染风格：屏幕空间程序化几何（零顶点输入，几何由索引推导）
//
// 一个 .slang = 一条渲染风格管线：本文件里同时包含该管线的 VS 与 FS 入口点，
// 用 [shader("vertex")] / [shader("fragment")] 区分。这样 VS 输出与 FS 输入
// 的 Varying 契约在同一编译单元内，编译器能直接查匹配。
//
// 转换规则见 tools/mb_glsl2slang.cpp 的文件头（规则 M / A / S / B / P / E / G / I / L / V）。
// **只做语法翻译，不改算式**：矩阵乘法按规则 M 映射成 mul()（两个操作数对调，
// 因为 slangc 的 mul 把第一个实参当右操作数 —— 实测见 EmitMul 注释），内建函数只改名不换参。


struct fullscreenVSMBVertexInput {
    [[vk::location(0)]] uint gl_VertexIndex;
    [[vk::location(1)]] uint gl_InstanceIndex;
};

struct fullscreenVSMBVertexOutput {
    float4 position : SV_Position;
    [[vk::location(0)]] float3 vColor;
    [[vk::location(1)]] float2 vUv;
    [[vk::location(2)]] nointerpolation uint vInstance;
};

static float2 fullscreenVSkCorners[6] = { float2(-1.0, -1.0), float2(1.0, -1.0), float2(1.0, 1.0), float2(-1.0, -1.0), float2(1.0, 1.0), float2(-1.0, 1.0) };

// ---- 入口：GLSL 的 main() → Slang 的 [shader("vertex")] fullscreenVS（源 fullscreen.vert）
[shader("vertex")]
fullscreenVSMBVertexOutput fullscreenVS(fullscreenVSMBVertexInput v) {
    fullscreenVSMBVertexOutput output;
    uint inst = v.gl_InstanceIndex;
    uint kCols = 4u;
    uint cx = inst % kCols;
    uint cy = inst / kCols;
    float2 cell = float2(1.0 / float(kCols), 1.0 / float(kCols));
    // 【t52 §10-①】Vulkan NDC +y 向下（与像素坐标同向），cy=0 直接放在 -y 端。
    float2 center = float2((float(cx) + 0.5) * cell.x, (float(cy) + 0.5) * cell.y) * 2.0 - 1.0;
    float2 half_extent = cell * 0.42;
    float2 corner = fullscreenVSkCorners[v.gl_VertexIndex];
    float2 pos = center + corner * half_extent;
    output.position = float4(pos, 0.0, 1.0);
    if (inst == 0u)     {
        output.vColor = float3(1.0, 0.0, 0.0);
    }
    else     {
        float t = float(inst) / 15.0;
        output.vColor = float3(0.15 + 0.8 * t, 0.25 + 0.6 * (1.0 - t), 0.35 + 0.5 * float(cx) / 3.0);
    }
    output.vUv = corner * 0.5 + 0.5;
    output.vInstance = inst;
    return output;
}

struct fullscreenFSMBFragmentInput {
    [[vk::location(0)]] float3 vColor;
    [[vk::location(1)]] float2 vUv;
    [[vk::location(2)]] nointerpolation uint vInstance;
};

struct fullscreenFSMBFragmentOutput {
    [[vk::location(0)]] float4 outColor : SV_Target0;
};

// ---- 入口：GLSL 的 main() → Slang 的 [shader("fragment")] fullscreenFS（源 fullscreen.frag）
[shader("fragment")]
fullscreenFSMBFragmentOutput fullscreenFS(fullscreenFSMBFragmentInput input) {
    fullscreenFSMBFragmentOutput output;
    if (input.vInstance == 0u)     {
        output.outColor = float4(1.0, 0.0, 0.0, 1.0);
        return output;
    }
    float3 c = input.vColor * (0.85 + 0.15 * input.vUv.y);
    output.outColor = float4(c, 1.0);
    return output;
}

struct l2SceneVSMBVertexInput {
    [[vk::location(0)]] uint gl_VertexIndex;
    [[vk::location(1)]] uint gl_InstanceIndex;
};

struct l2SceneVSMBVertexOutput {
    float4 position : SV_Position;
    [[vk::location(0)]] float3 vColor;
    [[vk::location(1)]] float2 vUv;
    [[vk::location(2)]] nointerpolation uint vInstance;
};

static float2 l2SceneVSkCorners[6] = { float2(-1.0, -1.0), float2(1.0, -1.0), float2(1.0, 1.0), float2(-1.0, -1.0), float2(1.0, 1.0), float2(-1.0, 1.0) };

// ---- 入口：GLSL 的 main() → Slang 的 [shader("vertex")] l2SceneVS（源 l2_scene.vert）
[shader("vertex")]
l2SceneVSMBVertexOutput l2SceneVS(l2SceneVSMBVertexInput v) {
    l2SceneVSMBVertexOutput output;
    uint inst = v.gl_InstanceIndex;
    uint kCols = 4u;
    uint cx = inst % kCols;
    uint cy = inst / kCols;
    float2 cell = float2(1.0 / float(kCols), 1.0 / float(kCols));
    // 【t52 §10-①】Vulkan NDC +y 向下（与像素坐标同向），cy=0 直接放在 -y 端。
    float2 center = float2((float(cx) + 0.5) * cell.x, (float(cy) + 0.5) * cell.y) * 2.0 - 1.0;
    float2 half_extent = cell * 0.42;
    float2 corner = l2SceneVSkCorners[v.gl_VertexIndex];
    float2 pos = center + corner * half_extent;
    output.position = float4(pos, 0.0, 1.0);
    if (inst == 0u)     {
        output.vColor = float3(0.0, 1.0, 0.0);
    }
    else     {
        float t = float(inst) / 15.0;
        output.vColor = float3(0.10 + 0.85 * t, 0.20 + 0.70 * (1.0 - t), 0.45 + 0.45 * float(cy) / 3.0);
    }
    output.vUv = corner * 0.5 + 0.5;
    output.vInstance = inst;
    return output;
}

struct l2SceneFSMBFragmentInput {
    [[vk::location(0)]] float3 vColor;
    [[vk::location(1)]] float2 vUv;
    [[vk::location(2)]] nointerpolation uint vInstance;
};

struct l2SceneFSMBFragmentOutput {
    [[vk::location(0)]] float4 outColor : SV_Target0;
};

// ---- 入口：GLSL 的 main() → Slang 的 [shader("fragment")] l2SceneFS（源 l2_scene.frag）
[shader("fragment")]
l2SceneFSMBFragmentOutput l2SceneFS(l2SceneFSMBFragmentInput input) {
    l2SceneFSMBFragmentOutput output;
    if (input.vInstance == 0u)     {
        output.outColor = float4(0.0, 1.0, 0.0, 1.0);
        return output;
    }
    float3 c = input.vColor * (0.85 + 0.15 * input.vUv.y);
    output.outColor = float4(c, 1.0);
    return output;
}
