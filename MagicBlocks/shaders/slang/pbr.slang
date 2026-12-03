// 由 MagicBlocks/tools/mb_glsl2slang 自动生成，请勿手改。
//
// 模块：pbr.slang
// 渲染风格：移动端 PBR（与 scene 共用 MeshVert/InstAttr 契约）
//
// 一个 .slang = 一条渲染风格管线：本文件里同时包含该管线的 VS 与 FS 入口点，
// 用 [shader("vertex")] / [shader("fragment")] 区分。这样 VS 输出与 FS 输入
// 的 Varying 契约在同一编译单元内，编译器能直接查匹配。
//
// 转换规则见 tools/mb_glsl2slang.cpp 的文件头（规则 M / A / S / B / P / E / G / I / L / V）。
// **只做语法翻译，不改算式**：矩阵乘法按规则 M 映射成 mul()（两个操作数对调，
// 因为 slangc 的 mul 把第一个实参当右操作数 —— 实测见 EmitMul 注释），内建函数只改名不换参。

#include "common/types.slang"


struct pbrSceneVSMBVertexStream {
    [[vk::location(0)]] float3 inPosition;
    [[vk::location(1)]] float3 inNormal;
    [[vk::location(2)]] float4 inColor;
    [[vk::location(3)]] float2 inUv;
};

struct pbrSceneVSMBInstanceStream {
    [[vk::location(4)]] float4 inModel0;
    [[vk::location(5)]] float4 inModel1;
    [[vk::location(6)]] float4 inModel2;
    [[vk::location(7)]] float4 inModel3;
    [[vk::location(8)]] float4 inBaseColor;
    [[vk::location(9)]] float4 inMaterial;
    [[vk::location(10)]] float4 inMaterial2;
};

struct pbrSceneVSMBVertexOutput {
    float4 position : SV_Position;
    [[vk::location(0)]] float3 vNormal;
    [[vk::location(1)]] float3 vWorldPos;
    [[vk::location(2)]] float4 vColor;
    [[vk::location(3)]] float2 vUv;
    [[vk::location(4)]] nointerpolation float vRoughness;
    [[vk::location(5)]] nointerpolation float vMetallic;
    [[vk::location(6)]] float3 vEmissive;
    [[vk::location(7)]] float3 vTangent;
    [[vk::location(8)]] float3 vBitangent;
    [[vk::location(9)]] nointerpolation float4 vBaseColor;
    // t52-D2：清漆层强度。**新增一条 varying 而不是复用现有 location**：
    // location 4/5 已经是 roughness/metallic 的 nointerpolation 标量，
    // 语义完全不同，塞进去会让"谁是谁"重新变成猜的。
    [[vk::location(10)]] nointerpolation float vClearcoat;
};

struct pbrSceneVSPushConstants {
    float4x4 view_proj;
    float4 viewport;
    float4 misc;
    float4 lighting;
};
[[vk::binding(0, 0)]] ConstantBuffer<pbrSceneVSPushConstants> pbrSceneVSpc;

// GLSL 的 mat3(M) 是"取左上 3×3 子矩阵"；Slang 里不能直接构造，
// 这里逐列取前 3 个分量 —— 与 GLSL 的定义逐位一致。
float3x3 MBMat3From(float4x4 m) {
    return float3x3(m[0].xyz, m[1].xyz, m[2].xyz);
}

float3 orthonormal_tangent(float3 n) {
    float3 a = abs(n);
    float3 helper;
    if (a.x <= a.y && a.x <= a.z)     {
        helper = float3(1.0, 0.0, 0.0);
    }
    else 
        if (a.y <= a.z)         {
            helper = float3(0.0, 1.0, 0.0);
        }
        else         {
            helper = float3(0.0, 0.0, 1.0);
        }
    float3 t = cross(helper, n);
    float len = length(t);
    if (len < 1e-5)     {
        return float3(1.0, 0.0, 0.0);
    }
    return t / len;
}

