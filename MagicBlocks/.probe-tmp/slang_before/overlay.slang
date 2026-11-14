// 由 MagicBlocks/tools/mb_glsl2slang 自动生成，请勿手改。
//
// 模块：overlay.slang
// 渲染风格：2D 覆盖层：UI / 图形 / 笔迹（像素坐标 + 立即模式）
//
// 一个 .slang = 一条渲染风格管线：本文件里同时包含该管线的 VS 与 FS 入口点，
// 用 [shader("vertex")] / [shader("fragment")] 区分。这样 VS 输出与 FS 输入
// 的 Varying 契约在同一编译单元内，编译器能直接查匹配。
//
// 转换规则见 tools/mb_glsl2slang.cpp 的文件头（规则 M / A / S / B / P / E / G / I / L / V）。
// **只做语法翻译，不改算式**：矩阵乘序按规则 M 交换参数，内建函数只改名不换参。


struct uiOverlayVSMBVertexInput {
    [[vk::location(0)]] uint gl_VertexIndex;
    [[vk::location(1)]] uint gl_InstanceIndex;
};

struct uiOverlayVSMBVertexOutput {
    float4 position : SV_Position;
    [[vk::location(0)]] float4 vColor;
};

struct uiOverlayVSUiPush {
    float2 viewport;
};
[[vk::push_constant]] ConstantBuffer<uiOverlayVSUiPush> uiOverlayVSpc;

// GLSL: layout(std430, binding=0) readonly buffer { vec4 kInstances[]; }
//
// ⚠️ 必须是 **只读** StructuredBuffer，不能写 RWStructuredBuffer。
// 迁移时这里一度写成 RW，结果顶点着色器"使用可写 storage buffer"，
// 触发 VUID-vkCreateGraphicsPipelines-... vertexPipelineStoresAndAtomics
// 未开启的校验错误 —— 一旦开启该 feature，又会把顶点阶段的可写 storage 能力
// 变成整机要求（不是所有移动 GPU 都保证）。而这份 shader 从头到尾只读它，
// 只读声明才是如实的。
[[vk::binding(0, 0)]] StructuredBuffer<float4> uiOverlayVSkInstances;

static float2 uiOverlayVSkCorners[4] = { float2(0.0, 0.0), float2(1.0, 0.0), float2(0.0, 1.0), float2(1.0, 1.0) };

// ---- 入口：GLSL 的 main() → Slang 的 [shader("vertex")] uiOverlayVS（源 ui_overlay.vert）
[shader("vertex")]
uiOverlayVSMBVertexOutput uiOverlayVS(uiOverlayVSMBVertexInput v) {
    uiOverlayVSMBVertexOutput output;
    uint base = uint(v.gl_InstanceIndex) * 2u;
    float4 rect = uiOverlayVSkInstances[base];
    float4 color = uiOverlayVSkInstances[base + 1u];
    float2 c = uiOverlayVSkCorners[v.gl_VertexIndex];
    float2 px = lerp(rect.xy, rect.zw, c);
    float2 ndc = float2(px.x / uiOverlayVSpc.viewport.x * 2.0 - 1.0, 1.0 - px.y / uiOverlayVSpc.viewport.y * 2.0);
    output.position = float4(ndc, 0.0, 1.0);
    output.vColor = color;
    return output;
}

struct uiOverlayFSMBFragmentInput {
    [[vk::location(0)]] float4 vColor;
};

struct uiOverlayFSMBFragmentOutput {
    [[vk::location(0)]] float4 outColor : SV_Target0;
};

// ---- 入口：GLSL 的 main() → Slang 的 [shader("fragment")] uiOverlayFS（源 ui_overlay.frag）
[shader("fragment")]
uiOverlayFSMBFragmentOutput uiOverlayFS(uiOverlayFSMBFragmentInput input) {
    uiOverlayFSMBFragmentOutput output;
    output.outColor = input.vColor;
    return output;
}

struct overlay2dVSMBVertexInput {
    [[vk::location(0)]] float2 inPosition;
    [[vk::location(1)]] float4 inColor;
};

struct overlay2dVSMBVertexOutput {
    float4 position : SV_Position;
    [[vk::location(0)]] float4 vColor;
};

struct overlay2dVSOverlayPush {
    float2 viewport_size;
};
[[vk::push_constant]] ConstantBuffer<overlay2dVSOverlayPush> overlay2dVSpc;

// ---- 入口：GLSL 的 main() → Slang 的 [shader("vertex")] overlay2dVS（源 overlay2d.vert）
[shader("vertex")]
overlay2dVSMBVertexOutput overlay2dVS(overlay2dVSMBVertexInput v) {
    overlay2dVSMBVertexOutput output;
    float2 ndc = float2(v.inPosition.x / overlay2dVSpc.viewport_size.x * 2.0 - 1.0, 1.0 - v.inPosition.y / overlay2dVSpc.viewport_size.y * 2.0);
    output.vColor = v.inColor;
    output.position = float4(ndc, 0.0, 1.0);
    return output;
}

struct overlay2dFSMBFragmentInput {
    [[vk::location(0)]] float4 vColor;
};

struct overlay2dFSMBFragmentOutput {
    [[vk::location(0)]] float4 outColor : SV_Target0;
};

// ---- 入口：GLSL 的 main() → Slang 的 [shader("fragment")] overlay2dFS（源 overlay2d.frag）
[shader("fragment")]
overlay2dFSMBFragmentOutput overlay2dFS(overlay2dFSMBFragmentInput input) {
    overlay2dFSMBFragmentOutput output;
    output.outColor = float4(input.vColor.rgb * input.vColor.a, input.vColor.a);
    return output;
}

struct strokeRibbonVSMBVertexInput {
    [[vk::location(0)]] float2 inPosition;
    [[vk::location(1)]] float4 inColor;
};

struct strokeRibbonVSMBVertexOutput {
    float4 position : SV_Position;
    [[vk::location(0)]] float4 vColor;
};

struct strokeRibbonVSPushConstants {
    float2 viewport_size;
    float2 pad;
};
[[vk::push_constant]] ConstantBuffer<strokeRibbonVSPushConstants> strokeRibbonVSpc;

// ---- 入口：GLSL 的 main() → Slang 的 [shader("vertex")] strokeRibbonVS（源 stroke_ribbon.vert）
[shader("vertex")]
strokeRibbonVSMBVertexOutput strokeRibbonVS(strokeRibbonVSMBVertexInput v) {
    strokeRibbonVSMBVertexOutput output;
    float2 ndc = float2(v.inPosition.x / strokeRibbonVSpc.viewport_size.x * 2.0 - 1.0, 1.0 - v.inPosition.y / strokeRibbonVSpc.viewport_size.y * 2.0);
    output.position = float4(ndc, 0.0, 1.0);
    output.vColor = v.inColor;
    return output;
}

struct strokeRibbonFSMBFragmentInput {
    [[vk::location(0)]] float4 vColor;
};

struct strokeRibbonFSMBFragmentOutput {
    [[vk::location(0)]] float4 outColor : SV_Target0;
};

// ---- 入口：GLSL 的 main() → Slang 的 [shader("fragment")] strokeRibbonFS（源 stroke_ribbon.frag）
[shader("fragment")]
strokeRibbonFSMBFragmentOutput strokeRibbonFS(strokeRibbonFSMBFragmentInput input) {
    strokeRibbonFSMBFragmentOutput output;
    output.outColor = input.vColor;
    return output;
}
