// O2 下对比 mul(A,B) 与 mul(B,A) 是否产出相同 SPIR-V。
// 矩阵与向量都从 constant buffer 取，避免常量折叠。
struct PC { float4x4 mat; float4 vec; };
[[vk::push_constant]] ConstantBuffer<PC> pc;
RWStructuredBuffer<float4> gOut;

[shader("compute")]
[numthreads(1, 1, 1)]
void order_ab(uint3 tid : SV_DispatchThreadID) {   // mul(m, v)
    float4x4 m = pc.mat;
    float4 v = pc.vec;
    gOut[0] = mul(m, v);
}

[shader("compute")]
[numthreads(1, 1, 1)]
void order_ba(uint3 tid : SV_DispatchThreadID) {   // mul(v, m)
    float4x4 m = pc.mat;
    float4 v = pc.vec;
    gOut[0] = mul(v, m);
}