// ---- 入口：GLSL 的 main() → Slang 的 [shader("vertex")] pbrSceneVS（源 pbr_scene.vert）
[shader("vertex")]
pbrSceneVSMBVertexOutput pbrSceneVS(pbrSceneVSMBVertexStream v, pbrSceneVSMBInstanceStream i) {
    pbrSceneVSMBVertexOutput output;
    float4x4 model = float4x4(i.inModel0, i.inModel1, i.inModel2, i.inModel3);
    float4 world = mul(float4(v.inPosition, 1.0), model);
    output.vWorldPos = world.xyz;
    // 手改点(MB24)：法线必须随模型矩阵旋转。转换器从 pbr_scene.vert 重新生成时
    // 必须保留这一行，否则"旋转模型"模式的背光面会重新过曝。
    float3 n = normalize(mul(v.inNormal, MBMat3From(model)));
    if (length(v.inNormal) < 1e-8) 
        n = float3(0.0, 0.0, 1.0);
    output.vNormal = n;
    float3 t = orthonormal_tangent(n);
    output.vTangent = t;
    output.vBitangent = cross(n, t);
    output.vColor = v.inColor * i.inBaseColor;
    output.vBaseColor = i.inBaseColor;
    output.vUv = v.inUv;
    output.vRoughness = i.inMaterial.w;
    output.vMetallic = i.inMaterial2.x;
    output.vEmissive = i.inMaterial.xyz;
    // t52-D2：inMaterial2.w 是材质参数表里的 clearcoat（"清漆层"）。
    //
    // 为什么是 .w 而不是随手挑一个：
    //   · .x 是 metallic（scene.slang 与 pbr.slang 都在读）；
    //   · .y 是 l3SceneTexturedVS 的浮雕强度（`i.inMaterial2.y`）。
    //     CPU 侧现在没有任何地方填它（_pad 无人写），所以它恒为 0；
    //     一旦把 clearcoat 放进去，浮雕会**突然开始生效**，那条管线的像素
    //     就会变 —— 那是把一个"新增参数"偷偷变成"改了一条既有渲染路径"。
    //   · .z 在 scene.slang 的实例流尾部未被读，但它在 CPU 结构体里
    //     对应 _pad[0]，与 .y 同理，占用它等于给未来的浮雕留隐患。
    //   · .w 是 CPU 侧 `_pad[2]` 的最后一个 float，四条 location 里唯一
    //     既没人读、也不在任何"未来要用"注释里提到的位置。
    //
    // 于是 clearcoat 借用真正的死角，stride 保持 112，既有 golden 一个字节都不动。
    output.vClearcoat = i.inMaterial2.w;
    output.position = mul(world, pbrSceneVSpc.view_proj);
    return output;
}

struct pbrSceneFSMBFragmentInput {
    [[vk::location(0)]] float3 vNormal;
    [[vk::location(1)]] float3 vWorldPos;
    [[vk::location(2)]] float4 vColor;
    [[vk::location(3)]] float2 vUv;
    [[vk::location(4)]] nointerpolation float vRoughness;
    [[vk::location(5)]] nointerpolation float vMetallic;
    [[vk::location(6)]] float3 vEmissive;
    [[vk::location(7)]] float3 vTangent;
    [[vk::location(8)]] float3 vBitangent;
    [[vk::location(9)]] nointerpolation float4 vBaseColor;
    [[vk::location(10)]] nointerpolation float vClearcoat;
};

struct pbrSceneFSMBFragmentOutput {
    [[vk::location(0)]] float4 outColor : SV_Target0;
};

struct pbrSceneFSPushConstants {
    float4x4 view_proj;
    float4 viewport;
    float4 misc;
    float4 lighting;
};
[[vk::binding(7, 0)]] ConstantBuffer<pbrSceneFSPushConstants> pbrSceneFSpc;

[[vk::binding(8, 0)]] SamplerCube pbrSceneFSuIrradiance;

[[vk::binding(1, 0)]] SamplerCube pbrSceneFSuPrefiltered0;

[[vk::binding(2, 0)]] SamplerCube pbrSceneFSuPrefiltered1;

[[vk::binding(3, 0)]] SamplerCube pbrSceneFSuPrefiltered2;

[[vk::binding(4, 0)]] SamplerCube pbrSceneFSuPrefiltered3;

[[vk::binding(5, 0)]] SamplerCube pbrSceneFSuPrefiltered4;

[[vk::binding(6, 0)]] Sampler2D pbrSceneFSuBrdfLut;

static float pbrSceneFSkPi = 3.14159265359;
static float pbrSceneFSkDielectricF0 = 0.04;
static float pbrSceneFSkEncodeGamma = 1.0 / 2.2;
static float3 pbrSceneFSkLightDir = normalize(float3(0.45, 0.85, 0.30));
static float3 pbrSceneFSkLightColor = float3(1.0, 0.96, 0.90);

float3 fresnel_schlick(float cos_theta, float3 f0) {
    float f = 1.0 - cos_theta;
    float f2 = f * f;
    float f5 = f2 * f2 * f;
    return f0 + (float3(1.0) - f0) * f5;
}

float distribution_ggx(float3 n, float3 h, float roughness) {
    float a = roughness * roughness;
    float a2 = a * a;
    float ndoth = max(dot(n, h), 0.0);
    float ndoth2 = ndoth * ndoth;
    float denom = ndoth2 * (a2 - 1.0) + 1.0;
    return a2 / max(pbrSceneFSkPi * denom * denom, 1e-7);
}

float geometry_schlick_ggx(float ndotv, float roughness) {
    float r = roughness + 1.0;
    float k = (r * r) / 8.0;
    return ndotv / (ndotv * (1.0 - k) + k);
}

float geometry_smith(float3 n, float3 v, float3 l, float roughness) {
    float ndotv = max(dot(n, v), 0.0);
    float ndotl = max(dot(n, l), 0.0);
    return geometry_schlick_ggx(ndotv, roughness) * geometry_schlick_ggx(ndotl, roughness);
}

float3 env_diffuse(float3 n) {
    return pbrSceneFSuIrradiance.Sample(n).rgb;
}

