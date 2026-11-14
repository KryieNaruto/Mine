RWStructuredBuffer<float4> gOut;
struct PC { float4x4 A; float4x4 B; };
[[vk::push_constant]] ConstantBuffer<PC> pc;

[shader("compute")]
[numthreads(1,1,1)]
void t3() {
    float4x4 m = float4x4(float4(1,0,0,0), float4(0,1,0,0), float4(0,0,1,0), float4(5,6,7,1));
    float4 v = float4(1, 2, 3, 1);
    float3 up = m[2].xyz;
    float4 world = mul(v, m);
    float4 r = mul(world, pc.A);
    gOut[0] = r + float4(up, 0);
}
