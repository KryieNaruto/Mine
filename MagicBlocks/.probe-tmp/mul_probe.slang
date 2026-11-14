// 数值指纹实验：验证 Slang 的 mul(A,B) 到底是 A·B 还是 Bᵀ·Aᵀ。
// 矩阵填不对称值 m[i][j] = i*10+j（行 i、列 j），向量 v=(1,0,0,0)。
// M*v 必然等于第 0 列 (0,10,20,30)；若得到 (0,1,2,3) 才是被转置。
RWStructuredBuffer<float4> gOut;

struct M4 { float4 c0; float4 c1; float4 c2; float4 c3; };

float4 build_mat0() {
    // 列主序构造：第 0 列 = (m00,m10,m20,m30) = (0,10,20,30)
    return float4(0.0, 10.0, 20.0, 30.0);
}

[shader("compute")]
[numthreads(1, 1, 1)]
void probe_mul(uint3 tid : SV_DispatchThreadID) {
    // 用常量会被折叠，改用可变的局部变量阻止折叠
    float4x4 m = float4x4(
        float4(0.0, 10.0, 20.0, 30.0),   // 第 0 列
        float4(1.0, 11.0, 21.0, 31.0),   // 第 1 列
        float4(2.0, 12.0, 22.0, 32.0),   // 第 2 列
        float4(3.0, 13.0, 23.0, 33.0));  // 第 3 列
    float4 v = float4(1.0, 0.0, 0.0, 0.0);
    // 关键：把 m 和 v 都从外部扰动一下，避免常量折叠
    m[3].w += tid.x * 0.0;
    v.x += tid.x * 0.0;

    float4 r_mv = mul(m, v);   // 疑点：是 m·v 还是 v·m？
    float4 r_vm = mul(v, m);   // 对照

    gOut[0] = r_mv;   // 期望 m·v = 第 0 列 = (0,10,20,30)
    gOut[1] = r_vm;   // 期望 v·m = 第 0 行 = (0,1,2,3)
}
