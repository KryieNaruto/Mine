// 由 MagicBlocks/tools/mb_glsl2slang 自动生成，请勿手改。
//
// 顶点流类型的唯一来源。scene.slang 与 pbr.slang 都 #include 本文件，
// 保证同一个 Model 的顶点数据在两条管线里 stride 逐字节一致。
//
// 注意：这里的 [[vk::location]] 是**唯一权威**，引擎那边的 CPU 结构体
// 必须与之一一对应（见 magicblocks_shader_reflection.h 的 CPU 结构体映射）。

// 逐顶点流（binding 0，stride 48）。
// CPU 侧对应 MeshVertex：position(12) + normal(12) + color(4, R8G8B8A8_UNORM) + uv(8)。
// color 在 CPU 是 4 字节打包格式，这里声明 float4 是为了让 shader 用起来自然，
// 真正的存储宽度由反射表里的 format/bytes 决定（StreamContract 提供）。
struct MeshVert {
    [[vk::location(0)]] float3 inPosition;
    [[vk::location(1)]] float3 inNormal;
    [[vk::location(2)]] float4 inColor;
    [[vk::location(3)]] float2 inUv;
};

// 逐实例流（binding 1，stride 112，instance step）。
// scene 与 pbr 都必须声明它，即使某个入口暂时不读材质 —— 顶点流契约要一致。
struct InstAttr {
    [[vk::location(4)]] float4 inModel0;
    [[vk::location(5)]] float4 inModel1;
    [[vk::location(6)]] float4 inModel2;
    [[vk::location(7)]] float4 inModel3;
    [[vk::location(8)]] float4 inBaseColor;
    [[vk::location(9)]] float4 inMaterial;
    [[vk::location(10)]] float4 inMaterial2;
};