float3 sample_prefiltered(int level, float3 r) {
    if (level <= 0) return pbrSceneFSuPrefiltered0.SampleLevel(r, 0.0).rgb;
    if (level == 1) return pbrSceneFSuPrefiltered1.SampleLevel(r, 0.0).rgb;
    if (level == 2) return pbrSceneFSuPrefiltered2.SampleLevel(r, 0.0).rgb;
    if (level == 3) return pbrSceneFSuPrefiltered3.SampleLevel(r, 0.0).rgb;
    return pbrSceneFSuPrefiltered4.SampleLevel(r, 0.0).rgb;
}

float3 prefiltered_at(float3 r, float roughness) {
    int levels = 5;
    float select = clamp(roughness, 0.0, 1.0) * float(levels - 1);
    int lo = int(floor(select));
    int hi = min(lo + 1, levels - 1);
    float f = select - float(lo);
    float3 a = sample_prefiltered(lo, r);
    float3 b = sample_prefiltered(hi, r);
    return lerp(a, b, f);
}

float3 env_specular(float3 n, float3 v, float roughness, float3 f0) {
    float3 r = reflect(-v, n);
    float ndotv = max(dot(n, v), 0.0);
    float3 prefiltered = prefiltered_at(r, roughness);
    float2 ab = pbrSceneFSuBrdfLut.SampleLevel(float2(ndotv, roughness), 0.0).rg;
    return prefiltered * (f0 * ab.x + float3(ab.y));
}

float3 albedo_from_vertex_color(float3 material_base) {
    return material_base;
}

// ---- 入口：GLSL 的 main() → Slang 的 [shader("fragment")] pbrSceneFS（源 pbr_scene.frag）
[shader("fragment")]
pbrSceneFSMBFragmentOutput pbrSceneFS(pbrSceneFSMBFragmentInput input) {
    pbrSceneFSMBFragmentOutput output;
    float3 n = normalize(input.vNormal);
    float3 v = normalize(pbrSceneFSpc.misc.xyz - input.vWorldPos);
    float roughness = clamp(input.vRoughness, 0.04, 1.0);
    float metallic = clamp(input.vMetallic, 0.0, 1.0);
    float3 albedo = albedo_from_vertex_color(input.vBaseColor.rgb);
    float3 f0 = lerp(float3(pbrSceneFSkDielectricF0), albedo, metallic);
    float3 diffuse_color = albedo * (1.0 - metallic);
    float3 l = pbrSceneFSkLightDir;
    float3 h = normalize(v + l);
    float ndotl = max(dot(n, l), 0.0);
    float ndotv = max(dot(n, v), 0.0);
    float3 direct = float3(0.0);
    if (ndotl > 0.0)     {
        float d = distribution_ggx(n, h, roughness);
        float g = geometry_smith(n, v, l, roughness);
        float3 f = fresnel_schlick(max(dot(h, v), 0.0), f0);
        float3 spec = (d * g * f) / max(4.0 * ndotv * ndotl, 1e-5);
        float3 kd = float3(1.0) - f;
        direct = (kd * diffuse_color / pbrSceneFSkPi + spec) * pbrSceneFSkLightColor * ndotl * max(pbrSceneFSpc.lighting.y, 0.0);
    }
    float3 ambient = max(pbrSceneFSpc.lighting.x, 0.0) * (env_diffuse(n) * diffuse_color + env_specular(n, v, roughness, f0));
    float3 emissive = input.vEmissive;
    float3 color = direct + ambient + emissive;

    // ---- t52-D2：清漆层（clearcoat）参与着色 ----
    //
    // 这是「材质参数由反射 + CPU 侧人为绑定提供」这条链在 **GPU 侧**的落点。
    // 它必须真的影响输出像素，否则 `clearcoat` 只是一行 CPU 内存里的元数据，
    // 「加一个参数只动表」这句话就成了假的。
    //
    // 物理上清漆层 = 一层低粗糙度的透明介质覆盖在基底上，效果是：
    //   · 掠射角方向反射变强（菲涅尔，这里用 (1-N·V)^3 近似）；
    //   · 掠射角的镜面高光更锐（用固定小粗糙度额外算一次 GGX）。
    // 强度由 clearcoat 线性控制；**clearcoat=0 时严格不改变任何像素**
    // （保证既有 golden 与"不开清漆"的材质一个字节都不变）。
    float clearcoat = clamp(input.vClearcoat, 0.0, 1.0);
    if (clearcoat > 0.0) {
        float ndotv_cc = max(dot(n, v), 0.0);
        float grazing = pow(1.0 - ndotv_cc, 3.0);
        float cc_rough = 0.08;
        float cc_d = distribution_ggx(n, h, cc_rough);
        float cc_g = geometry_smith(n, v, l, cc_rough);
        float cc_spec = (cc_d * cc_g * 0.25) / max(4.0 * ndotv * ndotl, 1e-5);
        float3 coat = float3(cc_spec * ndotl * max(pbrSceneFSpc.lighting.y, 0.0))
                    + float3(grazing) * max(pbrSceneFSpc.lighting.x, 0.0);
        color += coat * clearcoat;
    }

    color *= pbrSceneFSpc.misc.w;
    color = clamp(color, float3(0.0), float3(64.0));
    output.outColor = float4(color * input.vColor.a, input.vColor.a);
    return output;
}
