RWStructuredBuffer<float4> gOut;
cbuffer PC { float4x4 A; }

[shader("compute")]
[numthreads(1,1,1)]
void testMat() {
    float4 v = float4(1, 2, 3, 1);
    float4 r = mul(v, A);
    gOut[0] = r;
}
