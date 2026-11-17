// mb_glsl2slang —— MagicBlocks 的 GLSL → Slang 源转换器
//
// ============================================================================
// 为什么需要这个工具（先读这段，不要绕过它手改 shaders/slang/ 下的文件）
// ============================================================================
//
// 本轮迁移的终点是「24 个 shader 入口由 slang 编译，且 slang 反射是顶点布局
// 与描述符绑定的唯一权威」。迁移的**起点**是 24 个已经过像素回归的 GLSL 源
// （shaders/*.vert、*.frag）。
//
// 手抄一遍等于把"逐字节等价"这件最难验证的事交给人工，而 GLSL 与 Slang 的
// 语法差异恰好集中在几处**错了也不报错**的地方：
//
//   1. 矩阵：GLSL `mat4` 的构造顺序与 HLSL/Slang 相反
//        GLSL : mat4(a, b, c, d) → 第 0 列 = a、第 1 列 = b …
//        Slang: mul(float4x4, float4) 按**行向量**约定，float4x4(a,b,c,d) 的
//               第 0 **行** = a
//      直接换写法会让 world 矩阵被转置 —— 编译零错误，几何整个错位。
//
//   2. 矩阵乘法：GLSL `A * B` 是数学意义上的 A·B，在 Slang/HLSL 里是**逐元素**
//      乘法。`mul()` 才是矩阵乘。漏改不会有任何提示。
//
//   3. push constant：GLSL 的 `layout(push_constant) uniform B { … } pc;` 在
//      Slang 里要写成 `struct B {…}; [[vk::push_constant]] ConstantBuffer<B> pc;`。
//
//   4. 顶点输入/输出：GLSL 的多个独立 `layout(location=N) in T name;` 在 Slang
//      里要合并进**一个** struct 参数（或返回值）。SPIR-V 只保留字段的 OpName，
//      所以字段名必须原样保留 —— 反射头里顶点属性的名字就是它。
//
// 因此：**shaders/slang/*.slang 是生成物**，由本工具从 shaders/*.vert|*.frag
// 生成。要改 shader，改 GLSL 源（或改本工具），不要手改生成物 —— 手改会在
// 下一次生成时被静默覆盖。
//
// ============================================================================
// 转换规则（每条都对应上面一处"错了不报错"的坑）
// ============================================================================
//
// 规则 M —— 矩阵契约：**保留 GLSL 的列主序语义**
//
//   基本手法：`matN / vecN / floatN` 这些 GLSL 类型名整体改名成 Slang 的
//   `floatNxN / floatN`，于是 `mat4 m = mat4(c0,c1,c2,c3);` 变成
//   `float4x4 m = float4x4(c0,c1,c2,c3);`。构造顺序一个字都不用改：
//   "第 k 列 == 第 k 个形参"这件事在两边都成立。此时：
//       GLSL 的 m[col]      == Slang 的 m[col]        （取一列，语义相同）
//
//   然后，**矩阵参与的乘法，参数原样保留、不交换**（2026-11-14 修正，此前这里是反的）：
//       GLSL  M * v       →  mul(M, v)    （矩阵×向量，OpMatrixTimesVector）
//       GLSL  A * B       →  mul(A, B)    （矩阵×矩阵，OpMatrixTimesMatrix）
//       GLSL  v * M       →  mul(v, M)    （向量×矩阵，OpVectorTimesMatrix）
//
//   一句话：Slang 的 `mul(A,B) = A·B` 就是文档语义，**没有任何参数对调**。
//   下文"实测依据"一节保留了旧结论与它错在哪，务必连读，别只看结论。
//   而**标量参与的乘法留在 `*` 上**（逐元素缩放，不是线性代数）：
//       GLSL  M * s       →  M * s        （**不能**进 mul）
//       GLSL  s * M       →  s * M
//
//   **这是整个工具最容易写错、也最难发现的一条规则。**
//
//   ⚠ 下面这段是**旧结论，已被推翻**，保留它是因为"错在哪"比"正确结论"更能防止复发。
//   旧结论（slangc 2026.13，`-target spirv`，spirv-dis 逐条核对）：
//       mul(m, x)  →  OpVectorTimesMatrix x m       →  「x·m = mᵀ·x（转置，错）」
//       mul(x, m)  →  OpMatrixTimesVector m x       →  「m·x（正确）」
//   ⇒ 旧规则据此推出「mul 会交换操作数，三支都要交换」，于是三条映射全部写反。
//
//   **错在两处，且第二处让第一处永远无法自查：**
//   ① 把 `mul(m,x)` 的 `OpVectorTimesMatrix x m` 读成"mᵀ·x"。其实它就是 `xᵀ·m`，
//      也就是 `mul(A,B) = A·B` 的标准语义 —— 文档写法，没有对调。
//      一个操作数看反，整张映射表就反过来。
//   ② 旧规则同时声称"Slang 的 mul 按行向量约定工作，且 slangc 会把操作数对调"。
//      这个前提一旦成立，**任何**追踪结果都能被解释成"对调"，所以追踪本身
//      失去了证伪能力 —— 这正是它能活到今天的机制（CONVENTIONS.md §8）。
//
//   正确结论（现在 EmitMul 的实现，且有像素基线做独立佐证）：
//       mul(x, m) == m·x        mul(m, x) == xᵀ·m
//     二者是同一件事的两种写法，合起来就是 `mul(A,B) = A·B`。**不做任何交换。**
//   `v * M` 在 GLSL 里是行向量左乘 `vᵀ·M`；`mul(v, M)` 恰好给出同一个值，
//   所以 `v * M` 也原样映射成 `mul(v, M)`。
//
//   标量为什么必须排除：`M * s` 在 GLSL 里是**逐元素**缩放，`mul` 是线性代数
//   乘法。实测 slangc 对 `mul(A,s)` / `mul(s,A)` / `A*s` / `s*A` 四种写法都
//   接受、都折成 OpVectorTimesScalar —— 正因为"怎么写都对"，靠 slangc 报错
//   守不住这条边界，只能靠这里的类型判据。（`M[col]` 取列得向量，所以
//   `M * M[0]` 仍会正确落进 mul 分支。）
//
//   为什么这个 bug 极其阴险：两种写法都合法、都能编译、都产出合法 SPIR-V、
//   都通过 spirv-val，只是几何整体转置（实例平移落到 w 分量被丢弃，所有格子
//   塌到原点、画面上"柱子全没了"）。**只有像素回归能抓到** ——
//   一旦规则本身写反，像素回归反而会把它锁死成"正确行为"，所以规则 M 的
//   真值源只能是**与转换链无关的数值判据**，不能是这条链自己产的 SPIR-V。
//   **改这里必须同步跑矩阵基线差分**（见下方"规则 M 的 CI 自检"）。
//
//   特例：`mat3(M)` / `mat2(M)` —— GLSL 是"取左上 N×N 子矩阵"（第 k 列的前 N 个
//   分量）。Slang 里不能直接这么构造（分量数对不上），工具生成
//   `MBMat3From(M)` 辅助函数，逐列取 `M[k].xyz`。
//
// 规则 A —— 代数与内建函数
//   名字相同的直接沿用（fract、mod、dFdx、dFdy、smoothstep、clamp、mix、step、
//   normalize、length、distance、dot、cross、reflect、refract、pow、exp、log、
//   sqrt、inversesqrt、abs、min、max、floor、ceil、round、trunc、sign、radians、
//   degrees、sin、cos、tan、atan、asin、acos、tanh）。
//   GLSL 与 Slang 名字不同的，按下表改名（每条都经过实测确认）：
//       mod(x, y)      → x - y * floor(x / y)  只有在 y 为正常量时才等价，
//                        所以本工具**不改** mod，而是保留（Slang 有同名 mod，
//                        语义同 HLSL 的 fmod —— 本项目只对**非负** x 取模，
//                        两者结果相同，见下方"已知等价性依赖"）。
//       mix(a,b,t)     → lerp(a,b,t)
//       fract(x)       → frac(x)
//       inversesqrt(x) → rsqrt(x)
//       dFdx(x)        → ddx(x)
//       dFdy(x)        → ddy(x)
//       atan(y, x)     → atan2(y, x)
//       texture(s,uv)  → s.Sample(uv)           （采样器是 Sampler2D/SamplerCube）
//       textureLod(s,uv,lod) → s.SampleLevel(uv, lod)
//       textureSize(s, l)    → 不支持（本项目没用到，遇到直接报错）
//       gl_VertexIndex / gl_InstanceIndex → 见规则 I（注入为同名顶点属性，**不是** SV_VertexID）
//       gl_Position    → 返回值的 SV_Position 字段
//
// 规则 S —— 系统值
//   gl_Position → 生成返回值 struct 的 `float4 position : SV_Position` 字段，
//   函数体里的 `gl_Position` 改写成 `output.position`。
//   gl_VertexIndex / gl_InstanceIndex **不映射**到 SV_VertexID / SV_InstanceID，
//   改注入为同名顶点属性，理由见规则 I。
//
// 规则 I —— 顶点/实例索引：**禁用** SV_VertexID / SV_InstanceID，改走顶点属性
//   GLSL `gl_VertexIndex` / `gl_InstanceIndex`
//     → 各注入一个 `[[vk::location(N)]] uint gl_VertexIndex;` 顶点属性
//       （N 接在 GLSL 已声明输入的 location 最大值之后递增，顺序固定
//        vertexIndex → instanceIndex）。语义与 GLSL 内建完全一致：
//        首顶点索引 = 实际索引，不减 base。
//   为什么注入的属性名与内建**同名**：函数体里是原样搬过来的算式
//   （`(gl_VertexIndex << 1) & 2`），同名就不需要额外走标识符改名，
//   也就不存在"某个分支漏改"这种失败模式。
//   为什么不用 SV_VertexID / SV_InstanceID（踩坑记录，勿回退）：
//     Slang 对这两个 system value 用 **D3D 语义** —— SV_VertexID 被降级成
//     `VertexIndex − BaseVertex`，SV_InstanceID 降级成 `InstanceIndex − BaseInstance`。
//     只要它真的被用到，SPIR-V 里必然出现
//         OpCapability DrawParameters
//         OpDecorate %x BuiltIn BaseVertex   /   BuiltIn BaseInstance
//     DrawParameters 是 Vulkan 1.1 的 `VkPhysicalDeviceVulkan11Features::
//     shaderDrawParameters`。该能力没启用时驱动行为未定义：实测 SwiftShader
//     打印 `UNSUPPORTED: Unsupported capability 4427` 并整帧不渲染（天空盒全黑）。
//     逐项实验排除过的"看起来能行"的路子（全部无效）：
//       - `-emit-spirv-directly` / `-fvk-use-gl-layout` / `-fvk-use-entrypoint-name`
//       - `-profile spirv_1_3` / `spirv_1_5` / `sm_6_0` / `glsl_450`
//       - `-ignore-capabilities` / `-restrictive-capability-check`（只影响诊断）
//       - `spirv-opt --trim-capabilities` / `-O`（删不掉：它按指令引用统计，不看 BuiltIn 装饰）
//       - 手工删掉 OpCapability：`spirv-val` 报
//         `Operand 3 of Decorate requires one of these capabilities: DrawParameters`
//     反面验证：同样的 SPIR-V 删掉 BaseVertex/BaseInstance 那条依赖后，
//     `spirv-val --target-env vulkan1.1` 通过 —— 说明 DrawParameters 纯粹是那条
//     "减 base" 指令带来的，不是别的语法需要它。
//     ★ 所以规则 I 的目标（不产生 BaseVertex/BaseInstance）没有变，变的只是载体。
//
//   ---- 载体不能是 push constant（真实事故，勿回退）----
//   早期版本把两个索引当作 `uint vertexIndex` / `uint instanceIndex` 追加进
//   push constant 块。**这是错的，而且错得很隐蔽**：
//     push constant 是**逐 draw 一个值**的常量区；gl_VertexIndex 是**逐顶点**数据。
//     一条 draw 里三个顶点读到同一个值 ⇒ 三个顶点算出同一个坐标
//     ⇒ 三角形面积为零 ⇒ 天空整屏只剩清屏色。
//   失败表现：没有编译错误、没有验证层告警，只有像素断言
//   `distinct_colors == 1`。引擎推 0/1/2 任何单值都一样坏 —— 不是"忘了推"，
//   是这个容器根本装不下逐顶点数据。
//   教训：构建期断言只能拦"布局算错"，拦不住"载体装不下"。检查载体语义，
//   不要只检查字段偏移是否越界。
//
//   代价与约定：用到索引的入口会多出一条顶点缓冲，步长 4 字节/属性
//   （R32_UINT，VK_VERTEX_INPUT_RATE_VERTEX / _INSTANCE）。引擎侧须绑定它
//   并在 draw 前不需任何 push —— 见各入口反射出的 vertex_inputs。

//
// 规则 B —— 接口块合并
//   所有 `layout(location=N) in|out T name;` 按出现顺序合并进一个 struct
//   （名字 `MBVertexInput` / `MBVertexOutput` / `MBFragmentInput` /
//   `MBFragmentOutput`），字段名与类型原样保留，`flat` → `nointerpolation`，
//   location 原样带到 `[[vk::location(N)]]`。片段输出字段统一叫 `outColor`
//   （语义 `SV_Target0`），函数体里的 `outColor` 也相应改写成 `output.outColor`。
//
// 规则 P —— push constant
//   `layout(push_constant) uniform NAME { … } inst;`
//     → `struct NAME { … };`
//       `[[vk::push_constant]] ConstantBuffer<NAME> inst;`
//   字段名、类型、顺序原样保留。pbr_scene 的 VS/FS 两边逐字段一致，生成的
//   struct 也逐字段一致。
//
// 规则 E —— uniform / buffer 块（描述符）
//   `layout(set=S, binding=B) uniform sampler2D name;`
//     → `[[vk::binding(B, S)]] Sampler2D name;`
//   `… uniform samplerCube name[N];`     → `[[vk::binding(B,S)]] SamplerCube name[N];`
//   `… uniform sampler2D name;`          → `[[vk::binding(B,S)]] Sampler2D name;`
//   `layout(std430, binding=B) readonly buffer UBO { vec4 x[]; };`
//     → `[[vk::binding(B, 0)]] RWStructuredBuffer<float4> x;`
//   （GLSL 的 SSBO 没有 set，一律 set 0；本项目唯一的 SSBO 是 ui_overlay 的
//    扁平 `vec4 kInstances[]`，映射成 RWStructuredBuffer<float4> 是逐位等价的。）
//
// 规则 G —— 文件级 const：**必须**加 `static`
//   GLSL 顶层 `const vec2 kCorners[6] = {…};`
//     → `static float2 kCorners[6] = {…};`
//   不加 `static` 时 Slang 不把它当变量，而当"隐式全局 shader 参数"
//   （slangc warning[E39019]），并**自动生成**
//       [[vk::binding(0,0)]] uniform GlobalParams_std140 { … kCorners … };
//   让 shader 真去 descriptor set 0 / binding 0 读它。后果是反射里凭空多出
//   一个 GLSL 侧不存在的 descriptor，引擎的 pipeline layout 没声明它，于是
//   vkCreateGraphicsPipelines 报 "uses descriptor [Set 0, Binding 0, variable
//   "globalParams"] but the binding was not declared in pSetLayouts[0]"，
//   vkCmdDraw 再报 "statically uses descriptor set 0 ... not compatible"。
//   实测（slangc 2026.13）：加 `static` 后 SPIR-V 里 0 处 DescriptorSet/Binding
//   装饰，与 GLSL 基线指纹一致。语义无损：GLSL 全局 const 本就是编译期常量。
//
// 其它 GLSL 独占语法（#version/#extension 之外的预处理、`flat in` 之外的插值
// 限定符、不支持的内建函数、向量/矩阵之外的复合类型声明）：
// **一律报错并指出行号**，不静默降级 —— 静默降级在 shader 里等于画面错误。
//
// ============================================================================
// 已知等价性依赖（读代码时请一并确认）
// ============================================================================
//
//   * `%` 与 `/` 对 uint 的语义：GLSL 与 Slang 都是整数除法/取余，且本项目的
//     被除数恒非负（实例索引），负值语义不参与。
//   * `bool ? a : b` 两边都是短路求值，三元运算符原样保留。
//   * 位运算 `<<` `&` 对 uint 的语义一致（sky.vert 的 `(vi << 1) & 2`）。
//   * 显式 `float(x)` / `uint(x)` 标量转换两边都有，原样保留。
//
// ============================================================================
// 规则 M 的 CI 自检：GLSL 基线差分（不依赖本工具的任何假设）
// ============================================================================
//
// 为什么需要它：矩阵转置是"编译全绿、spirv-val 全过、画面全错"的错误，任何
// 靠本工具自己打标记的断言都会跟着标记一起错（和 bug 同构）。唯一不依赖假设的
// 判据是**拿 glslc 的产物做基线**——那些 SPIR-V 是像素回归过的既有正确行为。
//
// 两道防线，两道都要过：
//
//   ① 指令形态差分（快、定位准）
//      对每个入口，从两份 SPIR-V 里抽 `OpMatrixTimes* / OpVectorTimes*` 序列，
//      比对**指令种类**与**矩阵在哪一侧**。注意只比种类不够：
//      `OpMatrixTimesMatrix %a %b` 与 `%b %a` 种类相同、序列相同，数学结果却
//      互为转置 —— 所以必须把操作数追回它是"矩阵"还是"向量/另一个矩阵"。
//
//   ② 数值指纹（权威、不可欺骗）
//      给矩阵填可区分的不对称值（m[i][j] = i*10+j），向量填 (1,0,0,0)。
//      GLSL 的 `M*v` 必然得到第 0 列；若得到第 0 行，就是被转置了。
//      指令形态能被"看起来对"骗过，数值不会。
//
//   允许的差异必须**显式白名单化**，并写明原因，例如：
//      - "乘 1.0 的 OpVectorTimesScalar 条目差异"：常量折叠有无，数值恒等。
//   不能写成"差几条就放过"—— 那会让未来真正的语义差异同样被静默放过。
//
// ============================================================================

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <set>
#include <memory>
#include <sstream>
#include <string>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

namespace {

// ---------------------------------------------------------------- 诊断

struct Diag {
  std::string file;
  int line = 0;
  int col = 0;
  std::string message;
};

// ---------------------------------------------------------------- 词法

struct Token {
  enum class Kind { Ident, Number, Punct, End };
  Kind kind = Kind::End;
  std::string text;
  int line = 0;
  int col = 0;
};

bool IsIdentStart(char c) { return std::isalpha(static_cast<unsigned char>(c)) || c == '_'; }
bool IsIdentChar(char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '_'; }

// 词法分析：注释直接丢弃，但**行号必须准确**（报错要指到 GLSL 源的那一行）
bool Lex(const std::string& src, const std::string& file, std::vector<Token>* out, Diag* error) {
  size_t i = 0;
  int line = 1;
  int col = 1;
  const size_t n = src.size();
  while (i < n) {
    const char c = src[i];
    if (c == '\n') { ++i; ++line; col = 1; continue; }
    if (c == ' ' || c == '\t' || c == '\r') { ++i; ++col; continue; }
    if (c == '/' && i + 1 < n && src[i + 1] == '/') {
      while (i < n && src[i] != '\n') { ++i; ++col; }
      continue;
    }
    if (c == '/' && i + 1 < n && src[i + 1] == '*') {
      const int start_line = line;
      i += 2; col += 2;
      bool closed = false;
      while (i < n) {
        if (src[i] == '*' && i + 1 < n && src[i + 1] == '/') { i += 2; col += 2; closed = true; break; }
        if (src[i] == '\n') { ++i; ++line; col = 1; continue; }
        ++i; ++col;
      }
      if (!closed) { *error = {file, start_line, col, "块注释没有闭合"}; return false; }
      continue;
    }
    // 预处理指令：吃掉整行；#version / #extension 直接丢弃，其余报错
    if (c == '#') {
      std::string directive;
      size_t j = i + 1;
      while (j < n && (src[j] == ' ' || src[j] == '\t')) ++j;
      while (j < n && IsIdentChar(src[j])) directive += src[j++];
      const int start_line = line;
      while (j < n && src[j] != '\n') ++j;
      if (directive == "version" || directive == "extension" || directive.empty()) {
        i = j;
        continue;
      }
      *error = {file, start_line, col,
                "不支持的预处理指令 #" + directive + "（只允许 #version / #extension）"};
      return false;
    }
    if (IsIdentStart(c)) {
      Token t; t.kind = Token::Kind::Ident; t.line = line; t.col = col;
      while (i < n && IsIdentChar(src[i])) t.text += src[i++], ++col;
      out->push_back(std::move(t));
      continue;
    }
    if (std::isdigit(static_cast<unsigned char>(c)) ||
        (c == '.' && i + 1 < n && std::isdigit(static_cast<unsigned char>(src[i + 1])))) {
      Token t; t.kind = Token::Kind::Number; t.line = line; t.col = col;
      const size_t start = i;
      while (i < n) {
        const char d = src[i];
        if (std::isalnum(static_cast<unsigned char>(d)) || d == '.') { ++i; ++col; continue; }
        // 指数：1e-5 / 1E+5 / 1e5 —— 数字后面紧跟 e/E 时允许带一个符号，
        // 否则 `1e-5` 会被切成 `1e`, `-`, `5`，输出成 `1e - 5`（Slang 报错）。
        if ((d == '+' || d == '-') && i > start) {
          const char prev = src[i - 1];
          if (prev == 'e' || prev == 'E') { ++i; ++col; continue; }
        }
        if (d == '+' || d == '-') {
          // 数字里出现 +/- 只可能是后缀（极少见），这里只允许紧跟在指数里
          break;
        }
        break;
      }
      t.text = src.substr(start, i - start);
      out->push_back(std::move(t));
      continue;
    }
    static const char* kTwo[] = {"<<", ">>", "&&", "||", "==", "!=", "<=", ">=", "+=", "-=",
                                 "*=", "/=", "++", "--", "::"};
    bool matched = false;
    if (i + 1 < n) {
      const std::string pair = src.substr(i, 2);
      for (const char* p : kTwo) {
        if (pair == p) {
          out->push_back({Token::Kind::Punct, pair, line, col});
          i += 2; col += 2; matched = true; break;
        }
      }
    }
    if (matched) continue;
    out->push_back({Token::Kind::Punct, std::string(1, c), line, col});
    ++i; ++col;
  }
  out->push_back({Token::Kind::End, "", line, col});
  return true;
}

// ---------------------------------------------------------------- 类型表

bool IsGlslScalar(const std::string& t) {
  return t == "float" || t == "int" || t == "uint" || t == "bool" || t == "double";
}

// GLSL 的 vecN/ivecN/uvecN/bvecN → Slang 的 floatN/intN/uintN/boolN
bool MapVector(const std::string& t, std::string* out) {
  static const struct { const char* glsl; const char* base; } kTable[] = {
      {"vec", "float"}, {"ivec", "int"}, {"uvec", "uint"}, {"bvec", "bool"}, {"dvec", "double"}};
  for (const auto& e : kTable) {
    const std::string prefix = e.glsl;
    if (t.size() == prefix.size() + 1 && t.compare(0, prefix.size(), prefix) == 0) {
      const char n = t.back();
      if (n >= '1' && n <= '4') {
        *out = std::string(e.base) + n;
        return true;
      }
    }
  }
  return false;
}

// GLSL matN / matCxR → Slang floatNxN / floatCxR
bool MapMatrix(const std::string& t, std::string* out) {
  auto valid_num = [](const std::string& s) {
    if (s.size() == 1) return s[0] >= '2' && s[0] <= '4';
    if (s == "22" || s == "23" || s == "32" || s == "33" || s == "24" || s == "42" ||
        s == "34" || s == "43" || s == "44") {
      return true;
    }
    return false;
  };
  // Slang 拼写（float4x4 / float3x3 …）：本来就是目标类型，直接认
  if (t.size() == 8 && t.compare(0, 5, "float") == 0) {
    const std::string c = t.substr(5, 1);
    const std::string r = t.substr(7, 1);
    if (t[6] == 'x' && valid_num(c) && valid_num(r)) {
      *out = t;
      return true;
    }
  }
  if (t.size() < 4 || t.compare(0, 3, "mat") != 0) return false;
  const std::string tail = t.substr(3);
  std::string c, r;
  const size_t x = tail.find('x');
  if (x == std::string::npos) {
    c = tail; r = tail;
  } else {
    c = tail.substr(0, x);
    r = tail.substr(x + 1);
  }
  if (!valid_num(c) || !valid_num(r)) return false;
  *out = "float" + c + "x" + r;
  return true;
}

// 把任意 GLSL 类型名映射成 Slang 类型名。返回 false = 认不出（调用方报错）。
bool MapType(const std::string& t, std::string* out) {
  if (IsGlslScalar(t) || t == "void") { *out = t; return true; }
  if (MapVector(t, out)) return true;
  if (MapMatrix(t, out)) return true;
  return false;
}

// GLSL 内建函数 → Slang 内建函数（只列名字不同的；同名的不在表里）
const char* RenamedFunction(const std::string& name) {
  static const std::map<std::string, const char*> kTable = {
      {"mix", "lerp"},
      {"fract", "frac"},
      {"inversesqrt", "rsqrt"},
      {"dFdx", "ddx"},
      {"dFdy", "ddy"},
  };
  const auto it = kTable.find(name);
  return it == kTable.end() ? nullptr : it->second;
}

// 采样函数：texture / textureLod。返回 true = 已处理成方法调用
bool IsSampleFunction(const std::string& name) { return name == "texture" || name == "textureLod"; }

}  // namespace


namespace {

// ---------------------------------------------------------------- 语法树

// 表达式：只做"够用的结构化"，不是完整 GLSL 前端。目标是能识别
//   * 类型构造调用（mat4(...)、vec3(...)）—— 决定是否要生成 mul()
//   * 采样调用（texture / textureLod）—— 要变成方法调用
//   * 二元 '*' —— 判断两侧是否矩阵类型，决定是否要改写
// 其余一律按原文拼回去，保证"没动的部分逐字节不变"。
struct Expr;
using ExprPtr = std::shared_ptr<Expr>;

struct Expr {
  enum class Kind {
    Atom,      // 标识符 / 数字 / 字符串
    Unary,     // 前缀 - + ! ~ ++ --
    Postfix,   // x++ x-- x[i] x.f x.f(...)
    Binary,    // a op b
    Ternary,   // a ? b : c
    Call,      // f(args) 或 Type(args)
    Paren,     // (a)
    Assign,    // a = b, a += b
    Comma,     // a, b
  };
  Kind kind = Kind::Atom;
  std::string text;        // Atom 的字面文本；Binary/Assign 的运算符；Call 的被调名
  int array_size = -1;     // Call 且是 `T[N](…)` 数组构造时的 N（否则 -1）
  // Parser 里打的前置标记：1 = 这个 `*` 可能是矩阵乘法（Emitter 再用类型推断复核）
  int flag = 0;
  std::vector<ExprPtr> kids;
};

// 语句：声明 / 表达式 / if / for / return / 复合块。够覆盖本项目全部写法。
struct Stmt;
using StmtPtr = std::shared_ptr<Stmt>;

struct Stmt {
  enum class Kind { Decl, ExprStmt, If, For, While, Return, Block, Empty };
  Kind kind = Kind::Empty;
  // Decl
  std::string decl_type;                     // GLSL 类型名（未映射）
  struct Declarator {
    std::string name;
    int array_size = -1;                     // -1 = 非数组
    ExprPtr init;                            // 可为空
  };
  std::vector<Declarator> declarators;
  bool is_const = false;
  // ExprStmt / Return
  ExprPtr expr;
  // If / While
  ExprPtr cond;
  StmtPtr then_branch;
  StmtPtr else_branch;
  // For
  StmtPtr for_init;
  ExprPtr for_cond;
  ExprPtr for_step;
  StmtPtr body;
  // Block
  std::vector<StmtPtr> body_stmts;
  int line = 0;
};

// 一个接口变量声明（layout(location=N) in/out ...）
struct InterfaceVar {
  std::string type;      // GLSL 类型名
  std::string name;
  int location = -1;
  bool flat = false;
  bool is_input = true;
  int line = 0;
};

// uniform / SSBO 声明
struct ResourceVar {
  enum class Kind { Sampler, StorageBuffer };
  Kind kind = Kind::Sampler;
  std::string type;       // sampler2D / samplerCube
  std::string name;
  int array_size = -1;
  int set = 0;
  int binding = 0;
  // SSBO
  std::string ssbo_type;  // vec4
  int line = 0;
  // GLSL 侧是否标了 `readonly`。**必须一路带到发射端**：本项目只有只读实例缓冲，
  // 解析器对非 readonly 的 SSBO 直接 HardFail，所以这个字段恒为 true —— 但正因如此，
  // 一旦发射端不消费它，就会静默写成 RWStructuredBuffer（可写），校验层随即报
  // VUID-RuntimeSpirv-NonWritable —— 顶点阶段声明了可写 storage buffer。
  bool readonly = true;
};

struct PushBlock {
  std::string type_name;   // 块名（也是生成的 struct 名）
  std::string inst_name;   // 实例名
  struct Field {
    std::string type;
    std::string name;
  };
  std::vector<Field> fields;
  int line = 0;
  // t26:普通 uniform 块（UBO）而不是 push constant。
  //
  // 为什么要分出来:用户裁定 #3 规定**参数类常数禁止放 push constant**
  // (随场景/材质/配置变化的 view_proj / normal_matrix / lighting 都必须搬走),
  // 而搬走的目的地就是这里。GLSL 侧两者写法几乎一样,差别只在
  // `layout(push_constant)` 与 `layout(std140, binding=N)`;
  // Slang 侧差别是 `[[vk::push_constant]] ConstantBuffer<T>` 与
  // `[[vk::binding(N, set)]] ConstantBuffer<T>`。
  //
  // 注意与 ResourceVar(SSBO)分开:UBO 走 ConstantBuffer<T>,SSBO 走
  // StructuredBuffer<T>,反射出来的 VkDescriptorType 分别是 6 和 7。
  bool is_ubo = false;
  int ubo_set = 0;
  int ubo_binding = 0;
};

struct Function {
  std::string return_type;
  std::string name;
  struct Param {
    std::string type;
    std::string name;
  };
  std::vector<Param> params;
  StmtPtr body;
  int line = 0;
};

struct Shader {
  std::vector<InterfaceVar> interface_vars;
  std::vector<ResourceVar> resources;
  std::vector<PushBlock> push_blocks;
  std::vector<Function> functions;
  std::vector<StmtPtr> globals;   // 全局常量等（原样输出，类型已映射）
};

// ---------------------------------------------------------------- 解析器

class Parser {
 public:
  Parser(std::vector<Token> tokens, std::string file) : tokens_(std::move(tokens)), file_(file) {}

  bool ParseShader(Shader* out, Diag* error) {
    out_ = out;
    error_ = error;
    while (!AtEnd()) {
      if (!ParseTopLevel()) return false;
    }
    // 解析完成后、交给 Emitter 之前，把可能要做矩阵乘法改写的位置标出来
    for (StmtPtr& g : out->globals) MarkMatrixProducts(&g);
    for (Function& fn : out->functions) MarkMatrixProducts(&fn.body);
    return true;
  }

  // ---- 规则 M 的前置标记（important）
  //
  // GLSL 的 `*` 在"矩阵 × 矩阵 / 矩阵 × 向量 / 向量 × 矩阵"这几种情况下必须改成
  // Slang 的 mul()，其余情况（标量乘）保持 `*`。判定要用到类型信息，只有整个
  // shader 解析完（符号表齐了）才做得准 —— 但解析阶段不能调用 Emitter。
  //
  // 所以这里在**解析时**给每个二元 `*` 节点打标记：只要一边"看起来"是矩阵/向量，
  // 就把 needs_mul 记下来（宁可多标，后面 Emitter 再用 InferType 复核一遍，
  // 多标的会被放弃、少标的绝不会发生）。
  void MarkMatrixProducts(StmtPtr* stmt) {
    if (!stmt || !*stmt) return;
    Stmt& s = **stmt;
    MarkMatrixProductsExpr(&s.cond);
    MarkMatrixProductsExpr(&s.expr);
    if (s.for_init) MarkMatrixProducts(&s.for_init);
    if (s.then_branch) MarkMatrixProducts(&s.then_branch);
    if (s.else_branch) MarkMatrixProducts(&s.else_branch);
    if (s.body) MarkMatrixProducts(&s.body);
    for (StmtPtr& sub : s.body_stmts) MarkMatrixProducts(&sub);
    for (Stmt::Declarator& d : s.declarators) MarkMatrixProductsExpr(&d.init);
  }

  void MarkMatrixProductsExpr(ExprPtr* e) {
    if (!e || !*e) return;
    Expr& x = **e;
    for (ExprPtr& kid : x.kids) MarkMatrixProductsExpr(&kid);
    if (x.kind != Expr::Kind::Binary || x.text != "*") return;
    if (LooksLikeMatrixOrVector(x.kids[0]) || LooksLikeMatrixOrVector(x.kids[1])) {
      x.flag = 1;
    }
  }

  // 只做"粗判"：名字像矩阵类型 / 构造函数是矩阵 / 一条乘法链里出现过矩阵迹象。
  // 返回 true 时 Emitter 会用 InferType 精确复核，所以这里的误报是安全的。
  bool LooksLikeMatrixOrVector(const ExprPtr& e) const {
    if (!e) return false;
    switch (e->kind) {
      case Expr::Kind::Atom: {
        // 数字字面量是标量，别被下面的"保守认定"当成向量
        if (!e->text.empty() && (std::isdigit(static_cast<unsigned char>(e->text[0])) ||
                                 e->text[0] == '.')) {
          return false;
        }
        // gl_* 里可能带矩阵 / 向量（gl_Position 等），一律按向量算
        if (e->text.compare(0, 3, "gl_") == 0) return true;
        // ★ 裸标识符（局部变量 / 参数）一律按"可能是向量或矩阵"算。
        //
        // 这里是**唯一**不能省的一支。历史教训（本轮由 30 个失败测试顶出来的）：
        // 曾经这里直接 `return false`，理由是"Emitter 有 InferType 兜底"。但
        // InferType 只在 flag==1 时才会被调用（见 EmitBinary 开头），而 flag 由
        // 这个函数打 —— 裸标识符返回 false 意味着 `corner * half_extent`,
        // `v * M`, `f0 * ab.x` 这类**两侧都是变量**的乘法永远进不了推断，
        // 于是一律按逐元素 `*` 输出。逐元素乘在 Slang 里能编译、能跑，
        // 只是结果完全不对（症状：几何塌到看不见、颜色全黑、cubemap 变纯色）。
        // 反过来把裸标识符都认成"可能向量"是安全的：Emitter 会用 InferType
        // 精确复核，标量乘仍然输出 `*`。
        return true;
      }
      case Expr::Kind::Call: {
        const std::string& n = e->text;
        if (n.size() > 5 && n.compare(0, 5, "float") == 0) return true;   // float3 / float4x4
        if (n.size() > 3 && n.compare(0, 3, "mat") == 0) return true;     // mat3 / mat4
        if (n.size() > 3 && n.compare(0, 3, "vec") == 0) return true;     // vec3 / vec4
        if (n == "MBMat3From" || n == "MBMat2From") return true;
        return false;
      }
      case Expr::Kind::Binary:
        if (e->text == "*" || e->text == "/") {
          return LooksLikeMatrixOrVector(e->kids[0]) || LooksLikeMatrixOrVector(e->kids[1]);
        }
        // `+ -` 等：一侧是向量/矩阵，结果就是向量/矩阵（逐元素运算不改形状）
        return LooksLikeMatrixOrVector(e->kids[0]) || LooksLikeMatrixOrVector(e->kids[1]);
      case Expr::Kind::Postfix: {
        // `x.xyz` / `x[0]` 这类取分量结果按向量算
        if (e->text.size() > 1 && (e->text[0] == '.' || e->text[0] == '[')) return true;
        return LooksLikeMatrixOrVector(e->kids.empty() ? nullptr : e->kids[0]);
      }
      case Expr::Kind::Paren:
      case Expr::Kind::Unary:
        return LooksLikeMatrixOrVector(e->kids.empty() ? nullptr : e->kids[0]);
      default:
        return false;
    }
  }

 private:
  // ---- 基础

  const Token& Peek(size_t ahead = 0) const {
    const size_t i = pos_ + ahead;
    return i < tokens_.size() ? tokens_[i] : tokens_.back();
  }
  bool AtEnd() const { return Peek().kind == Token::Kind::End; }
  bool IsPunct(const char* text, size_t ahead = 0) const {
    return Peek(ahead).kind == Token::Kind::Punct && Peek(ahead).text == text;
  }
  bool IsIdent(const char* text, size_t ahead = 0) const {
    return Peek(ahead).kind == Token::Kind::Ident && Peek(ahead).text == text;
  }
  bool Accept(const char* text) {
    if (IsPunct(text) || IsIdent(text)) { ++pos_; return true; }
    return false;
  }
  bool Expect(const char* text, const char* what) {
    if (Accept(text)) return true;
    Fail(Peek(), std::string("期望 '") + text + "'（" + what + "），实际是 '" + Peek().text + "'");
    return false;
  }
  void Fail(const Token& at, const std::string& message) {
    *error_ = {file_, at.line, at.col, message};
  }

  struct LayoutQualifier {
    bool has_location = false;
    int location = -1;
    bool has_set = false;
    int set = 0;
    bool has_binding = false;
    int binding = 0;
    bool is_push_constant = false;
    bool flat = false;
    bool std430 = false;
    // t26:UBO 的布局口径。以前 std140 被**静默忽略**(见下面 ParseLayout 原实现),
    // 而 UBO 的对齐规则与 std430 不同 —— 静默接受等于让 C++ 侧写进去的字节与
    // 着色器读到的错位,表现为"数据全错但不报错"。所以必须记住它再显式校验。
    bool std140 = false;
  };

  // ---- 顶层

  bool ParseTopLevel() {
    // layout(...) 前缀
    LayoutQualifier layout;
    const int line = Peek().line;
    if (IsIdent("layout") && IsPunct("(", 1)) {
      if (!ParseLayout(&layout)) return false;
    }
    if (IsIdent("flat")) {
      layout.flat = true;
      ++pos_;
    }

    // push constant uniform / UBO(t26: 普通 uniform 块,带 binding)
    if (IsIdent("uniform") && (layout.is_push_constant || layout.has_binding || IsPunct("{"  , 2) || Peek(2).kind == Token::Kind::Ident)) {
      // 只有带 { 的块才是 push constant / uniform block
      // 先看形态：uniform NAME { ... } inst ;
      size_t probe = pos_ + 1;
      const bool block_form = probe < tokens_.size() && tokens_[probe].kind == Token::Kind::Ident &&
                              probe + 1 < tokens_.size() && tokens_[probe + 1].text == "{";
      if (block_form) {
        return ParseBlockForm(layout);
      }
    }
    if (IsIdent("uniform") || (IsIdent("readonly") && IsIdent("buffer", 1)) ||
        IsIdent("buffer")) {
      return ParseUniformOrBuffer(layout);
    }

    // 接口变量：layout(location=N) in|out ...
    if ((IsIdent("in") || IsIdent("out")) && (layout.has_location || layout.flat || layout.is_push_constant)) {
      return ParseInterfaceVar(layout);
    }
    if (IsIdent("in") || IsIdent("out")) {
      // 没有 layout 的 in/out：本项目 GLSL 源里不存在，报错而不是猜
      Fail(Peek(), "in/out 声明必须带 layout(location = N)");
      return false;
    }

    // 函数定义或全局变量
    return ParseFunctionOrGlobal();
  }

  bool ParseIntLiteral(int* out) {
    if (Peek().kind != Token::Kind::Number) {
      Fail(Peek(), "期望整数字面量，实际是 '" + Peek().text + "'");
      return false;
    }
    const std::string text = Peek().text;
    std::string digits;
    for (char c : text) {
      if (std::isdigit(static_cast<unsigned char>(c))) digits += c;
      else break;
    }
    if (digits.empty()) {
      Fail(Peek(), "无法解析整数字面量 '" + text + "'");
      return false;
    }
    *out = std::atoi(digits.c_str());
    ++pos_;
    return true;
  }

  bool ParseLayout(LayoutQualifier* out) {
    ++pos_;   // layout
    if (!Expect("(", "layout 限定符")) return false;
    while (!IsPunct(")")) {
      if (AtEnd()) { Fail(Peek(), "layout 没有闭合"); return false; }
      if (IsPunct(",")) { ++pos_; continue; }
      const std::string key = Peek().text;
      if (key == "std430") { out->std430 = true; ++pos_; continue; }
      if (key == "std140") { out->std140 = true; ++pos_; continue; }
      if (key == "readonly" || key == "writeonly" || key == "coherent") { ++pos_; continue; }
      if (key == "set") {
        ++pos_;
        if (!Expect("=", "layout(set = N)")) return false;
        out->has_set = true;
        if (!ParseIntLiteral(&out->set)) return false;
        continue;
      }
      if (key == "binding") {
        ++pos_;
        if (!Expect("=", "layout(binding = N)")) return false;
        out->has_binding = true;
        if (!ParseIntLiteral(&out->binding)) return false;
        continue;
      }
      if (key == "location") {
        ++pos_;
        if (!Expect("=", "layout(location = N)")) return false;
        out->has_location = true;
        if (!ParseIntLiteral(&out->location)) return false;
        continue;
      }
      if (key == "push_constant") { out->is_push_constant = true; ++pos_; continue; }
      if (key == "constant_id") {
        Fail(Peek(), "layout(constant_id = N) 是 specialization constant，本工具不支持");
        return false;
      }
      Fail(Peek(), "不认识的 layout 限定符 '" + key + "'");
      return false;
    }
    ++pos_;   // )
    return true;
  }

  // uniform NAME { ... } inst;  （push constant 或 UBO）
  bool ParseBlockForm(const LayoutQualifier& layout) {
    ++pos_;   // uniform
    const int line = Peek().line;
    const std::string block_name = Peek().text;
    if (Peek().kind != Token::Kind::Ident) {
      Fail(Peek(), "期望块名");
      return false;
    }
    ++pos_;
    if (!Expect("{", "块体")) return false;

    PushBlock block;
    block.type_name = block_name;
    block.line = line;
    while (!IsPunct("}")) {
      if (AtEnd()) { Fail(Peek(), "块体没有闭合"); return false; }
      PushBlock::Field field;
      field.type = Peek().text;
      if (Peek().kind != Token::Kind::Ident) {
        Fail(Peek(), "期望字段类型");
        return false;
      }
      ++pos_;
      if (Peek().kind != Token::Kind::Ident) {
        Fail(Peek(), "期望字段名");
        return false;
      }
      field.name = Peek().text;
      ++pos_;
      if (IsPunct("[")) {
        Fail(Peek(), "push constant / uniform 块里的数组字段本工具不支持（本项目没用到）");
        return false;
      }
      if (!Expect(";", "字段声明结尾")) return false;
      block.fields.push_back(field);
    }
    ++pos_;   // }
    if (Peek().kind != Token::Kind::Ident) {
      Fail(Peek(), "期望块实例名");
      return false;
    }
    block.inst_name = Peek().text;
    ++pos_;
    if (!Expect(";", "块声明结尾")) return false;

    if (!layout.is_push_constant) {
      // t26:普通 uniform 块 = UBO。以前这里直接 HardFail("本项目只用 push constant
      // 与 SSBO")—— 那句话在当时是对的,但它**同时也是用户裁定 #3 无法落地的原因**:
      // 参数类常数不许放 push constant,而又没有别的出口。
      //
      // UBO 必须带 binding:Vulkan 的 descriptor 没有 binding 号就没法绑,
      // 而"补一个默认 0"会让两支 shader 抢同一个槽位(且不报错)。
      if (!layout.has_binding) {
        Fail(Peek(0), "普通 uniform 块（UBO）必须带 layout(std140, binding = N)："
                      "没有 binding 号无法建立描述符");
        return false;
      }
      block.is_ubo = true;
      block.ubo_set = layout.has_set ? layout.set : 0;
      block.ubo_binding = layout.binding;
      // std140 是本项目 UBO 的唯一布局口径。不校验它等于静默接受 std430 的块 ——
      // 两者的数组/vec3 对齐规则不同,C++ 侧写进去的字节会与着色器读到的错位。
      if (!layout.std140) {
        Fail(Peek(0), "普通 uniform 块（UBO）必须声明 layout(std140)："
                      "本项目 C++ 侧按 std140 打包常数,别的布局会让字段错位");
        return false;
      }
    }
    out_->push_blocks.push_back(block);
    return true;
  }

  // uniform sampler2D name[N]; / readonly buffer B { vec4 x[]; };
  bool ParseUniformOrBuffer(const LayoutQualifier& layout) {
    const int line = Peek().line;
    bool readonly = false;
    if (IsIdent("readonly")) { readonly = true; ++pos_; }
    const bool is_buffer = Accept("buffer");
    ResourceVar res;
    res.line = line;
    res.set = layout.has_set ? layout.set : 0;
    res.binding = layout.has_binding ? layout.binding : 0;
    if (!layout.has_binding) {
      Fail(Peek(), "uniform / buffer 必须带 layout(binding = N)");
      return false;
    }
    if (!is_buffer) {
      if (!Accept("uniform")) {
        Fail(Peek(), "期望 uniform");
        return false;
      }
      res.kind = ResourceVar::Kind::Sampler;
      res.type = Peek().text;
      if (Peek().kind != Token::Kind::Ident) {
        Fail(Peek(), "期望采样器类型");
        return false;
      }
      ++pos_;
      if (res.type != "sampler2D" && res.type != "samplerCube") {
        Fail(Peek(), "不支持的采样器类型 '" + res.type + "'（只支持 sampler2D / samplerCube）");
        return false;
      }
      res.name = Peek().text;
      if (Peek().kind != Token::Kind::Ident) {
        Fail(Peek(), "期望变量名");
        return false;
      }
      ++pos_;
      if (IsPunct("[")) {
        ++pos_;
        if (!ParseIntLiteral(&res.array_size)) return false;
        if (!Expect("]", "数组长度")) return false;
      }
      if (!Expect(";", "uniform 声明结尾")) return false;
      out_->resources.push_back(res);
      return true;
    }

    // buffer B { vec4 x[]; };
    res.kind = ResourceVar::Kind::StorageBuffer;
    if (Peek().kind != Token::Kind::Ident) {
      Fail(Peek(), "期望 SSBO 块名");
      return false;
    }
    ++pos_;   // 块名（丢弃）
    if (!Expect("{", "SSBO 块体")) return false;
    if (Peek().kind != Token::Kind::Ident) {
      Fail(Peek(), "期望 SSBO 元素类型");
      return false;
    }
    res.ssbo_type = Peek().text;
    ++pos_;
    res.name = Peek().text;
    if (Peek().kind != Token::Kind::Ident) {
      Fail(Peek(), "期望 SSBO 数组名");
      return false;
    }
    ++pos_;
    if (!Expect("[", "SSBO 必须是运行时数组")) return false;
    if (!Expect("]", "SSBO 必须是运行时数组")) return false;
    if (!Expect(";", "SSBO 字段结尾")) return false;
    if (!Expect("}", "SSBO 块体")) return false;
    if (!Expect(";", "SSBO 块结尾")) return false;
    if (!readonly) {
      Fail(Peek(), "SSBO 只支持 readonly（本项目是只读实例缓冲）");
      return false;
    }
    res.readonly = readonly;
    out_->resources.push_back(res);
    return true;
  }

  // layout(location=N) in|out T name;
  bool ParseInterfaceVar(const LayoutQualifier& layout) {
    const int line = Peek().line;
    InterfaceVar var;
    var.line = line;
    var.flat = layout.flat;
    var.location = layout.has_location ? layout.location : -1;
    if (IsIdent("in")) { var.is_input = true; ++pos_; }
    else if (IsIdent("out")) { var.is_input = false; ++pos_; }
    else {
      Fail(Peek(), "期望 in / out");
      return false;
    }
    if (Peek().kind != Token::Kind::Ident) {
      Fail(Peek(), "期望接口变量类型");
      return false;
    }
    var.type = Peek().text;
    ++pos_;
    if (Peek().kind != Token::Kind::Ident) {
      Fail(Peek(), "期望接口变量名");
      return false;
    }
    var.name = Peek().text;
    ++pos_;
    if (!Expect(";", "接口变量声明结尾")) return false;
    if (var.location < 0) {
      Fail(Peek(), "接口变量 '" + var.name + "' 缺少 layout(location = N)");
      return false;
    }
    out_->interface_vars.push_back(var);
    return true;
  }

  // 函数定义，或全局变量（const 数组等）
  bool ParseFunctionOrGlobal() {
    const int line = Peek().line;
    bool is_const = false;
    int save = pos_;
    if (IsIdent("const")) { is_const = true; ++pos_; }

    if (Peek().kind != Token::Kind::Ident) {
      Fail(Peek(), "期望类型名或 const");
      return false;
    }
    const std::string type = Peek().text;
    ++pos_;
    if (Peek().kind != Token::Kind::Ident) {
      Fail(Peek(), "期望标识符");
      return false;
    }
    const std::string name = Peek().text;
    ++pos_;

    if (IsPunct("(")) {
      // 函数
      if (is_const) { Fail(Peek(), "const 函数不支持"); return false; }
      Function fn;
      fn.line = line;
      fn.return_type = type;
      fn.name = name;
      if (!ParseParamList(&fn.params)) return false;
      // 注意：ParseBlock 自己会 Expect("{")，这里**不能**再吃一次
      StmtPtr body;
      if (!ParseBlock(&body)) return false;
      fn.body = body;
      out_->functions.push_back(fn);
      return true;
    }

    // 全局变量（本项目只出现 const 数组、const 标量）
    pos_ = save;
    StmtPtr stmt;
    if (!ParseStatement(&stmt)) return false;
    out_->globals.push_back(stmt);
    return true;
  }

  bool ParseParamList(std::vector<Function::Param>* out) {
    if (!Expect("(", "参数列表")) return false;
    if (Accept(")")) return true;
    while (true) {
      Function::Param p;
      if (Peek().kind != Token::Kind::Ident) {
        Fail(Peek(), "期望参数类型");
        return false;
      }
      p.type = Peek().text;
      ++pos_;
      if (Peek().kind != Token::Kind::Ident) {
        Fail(Peek(), "期望参数名");
        return false;
      }
      p.name = Peek().text;
      ++pos_;
      out->push_back(p);
      if (Accept(",")) continue;
      break;
    }
    return Expect(")", "参数列表");
  }

  // ---- 语句

  bool ParseBlock(StmtPtr* out) {
    auto block = std::make_shared<Stmt>();
    block->kind = Stmt::Kind::Block;
    block->line = Peek().line;
    if (!Expect("{", "块")) return false;
    while (!IsPunct("}")) {
      if (AtEnd()) { Fail(Peek(), "块没有闭合"); return false; }
      StmtPtr s;
      if (!ParseStatement(&s)) return false;
      block->body_stmts.push_back(s);
    }
    ++pos_;   // }
    *out = block;
    return true;
  }

  bool ParseStatement(StmtPtr* out) {
    const int line = Peek().line;
    if (IsPunct("{")) return ParseBlock(out);
    if (Accept(";")) {
      auto s = std::make_shared<Stmt>();
      s->kind = Stmt::Kind::Empty;
      s->line = line;
      *out = s;
      return true;
    }
    if (IsIdent("if")) {
      ++pos_;
      auto s = std::make_shared<Stmt>();
      s->kind = Stmt::Kind::If;
      s->line = line;
      if (!Expect("(", "if 条件")) return false;
      if (!ParseExpression(&s->cond)) return false;
      if (!Expect(")", "if 条件")) return false;
      if (!ParseStatement(&s->then_branch)) return false;
      if (Accept("else")) {
        if (!ParseStatement(&s->else_branch)) return false;
      }
      *out = s;
      return true;
    }
    if (IsIdent("for")) {
      ++pos_;
      auto s = std::make_shared<Stmt>();
      s->kind = Stmt::Kind::For;
      s->line = line;
      if (!Expect("(", "for 头")) return false;
      // init：声明或表达式语句
      if (IsPunct(";")) {
        ++pos_;
      } else {
        if (!ParseStatement(&s->for_init)) return false;
      }
      if (!IsPunct(";")) {
        if (!ParseExpression(&s->for_cond)) return false;
      }
      if (!Expect(";", "for 条件结尾")) return false;
      if (!IsPunct(")")) {
        if (!ParseExpression(&s->for_step)) return false;
      }
      if (!Expect(")", "for 头")) return false;
      if (!ParseStatement(&s->body)) return false;
      *out = s;
      return true;
    }
    if (IsIdent("while")) {
      Fail(Peek(), "while 循环本工具不支持（本项目没用到，遇到就报错而不是猜）");
      return false;
    }
    if (IsIdent("return")) {
      ++pos_;
      auto s = std::make_shared<Stmt>();
      s->kind = Stmt::Kind::Return;
      s->line = line;
      if (!IsPunct(";")) {
        if (!ParseExpression(&s->expr)) return false;
      }
      if (!Expect(";", "return 结尾")) return false;
      *out = s;
      return true;
    }

    // 声明？
    int save = pos_;
    bool is_const = false;
    if (IsIdent("const")) { is_const = true; ++pos_; }
    if (Peek().kind == Token::Kind::Ident &&
        (IsGlslScalar(Peek().text) || Peek().text.size() > 2) &&
        Peek(1).kind == Token::Kind::Ident) {
      // 形如 float x = ...;  / vec2 y;  —— 但要排除 `foo(a, b)` 这种调用：
      // 那要求 Peek(1) 是 '('，而这里 Peek(1) 是标识符，已经排除了。
      auto s = std::make_shared<Stmt>();
      s->kind = Stmt::Kind::Decl;
      s->line = line;
      s->is_const = is_const;
      s->decl_type = Peek().text;
      ++pos_;
      while (true) {
        Stmt::Declarator d;
        if (Peek().kind != Token::Kind::Ident) {
          Fail(Peek(), "期望变量名");
          return false;
        }
        d.name = Peek().text;
        ++pos_;
        if (IsPunct("[")) {
          ++pos_;
          // 数组长度可以是字面量，也可以出现在 `vec2[6](…)` 这种类型构造里（GLSL 的
          // `T[N](…)` 是数组构造）。统一按表达式解析，非字面量一律报错不猜。
          ExprPtr size_expr;
          if (!ParseAssignment(&size_expr)) return false;
          if (size_expr->kind != Expr::Kind::Atom ||
              size_expr->text.find_first_not_of("0123456789") != std::string::npos) {
            Fail(Peek(), "数组长度只支持整数字面量（本工具不支持常量表达式长度）");
            return false;
          }
          d.array_size = std::atoi(size_expr->text.c_str());
          if (!Expect("]", "数组长度")) return false;
        }
        if (Accept("=")) {
          if (!ParseAssignment(&d.init)) return false;
        }
        s->declarators.push_back(d);
        if (Accept(",")) continue;
        break;
      }
      if (!Expect(";", "声明结尾")) return false;
      *out = s;
      return true;
    }
    pos_ = save;

    auto s = std::make_shared<Stmt>();
    s->kind = Stmt::Kind::ExprStmt;
    s->line = line;
    if (!ParseExpression(&s->expr)) return false;
    if (!Expect(";", "语句结尾")) return false;
    *out = s;
    return true;
  }

  // ---- 表达式（优先级爬升）

  bool ParseExpression(ExprPtr* out) { return ParseComma(out); }

  bool ParseComma(ExprPtr* out) {
    if (!ParseAssignment(out)) return false;
    while (IsPunct(",")) {
      ++pos_;
      ExprPtr rhs;
      if (!ParseAssignment(&rhs)) return false;
      auto e = std::make_shared<Expr>();
      e->kind = Expr::Kind::Comma;
      e->text = ",";
      e->kids = {*out, rhs};
      *out = e;
    }
    return true;
  }

  bool ParseAssignment(ExprPtr* out) {
    if (!ParseTernary(out)) return false;
    static const char* kAssignOps[] = {"=", "+=", "-=", "*=", "/="};
    for (const char* op : kAssignOps) {
      if (IsPunct(op)) {
        ++pos_;
        ExprPtr rhs;
        if (!ParseAssignment(&rhs)) return false;
        auto e = std::make_shared<Expr>();
        e->kind = Expr::Kind::Assign;
        e->text = op;
        e->kids = {*out, rhs};
        *out = e;
        return true;
      }
    }
    return true;
  }

  bool ParseTernary(ExprPtr* out) {
    if (!ParseBinary(out, 0)) return false;
    if (IsPunct("?")) {
      ++pos_;
      ExprPtr a, b;
      if (!ParseAssignment(&a)) return false;
      if (!Expect(":", "三元运算符")) return false;
      if (!ParseAssignment(&b)) return false;
      auto e = std::make_shared<Expr>();
      e->kind = Expr::Kind::Ternary;
      e->text = "?";
      e->kids = {*out, a, b};
      *out = e;
    }
    return true;
  }

  static const std::vector<std::vector<std::string>>& BinaryLevels() {
    // 从低到高：|| && | ^ & ==/!= 关系 移位 加减 乘除模
    static const std::vector<std::vector<std::string>> kLevels = {
        {"||"}, {"&&"}, {"|"}, {"^"}, {"&"}, {"==", "!="}, {"<", ">", "<=", ">="},
        {"<<", ">>"}, {"+", "-"}, {"*", "/", "%"}};
    return kLevels;
  }

  bool ParseBinary(ExprPtr* out, size_t level) {
    if (level >= BinaryLevels().size()) return ParseUnary(out);
    if (!ParseBinary(out, level + 1)) return false;
    while (true) {
      bool matched = false;
      for (const std::string& op : BinaryLevels()[level]) {
        if (IsPunct(op.c_str())) {
          ++pos_;
          ExprPtr rhs;
          if (!ParseBinary(&rhs, level + 1)) return false;
          auto e = std::make_shared<Expr>();
          e->kind = Expr::Kind::Binary;
          e->text = op;
          e->kids = {*out, rhs};
          *out = e;
          matched = true;
          break;
        }
      }
      if (!matched) break;
    }
    return true;
  }

  bool ParseUnary(ExprPtr* out) {
    static const char* kPrefix[] = {"-", "+", "!", "~", "++", "--"};
    for (const char* op : kPrefix) {
      if (IsPunct(op)) {
        ++pos_;
        ExprPtr operand;
        if (!ParseUnary(&operand)) return false;
        auto e = std::make_shared<Expr>();
        e->kind = Expr::Kind::Unary;
        e->text = op;
        e->kids = {operand};
        *out = e;
        return true;
      }
    }
    return ParsePostfix(out);
  }

  bool ParsePostfix(ExprPtr* out) {
    if (!ParsePrimary(out)) return false;
    while (true) {
      if (IsPunct("[")) {
        ++pos_;
        ExprPtr index;
        if (!ParseExpression(&index)) return false;
        if (!Expect("]", "下标")) return false;
        auto e = std::make_shared<Expr>();
        e->kind = Expr::Kind::Postfix;
        e->text = "[]";
        e->kids = {*out, index};
        *out = e;
        continue;
      }
      if (IsPunct(".")) {
        ++pos_;
        if (Peek().kind != Token::Kind::Ident) {
          Fail(Peek(), "期望成员名");
          return false;
        }
        const std::string member = Peek().text;
        ++pos_;
        if (IsPunct("(")) {
          ExprPtr args;
          if (!ParseArgList(&args)) return false;
          auto e = std::make_shared<Expr>();
          e->kind = Expr::Kind::Call;
          e->text = member;
          e->kids.push_back(*out);
          e->kids.push_back(args);
          *out = e;
        } else {
          auto e = std::make_shared<Expr>();
          e->kind = Expr::Kind::Postfix;
          e->text = "." + member;
          e->kids = {*out};
          *out = e;
        }
        continue;
      }
      if (IsPunct("++") || IsPunct("--")) {
        auto e = std::make_shared<Expr>();
        e->kind = Expr::Kind::Postfix;
        e->text = Peek().text;
        ++pos_;
        e->kids = {*out};
        *out = e;
        continue;
      }
      break;
    }
    return true;
  }

  // 解析成 (a, b, c) 形式，返回一个 Comma 链（方便统一遍历）。
  // 注意：ParseExpression 已经吃掉逗号，所以这里不能再 Accept(",") —— 否则会把
  // "f(a, b)" 的第一项当成完整表达式后直接去 Expect(")")，然后报错在 '(' 上。
  bool ParseArgList(ExprPtr* out) {
    if (!Expect("(", "参数列表")) return false;
    auto empty = std::make_shared<Expr>();
    empty->kind = Expr::Kind::Atom;
    empty->text = "";
    if (Accept(")")) { *out = empty; return true; }
    ExprPtr list;
    if (!ParseExpression(&list)) return false;
    if (!Expect(")", "参数列表")) return false;
    *out = list;
    return true;
  }

  bool ParsePrimary(ExprPtr* out) {
    const Token& t = Peek();
    if (t.kind == Token::Kind::Number) {
      auto e = std::make_shared<Expr>();
      e->kind = Expr::Kind::Atom;
      e->text = t.text;
      ++pos_;
      *out = e;
      return true;
    }
    if (t.kind == Token::Kind::Ident) {
      const std::string name = t.text;
      ++pos_;
      // `vec2[6](…)`：数组构造，长度只认整数字面量。
      // 注意必须回退：`arr[i]` 的下标解析在 ParsePostfix 里，这里遇到 `[` 但后面
      // 不是"整数字面量 + ] + (" 时必须原样退回，否则 `kCorners[gl_VertexIndex]`
      // 会被误当成数组构造。
      int array_size = -1;
      if (IsPunct("[") && Peek(1).kind == Token::Kind::Number && IsPunct("]", 2) &&
          IsPunct("(", 3)) {
        ++pos_;
        if (!ParseIntLiteral(&array_size)) return false;
        if (!Expect("]", "数组构造长度")) return false;
      }
      if (IsPunct("(")) {
        ExprPtr args;
        if (!ParseArgList(&args)) return false;
        auto e = std::make_shared<Expr>();
        e->kind = Expr::Kind::Call;
        e->text = name;
        e->array_size = array_size;
        e->kids.push_back(nullptr);   // 无接收者
        e->kids.push_back(args);
        *out = e;
        return true;
      }
      if (array_size >= 0) {
        Fail(Peek(), "'" + name + "[N]' 之后必须是 '('（数组构造）");
        return false;
      }
      auto e = std::make_shared<Expr>();
      e->kind = Expr::Kind::Atom;
      e->text = name;
      *out = e;
      return true;
    }
    if (IsPunct("(")) {
      ++pos_;
      ExprPtr inner;
      if (!ParseExpression(&inner)) return false;
      if (!Expect(")", "括号")) return false;
      auto e = std::make_shared<Expr>();
      e->kind = Expr::Kind::Paren;
      e->kids = {inner};
      *out = e;
      return true;
    }
    Fail(Peek(), "无法解析的表达式起始符号 '" + t.text + "'");
    return false;
  }

  std::vector<Token> tokens_;
  size_t pos_ = 0;
  std::string file_;
  Shader* out_ = nullptr;
  Diag* error_ = nullptr;
};

}  // namespace


namespace {

// ---------------------------------------------------------------- 类型推断（只区分"是不是矩阵"）

// 值类别：判断一个表达式属于哪一类操作数。
//
// 这四个标志**互斥且完备**：每次 InferType 返回，必须恰好命中其中一类。
// 早期只有 is_matrix / is_vector，其余一律"都不是"来隐式表示标量 ——
// 那个隐式约定正是生成期断言写不出来的原因：`2.0` 和"推断不出来"都表现为
// "两者皆 false"，断言无法区分该放行还是该报错（详见 AssertNoBareMatrixMul
// 的三次失败记录）。所以把这两个状态显式化：
//
//   is_matrix  矩阵
//   is_vector  向量（含 `M[col]` 取列、swizzle；语义是"可参与线性代数乘法"）
//   is_scalar  **确定**是标量：数字字面量、已知标量类型的变量、标量结果的内建函数
//   is_unknown **推断失败**：符号表查不到、命中没实现的表达式形态等
//
// 判别优先级：matrix > vector > scalar > unknown。
// 保守原则：拿不准时归 is_unknown 而**不是** is_scalar —— 让断言"未知即报错"，
// 而不是"未知当成标量放行"。宁可多报一次让人来看，也不要静默放过一条错乘法。
struct TypeInfo {
  bool is_matrix = false;
  bool is_vector = false;
  bool is_scalar = false;
  bool is_unknown = false;
  std::string glsl_type;   // 已知时的 GLSL 类型名（用于 mat3(M) 之类的特例）

  // 恰好一类。用于 debug 断言与错误文案。
  int ClassCount() const {
    return (is_matrix ? 1 : 0) + (is_vector ? 1 : 0) + (is_scalar ? 1 : 0) + (is_unknown ? 1 : 0);
  }
  std::string Describe() const {
    if (is_matrix) return "矩阵";
    if (is_vector) return "向量";
    if (is_scalar) return "标量";
    if (is_unknown) return "类型未知";
    return "未分类(内部错误)";
  }
};

// 符号表：变量名 → GLSL 类型名
using TypeTable = std::map<std::string, std::string>;

// 返回**标量**的内建函数名。
// 用途只有一个：让 InferType 能把它们归成 is_scalar 而不是 is_unknown，
// 否则像 `dot(a,b) * 2.0 * v` 里的 dot(...) 会被当成"未知"而让断言误报。
//
// ★ 收录标准：**无论参数形态如何，结果都必然是标量**。
//   像 clamp / min / max / mix / abs / floor / step / smoothstep 这些
//   **参数是向量时结果也是向量**，一律不收 —— 收进来就会把
//   `clamp(v,0,1) * M` 这种真错误静默放行成"标量乘"。
//   宁可少列（少列只是断言多报一次，人工看一眼就能补），不可多列。
static const std::set<std::string> kScalarBuiltins = {
    "dot", "length", "distance", "determinant",
    "any", "all",
    "exp", "exp2", "log", "log2", "sqrt", "inversesqrt",
    "sin", "cos", "tan", "asin", "acos", "atan", "sinh", "cosh", "tanh",
    "radians", "degrees",
    // Slang 侧写法
    "rsqrt", "rcp",
};

// 返回值形态**跟随参数**的内建函数：参数是标量→标量，参数是向量→向量。
// 逐参数推断（见 InferType 的 Call 分支），不硬编码成标量 ——
// 硬编码会把 `clamp(v,0,1) * M` 这种真错误静默放行成"标量乘"。
static const std::set<std::string> kShapeFollowsArgs = {
    "min", "max", "clamp", "abs", "sign", "floor", "ceil", "trunc", "round",
    "fract", "mod", "step", "smoothstep", "mix", "pow",
    // Slang 侧写法
    "saturate", "lerp",
};

class Emitter {
 public:
  Emitter(const Shader& shader, const std::string& stage, const std::string& file)
      : shader_(shader), stage_(stage), file_(file) {}
  Emitter(const Shader& shader, const std::string& stage, const std::string& file,
          std::string entry_name, bool module_mode)
      : shader_(shader), stage_(stage), file_(file), entry_name_(std::move(entry_name)),
        module_mode_(module_mode) {}

  // 生成整个 Slang 文件。失败时返回空串并填 error。
  std::string Emit(Diag* error) {
    error_ = error;
    if (!BuildSymbolTable()) return std::string();
    if (!ValidateEntryPoint()) return std::string();

    std::string out;
    if (!module_mode_) {
      out += "// 由 MagicBlocks/tools/mb_glsl2slang 自动生成，请勿手改。\n";
      out += "//\n";
      out += "// 源：" + file_ + "（GLSL）→ 本文件（Slang）。\n";
      out += "// 转换规则见 tools/mb_glsl2slang.cpp 的文件头（规则 M / A / S / B / P / E）。\n";
      out += "//\n";
      out += "// 这里**只做语法翻译，不改任何算式**：矩阵构造顺序原样、乘法改 mul 时乘序\n";
      out += "// 按规则 M 反过来、内建函数只改名字不改参数。要改行为请改 GLSL 源。\n";
      out += "\n";
    }

    // 模块模式与单文件模式走**同一条**生成路径，区别只有：
    //   1. 文件头注释由聚合器写；
    //   2. push constant 结构体名、描述符名、全局常量名都要带入口前缀，
    //      否则同一模块里 VS/FS 各自的声明会重名。
    //
    // 关于「一个模块能不能有多个 push constant 块」：**能**，而且这是实测结论。
    // slangc 编译某个 entry 时只发射该 entry **可达**的 push constant 块：
    // 同一文件里声明 PcVs 和 PcFs 两个 [[vk::push_constant]] 块，
    // 编 vsMain 得到的 SPIR-V 里只有 PcVs，编 fsMain 只有 PcFs。
    // 所以入口级 push constant 隔离是**天然**的，不需要在生成期做统一或合并，
    // 也不需要为了"避让"而牺牲某个入口的尺寸。
    if (!BuildInterfaceBlocks()) return std::string();
    if (!EmitSharedDecls(&out)) return std::string();
    if (!EmitEntryPoint(&out)) return std::string();
    return out;
  }

  // ==========================================================================
  // 生成期断言：矩阵参与线性代数乘法时必须输出成 mul()，不得落成裸 `*`
  // ==========================================================================
  //
  // ---- 为什么要有它 ----
  // 这条规则被违反时，症状全是**静默或错位**的：
  //   写 `M * v` → Slang 没有这个重载，slangc 报 E39999，但只在产物层暴露，
  //   而且只在 24 个入口里挂 3 个，看源码 `mat3(M) * v` 完全"正常"。
  //   写 `v * M` / `A * B` 若被误判成标量乘，则**能编译、能跑、结果全错**。
  //
  // ---- 断言放在哪一层（重要，前三次尝试全错在这里）----
  //   第 1 版：扫表达式树找"裸露的矩阵乘法" —— **原理错误**。
  //     规则 M 的改写发生在**发射期**（EmitBinary 决定输出 mul 还是 `*`），
  //     它**不修改 AST**。AST 里 `M * v` 永远是一个 Binary `*` 节点，无论最后
  //     发射成 `mul(M, v)` 还是 `M * v`。于是在 AST 层找发射层的事，
  //     扫到的全是已正确改写的节点 —— 24 个入口误报 6 个。
  //     **教训：检查工具必须和它检查的机制处在同一层。**
  //   第 2 版：扫产物文本里"矩阵名挨着 `*`" —— 负向用例
  //     `pc.world * pc.scale`（**合法的矩阵缩放**）被误拦。
  //     纯词法判断不了 `*` 另一侧是标量还是向量，而那正是判据的关键。
  //   第 3 版：用 `glsl_type` 是否为空区分"真标量"和"没推断出来" ——
  //     数字字面量 `2.0` 的 `glsl_type` 也是空，仍然分不开。
  //     **根因是类型系统缺口，不是断言写法问题。**
  //
  // ---- 最终做法 ----
  //   ① 先补类型系统缺口：TypeInfo 增加显式的 is_scalar / is_unknown，
  //      四类互斥且完备（见 TypeInfo 的注释）。
  //   ② 断言就放在**决策点**（EmitBinary 选分支的时刻）—— 与机制同层，
  //      直接读两侧的 TypeInfo，不做任何词法猜测。
  //   ③ 判据："类型未知"就报错（不是"当成标量放行"）；矩阵已参与却判不出
  //      另一侧类别也报错。合法的 `M * s` 因 is_scalar 为真而正常放行。
  //   这样断言不需要二次遍历、不会误报合法缩放、也不依赖文本形态。
  //
  // ---- 一个不变量 ----
  //   InferType 的返回值必须恰好命中一类（ClassCount() == 1）。这里的断言
  //   顺带把它当自检用：任何一条乘法路径上出现未分类的 TypeInfo 都会报错，
  //   而不是让"什么都没置位"默默传播下去。
  void RecordAssertFailure(const ExprPtr& e, const TypeInfo& a, const TypeInfo& b,
                           const std::string& why) {
    SetError(0, "生成期断言失败 —— " + why + "。\n" +
                    "  位置：" + file_ + "\n" +
                    "  表达式：`" + ExprToText(e) + "`\n" +
                    "  左侧推断：" + a.Describe() + "（glsl_type='" + a.glsl_type + "'）\n" +
                    "  右侧推断：" + b.Describe() + "（glsl_type='" + b.glsl_type + "'）\n" +
                    "矩阵与矩阵/向量相乘必须输出成 mul()，合法保留 `*` 的只有矩阵×标量缩放。"
                    "出现这条多半是 InferType 漏了某种操作数 —— 历史案例：接口变量未登记进"
                    "符号表、矩阵未置 is_vector、MBMatNFrom 等工具生成的函数未识别为矩阵、"
                    "内建函数返回值未收录进 kScalarBuiltins。");
  }

  // 把一个表达式还原成近似原文，只用于断言报错时给人看。
  // 不追求逐字还原（美化器不在本工具的职责里），保证能一眼定位是哪个式子就够。
  std::string ExprToText(const ExprPtr& e) {
    if (!e) return "<null>";
    switch (e->kind) {
      case Expr::Kind::Atom: return e->text;
      case Expr::Kind::Paren: return "(" + ExprToText(e->kids[0]) + ")";
      case Expr::Kind::Unary: return e->text + ExprToText(e->kids[0]);
      case Expr::Kind::Postfix:
        if (e->kids.size() == 1) return ExprToText(e->kids[0]) + e->text;
        return ExprToText(e->kids[0]) + e->text + ExprToText(e->kids[1]);
      case Expr::Kind::Binary:
        return ExprToText(e->kids[0]) + " " + e->text + " " + ExprToText(e->kids[1]);
      case Expr::Kind::Ternary:
        return ExprToText(e->kids[0]) + " ? " + ExprToText(e->kids[1]) + " : " +
               ExprToText(e->kids[2]);
      case Expr::Kind::Call: {
        std::string s = e->text + "(";
        if (e->kids.size() > 1) s += ExprToText(e->kids[1]);
        return s + ")";
      }
      case Expr::Kind::Assign:
        return ExprToText(e->kids[0]) + " " + e->text + " " + ExprToText(e->kids[1]);
      case Expr::Kind::Comma:
        return ExprToText(e->kids[0]) + ", " + ExprToText(e->kids[1]);
    }
    return "<?>";
  }

  // 生成一个 shader（= 一个入口）需要的**共享声明**：接口 struct、push constant、
  // 描述符、全局常量、辅助函数、非 main 的函数。
  //
  // 为什么抽成一个函数：单文件模式与模块模式要生成的东西**完全一样**，
  // 区别只在别处（file 头注释、push 结构体命名加入口前缀）。早先模块分支只调了
  // EmitEntryPoint 就 return，导致产物里入口体引用的类型/资源/常量全部未定义——
  // 那不是"少调了一个函数"，是两条路径各写了一遍声明生成而模块那条抄漏了。
  // 现在只有一份实现，两条路径共用，结构上不可能再漏。
  bool EmitSharedDecls(std::string* out_ptr) {
    std::string& out = *out_ptr;

    // 接口 struct 必须先生成：只有它知道自己有没有输入（决定 main 要不要带 input 参数）
    for (const std::string& block : interface_blocks_) out += block;

    // 辅助函数（MBMatNFrom）要不要输出，得先扫一遍函数体才知道；
    // 但函数体排在辅助函数之后生成，不能边生成边定。这里先走一遍把它们 emit 到
    // 临时串里把 flags 打开（结果丢弃），保证下面第 4 步一定定义在用之前。
    {
      std::string scratch;
      for (const Function& fn : shader_.functions) {
        if (!EmitHelperFunction(fn, &scratch)) return false;
      }
      // ★ 还要扫一遍 main 的函数体。MBMat3From 之类的辅助函数绝大多数出现在
      //   **入口函数体**里（`mat3(pc.world) * v.inNormal`），只扫非 main 的函数
      //   会漏掉它们 → uses_mat_from_ 仍为空 → 定义不生成 →
      //   slangc 报 "undefined identifier 'MBMat3From'"。
      //
      //   注意这里**不能**调 EmitStmt 走完整生成：那会在语法树上做
      //   RenameForEntryPoint 改名，而正式生成还要再走一遍，第二次就改错了。
      //   只做只读的类型推断即可 —— 推断失败无所谓（正式生成会报），
      //   这一步唯一的目的是把 uses_mat_from_ 打开。
      for (const Function& fn : shader_.functions) {
        if (fn.name != "main" || !fn.body) continue;
        for (const StmtPtr& s : fn.body->body_stmts) ProbeMatHelpers(s);
      }
    }

    // 1) push constant（规则 P）
    //
    // 规则 I 曾经在这里"接管"顶点 Stage 的 push constant，把索引以 uint 字段
    // 追加进去 —— 那是错误设计（逐 draw 容器装逐顶点数据），已废弃。
    // 现在索引走顶点属性，push constant 一律按 GLSL 源原样生成。
    for (const PushBlock& block : shader_.push_blocks) {
      out += "struct " + PushStructName(block) + " {\n";
      for (const PushBlock::Field& field : block.fields) {
        std::string mapped;
        if (!MapType(field.type, &mapped)) {
          SetError(block.line, std::string(block.is_ubo ? "uniform buffer" : "push constant") +
                                   " 字段 '" + field.name + "' 的类型 '" + field.type + "' 认不出");
          return false;
        }
        out += "    " + mapped + " " + field.name + ";\n";
      }
      out += "};\n";
      if (block.is_ubo) {
        // t26:普通 uniform 块 → `[[vk::binding(N, set)]] ConstantBuffer<T>`
        // (没有 [[vk::push_constant]] 就是 UBO)。反射工具会把它翻成
        // descriptor_type=6(UNIFORM_BUFFER)。
        out += "[[vk::binding(" + std::to_string(block.ubo_binding) + ", " +
               std::to_string(block.ubo_set) + ")]] ConstantBuffer<" + PushStructName(block) + "> " +
               PushInstName(block) + ";\n\n";
      } else {
        out += "[[vk::push_constant]] ConstantBuffer<" + PushStructName(block) + "> " +
               PushInstName(block) + ";\n\n";
      }
    }

    // 2) 描述符（uniform sampler / SSBO）
    for (const ResourceVar& res : shader_.resources) {
      if (res.kind == ResourceVar::Kind::Sampler) {
        const std::string type = (res.type == "samplerCube") ? "SamplerCube" : "Sampler2D";
        out += "[[vk::binding(" + std::to_string(res.binding) + ", " + std::to_string(res.set) +
               ")]] " + type + " " + ResourceName(res);
        if (res.array_size >= 0) out += "[" + std::to_string(res.array_size) + "]";
        out += ";\n";
      } else {
        // readonly buffer B { vec4 x[]; } → StructuredBuffer<float4> x;
        //                                 （**不是** RWStructuredBuffer，见下方注释）
        std::string element;
        if (!MapType(res.ssbo_type, &element)) {
          SetError(res.line, "SSBO 元素类型 '" + res.ssbo_type + "' 认不出");
          return false;
        }
        out += "// GLSL: layout(std430, binding=" + std::to_string(res.binding) +
               ") readonly buffer { " + res.ssbo_type + " " + res.name + "[]; }\n";
        // ★ 只读 SSBO 必须发射成 `StructuredBuffer`（带 NonWritable decoration），
        //   不能发射成 `RWStructuredBuffer`。两者**逐位布局完全一致**，所以
        //   顶点数据"看起来"都对 —— 差别只在 SPIR-V 元数据上：少了 NonWritable，
        //   校验层就认为顶点着色器使用可写 storage buffer，报
        //   VUID-RuntimeSpirv-NonWritable；而拿不到 NonWritable 的设备还要额外
        //   开启 vertexPipelineStoresAndAtomics（不是所有移动 GPU 都保证有）。
        //   这份 shader 从头到尾只读它，只读声明才是如实的。
        const char* ssbo_kind = res.readonly ? "StructuredBuffer<" : "RWStructuredBuffer<";
        out += "[[vk::binding(" + std::to_string(res.binding) + ", 0)]] " + ssbo_kind +
               element + "> " + ResourceName(res) + ";\n";
      }
      out += "\n";
    }

    // 3) 全局常量（const 数组/标量）
    //
    // ★ 模块模式下要在**函数体发射之前**就把改名表填好并打到 AST 上。
    //   原因：改名必须发生在 RenameForEntryPoint / EmitExpr 之前，否则
    //   InferType 在断言里看到的是还没改名的 Atom（`kPi`），而 symbols_ 里
    //   登记的是改名后的 `pbrSceneFSkPi` → 类型推断落空 → 生成期断言误报
    //   "两侧操作数类型都无法推断"。所以顺序是：
    //     PrepareGlobalRename()（填表）→ 改全局常量的初始值 → 后面第 5 步的函数体
    //   由 RenameExpr 改名。
    PrepareGlobalRename();
    //
    // 必须带 `static`：Slang 里 `float2 kCorners[6] = {...};` 这种"裸"文件级声明
    // **不是全局变量，而是隐式全局 shader 参数**（slangc 会打 warning[E39019]
    // "implicit global shader parameter"）。后果很硬：Slang 自动生成一个
    //   [[vk::binding(0,0)]] uniform GlobalParams_std140 { ...kCorners... };
    // 并让 shader 真的从 descriptor set 0 / binding 0 读它 —— 于是
    //   ① 反射多出一个 GLSL 侧根本不存在的 descriptor；
    //   ② 引擎的 VkPipelineLayout 里没有这个 binding，vkCreateGraphicsPipelines 直接
    //      报 "uses descriptor [Set 0, Binding 0, variable "globalParams"] but the
    //      binding was not declared in ... pSetLayouts[0]"；
    //   ③ vkCmdDraw 再报 "statically uses descriptor set 0 ... not compatible"。
    // 实测（slangc 2026.13，-O2 -emit-spirv-directly 也一样）：加 `static` 后该
    // uniform 完全消失，SPIR-V 里 0 处 DescriptorSet/Binding 装饰，与 GLSL 基线一致。
    // 语义上也没损失：GLSL 的全局 const 本来就是编译期常量，本来就该进常量区。
    for (const StmtPtr& stmt : shader_.globals) {
      if (!EmitGlobalConst(stmt, &out)) return false;
    }
    if (!shader_.globals.empty()) out += "\n";

    // 4) 辅助函数（matN(M) 的"取左上 N×N 子矩阵"）
    //
    // 按需输出：只生成函数体真正用到的那些。生成顺序固定（mat2→mat3→mat4），
    // 保证同一输入两次生成的产物逐字节一致。
    //
    // ★ 模块模式下**跳过**：这些辅助函数是纯函数、与入口无关（都接 float4x4 返回
    //   子矩阵），同一个模块里每个入口各生成一份就会撞 slangc 的
    //   "error[E30201] function 'MBMat3From' already has a body"。
    //   由 RunModuleMode 在模块层去掉重后统一生成一次（它知道全模块的并集）。
    if (module_mode_) {
      // 但"用到了哪些"这件事仍要在每个入口里算一遍，记到 emitted_mat_helpers_ 上，
      // 让外层能取并集。
      emitted_mat_helpers_ = uses_mat_from_;
    } else if (!uses_mat_from_.empty()) {
      EmitMatHelperDefs(uses_mat_from_, &out);
    }

    // 5) 函数
    for (const Function& fn : shader_.functions) {
      if (fn.name != "main") {
        if (!EmitHelperFunction(fn, &out)) return false;
        out += "\n";
      }
    }
    return true;
  }

  // 规则 V：流前缀 → 共享类型名。**必须公开**——它在 Emit() 之前由调用方
  // （--module 聚合模式的主流程）设置，属于构造期配置，不是内部实现。
  // 曾放在 private 里导致 `error C2248: 无法访问 private 成员`，编译直接断。
  // 映射由 --stream-type 传入（构建脚本从 mb_shader_tool 的流契约表读出来）。
  void SetStreamTypes(std::map<std::string, std::string> types) {
    stream_types_ = std::move(types);
  }

  // 本入口用到了哪些子矩阵辅助函数。Emit() 之后调用才有效。
  // 模块模式靠它取并集、在模块层只生成一次定义（见 EmitMatHelperDefs）。
  const std::set<std::string>& MatHelpersUsed() const { return emitted_mat_helpers_; }

  // 只读探测：把语句里出现的 `matN(X)` 记进 uses_mat_from_，**不改写语法树**。
  //
  // 为什么单独写一个而不是复用 EmitStmt：EmitStmt 会顺带做 RenameForEntryPoint
  // 改写，而预扫描之后正式生成还要再跑一遍，第二次就改错了。这里只要"用到了
  // 哪些辅助函数"这一个副作用，所以只做遍历。
  void ProbeMatHelpers(const StmtPtr& s) {
    if (!s) return;
    if (s->expr) ProbeMatHelpersExpr(s->expr);
    if (s->cond) ProbeMatHelpersExpr(s->cond);
    if (s->for_cond) ProbeMatHelpersExpr(s->for_cond);
    if (s->for_step) ProbeMatHelpersExpr(s->for_step);
    for (const Stmt::Declarator& d : s->declarators) ProbeMatHelpersExpr(d.init);
    ProbeMatHelpers(s->then_branch);
    ProbeMatHelpers(s->else_branch);
    ProbeMatHelpers(s->for_init);
    ProbeMatHelpers(s->body);
    for (const StmtPtr& k : s->body_stmts) ProbeMatHelpers(k);
  }

  void ProbeMatHelpersExpr(const ExprPtr& e) {
    if (!e) return;
    if (e->kind == Expr::Kind::Call && !MatrixSubmatrixHelper(e->text).empty()) {
      // 只关心"单参数 + 参数是矩阵"这一种（与 EmitCall 的判据一致）
      std::vector<ExprPtr> args;
      FlattenArgs(e->kids.size() > 1 ? e->kids[1] : nullptr, &args);
      if (args.size() == 1 && InferTypeScoped(args[0]).is_matrix) {
        uses_mat_from_.insert(MatrixSubmatrixHelper(e->text));
      }
    }
    for (const ExprPtr& k : e->kids) ProbeMatHelpersExpr(k);
  }

  // 预扫描期的类型推断：`pc.world` 这类 push 成员要按**唯一化之后**的实例名去查。
  //
  // 为什么不能直接用 InferType：此时还没跑 RenameForEntryPoint，语法树里仍是
  // GLSL 源的 `pc`，而 push_members_ 的键已经是 `cubeVSpc.world`（模块模式）。
  // 直接查必然落空 → 认不出矩阵 → MBMat3From 不被登记 → 定义不生成。
  // 这里只对"实例名.成员"这一种形态做作用域替换，其余原样交给 InferType。
  TypeInfo InferTypeScoped(const ExprPtr& e) {
    if (!e) return InferType(e);
    if (e->kind == Expr::Kind::Postfix && e->text.size() > 1 && e->text[0] == '.' &&
        e->kids.size() == 1 && e->kids[0] && e->kids[0]->kind == Expr::Kind::Atom) {
      const std::string key = ScopedPushInstFor(e->kids[0]->text) + e->text;
      const auto it = push_members_.find(key);
      if (it != push_members_.end()) return ClassifyTypeName(it->second);
    }
    return InferType(e);
  }

  // 把子矩阵抽取辅助函数的**定义**写出来。public：RunModuleMode 也要调它。
  //
  // 抽成独立函数而不是留在 EmitSharedDecls 里，是因为它有两个调用方：
  //   · 单文件模式：每个 .slang 自己生成自己用到的；
  //   · 模块模式：一个模块里所有入口的并集，**只生成一次**（否则撞
  //     slangc 的 "error[E30201] function 'MBMat3From' already has a body"）。
  // 两个调用方共用同一份实现，保证产物逐字节一致。
  static void EmitMatHelperDefs(const std::set<std::string>& which, std::string* out) {
    if (which.empty()) return;
    *out += "// GLSL 的 matN(M) 是\"取左上 N×N 子矩阵\"；Slang 里不能直接构造，\n";
    *out += "// 这里逐列取前 N 个分量 —— 与 GLSL 的定义逐位一致。\n";
    static constexpr int kDims[] = {2, 3, 4};
    for (const int n : kDims) {
      const std::string fn = "MBMat" + std::to_string(n) + "From";
      if (which.find(fn) == which.end()) continue;
      const std::string dim = std::to_string(n);
      const std::string swz = SwizzleForDim(n);
      *out += "float" + dim + "x" + dim + " " + fn + "(float4x4 m) {\n";
      *out += "    return float" + dim + "x" + dim + "(";
      for (int c = 0; c < n; ++c) {
        if (c) *out += ", ";
        *out += "m[" + std::to_string(c) + "]." + swz;
      }
      *out += ");\n";
      *out += "}\n";
    }
    *out += "\n";
  }

 private:
  void SetError(int line, const std::string& message) {
    *error_ = {file_, line, 0, message};
  }

  // 模块模式下 push constant 结构名要带入口前缀，否则同一模块里 VS/FS 都叫
  // PushConstants 会重复定义（GLSL 里它们是两个文件，Slang 里是同一个文件）。
  // 单文件模式保持原名，避免无谓地改生成物。
  std::string PushStructName(const PushBlock& block) const {
    if (!module_mode_ || entry_name_.empty()) return block.type_name;
    return entry_name_ + block.type_name;
  }

  // 子矩阵抽取辅助函数的名字。维度从构造函数名里解出来：
  //   mat3 / float3x3 → MBMat3From，mat2 / float2x2 → MBMat2From，mat4 → MBMat4From
  // 返回空串表示认不出维度。**通用规则，不是只认 mat2/mat3 两个特例。**
  static std::string MatrixSubmatrixHelper(const std::string& ctor) {
    // GLSL 拼写：matN
    if (ctor.size() == 4 && ctor.compare(0, 3, "mat") == 0 && ctor[3] >= '2' && ctor[3] <= '4') {
      return std::string("MBMat") + ctor[3] + "From";
    }
    // Slang 拼写：floatNxN
    if (ctor.size() == 8 && ctor.compare(0, 5, "float") == 0 && ctor[5] == 'x' &&
        ctor[6] >= '2' && ctor[6] <= '4' && ctor[6] == ctor[7]) {
      return std::string("MBMat") + ctor[6] + "From";
    }
    return std::string();
  }

  // 取前 N 个分量的 swizzle（mat2 → "xy"、mat3 → "xyz"、mat4 → "xyzw"）
  static std::string SwizzleForDim(int n) {
    switch (n) {
      case 2: return "xy";
      case 3: return "xyz";
      default: return "xyzw";
    }
  }

  // 模块模式下 push constant 的**实例名**也必须带入口前缀。原因同 PushStructName：
  // 同一模块里 vs 和 fs 各有一个 GLSL push 块，实例名都叫 `pc`，不前缀就重名
  // （slangc: error[E30200] conflicting declaration / ambiguous reference to 'pc'）。
  //
  // 注意这**不影响** shader 正文的写法：函数体里的 `pc` 由 RewriteBareName 在
  // 语法树上改名，不需要在 GLSL 源里出现前缀。
  std::string PushInstName(const PushBlock& block) const {
    if (!module_mode_ || entry_name_.empty()) return block.inst_name;
    return entry_name_ + block.inst_name;
  }

  // 函数体里对 push 成员的引用用的是**源码里的实例名**（`pc.view_proj`），
  // 在模块模式下要换成唯一化后的名字。PushBlock 列表里找实例名匹配的那一项。
  std::string ScopedPushInstFor(const std::string& inst) const {
    for (const PushBlock& block : shader_.push_blocks) {
      if (block.inst_name == inst) return PushInstName(block);
    }
    return inst;
  }

  // 模块模式下文件级描述符（uniform sampler / SSBO）名也要带入口前缀。原因同
  // PushStructName：GLSL 里 l3_scene.frag 和 l3_scene_textured.frag 各有一个
  // `uStampTex`，合成一个 .slang 后就是同一作用域里的两个同位声明
  // （slangc: error[E30200] conflicting declaration ... conflicts with existing
  // declaration）。注意**不能靠去重解决**：两个入口的 binding 未必相同，
  // 合并成一份会让其中一个入口用错 binding。
  //
  // 说明：GLSL 侧 `uStampTex` 是 FS 用的，和同名 VS 声明本来就互不影响；
  // 前缀保证产物里也不互相影响。
  std::string ResourceName(const ResourceVar& res) const {
    if (!module_mode_ || entry_name_.empty()) return res.name;
    return entry_name_ + res.name;
  }

  // 文件级全局常量（`static float3 kLightDir = ...;`）同理需要入口前缀。
  //
  // 实现放在 EmitGlobalConst 里（改名在发射那一刻做），而不是在 AST 上预设。
  // 原因此前踩过坑：预扫（ProbeMatHelpers）必须看到**原始名字**才能工作，
  // 而 Emit 里语法树只走一遍 —— 在 EmitSharedDecls 期间改 AST 会让后面的
  // 正式生成读到已改名的树。发射期改名没有这个耦合。
  //
  // 前瞻扫描跑在 EmitGlobalConst 之前，它只按原始名字工作，不受影响。

  std::string MapTypeOrFail(const std::string& glsl, int line) {
    std::string mapped;
    if (!MapType(glsl, &mapped)) {
      SetError(line, "类型 '" + glsl + "' 认不出（本工具只支持 GLSL 的标量/向量/矩阵）");
      return std::string();
    }
    return mapped;
  }

  bool IsMatrixType(const std::string& glsl) const {
    std::string mapped;
    return MapMatrix(glsl, &mapped);
  }

  // 构造函数名能不能当矩阵用：`mat4(...)` / `mat3(M)` / `float4x4` 都算；
  // `float3x3(pc.world)` 这种"从 4x4 取左上 3x3 子矩阵"的构造也必须算，否则
  // `float3x3(M) * v` 会退化成逐元素乘 —— 编译能过、法线全错。
  static bool IsMatrixConstructor(const std::string& name) {
    std::string mapped;
    if (MapMatrix(name, &mapped)) return true;
    // 本工具自己生成的"取左上子矩阵"辅助函数，返回矩阵
    if (!MatrixSubmatrixHelper(name).empty()) return true;
    auto is_dim = [](char c) { return c >= '2' && c <= '4'; };    if (name == "float3x3" || name == "float2x2" || name == "float4x4") return true;
    // floatCxR
    if (name.size() == 8 && name.compare(0, 5, "float") == 0 && name[5] >= '2' && name[5] <= '4' &&
        name[6] == 'x' && is_dim(name[7])) {
      return true;
    }
    return false;
  }

  bool IsVectorType(const std::string& glsl) const {
    std::string mapped;
    return MapVector(glsl, &mapped);
  }

  // 向量构造名：GLSL 的 vec3 与映射后的 float3 都认
  static bool IsVectorConstructor(const std::string& name) {
    std::string mapped;
    if (MapVector(name, &mapped)) return true;
    static const char* kBases[] = {"float", "int", "uint", "bool", "double"};
    for (const char* base : kBases) {
      const size_t n = std::string(base).size();
      if (name.size() == n + 1 && name.compare(0, n, base) == 0 && name[n] >= '1' && name[n] <= '4') {
        return true;
      }
    }
    return false;
  }

  // 收集"变量名 → GLSL 类型"：接口变量（in/out）、函数参数、局部声明、全局常量，
  // 以及 push constant 实例
  bool BuildSymbolTable() {
    // ★ 接口变量必须先登记。
    //   教训：早先这里漏了 `shader_.interface_vars`，于是 `in vec3 inNormal` 在整个
    //   符号表里查不到，InferType 对它返回"既不是矩阵也不是向量"的空 TypeInfo。
    //   后果不是静默的转置，而是**直接编译失败**：
    //       error[E39999]: no overload for '*' applicable to
    //                      arguments of type (matrix<float,3,3>, vector<float,3>)
    //   因为 `mat3(pc.world) * inNormal` 左右两侧"含矩阵"的判定都落空，
    //   needs_mul 为假，于是原样输出成 `matrix * vector` —— Slang 没有这个重载。
    //   受影响的是所有用顶点输入参与乘法的 shader（cube.vert / l3_scene.vert /
    //   l3_scene_textured.vert），整个 shader 生成因此中断。
    //
    //   注意 in 和 out 都要登记：out 变量在片元里也可能参与后续运算。
    //
    //   登记**两次**：
    //     1. 裸字段名 → 类型。生成物把接口变量收进 struct，源码里的 `inNormal`
    //        在 Slang 里变成了 `v.inNormal`，但**转换期**符号表要能按原名的
    //        `inNormal` 查到类型 —— InferType 看到的是 GLSL 原文。
    //     2. `v.字段名` / `v_字段名` 之类的成员访问兜底，见 Postfix 分支。
    //
    //   第 1 条是必做的：`mat3(pc.world) * inNormal` 的右操作数就是裸标识符，
    //   查不到就退化成"既非矩阵也非向量"，needs_mul 恒为假。
    for (const InterfaceVar& iv : shader_.interface_vars) {
      if (iv.name.empty() || iv.type.empty()) continue;
      symbols_[iv.name] = iv.type;
      // 接口字段在生成物里都挂在入口参数上，各种前缀都预登记一份。
      // 入口参数名由 BuildInterfaceBlocks 决定（v = 逐顶点流、i = 逐实例流、
      // input = 片元入口参数）。★ 早先只登记了 v./o.，于是片元里
      // `input.vColor * diffuse` 的左侧推断成"类型未知"，生成期断言直接报错。
      // 这些前缀必须一次列全，而不是遇到一个补一个。
      interface_members_["v." + iv.name] = iv.type;
      interface_members_["i." + iv.name] = iv.type;
      interface_members_["o." + iv.name] = iv.type;
      interface_members_["input." + iv.name] = iv.type;
      interface_members_["output." + iv.name] = iv.type;
    }
    // push constant 实例本身登记成 "块实例名.字段名 → 字段类型"，这样 InferType 才知道
    // `pc.world` 是矩阵 —— 这一步不做完，`pc.world * vPos` 就不会被改写成 mul()。
    for (const PushBlock& block : shader_.push_blocks) {
      for (const PushBlock::Field& f : block.fields) {
        // ★ 键必须用**唯一化之后**的实例名。模块模式下 RenameExpr 会把函数体里的
      //   `pc` 改成 `skyFSpc`，而这里若仍用 GLSL 源里的 `pc` 建键，
      //   InferType 查 `skyFSpc.inv_proj_rot` 就查不到 → 认不出矩阵 →
      //   `M * v` 不走 mul() → slangc 报
      //   "no overload for '*' applicable to (matrix<float,4,4>, vector<float,4>)"。
      push_members_[PushInstName(block) + "." + f.name] = f.type;
      }
    }
    for (const StmtPtr& stmt : shader_.globals) CollectDecls(stmt);
    for (const Function& fn : shader_.functions) {
      if (!fn.return_type.empty()) return_types_[fn.name] = fn.return_type;
      for (const Function::Param& p : fn.params) symbols_[p.name] = p.type;
      CollectDecls(fn.body);
    }
    // ★ 模块模式下文件级全局常量的**登记名**也要换成唯一化后的名字。
    //   改名表在 EmitSharedDecls 的第 3 步才填（那时才轮到全局常量），但
    //   BuildSymbolTable 在 Emit 一开头就跑了 —— 两边顺序对不上。
    //   这里用和 PrepareGlobalRename 完全相同的规则现算一遍（纯函数，
    //   不依赖任何已发射状态），把 symbols_ / global_rename_ 都对齐。
    //   漏掉这步的症状是可预测的：函数体里 `kPi` 已被 RenameExpr 改成
    //   `pbrSceneFSkPi`，但 symbols_ 里只有 `kPi` → InferType 落空 →
    //   生成期断言误报"两侧操作数类型都无法推断"。
    if (module_mode_ && !entry_name_.empty()) {
      for (const StmtPtr& stmt : shader_.globals) {
        if (!stmt || stmt->kind != Stmt::Kind::Decl) continue;
        for (const Stmt::Declarator& d : stmt->declarators) {
          const std::string renamed = entry_name_ + d.name;
          global_rename_[d.name] = renamed;
          symbols_[renamed] = stmt->decl_type;
        }
      }
    }
    return true;
  }

  void CollectDecls(const StmtPtr& stmt) {
    if (!stmt) return;
    if (stmt->kind == Stmt::Kind::Decl) {
      for (const Stmt::Declarator& d : stmt->declarators) symbols_[d.name] = stmt->decl_type;
    }
    if (stmt->then_branch) CollectDecls(stmt->then_branch);
    if (stmt->else_branch) CollectDecls(stmt->else_branch);
    if (stmt->for_init) CollectDecls(stmt->for_init);
    if (stmt->body) CollectDecls(stmt->body);
    for (const StmtPtr& s : stmt->body_stmts) CollectDecls(s);
  }

  // 只支持一个 main()
  bool ValidateEntryPoint() {
    int mains = 0;
    for (const Function& fn : shader_.functions) {
      if (fn.name == "main") ++mains;
    }
    if (mains != 1) {
      Diag dummy;
      dummy.line = 0;
      *error_ = {file_, 0, 0, "必须恰好有一个 main()，实际有 " + std::to_string(mains) + " 个"};
      return false;
    }
    return true;
  }

  // ---- 表达式

  // 数字字面量：`2` / `2.0` / `1.0f` / `2u` / `.5` / `0x10` / `1e-3`。
  // 判据：首字符是数字，或 "." 后紧跟数字；后续字符只允许数字、'.'、指数/进制符号、类型后缀。
  static bool IsNumericLiteral(const std::string& s) {
    if (s.empty()) return false;
    size_t i = 0;
    if (s[0] == '.') {
      if (s.size() < 2 || !std::isdigit(static_cast<unsigned char>(s[1]))) return false;
      ++i;
    } else if (!std::isdigit(static_cast<unsigned char>(s[0]))) {
      return false;
    }
    for (; i < s.size(); ++i) {
      const char c = s[i];
      if (std::isdigit(static_cast<unsigned char>(c))) continue;
      if (c == '.' || c == 'x' || c == 'X' || c == 'e' || c == 'E') continue;
      // 后缀：u/U/f/F/lf/LF/hf/HF、十六进制 a-f
      if (c == 'u' || c == 'U' || c == 'f' || c == 'F' || c == 'l' || c == 'L' ||
          c == 'h' || c == 'H')
        continue;
      if ((c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F')) continue;   // 十六进制位
      if (c == '+' || c == '-') {
        // 只允许出现在指数/进制标记之后
        if (i > 0 && (s[i - 1] == 'e' || s[i - 1] == 'E')) continue;
        return false;
      }
      return false;
    }
    return true;
  }

  // 把一个已知的 GLSL 类型名分类。**所有"已知类型名"的地方都走这里**，
  // 免得每个分支各写一遍 IsMatrixType/IsVectorType 而漏掉标量那一类。
  TypeInfo ClassifyTypeName(const std::string& glsl_type) {
    TypeInfo info;
    info.glsl_type = glsl_type;
    info.is_matrix = IsMatrixType(glsl_type);
    info.is_vector = IsVectorType(glsl_type);
    // 既非矩阵也非向量 ⇒ 确定是标量（float/int/uint/bool 等）。
    // 注意：只要类型名是从符号表/函数签名/字段声明里查到的，它就是**确定**的，
    // 不存在"未知"。
    if (!info.is_matrix && !info.is_vector) info.is_scalar = true;
    return info;
  }

  // 判断一个表达式的值类别（矩阵/向量/标量/未知）。
  //
  // 不变式：返回值的 ClassCount() 必须恰好为 1。所有 return 路径都已保证，
  // 兜底路径显式置 is_unknown。
  TypeInfo InferType(const ExprPtr& e) {
    TypeInfo info;
    if (!e) {
      info.is_unknown = true;
      return info;
    }
    switch (e->kind) {
      case Expr::Kind::Atom: {
        const auto it = symbols_.find(e->text);
        if (it != symbols_.end()) return ClassifyTypeName(it->second);
        // 数字字面量：`2.0` / `3` / `1.0f` / `2u` / `0x10`。**必须**归为标量。
        // 这是第三版断言失败的教训：早先靠"glsl_type 为空 + 两个 is_ 都是 false"
        // 隐式表示标量，结果和"推断失败"无法区分 —— `pc.world * pc.scale`
        // 里的 `pc.scale` 是标量，`2.0` 也是标量，两者当时都表现为"空"。
        if (IsNumericLiteral(e->text) || e->text == "true" || e->text == "false") {
          info.is_scalar = true;
          return info;
        }
        // 查不到：**明确标记为未知**，让断言"未知即报错"。
        // 注意 gl_VertexIndex / gl_InstanceIndex 这类内建也走这里 ——
        // 它们是 int 标量，且经常参与乘法（`uint(gl_InstanceIndex) * 2u`），
        // 不归成标量会让断言误报。GLSL 的 gl_* 里参与算术的只有几个整数内建。
        if (e->text.rfind("gl_", 0) == 0) {
          info.is_scalar = true;
          return info;
        }
        info.is_unknown = true;
        return info;
      }
      case Expr::Kind::Paren:
        return InferType(e->kids[0]);
      // 前缀负号不改变类型
      case Expr::Kind::Unary:
        return InferType(e->kids.empty() ? nullptr : e->kids[0]);
      case Expr::Kind::Binary:
        if (e->text == "*") {
          const TypeInfo a = InferType(e->kids[0]);
          const TypeInfo b = InferType(e->kids[1]);
          // 这条乘法本身是矩阵乘法（只要有一侧是矩阵，就必然走 mul()），
          // 所以结果**必须**也标成"含矩阵"—— 否则 `M * v * w` 这种左结合链里
          // 外层那次乘法会以为左边是逐元素结果，从而漏掉改写。
          // 形状（矩阵还是向量）在 EmitMul 里不参与判定，这里给保守值即可。
          if (a.is_matrix || b.is_matrix) {
            info.is_matrix = true;
            return info;
          }
          // 任一侧未知：结果也未知。**不能**因为"另一侧是标量"就断定结果是标量 ——
          // 未知的那侧可能是个矩阵，`? * 2.0 * v` 的结论会完全不同。
          if (a.is_unknown || b.is_unknown) {
            info.is_unknown = true;
            return info;
          }
          // 无矩阵参与：向量×标量得向量，标量×标量得标量，向量×向量（逐元素）得向量
          if (a.is_vector || b.is_vector) {
            info.is_vector = true;
            return info;
          }
          info.is_scalar = true;
          return info;
        }
        // 矩阵 / 标量与向量 / 标量：结果类型沿用已知的一侧
        if (e->text == "/") {
          const TypeInfo a = InferType(e->kids[0]);
          const TypeInfo b = InferType(e->kids[1]);
          if (a.is_matrix || a.is_vector) return a;
          if (a.is_unknown || b.is_unknown) {
            info.is_unknown = true;
            return info;
          }
          return b;
        }
        // `+ -` 逐元素，形状跟"非标量的一侧"走。少了这一支，
        // `(a - b) * M` 里的 `(a - b)` 会被当作标量，整条乘法就被误判。
        if (e->text == "+" || e->text == "-") {
          const TypeInfo a = InferType(e->kids[0]);
          const TypeInfo b = InferType(e->kids[1]);
          if (a.is_matrix) return a;
          if (b.is_matrix) return b;
          if (a.is_unknown || b.is_unknown) {
            info.is_unknown = true;
            return info;
          }
          if (a.is_vector) return a;
          if (b.is_vector) return b;
          info.is_scalar = true;
          return info;
        }
        // 比较/逻辑运算（< <= > >= == != && ||）结果是 bool 标量
        if (e->text == "<" || e->text == "<=" || e->text == ">" || e->text == ">=" ||
            e->text == "==" || e->text == "!=" || e->text == "&&" || e->text == "||") {
          info.is_scalar = true;
          return info;
        }
        info.is_unknown = true;
        return info;
      case Expr::Kind::Call: {
        const std::string& name = e->text;
        // 名字可能已经映射过（float4x4）也可能还是 GLSL 拼写（mat4），两种都认
        if (IsMatrixConstructor(name)) {
          info.glsl_type = name;
          info.is_matrix = true;
          return info;
        }
        if (IsVectorConstructor(name)) {
          info.glsl_type = name;
          info.is_vector = true;
          return info;
        }        // 用户辅助函数的返回值：查函数签名（如 `mat4 ModelToWorld()`）
        const auto ft = return_types_.find(name);
        if (ft != return_types_.end()) {
          info.glsl_type = ft->second;
          info.is_matrix = IsMatrixType(ft->second);
          info.is_vector = IsVectorType(ft->second);
          return info;
        }
        // ★ 工具自己生成的子矩阵抽取函数：`MBMatNFrom(M)`，产出的是矩阵。
        //
        //   为什么必须在这里认出来 —— 真实机制（早先这条注释写错过，别照旧版理解）：
        //
        //   EmitBinary 用
        //       scalar_involved = !(a.is_matrix || a.is_vector) || !(b.is_matrix || b.is_vector)
        //   来判断"是否有一侧是标量"。这个判据的**意图**是对的：一侧既非矩阵也非向量
        //   ⇒ 标量参与 ⇒ 逐元素乘。错的是上游：
        //   如果矩阵只置 is_matrix 而不置 is_vector，`!(is_matrix||is_vector)` 仍为真，
        //   于是矩阵被**误判成标量**，整条乘法走标量分支、原样输出 `*`；
        //   而 Slang 里 `matrix * vector` 根本不存在这个重载：
        //       error[E39999]: no overload for '*' applicable to
        //                      arguments of type (matrix<float,3,3>, vector<float,3>)
        //
        //   所以 is_vector 在本文件里的语义是"可参与线性代数乘法的操作数"，
        //   不是严格的"是个向量"—— 见下方 `M[col]` 取列同样置 is_vector 的用法。
        //   矩阵必须同时满足它，判据才自洽。
        //
        //   配套的第二个必要条件：**右操作数也要能推断出类型**。`mat3(pc.world) *
        //   v.inNormal` 里右侧是接口变量成员，若符号表没登记接口变量，
        //   它同样塌成"既非矩阵也非向量"，判据照样误判成标量。
        //   两处缺一不可（见 BuildSymbolTable 里的接口变量登记）。
        //   受影响的是所有 `matN(*)` 用法：cube.vert / l3_scene.vert /
        //   l3_scene_textured.vert。
        //   通用形：MBMat<2|3|4>From（不写死具体维度）。
        if (name.size() == 10 && name.compare(0, 5, "MBMat") == 0 && name[5] >= '2' &&
            name[5] <= '4' && name.compare(6, 4, "From") == 0) {
          info.glsl_type = std::string("mat") + name[5];
          info.is_matrix = true;
          // 矩阵同样是"可参与 mul 的操作数"，不是标量。缺这一行，scalar_involved
          // 会把矩阵误判成标量，乘法退化成 `*`（见上面注释）。
          info.is_vector = true;
          return info;
        }
        // 标量构造：`float(cx)` / `uint(gl_InstanceIndex)` / `int(...)` / `bool(...)`。
        // GLSL 里这些是类型转换，结果一定是标量。
        if (name == "float" || name == "uint" || name == "int" || name == "bool" ||
            name == "double") {
          info.glsl_type = name;
          info.is_scalar = true;
          return info;
        }
        // 返回值形态跟随参数的内建函数：`max/clamp/abs/...` 在参数是标量时返回标量，
        // 是向量时返回向量。**逐参数看**，而不是硬编码成标量 ——
        // 硬编码会把 `clamp(v,0,1) * M` 这种真错误静默放行成"标量乘"。
        if (kShapeFollowsArgs.count(name)) {
          std::vector<ExprPtr> args;
          FlattenArgs(e->kids.size() > 1 ? e->kids[1] : nullptr, &args);
          bool any_unknown = false;
          for (const ExprPtr& arg : args) {
            const TypeInfo t = InferType(arg);
            if (t.is_matrix) return t;              // 矩阵参数 → 结果仍是矩阵
            if (t.is_vector) {
              info.is_vector = true;                // 有一个向量参数 → 结果是向量
            }
            if (t.is_unknown) any_unknown = true;
          }
          if (info.is_vector) return info;
          if (any_unknown) {
            info = TypeInfo{};
            info.is_unknown = true;
            return info;
          }
          info.is_scalar = true;
          return info;
        }
        // 无论参数形态、结果都必然是标量的内建函数
        if (kScalarBuiltins.count(name)) {
          info.is_scalar = true;
          return info;
        }
        info.is_unknown = true;
        return info;
      }
      // `M[col]` 取列是向量；`v.xyz` 之类 swizzle 保持向量；其余（`x.f`）沿用接收者
      case Expr::Kind::Postfix: {
        // push constant 成员：`pc.world` → 查 "pc.world" 的声明类型
        if (e->text.size() > 1 && e->text[0] == '.' && e->kids.size() == 1 &&
            e->kids[0] && e->kids[0]->kind == Expr::Kind::Atom) {
          const std::string key = e->kids[0]->text + e->text;
          const auto jt = push_members_.find(key);
          if (jt != push_members_.end()) return ClassifyTypeName(jt->second);
          // 接口变量成员：`v.inNormal`（产物写法）同样要能查到类型
          const auto it2 = interface_members_.find(key);
          if (it2 != interface_members_.end()) return ClassifyTypeName(it2->second);
        }
        const TypeInfo base = InferType(e->kids.empty() ? nullptr : e->kids[0]);
        if (e->text.size() > 1 && e->text[0] == '.' &&
            e->text.find_first_not_of(".xyzwrgbastpq", 1) == std::string::npos) {
          // swizzle：矩阵取列仍是向量；单分量取值退化成标量，这里按向量保守处理，
          // 只会让 `A * B` 走 mul() 的判定更宽松，不会漏判矩阵。
          info.is_vector = true;
          return info;
        }
        if (base.is_matrix) {
          info.is_vector = true;   // M[col] 是列向量
          return info;
        }
        return base;
      }
      default:
        info.is_unknown = true;
        return info;
    }
  }

  // 名字层面的改写：GLSL 的 `mat3` / `vec3` 既要在**构造**位置改名（mat3(M) 变成
  // 取子矩阵），也会被 InferType 当作类型名。统一在这里落一次，避免各处各认一套。
  // 返回 true = 已经整段输出完毕。
  bool EmitExprSpecial(const ExprPtr& e, std::string* out) {
    if (e->kind != Expr::Kind::Call) return false;
    const bool has_receiver = !e->kids.empty() && e->kids[0] != nullptr;
    if (has_receiver) return false;
    std::string mapped;
    if (MapMatrix(e->text, &mapped)) {
      // 列主序语义：GLSL 的第 k 个参数是第 k 列 == Slang 的第 k 行，顺序不动
      std::vector<ExprPtr> args;
      FlattenArgs(e->kids.size() > 1 ? e->kids[1] : nullptr, &args);
      if (args.size() == 1 && InferType(args[0]).is_matrix) return false;   // 交给 EmitCall 做取子矩阵
      *out += mapped + "(";
      for (size_t i = 0; i < args.size(); ++i) {
        if (i) *out += ", ";
        if (!EmitExpr(args[i], out)) return false;
      }
      *out += ")";
      return true;
    }
    if (MapVector(e->text, &mapped)) {
      return false;   // 继续走 EmitCall（vec3(...) → float3(...) 的改名在那边做）
    }
    return false;
  }

  // 逗号链拆成列表
  static void FlattenArgs(const ExprPtr& e, std::vector<ExprPtr>* out) {
    if (!e) return;
    if (e->kind == Expr::Kind::Comma) {
      FlattenArgs(e->kids[0], out);
      FlattenArgs(e->kids[1], out);
      return;
    }
    if (e->kind == Expr::Kind::Atom && e->text.empty()) return;   // 空参数列表
    out->push_back(e);
  }

  bool EmitExpr(const ExprPtr& e, std::string* out) {
    if (!e) return true;
    if (EmitExprSpecial(e, out)) return true;
    switch (e->kind) {
      case Expr::Kind::Atom:
        // gl_Position 在顶点着色器里是内建输出，函数体里改写成返回值字段
        if (e->text == "gl_Position" && stage_ == "vertex") {
          *out += "output.position";
          return true;
        }
        if (e->text == "gl_VertexIndex" || e->text == "gl_InstanceIndex") {
          *out += e->text;   // 参数名保留原名（见规则 S）
          return true;
        }
        // 模块模式下描述符名唯一化（`uSkyCube` → `skyFSuSkyCube`）：声明侧在
        // EmitSharedDecls 第 2 步改名，引用侧在这里改，两边共用 ResourceName。
        // 漏掉这一步的症状是 `undefined identifier 'uSkyCube'` —— 声明明明就在
        // 同一个文件里，只是换了名字。
        //
        // 为什么放在这一层而不是 RewriteBareName：后者返回非空会被上层当成
        // "`xxx.member`" 成员访问去拆分（按 '.' 切前段和 `.member`），描述符名
        // 没有点，会直接越界崩溃（实测 0xC0000409）。Atom 分支只写名字，
        // 不参与那种拆分，是唯一安全的落点。
        for (const ResourceVar& res : shader_.resources) {
          if (res.name == e->text) {
            *out += ResourceName(res);
            return true;
          }
        }
        *out += e->text;
        return true;

      case Expr::Kind::Paren:
        *out += "(";
        if (!EmitExpr(e->kids[0], out)) return false;
        *out += ")";
        return true;

      case Expr::Kind::Unary:
        *out += e->text;
        return EmitExpr(e->kids[0], out);

      case Expr::Kind::Postfix:
        if (e->text == "[]") {
          if (!EmitExpr(e->kids[0], out)) return false;
          *out += "[";
          if (!EmitExpr(e->kids[1], out)) return false;
          *out += "]";
          return true;
        }
        if (!EmitExpr(e->kids[0], out)) return false;
        *out += e->text;   // "." member 或 "++"/"--"
        return true;

      case Expr::Kind::Assign:
        if (!EmitExpr(e->kids[0], out)) return false;
        *out += " " + e->text + " ";
        return EmitExpr(e->kids[1], out);

      case Expr::Kind::Comma:
        if (!EmitExpr(e->kids[0], out)) return false;
        *out += ", ";
        return EmitExpr(e->kids[1], out);


      case Expr::Kind::Ternary:
        if (!EmitExpr(e->kids[0], out)) return false;
        *out += " ? ";
        if (!EmitExpr(e->kids[1], out)) return false;
        *out += " : ";
        return EmitExpr(e->kids[2], out);

      case Expr::Kind::Binary:
        return EmitBinary(e, out);

      case Expr::Kind::Call:
        return EmitCall(e, out);
    }
    return true;
  }

  // 规则 M 的核心：`A * B`
  bool EmitBinary(const ExprPtr& e, std::string* out) {
    if (e->text != "*") {
      if (!EmitExpr(e->kids[0], out)) return false;
      *out += " " + e->text + " ";
      return EmitExpr(e->kids[1], out);
    }    // ★ 判据只有一个：**真实类型推断**。
    //
    // 这里曾经先看解析期打的 flag（"看起来像矩阵/向量就标 1"），只有 flag==1 才
    // 调 InferType。那是一个把注释里的"宁可多标"当成事实的假设 —— 而
    // LooksLikeMatrixOrVector 当时对裸标识符返回 false，于是"两侧都是变量"的
    // 乘法（`corner * half_extent` / `v * M` / `f0 * ab.x`）永远不会被推断，
    // 全部按逐元素乘法输出。Slang 对逐元素乘法不报错，结果却是错的。
    // 因此：`*` 一律走 InferType，由两侧的真实类型决定改写与否。
    const TypeInfo a = InferType(e->kids[0]);
    const TypeInfo b = InferType(e->kids[1]);
    // 注意别把"至少一侧是矩阵"当成"用 * 就行"：GLSL 里 `v * s` 与 `M * v` 都是
    // `*`，而 Slang 里前者是逐元素乘、后者必须是 mul。只有出现矩阵与矩阵/向量相乘
    // 才改写，其余保留 `*`。
    //
    // 反向也不行：**向量 × 向量是逐元素乘**（GLSL 的定义），绝不能改写 ——
    // `dot` 才是点积。所以只有"至少一侧是矩阵"才进 mul()。
    const bool needs_mul = a.is_matrix || b.is_matrix;
    if (!needs_mul) {
      // ★ 生成期断言（判据在此处采集，理由见断言的注释）：
      //   没有矩阵参与，却有一侧**类型未知** —— 这一侧可能其实是个矩阵，
      //   那样这条乘法本该走 mul()，现在会原样输出 `*`。
      //   类型推断失败是转换器自身的缺陷，必须报出来，不能当标量放行。
      //
      // ★★ 但"类型未知"本身不足以判定危险 —— 2026-11-13 实测的过报：
      //     `input.vColor * diffuse`
      //     左侧 = 片元输入结构体成员 `input.vColor`（GLSL 阶段内建接口，
      //            转换器的符号表不登记这种"结构体成员"形态）→ is_unknown
      //     右侧 = `float diffuse` → is_scalar
      //     这条**必须**保留 `*`（向量×标量 = 逐元素乘），却被断言拦下，
      //     导致 24 个文件全部无法生成。
      //
      //   所以真正的危险条件是**另一侧也判不出来**：
      //     · 一侧未知 + 另一侧确定是标量/向量 ⇒ 逐元素乘，安全（本例）
      //     · 一侧未知 + 另一侧也未知       ⇒ 无法排除"矩阵×未知"，
      //                                        这才可能漏掉 mul()，必须报错
      //   也就是说：判据是"两**侧都**未知"，不是"任一侧未知"。
      //   这与下面 mul 分支的判据严格程度一致 —— 那边因为确知有矩阵，
      //   所以另一侧只要不"确定"就报错；这边没有矩阵，所以要求更宽。
      if (a.is_unknown && b.is_unknown) {
        RecordAssertFailure(e, a, b,
                            "两侧操作数类型都无法推断，无法排除其中一侧是矩阵，"
                            "因此无法判断这条乘法是否需要改写成 mul()");
        return false;
      }
      if (!EmitExpr(e->kids[0], out)) return false;
      *out += " * ";
      return EmitExpr(e->kids[1], out);
    }
    // ★ 矩阵 × 标量 / 标量 × 矩阵 = **逐元素缩放**，不是线性代数乘法。
    //   必须留在 `*` 上，绝不能进 mul()：mul 是线性代数乘法（见 EmitMul），
    //   把一个"逐元素"运算送进"线性代数"函数里，靠 slangc 恰好都接受才没炸，
    //   是纯运气。实测（slangc 2026.13）`mul(A,s)` / `mul(s,A)` / `A*s` / `s*A`
    //   四种写法 slangc 都收，且都折成 OpVectorTimesScalar —— 正因为都"看着对"，
    //   才更要用类型守住，而不是指望它碰巧对。
    //
    //   判据：只要有一侧**确定是标量**，就是标量参与 → 走 `*`。
    //   ★ 这里必须用 is_scalar 显式判断，不能用"既非矩阵也非向量"来间接表达：
    //     后者把"标量"和"类型未知"混为一谈，`M * <未知>` 会被当成合法的
    //     矩阵缩放静默放行 —— 这正是生成期断言前三次尝试写不出来的根因。
    //   注意 `M[col]` 在 InferType 里是 is_vector=true（取列得向量），
    //   `M * M[0]` 这类是真矩阵乘向量，会正确落到下面的 mul 分支。
    const bool scalar_involved = a.is_scalar || b.is_scalar;
    if (scalar_involved) {
      if (!EmitExpr(e->kids[0], out)) return false;
      *out += " * ";
      return EmitExpr(e->kids[1], out);
    }
    // ★ 生成期断言：matrix 已经参与、另一侧既不是标量也不是矩阵/向量。
    //   合法组合只剩"矩阵 × 矩阵/向量"，走到这里说明另一侧的类别不合法
    //   （is_unknown，或四类都没置位的内部错误）→ 不能输出 mul，报错。
    if (a.is_unknown || b.is_unknown || a.ClassCount() != 1 || b.ClassCount() != 1) {
      RecordAssertFailure(e, a, b, "矩阵参与乘法，但另一侧无法判定为标量/向量/矩阵");
      return false;
    }
    // 规则 M′：矩阵与向量/矩阵之间的乘法，**参数原样保留、不交换**（论证见 EmitMul）。
    //   GLSL M * v  →  mul(M, v)
    //   GLSL A * B  →  mul(A, B)
    //   GLSL v * M  →  mul(v, M)
    return EmitMul(e, out);
  }

  // 把矩阵参与的乘法输出成 mul(...)。**调用方必须已排除标量参与的情形**
  // （见 EmitExpr 里的 scalar_involved 判据）—— 标量是逐元素缩放，不属于这里。
  //
  // ==========================================================================
  // 实测：Slang 的 mul 到底算什么（slangc 2026.13.1，`-target spirv`）
  // ==========================================================================
  //
  //   mul(x, m)  →  OpMatrixTimesVector  m x   →  m·x      （列向量右乘，正确）
  //   mul(m, x)  →  OpVectorTimesMatrix  x m   →  xᵀ·m     （= (mᵀ·x)ᵀ，同一事实）
  //   mul(A, B)  →  OpMatrixTimesMatrix  A B   →  A·B      （正确）
  //
  // 一句话：**`mul(A,B) = A·B`，就是文档语义，没有任何参数对调。**
  // 所以算子映射与 C++ 的数学乘序完全一致，不做交换：
  //   GLSL  M * v  →  mul(M, v)
  //   GLSL  A * B  →  mul(A, B)
  //   GLSL  v * M  →  mul(v, M)      // v*M 在 GLSL 里是行向量左乘 = Mᵀ·v，同义
  //
  // ---- ⚠ 本节曾是反的，且反了整整一轮交付。留下教训，别重犯 ----
  //   旧版本在这里写着「mul 会交换操作数，三支都要交换」，并给出了看似严密的
  //   "追 OpAccessChain 成员下标"的证据。它错在一个观察上：把
  //   `OpVectorTimesMatrix x m` 读成了 `mᵀ·x`。读反一个操作数，整张表就反过来。
  //   为什么没有东西拦住它：
  //     a) 那个"证据"是手工作业，没有断言、没有反向标定 —— 追错了不会被发现；
  //     b) 它附带的前提「slangc 会把操作数对调」一旦被当真，**任何**追踪结果
  //        都能自圆其说，证伪能力就此归零（CONVENTIONS.md §8）；
  //     c) 像素回归在错误规则下也会"全绿"（它对生成物自洽），于是反向的规则
  //        被基线锁死成"正确"。
  //   ⇒ 现在唯一被接受的真值源是：**C++ 数学定义 + 像素基线**这两条彼此独立的证据。
  //
  // ---- 怎么重测（下次怀疑这里，照这个流程，别靠推理）----
  //   ① 别用常量矩阵。常量会被 slangc 常量折叠，折叠后的指令看不出乘序。
  //      用 SSBO / constant buffer 把矩阵喂进去（`gIn[0..3]` 当四列）。
  //   ② 最硬的是**数值指纹**，不是指令形态：给矩阵填不对称值 m[i][j] = i*10+j，
  //      取 v = (1,0,0,0)。`M*v` 必然等于第 0 **列** (m00,m10,m20,m30)；
  //      若得到第 0 **行** (m00,m01,m02,m03)，才是被转置了。
  //      指令 ID 顺序会被 slangc 重排，数值不会骗人。
  //   ③ 端到端佐证：`magicblocks_l3_pixel_regression_test` 等像素用例。
  //      任何转置错误都会让几何整体错位，逐字节基线不可能命中。
  //
  // ---- 为什么这个 bug 能潜伏 ----
  //   两种写法都合法、都能编译、都产出合法 SPIR-V、都过 spirv-val，
  //   只是几何整体错位（或天空方向全错）。**编译器给不了任何提示**，
  //   只有像素回归或基线差分能抓到。改动这里必须同步跑
  //   tools 里的矩阵基线差分（见文件头规则 M 的 CI 自检一节）。
  bool EmitMul(const ExprPtr& e, std::string* out) {
    // 【规则 M′ · 2026-11-14 修正 —— 推翻了上面规则 M 的"全部交换"结论】
    //
    // 新的实测结论只有两条，且**互为对方的逆命题**，合起来才自洽：
    //   mul(x, m)  →  OpMatrixTimesVector %m %x    →  m·x       （列向量右乘：正确）
    //   mul(m, x)  →  OpVectorTimesMatrix %x %m    →  xᵀ·m       （= (mᵀ·x)ᵀ）
    //
    // 注意二者不是"A 对 B 错"，而是**同一件事实的两种写法**：
    //   mul(x, m) = m·x        mul(m, x) = xᵀ·m
    // 这正是文档化的 `mul(A,B) = A·B` 与 `mul(v,M) = v·M`，没有任何"对调"。
    // 旧规则 M 把 `mul(m,x)` 的 OpVectorTimesMatrix 读成了"mᵀ·x"（转置），
    // 于是推出"mul 会交换操作数"，再把三条 GLSL 形态全部写反 —— 一个操作数看反，
    // 整张映射表反过来。
    //
    // ---- 为什么旧结论活了下来（这段比结论本身更值得看）----
    // ① 旧证据是"顺着 OpAccessChain 把 ID 追回 A/B"。这一步一旦把两个矩阵的
    //    追踪结果对调，得出的就是相反的乘序，而**没有任何断言能发现它**。
    // ② 用来佐证的"运行时受控实验"其实是**沿着同一条错误链算出的推论**：
    //    实验只证明"GPU 把 model 当行主序解释"，而这句话正是把
    //    `mul(v,M) = Mᵀ·v` 当作正确映射时得出的解释。用它反过来支持该映射，是循环论证。
    // ③ SPIR-V 装饰 `RowMajor` 与 slangc 的 `-matrix-layout-column-major` 标志
    //    **方向相反**（见 CONVENTIONS.md §2.1）。看到 RowMajor 就判"C++ 侧喂错了"
    //    是第二重误读。
    //
    // ---- 独立证据（不是推理，是可以重跑的命令）----
    //  `magicblocks_l3_pixel_regression_test` 等多条像素用例在旧映射下全绿，
    //  而任何转置错误都必然让几何整体错位、像素不可能逐字节命中基线。
    //  另外 CPU 侧 Mat4 是 `m[col*4+row]`（types.h:109-114），block_model_matrix
    //  把平移写进 out[12..14]（第 3 列），顶点色/位置与像素用例口径一致。
    //
    // ---- 结论：算子映射与 C++ 的数学乘序**完全一致**，不做任何交换 ----
    //   GLSL  M * v  →  mul(M, v)     (OpMatrixTimesVector)
    //   GLSL  A * B  →  mul(A, B)     (OpMatrixTimesMatrix)
    //   GLSL  v * M  →  mul(v, M)     (OpVectorTimesMatrix, v 当行向量 = Mᵀ·v，与 GLSL 同义)
    //   GLSL  M * s / s * M → 保留裸 `*`（逐元素缩放，调用方已排除标量）
    //
    // ---- 违反后会看到什么（都是不报错的静默错误）----
    //   照旧规则交换 → 每条矩阵乘法都转置一次。单个 M*v 的后果是：
    //   实例平移落在 model 的第 4 行（即 w 分量）被丢掉，所有格子塌到原点，
    //   画面上"柱子全没了"，而 vkCreateGraphicsPipelines / spirv-val 全都不报错。
    //   实测：修复前 StackCellOrder 内面 pass 只有 99 个前景像素（应为数千），
    //   修复后恢复。这是本仓库真实发生过的事故，不是假设。
    //
    // 改动这里必须同步跑矩阵基线差分（见文件头规则 M 的 CI 自检一节）。
    // 【规则 M · 2026-11-14 二次修正 —— M′ 的"不交换"结论是错的，实测推翻】
    //
    // ---- 事实（spirv-dis 原文，可重跑，无解释空间）----
    // 用 .probe-tmp/mul_probe.slang（矩阵填 m[i][j]=i*10+j 的非对称值）实测：
    //     mul(m, v)  →  %63 = OpVectorTimesMatrix %v4float %62 %61   ⇒  vᵀ · m
    //     mul(v, m)  →  %66 = OpMatrixTimesVector %v4float %65 %64   ⇒  m · v
    // 即 **slangc 把 mul 的两个操作数对调了**：第一个实参当成了"右操作数"。
    // 这正是最初规则 M 的结论，M′ 把它推翻了，而 M′ 是错的。
    //
    // ---- M′ 错在哪 ----
    // M′ 声称"实测 mul(m,x) → OpMatrixTimesVector %m %x"。重新编译同一份
    // scene.slang 得到的却是：源码 `mul(model, float4(v.inPosition,1))`
    // 产出 `%52 = OpVectorTimesMatrix %v4float %51 %model` —— 指令名与 M′ 的
    // 断言相反。M′ 把"文档里 mul(A,B)=A·B"的概念约定当成了 slangc 的实现，
    // 再用它去解释指令，而不是反过来读指令。
    //
    // ---- 违反后会看到什么（静默、不报错）----
    // 不交换时 `mul(model, world)` 实际算成 `worldᵀ·model`，实例平移落在
    // model 第 4 行被当成 w 丢掉 ⇒ 12 个格子全部塌到同一条竖轴，
    // 画面上是一根"星形尖刺"而不是柱子。实测：StackRender.BothPassesRenderOnDepthTarget
    // 包围盒 98x71 且中心偏上 46px（正确值约 34x35、中心 (156,124)），
    // 而 vkCreateGraphicsPipelines / spirv-val 全程零报错。
    //
    // ---- 为什么这个 bug 反复潜伏 ----
    //   两种写法都合法、都过 spirv-val，只有几何错位；编译器给不了任何提示。
    //   唯一稳定的判据是**读 spirv-dis 的指令操作数顺序**，而不是读文档。
    //   改动这里必须重新编译 .slang 并跑像素用例。
    ExprPtr first = e->kids[1];
    ExprPtr second = e->kids[0];
    *out += "mul(";
    if (!EmitExpr(first, out)) return false;
    *out += ", ";
    if (!EmitExpr(second, out)) return false;
    *out += ")";
    return true;
  }

  bool EmitCall(const ExprPtr& e, std::string* out) {
    const std::string& name = e->text;
    const int array_size = e->array_size;
    const ExprPtr receiver = e->kids.size() > 0 ? e->kids[0] : nullptr;
    const ExprPtr arg_list = e->kids.size() > 1 ? e->kids[1] : nullptr;

    std::vector<ExprPtr> args;
    FlattenArgs(arg_list, &args);

    // ---- mat3(M) / mat2(M) …：取左上子矩阵。
    //
    // 通用规则（而不是"mat3 一个特例、mat2 一个特例"）：**任何"矩阵构造函数 + 单个
    // 矩阵参数"都按子矩阵抽取处理**。GLSL 规范里 `matN(M)` 对矩阵参数的定义就是
    // "取 M 左上 N×N"，N 由构造函数决定 —— 所以这条规则覆盖 mat2/mat3/mat4 全部，
    // 不存在第二个特例可写。
    //
    // 为什么必须单独处理：Slang 的 `float3x3(float4x4)` 构造函数**不存在**这个重载
    // （它只接受分量/列向量），直接翻译会编译失败。所以生成一个逐列取前 N 个分量的
    // 辅助函数，与 GLSL 定义逐位一致。
    //
    // 注意此时名字**已经**被 MapMatrix 改成了 float3x3 / float2x2，两种拼写都要认。
    if (!receiver && args.size() == 1 && IsMatrixConstructor(name)) {
      const TypeInfo arg = InferType(args[0]);
      if (arg.is_matrix) {
        const std::string fn = MatrixSubmatrixHelper(name);
        if (fn.empty()) {
          SetError(0, "矩阵构造函数 '" + name + "' 认不出维度，无法生成子矩阵抽取");
          return false;
        }
        uses_mat_from_.insert(fn);
        *out += fn + "(";
        if (!EmitExpr(args[0], out)) return false;
        *out += ")";
        return true;
      }
    }

    // ---- texture(s, uv) / textureLod(s, uv, lod)：变成采样器的方法调用
    //
    // 规则 L：**顶点 Stage 的 texture() 必须显式给 LOD**。
    //   GLSL 的 `texture(s, uv)` 是"隐式 LOD"，而 Vulkan 只允许在 fragment（及
    //   compute/mesh/task）里用 OpImageSampleImplicitLod；写进 vertex shader 就是
    //   `spirv-val` 的硬错误：
    //     ImplicitLod instructions require Fragment, GLCompute, MeshEXT or TaskEXT
    //     execution model: ImageSampleImplicitLod
    //   GLSL 侧之所以能过，是因为 glslc 在顶点 Stage 自动降级成
    //   `OpImageSampleExplicitLod … Lod %float_0`（实测：本项目的
    //   l3_scene_textured.vert 在 GLSL 下 val 通过，指令就是 ExplicitLod + Lod 0）。
    //   而 Slang 照字面生成 ImplicitLod，slangc 不拦、spirv-val 拦。
    //   所以本工具在**顶点 Stage**把 `texture(s, uv)` 显式改写成 `SampleLevel(uv, 0.0)`，
    //   与 glslc 的降级结果逐位一致；fragment Stage 保持 `Sample(uv)`（那边合法，
    //   且必须保留隐式 LOD 才能拿到正确的 mip 选择）。
    if (!receiver && IsSampleFunction(name)) {
      if (args.size() < 2) {
        SetError(0, name + "() 至少需要两个参数");
        return false;
      }
      const bool vertex_implicit_lod = (name == "texture") && (stage_ == "vertex");
      if (!EmitExpr(args[0], out)) return false;
      *out += (name == "texture" && !vertex_implicit_lod) ? ".Sample(" : ".SampleLevel(";
      for (size_t i = 1; i < args.size(); ++i) {
        if (i > 1) *out += ", ";
        if (!EmitExpr(args[i], out)) return false;
      }
      if (vertex_implicit_lod) *out += ", 0.0";  // 顶点 Stage：LOD 0，对齐 glslc 的降级
      *out += ")";
      return true;
    }

    // ---- 数组构造：GLSL 的 `vec2[6](a, b, …)` → Slang 的 `{ a, b, … }`
    //      Slang 没有 `T[N](…)` 语法，常量数组用初始化列表。元素顺序逐个对应。
    if (!receiver && array_size >= 0) {
      std::string element;
      if (!MapType(name, &element)) {
        SetError(0, "数组构造的元素类型 '" + name + "' 认不出");
        return false;
      }
      *out += "{ ";
      for (size_t i = 0; i < args.size(); ++i) {
        if (i) *out += ", ";
        if (!EmitExpr(args[i], out)) return false;
      }
      *out += " }";
      return true;
    }

    // ---- 类型构造：mat4/vec3/float2 … 只改名，参数顺序**不动**（规则 M）
    // `float4(vec3, 1.0)`：GLSL 的向量构造允许"分量拼接"，Slang 的构造函数
    // 只接受等长参数，必须写成对象初始化器 `{ vec3, 1.0 }`（两者逐分量等价）。
    // 判据：参数个数 > 目标向量维数 → 一定是拼接（等长构造不可能超维）。
    {
      std::string mapped;
      if (!receiver && MapVector(name, &mapped)) {

        const int rows = mapped[7] - '0';
        const int cols = mapped[5] - '0';
        const bool row_packed = static_cast<int>(args.size()) == rows * cols;
        *out += mapped + "(";
        if (row_packed) {
          for (int r = 0; r < rows; ++r) {
            if (r) *out += ", ";
            *out += "float" + std::to_string(cols) + "(";
            for (int c = 0; c < cols; ++c) {
              if (c) *out += ", ";
              if (!EmitExpr(args[static_cast<size_t>(r) * static_cast<size_t>(cols) +
                                 static_cast<size_t>(c)],
                            out)) {
                return false;
              }
            }
            *out += ")";
          }
        } else {
          for (size_t i = 0; i < args.size(); ++i) {
            if (i) *out += ", ";
            if (!EmitExpr(args[i], out)) return false;
          }
        }
        *out += ")";
        return true;
      }
    }

    // ---- 内建函数改名
    const char* renamed = receiver ? nullptr : RenamedFunction(name);
    // ---- 成员方法调用（texture(...).rgb 之类）
    if (receiver) {
      if (!EmitExpr(receiver, out)) return false;
      *out += "." + name + "(";
    } else {
      *out += (renamed ? renamed : name) + "(";
    }
    for (size_t i = 0; i < args.size(); ++i) {
      if (i) *out += ", ";
      if (!EmitExpr(args[i], out)) return false;
    }
    *out += ")";
    return true;
  }

  // ---- 语句

  bool EmitStmt(const StmtPtr& stmt, int indent, std::string* out) {
    if (!stmt) return true;
    const std::string pad(static_cast<size_t>(indent) * 4, ' ');
    switch (stmt->kind) {
      case Stmt::Kind::Empty:
        *out += pad + ";\n";
        return true;
      case Stmt::Kind::Block:
        *out += pad + "{\n";
        for (const StmtPtr& s : stmt->body_stmts) {
          if (!EmitStmt(s, indent + 1, out)) return false;
        }
        *out += pad + "}\n";
        return true;
      case Stmt::Kind::Decl: {
        const std::string mapped = MapTypeOrFail(stmt->decl_type, stmt->line);
        if (mapped.empty()) return false;
        // 局部 `const` 直接输出**普通局部变量**（丢掉 const），不要写成 `static const`。
        //
        // 踩过的坑（slangc 2026.13 实测）：`static const float s = clamp(x,0,1)*...;`
        // 只要初始化式不是编译期常量，slangc 会报 E41033 "use of uninitialized value"
        // 然后 **0xC0000005 崩溃**（退出码 -1073741819）。已被最小复现锁定：
        //   static const int levels = 5;
        //   static const float sel  = clamp(r,0,1) * float(levels-1);   // ← 这里非 constexpr
        //   static const int lo     = int(floor(sel));                  // ← 再被当数组下标用
        //   uPrefiltered[lo]                                            // ← 崩溃
        // 同一段代码写成普通局部变量（运行时求值）则完全正常。
        // 语义上也没损失：GLSL 的 const 局部变量本来就在每次调用时初始化。
        *out += pad;
        *out += mapped + " ";
        for (size_t i = 0; i < stmt->declarators.size(); ++i) {
          const Stmt::Declarator& d = stmt->declarators[i];
          if (i) *out += ", ";
          *out += d.name;
          if (d.array_size >= 0) *out += "[" + std::to_string(d.array_size) + "]";
          if (d.init) {
            *out += " = ";
            if (!EmitExpr(d.init, out)) return false;
          }
        }
        *out += ";\n";
        return true;
      }
      case Stmt::Kind::ExprStmt:
        *out += pad;
        if (!EmitExpr(stmt->expr, out)) return false;
        *out += ";\n";
        return true;
      case Stmt::Kind::Return:
        *out += pad + "return";
        if (stmt->expr) {
          *out += " ";
          if (!EmitExpr(stmt->expr, out)) return false;
        } else if (!in_helper_function_) {
          // GLSL 的 `return;` 写在 main() 里表示"到此为止"（本项目只用在片段着色器
          // 提前输出），Slang 的入口有返回值，必须写成 `return output;`。
          *out += " output";
        }
        *out += ";\n";
        return true;
      case Stmt::Kind::If:
        *out += pad + "if (";
        if (!EmitExpr(stmt->cond, out)) return false;
        *out += ") ";
        if (!EmitStmtInline(stmt->then_branch, indent, out)) return false;
        if (stmt->else_branch) {
          *out += pad + "else ";
          if (!EmitStmtInline(stmt->else_branch, indent, out)) return false;
        }
        return true;
      case Stmt::Kind::For:
        *out += pad + "for (";
        if (stmt->for_init) {
          // for 的 init 不用行尾分号（EmitStmt 会加一个）
          std::string init;
          if (!EmitStmt(stmt->for_init, 0, &init)) return false;
          while (!init.empty() && (init.back() == '\n' || init.back() == ' ')) init.pop_back();
          *out += init;
        } else {
          *out += ";";
        }
        *out += " ";
        if (stmt->for_cond) {
          if (!EmitExpr(stmt->for_cond, out)) return false;
        }
        *out += "; ";
        if (stmt->for_step) {
          // for 的 step 本来就没有分号，直接输出
          if (!EmitExpr(stmt->for_step, out)) return false;
        }
        *out += ") ";
        return EmitStmtInline(stmt->body, indent, out);
      case Stmt::Kind::While:
        SetError(stmt->line, "while 循环本工具不支持");
        return false;
    }
    return true;
  }

  // 文件级声明：输出成 `static <类型> <名> ...;`
  //
  // 只服务于 shader_.globals（GLSL 顶层的 const 数组/标量）。理由见调用点的长注释：
  // Slang 的隐式全局参数机制会把裸声明变成 descriptor。这里保留 `const` 的语义
  // （不可写），但不写 `const` 关键字——Slang 的 `static const` 与 GLSL 的 `const`
  // 在"必须编译期可求值"这一点上不一致，而实测 `static` 已经足以让它们落在常量区。
  //
  // ★ 模块模式下先登记改名表、再输出。道理见下：
  //   ① 声明必须**先于**函数体发射（EmitSharedDecls 的第 3 步在第 5 步之前），
  //      所以等函数体发射时 global_rename_ 已经填好；
  //   ② 但 `static float3 kHalf = kLightDir + ...` 这种初始值引用同一批常量，
  //      它必须走**已经改名**的那一份，否则引用侧和声明侧对不上；
  //   ③ 发射**前**就把表整体填好（而不是边发边填），才能保证无论常量以什么顺序
  //      出现在源文件里，初始值里的引用都能查到 —— 包括前向引用。
  void PrepareGlobalRename() {
    global_rename_.clear();
    if (!module_mode_ || entry_name_.empty()) return;
    for (const StmtPtr& stmt : shader_.globals) {
      if (!stmt || stmt->kind != Stmt::Kind::Decl) continue;
      for (const Stmt::Declarator& d : stmt->declarators) {
        global_rename_[d.name] = entry_name_ + d.name;
      }
      // 把改名打到初始值上：断言里的 InferType 读的就是这棵树
      // （symbols_ 登记的是改名后的名字，不改就推断落空）。
      RenameExpr(stmt->expr, false);
      for (Stmt::Declarator& d : stmt->declarators) RenameExpr(d.init, false);
    }
  }

  bool EmitGlobalConst(const StmtPtr& stmt, std::string* out) {
    if (!stmt || stmt->kind != Stmt::Kind::Decl) {
      // 其它形态的文件级语句本项目不会出现；照原样输出会退回隐式参数，宁可报错。
      SetError(stmt ? stmt->line : 0, "文件级声明只支持变量声明（const 数组/标量）");
      return false;
    }
    const std::string mapped = MapTypeOrFail(stmt->decl_type, stmt->line);
    if (mapped.empty()) return false;
    *out += "static " + mapped + " ";
    for (size_t i = 0; i < stmt->declarators.size(); ++i) {
      const Stmt::Declarator& d = stmt->declarators[i];
      if (i) *out += ", ";
      // 模块模式下文件级常量名唯一化（`kLightDir` → `l3SceneFSkLightDir`）：
      // l3_scene.frag 和 l3_scene_textured.frag 各有一个 kLightDir，
      // 合进同一个 .slang 就是同一作用域里的重复声明
      // （slangc: error[E30200] conflicting declaration）。改名表由
      // PrepareGlobalRename 事先填好，这里只查。
      const auto it = global_rename_.find(d.name);
      *out += (it != global_rename_.end()) ? it->second : d.name;
      if (d.array_size >= 0) *out += "[" + std::to_string(d.array_size) + "]";
      if (d.init) {
        *out += " = ";
        if (!EmitExpr(d.init, out)) return false;
      }
    }
    *out += ";\n";
    return true;
  }

  // 输出一个语句，若它是块就按块缩进，否则另起一行
  bool EmitStmtInline(const StmtPtr& stmt, int indent, std::string* out) {
    if (stmt && stmt->kind == Stmt::Kind::Block) return EmitStmt(stmt, indent, out);
    *out += "\n";
    return EmitStmt(stmt, indent + 1, out);
  }

  // ---- 函数体（非 main 的辅助函数）

  bool EmitHelperFunction(const Function& fn, std::string* out) {
    // ★ 模块模式下辅助函数体也要做**全局常量**重命名。
    //   入口函数走 RenameForEntryPoint()，但 helper（如 distribution_ggx）以前
    //   直接 EmitStmt，函数体里的全局常量引用就被漏掉了 —— 声明侧改成了
    //   `pbrSceneFSkPi`，引用侧还留着 `kPi`，症状是
    //   "error[E30015] undefined identifier 'kPi'"。
    //
    //   注意这里**不能**复用 RenameForEntryPoint：那一套还会跑 RewriteBareName，
    //   把 helper 的局部变量/push 实例当成接口变量改写成 `input.xxx`，
    //   helper 里根本没有 input 参数，结果是一片语法错误。
    //   所以只做 global_rename_ 这一种替换，而且只认裸标识符。
    //   查不到的表项不会命中，重复调用天然幂等。
    if (module_mode_ && !entry_name_.empty() && !global_rename_.empty()) {
      // fn 是 const 引用：这里只改 StmtPtr 指向的**节点内容**，不修改指针本身，
      // 对 const Function 的内存布局没有任何影响。
      StmtPtr body = fn.body;
      RenameGlobalConstRefs(body);
    }
    const std::string ret = MapTypeOrFail(fn.return_type, fn.line);
    if (ret.empty()) return false;
    *out += ret + " " + fn.name + "(";
    for (size_t i = 0; i < fn.params.size(); ++i) {
      const std::string mapped = MapTypeOrFail(fn.params[i].type, fn.line);
      if (mapped.empty()) return false;
      if (i) *out += ", ";
      *out += mapped + " " + fn.params[i].name;
    }
    *out += ") ";
    return EmitStmt(fn.body, 0, out);
  }

  // ---- 接口 struct + 入口函数

  // 规则 V：顶点输入按"逐顶点 / 逐实例"拆成两个 struct 参数。
  //
  // 为什么必须拆：Vulkan 的一条顶点绑定（binding）在 shader 侧对应**一个参数**。
  // 全塞进一个 struct 就只有一条流，实例属性会被当成逐顶点属性，实例化失效，
  // 步长也对不上任何 C++ 结构体（本项目真实形态是 binding0=48B 逐顶点、
  // binding1=112B 逐实例）。拆成两个参数后，反射能按参数名前缀分组。
  //
  // 判定"哪些 location 是实例属性"：GLSL 里没有这个信息，本项目用固定约定 ——
  // loc 0..3 逐顶点，loc 4 起逐实例（见各 .vert 源文件里的注释）。
  // 只有真带实例属性的 shader 才拆；其余保持单参数。
  static constexpr unsigned kFirstInstanceLocation = 4;

  // 规则 I 注入的索引属性名。名字刻意与 GLSL 内建同名（`gl_VertexIndex` /
  // `gl_InstanceIndex`）而不是叫 `vertexIndex`：函数体里的算式是原样搬过来的
  // （`(gl_VertexIndex << 1) & 2`），同名就不需要额外做标识符改名，
  // 也就不存在"改名漏了某个分支"这种失败模式。
  static constexpr const char* kVertexIndexField = "gl_VertexIndex";
  static constexpr const char* kInstanceIndexField = "gl_InstanceIndex";
  static constexpr int kSysIndexLine = -1;  // 标记：不是 GLSL 源里的行

  bool BuildInterfaceBlocks() {
    // ★ 必须先算 has_vertex_id_ / has_instance_id_：下面注入索引属性时要用它。
    //   放在函数末尾赋值过一次，导致注入分支永远看到 false —— 症状是索引属性
    //   根本没生成，而 RewriteBareName 又把 `gl_VertexIndex` 当成接口变量去查
    //   （查不到 → 返回空串 → 原样保留 → slangc 报 undefined identifier）。
    has_vertex_id_ = HasSystemUsage("gl_VertexIndex");
    has_instance_id_ = HasSystemUsage("gl_InstanceIndex");

    std::vector<InterfaceVar> inputs, outputs;
    for (const InterfaceVar& v : shader_.interface_vars) {
      (v.is_input ? inputs : outputs).push_back(v);
    }
    const std::string in_name = (stage_ == "vertex") ? "MBVertexInput" : "MBFragmentInput";
    const std::string out_name = (stage_ == "vertex") ? "MBVertexOutput" : "MBFragmentOutput";

    // 模块模式下接口 struct 必须带入口前缀：同一个 .slang 里 vs / fs 的接口**内容不同**
    // （cubeVS 输出 3 个字段，cubeFS 输入 2 个），不能共用一份定义；不前缀就会撞名。
    // 单文件模式只有一个入口，保持原名（生成物与旧版本逐字节一致，便于比对）。
    auto ScopedName = [&](const std::string& base) {
      return (module_mode_ && !entry_name_.empty()) ? entry_name_ + base : base;
    };

    auto emit_struct = [&](const std::string& name, const std::vector<InterfaceVar>& vars,
                           bool is_output) -> bool {
      std::string text = "struct " + name + " {\n";
      if (is_output && stage_ == "vertex") {
        text += "    float4 position : SV_Position;\n";
      }
      for (const InterfaceVar& v : vars) {
        const std::string mapped = MapTypeOrFail(v.type, v.line);
        if (mapped.empty()) return false;
        text += "    [[vk::location(" + std::to_string(v.location) + ")]] ";
        if (v.flat) text += "nointerpolation ";
        // 片段输出用 SV_Target；顶点输出/片段输入用显式 location（已是 authoritative）
        if (is_output && stage_ != "vertex") {
          text += mapped + " " + v.name + " : SV_Target" + std::to_string(v.location) + ";\n";
        } else {
          text += mapped + " " + v.name + ";\n";
        }
      }
      text += "};\n\n";
      interface_blocks_.push_back(text);
      return true;
    };

    // ---- 规则 I：顶点/实例索引以顶点属性形式注入
    //
    // 位置：**追加在 GLSL 声明的输入之后**，location 接着最大值递增。
    // 为什么不能硬编码 0/1：`ui_overlay.vert` 自己就有 `layout(location=0) in vec2`
    // 之类的输入，固定 0 会撞 location。接在尾部与现有流契约（"紧凑累加"）一致。
    //
    // 语义：这两条是**逐顶点 / 逐实例**数据，必须由顶点缓冲喂（步长 4B）。
    // 早期版本把它们放进 push constant —— 那是**逐 draw** 容器，一条 draw 只有一个
    // 值，三个顶点读到同一个索引 ⇒ 退化三角形 ⇒ 天空整屏纯色（真实事故）。
    // 详见文件头"规则 I"。
    if (stage_ == "vertex" && (has_vertex_id_ || has_instance_id_)) {
      int next = 0;
      // 用三目而不是 std::max：windows.h 把 max 定义成宏，`std::max(` 里的 `(` 会被
      // 预处理器当成宏调用参数，报 C2589 "“::”右边的非法标记"。
      for (const InterfaceVar& v : inputs) {
        const int after = v.location + 1;
        if (after > next) next = after;
      }
      if (has_vertex_id_) {
        inputs.push_back(InterfaceVar{"uint", kVertexIndexField, next++, false, true, kSysIndexLine});
      }
      if (has_instance_id_) {
        inputs.push_back(
            InterfaceVar{"uint", kInstanceIndexField, next++, false, true, kSysIndexLine});
      }
    }

    // ---- 顶点输入的流拆分
    std::vector<InterfaceVar> per_vertex, per_instance;
    if (stage_ == "vertex") {
      for (const InterfaceVar& v : inputs) {
        if (v.location >= kFirstInstanceLocation) per_instance.push_back(v);
        else per_vertex.push_back(v);
      }
    }

    if (!inputs.empty() || stage_ == "fragment") {
      if (!inputs.empty() && stage_ == "vertex" && !per_instance.empty()) {
        // 两条流：v（逐顶点）+ i（逐实例）
        //
        // ★ 这里**不能**无条件 emit 本地 struct。`--stream-type v=MeshVert,i=InstAttr`
        //   指定了外部类型名时，参数声明用的就是 `MeshVert`/`InstAttr`（由
        //   common/types.slang 提供，其 `[[vk::location]]` 是唯一权威）。若同时再
        //   emit 一份本地 `l3SceneVSMBVertexStream`，两份定义并存，编译器按参数的
        //   类型名去找 —— 本地那份名字对不上，只剩"隐式结构体"可用，于是把结构体
        //   字段**按出现顺序自动重排 location**，整片输入错位。
        //
        //   真实事故（2026-11-14）：instance 流 4..10 被挤成 8..14，而引擎按 4..10
        //   填 baseColor/model 矩阵 ⇒ model0 读到的是 baseColor、model1..3 读到材质，
        //   四个 model 矩阵列全是垃圾 ⇒ 所有顶点投影到画面外 ⇒ Stack/Blocks/MsaaPixel
        //   共 19 个用例"什么都没画"，包围盒 0x0、distinct_colors=1。
        const bool v_external = stream_types_.count("v") != 0;
        const bool i_external = stream_types_.count("i") != 0;
        if (!v_external && !per_vertex.empty() &&
            !emit_struct(ScopedName("MBVertexStream"), per_vertex, false))
          return false;
        if (!i_external && !emit_struct(ScopedName("MBInstanceStream"), per_instance, false))
          return false;
      } else if (!inputs.empty()) {
        if (!emit_struct(ScopedName(in_name), inputs, false)) return false;
      }
    }
    if (!outputs.empty() || stage_ == "vertex") {
      if (!emit_struct(ScopedName(out_name), outputs, true)) return false;
    }

    if (stage_ == "vertex" && !per_instance.empty()) {
      split_input_ = true;
      // 规则 V：拆流时，流的类型名由**外部**指定（--stream-type v=MeshVert,i=InstAttr），
      // 因为"48B 流叫 MeshVert"是布局知识，属于 mb_shader_tool 的流契约表，
      // 不属于语法转换器（见 CONVENTIONS 第五节）。没指定时退回本地生成的
      // MBVertexStream/MBInstanceStream（单文件模式仍然自洽）。
      input_struct_ = per_vertex.empty() ? std::string() : StreamTypeFor("v", "MBVertexStream");
      instance_struct_ = StreamTypeFor("i", "MBInstanceStream");
    } else {
      split_input_ = false;
      input_struct_ = inputs.empty() ? std::string() : ScopedName(in_name);
      instance_struct_.clear();
    }
    output_struct_ = ScopedName(out_name);
    output_vars_ = outputs;
    return true;
  }

  // 扫一遍函数体，看某个名字有没有被用到（决定要不要注入索引顶点属性）
  bool HasSystemUsage(const std::string& name) const {
    bool found = false;
    for (const Function& fn : shader_.functions) {
      if (fn.name == "main") ScanStmt(fn.body, name, &found);
    }
    return found;
  }

  static void ScanExpr(const ExprPtr& e, const std::string& name, bool* found) {
    if (!e || *found) return;
    if (e->kind == Expr::Kind::Atom && e->text == name) { *found = true; return; }
    if (e->kind == Expr::Kind::Postfix && e->text == "." + name) { *found = true; return; }
    for (const ExprPtr& k : e->kids) ScanExpr(k, name, found);
  }

  static void ScanStmt(const StmtPtr& s, const std::string& name, bool* found) {
    if (!s || *found) return;
    ScanExpr(s->expr, name, found);
    ScanExpr(s->cond, name, found);
    ScanExpr(s->for_cond, name, found);
    ScanExpr(s->for_step, name, found);
    for (const Stmt::Declarator& d : s->declarators) ScanExpr(d.init, name, found);
    ScanStmt(s->then_branch, name, found);
    ScanStmt(s->else_branch, name, found);
    ScanStmt(s->for_init, name, found);
    ScanStmt(s->body, name, found);
    for (const StmtPtr& c : s->body_stmts) ScanStmt(c, name, found);
  }

  // ---- 规则 B / S 的名字改写
  //
  // GLSL 里 `layout(location=N) out vec4 outColor;` 是**全局变量**，函数体直接写
  // `outColor = …`；Slang 里它变成了返回值 struct 的字段，函数体必须写
  // `output.outColor = …`。同理 `gl_Position` → `output.position`。
  // 这里直接在语法树上把裸标识符换成 Postfix(output, .name)，只动"位置正确"的
  // 那些节点：声明的名字、赋值的左值成员名、调用名、`x.` 后面的成员名都不改。

  // 规则 I：顶点/实例索引 → **同名顶点属性**（见 BuildInterfaceBlocks）。
  //
  // 不用 SV_VertexID / SV_InstanceID：Slang 按 D3D 语义把它降级成
  // `VertexIndex − BaseVertex`，只要真的被用到就必然发出
  // `OpCapability DrawParameters`；SwiftShader 不支持该能力
  // （`Unsupported capability 4427`）并整帧不渲染。
  // 完整实验记录见文件头"规则 I"。
  //
  // 也不用 push constant：那是逐 draw 容器，装不下逐顶点数据
  // （真实事故：索引恒为同一个值 ⇒ 退化三角形 ⇒ 天空整屏纯色）。
  std::string RewriteBareName(const std::string& name) const {
    if (stage_ == "vertex" && name == "gl_Position") return "output.position";
    // 规则 I：内建索引已被注入成同名顶点属性（见 BuildInterfaceBlocks），
    // 落到下面的接口变量分支即可 —— 不需要单独的分支。
    // ★ 描述符（sampler / SSBO）**不在这里**改名。
    //
    // 曾经在这里加过 `for (res : shader_.resources) if (res.name == name) return
    // ResourceName(res);`，结果转换器在 l3_scene_textured.vert 上直接崩溃
    // （0xC0000409）。原因：RewriteBareName 的返回值会被上层当成
    // "`xxx.yyy` 这种成员访问"来拆 —— 它把返回值按第一个 '.' 切成
    // `<左>.<成员>`，再包成 Postfix 节点。描述符名没有点，于是返回的
    // `l3SceneTexturedVSuStampTex` 里 dot == npos，`substr(dot)` 撞上
    // std::out_of_range / 空串越界。
    //
    // 正确做法：描述符的改名放到 **EmitExpr 的 Atom 分支**（见那边的
    // ResourceName 查找），那里只写名字、不参与成员访问拆分。声明侧与引用侧
    // 共用同一个 ResourceName()，两边不会漂移。
    // 规则 I：注入的两个索引属性**不在** shader_.interface_vars 里（那是 GLSL 源
    // 声明的），所以必须先单独处理，否则裸标识符会原样漏到产物里
    // （slangc: error[E30015] undefined identifier 'gl_VertexIndex'）。
    // 它们一定被注入成逐顶点的输入属性，所以挂 `v.`（与上面的规则 V 一致）。
    if (stage_ == "vertex" && !input_struct_.empty() &&
        (name == kVertexIndexField || name == kInstanceIndexField)) {
      return "v." + name;
    }
    for (const InterfaceVar& v : shader_.interface_vars) {
      if (v.name != name) continue;
      if (v.is_input) {
        // 规则 V：逐实例属性挂 `i.`，逐顶点挂 `v.`（未拆流时只有 `v.`）
        if (split_input_) {
          return (v.location >= kFirstInstanceLocation ? "i." : "v.") + name;
        }
        if (!input_struct_.empty()) return (stage_ == "vertex" ? "v." : "input.") + name;
      }
      if (!v.is_input) return "output." + name;
    }
    return std::string();
  }

  void RenameExpr(ExprPtr& e, bool lvalue) {
    if (!e) return;
    switch (e->kind) {
      case Expr::Kind::Atom: {
        // 形如 `p.f` 的成员访问在语法树里是 Postfix('.f') 包住 Atom('p')，不在这里处理；
        // 这里只认"裸标识符"。已经改写过一次的（output.xxx）也不会再命中。
        //
        // ★ 模块模式下 push constant 的实例名要改成入口唯一名（`pc` → `skyFSpc`）。
        //   必须在**这一层**改：`pc.view_proj` 在树里是 Postfix('.view_proj') 包住
        //   Atom('pc')，只换 Atom 的名字，成员名保持不变 —— 语义完全等价。
        //   反过来在字符串层做替换会误伤同名的局部变量。
        {
          const std::string scoped = ScopedPushInstFor(e->text);
          if (scoped != e->text) {
            e->text = scoped;
            return;
          }
        }
        // ★ 模块模式下文件级全局常量名同样唯一化（`kCorners` → `fullscreenVSkCorners`）。
        //   声明侧在 EmitGlobalConst 里改名，这里改引用侧，两边共用 global_rename_。
        //   必须早于 RewriteBareName：后者只认接口变量/push 字段，会把常量当成
        //   无关键漏过去（症状是 "undefined identifier 'kCorners'"）。
        {
          const auto it = global_rename_.find(e->text);
          if (it != global_rename_.end()) {
            e->text = it->second;
            return;
          }
        }
        const std::string replaced = RewriteBareName(e->text);
        if (!replaced.empty() && e->text != replaced) {
          auto ret = std::make_shared<Expr>();
          ret->kind = Expr::Kind::Atom;
          const size_t dot = replaced.find('.');
          ret->text = replaced.substr(0, dot);
          auto member = std::make_shared<Expr>();
          member->kind = Expr::Kind::Postfix;
          member->text = replaced.substr(dot);
          member->kids = {ret};
          e = member;
        }
        return;
      }
      case Expr::Kind::Unary:
        RenameExpr(e->kids[0], lvalue);
        return;
      case Expr::Kind::Paren:
        RenameExpr(e->kids[0], false);
        return;
      case Expr::Kind::Postfix:
        if (e->text == "[]") {
          RenameExpr(e->kids[0], lvalue);
          RenameExpr(e->kids[1], false);
        } else if (e->text == "++" || e->text == "--") {
          RenameExpr(e->kids[0], lvalue);
        } else {
          // `x.member`：x 是左值与否保持不变，member 名不改
          RenameExpr(e->kids[0], lvalue);
        }
        return;
      case Expr::Kind::Binary:
        RenameExpr(e->kids[0], false);
        RenameExpr(e->kids[1], false);
        return;
      case Expr::Kind::Assign:
        RenameExpr(e->kids[0], true);
        RenameExpr(e->kids[1], false);
        return;
      case Expr::Kind::Ternary:
        for (ExprPtr& k : e->kids) RenameExpr(k, false);
        return;
      case Expr::Kind::Comma:
        RenameExpr(e->kids[0], false);
        RenameExpr(e->kids[1], false);
        return;
      case Expr::Kind::Call:
        // kids[0] 是接收者（可能为空），kids[1] 是参数表；被调名不是标识符节点
        for (size_t i = 1; i < e->kids.size(); ++i) RenameExpr(e->kids[i], false);
        if (!e->kids.empty()) RenameExpr(e->kids[0], false);
        return;
    }
  }

  // 只把 global_rename_ 里的名字改成模块内唯一名，其它一律不动。
  // 专供辅助函数体使用：那里没有接口变量/push 字段的隐式参数概念，
  // 任何 RewriteBareName 式的改写都是错的。
  void RenameGlobalConstRefsExpr(ExprPtr& e) {
    if (!e) return;
    if (e->kind == Expr::Kind::Atom) {
      const auto it = global_rename_.find(e->text);
      if (it != global_rename_.end()) e->text = it->second;
      return;
    }
    for (ExprPtr& k : e->kids) RenameGlobalConstRefsExpr(k);
  }

  void RenameGlobalConstRefs(StmtPtr& s) {
    if (!s) return;
    for (Stmt::Declarator& d : s->declarators) RenameGlobalConstRefsExpr(d.init);
    RenameGlobalConstRefsExpr(s->expr);
    RenameGlobalConstRefsExpr(s->cond);
    RenameGlobalConstRefsExpr(s->for_cond);
    RenameGlobalConstRefsExpr(s->for_step);
    RenameGlobalConstRefs(s->then_branch);
    RenameGlobalConstRefs(s->else_branch);
    RenameGlobalConstRefs(s->for_init);
    RenameGlobalConstRefs(s->body);
    for (StmtPtr& c : s->body_stmts) RenameGlobalConstRefs(c);
  }

  void RenameForEntryPoint(StmtPtr& s) {
    if (!s) return;
    if (s->kind == Stmt::Kind::Decl) {
      for (Stmt::Declarator& d : s->declarators) RenameExpr(d.init, false);
    }
    RenameExpr(s->expr, false);
    RenameExpr(s->cond, false);
    RenameExpr(s->for_cond, false);
    RenameExpr(s->for_step, false);
    RenameForEntryPoint(s->then_branch);
    RenameForEntryPoint(s->else_branch);
    RenameForEntryPoint(s->for_init);
    RenameForEntryPoint(s->body);
    for (StmtPtr& c : s->body_stmts) RenameForEntryPoint(c);
  }

  bool EmitEntryPoint(std::string* out) {
    const Function* main_fn = nullptr;
    for (const Function& fn : shader_.functions) {
      if (fn.name == "main") main_fn = &fn;
    }
    if (!main_fn) {
      *error_ = {file_, 0, 0, "找不到 main()"};
      return false;
    }

    const std::string fn_name = entry_name_.empty() ? std::string("main") : entry_name_;
    *out += "// ---- 入口：GLSL 的 main() → Slang 的 [shader(\"" + stage_ + "\")] " + fn_name +
            "（源 " + file_ + "）\n";
    *out += "[shader(\"" + stage_ + "\")]\n";
    *out += output_struct_ + " " + fn_name + "(";
    bool first = true;
    // 规则 V：拆流时用固定形参名 v / i —— 反射按参数名前缀分组，名字必须可预测
    if (split_input_) {
      if (!input_struct_.empty()) {
        *out += input_struct_ + " v";
        first = false;
      }
      if (!instance_struct_.empty()) {
        if (!first) *out += ", ";
        *out += instance_struct_ + " i";
        first = false;
      }
    } else if (!input_struct_.empty()) {
      // 顶点着色器用固定名 `v`（流约定的 key 是参数名，拆流与未拆流共用同一个）。
      // 片段着色器保持 `input` —— 片段里常有局部变量 `v`（视线方向），会撞名。
      *out += input_struct_ + (stage_ == "vertex" ? " v" : " input");
      first = false;
    }
    *out += ") {\n";
    *out += "    " + output_struct_ + " output;\n";

    // 规则 I：`gl_VertexIndex` / `gl_InstanceIndex` 已在 RewriteBareName 里直接改名成
    // `pc.vertexIndex` / `pc.instanceIndex`（push constant 成员，只读，语义与 GLSL 一致），
    // 不需要中间局部量。

    // main 的函数体（去掉最外层花括号）。
    // 先把"名字"在语法树上重写一遍（规则 B/S）：接口变量与 gl_Position 在
    // Slang 里都变成了局部 output 的字段，逐节点改名比字符串替换安全得多。
    for (const StmtPtr& s : main_fn->body->body_stmts) {
      StmtPtr node = s;
      RenameForEntryPoint(node);
      if (!EmitStmt(node, 1, out)) return false;
    }
    *out += "    return output;\n";
    *out += "}\n";
    return true;
  }

  // 规则 V：流前缀 → 共享类型名。转换器只做机械替换，不知道流的布局含义。
  // 映射由 --stream-type 传入（构建脚本从 mb_shader_tool 的流契约表读出来）。
  // 对应的 SetStreamTypes 是公开的（见 Emit() 之后），这里只做查询。
  std::string StreamTypeFor(const std::string& prefix, const std::string& fallback) const {
    auto it = stream_types_.find(prefix);
    if (it != stream_types_.end()) return it->second;
    // 回退名必须与 emit_struct(ScopedName(...)) 声明出来的名字**完全一致**：
    // 模块模式下结构体声明带入口前缀（l3SceneVS + MBVertexStream），
    // 而入口函数签名里的类型名同样要走前缀，否则会出现
    // "undefined identifier 'MBVertexStream'"。
    // 外部用 --stream-type 指定的名字是终名（类型取自模块外的 common/types.slang），
    // 不加前缀。
    return (module_mode_ && !entry_name_.empty()) ? entry_name_ + fallback : fallback;
  }

  const Shader& shader_;
  std::string stage_;
  std::string file_;
  // 模块化：入口点名字（空 = 单文件模式，用 main）与"是否为聚合模块的一部分"
  std::string entry_name_;
  bool module_mode_ = false;
  Diag* error_ = nullptr;
  TypeTable symbols_;
  // "块实例名.字段名" → GLSL 类型（push constant 成员），供 InferType 判定矩阵/向量
  TypeTable push_members_;  // "v.字段名" / "o.字段名" → GLSL 类型（in/out 接口变量），供 InferType 判定矩阵/向量。
  // 生成物把接口变量收进 struct，于是源码里的 `inNormal` 在产物里是 `v.inNormal`；
  // 但 InferType 处理的是 GLSL 原文，裸名已由 symbols_ 覆盖，这张表只在源码本身
  // 就写了成员访问时兜底（例如已经被改写成 `v.xxx` 的场景）。
  TypeTable interface_members_;
  // 模块模式下文件级全局常量的改名表：原始名 → 模块内唯一名（`kLightDir` →
  // `l3SceneFSkLightDir`）。只在 EmitGlobalConst 发射期填，供同一入口里后续
  // 全局常量的初始值引用它时改名用；不跨入口复用（每个入口自己的 Emitter）。
  std::map<std::string, std::string> global_rename_;
  // 用户辅助函数名 → 返回类型（`mat4 ModelToWorld()` 之类），供 InferType 判定
  TypeTable return_types_;
  std::vector<std::string> interface_blocks_;
  std::string input_struct_;
  std::string instance_struct_;   // 规则 V：拆流时的逐实例流 struct（未拆则空）
  // 规则 V：流前缀（"v"/"i"）→ 共享类型名，由 --stream-type 注入
  std::map<std::string, std::string> stream_types_;
  bool split_input_ = false;      // 顶点输入是否拆成 v / i 两个参数
  // 规则 I：GLSL 源里是否用了 gl_VertexIndex / gl_InstanceIndex。
  // 用到就各注入一个 uint 顶点属性（见 BuildInterfaceBlocks），不使用 push constant。
  bool has_vertex_id_ = false;
  bool has_instance_id_ = false;
  std::string output_struct_;
  std::vector<InterfaceVar> output_vars_;
  // 用到的子矩阵抽取辅助函数名集合（"MBMat2From"/"MBMat3From"/"MBMat4From"）。
  // 用集合而非若干个 bool：维度是通用的，不该每加一个维度就加一个成员。
  std::set<std::string> uses_mat_from_;

  // 本入口用到的辅助函数（模块模式下外层取并集用，见 EmitMatHelperDefs）
  std::set<std::string> emitted_mat_helpers_;
  // 正在输出辅助函数（非入口）── 决定 `return;` 要不要补 output
  bool in_helper_function_ = false;
};

}  // namespace

// ---------------------------------------------------------------- 文件与入口

namespace {

std::wstring Widen(const std::string& s) {
  if (s.empty()) return std::wstring();
  const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
  std::wstring w(static_cast<size_t>(n), L'\0');
  MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), n);
  return w;
}

bool UTF8FromWide(const std::wstring& w, std::string* out) {
  if (w.empty()) { out->clear(); return true; }
  const int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0,
                                    nullptr, nullptr);
  std::string s(static_cast<size_t>(n), '\0');
  WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), s.data(), n, nullptr,
                      nullptr);
  *out = s;
  return true;
}

// 路径一律按 UTF-8 进、宽字符出 —— 仓库路径里有中文时 fopen 会打不开
// ------------------------------------------------------------------ 产物编码
//
// **所有产物一律写 UTF-8（带 BOM）**。这一条是硬要求，不是风格：
//
//   本工具内部把源码当 UTF-8 字节串处理，注释里的中文原样透传。一旦产物落成
//   GBK（Windows 默认 ANSI 代码页），后果是**不可见但致命**的：
//     · 视觉上文件看着"正常"（编辑器按 GBK 解码），但每个中文字符是 2 个
//       GBK 字节，尾字节可能落在 0x40..0x7E —— 那正是 ASCII 字母的区间；
//     · 于是 `// 入口：GLSL 的 main() → Slang 的 [shader("vertex")] xxx`
//       这种注释行，GBK 字节被 slangc 按 UTF-8 严格解码时直接判非法，
//       换行符被吞掉，**后面的 [shader("vertex")] 属性整行并进了注释**；
//     · 症状极具误导性：slangc 报 `error[E30027]: member not found` 或
//       `undefined identifier`，指向的是被吞掉属性之后的上一行，看上去和
//       注释毫无关系。
//   实测（2026-11-13）：scene/pbr/sky/overlay/screen 五个模块全军覆没、
//   debug 一个没事 —— 差别就是产物里有没有中文注释。
//
//   带 BOM 是为了让工具链（slangc / CMake / 编辑器）无歧义地判定为 UTF-8；
//   UTF-8 BOM 对 slangc 是合法的（它按 UTF-8 解析，BOM 属于允许的前导字节）。
//   GLSL 源同样是 UTF-8（无 BOM），ReadFile 按字节读，不需要转码。
static const char kUtf8Bom[] = "\xEF\xBB\xBF";

bool ReadFile(const std::string& path, std::string* out) {
  std::ifstream in(Widen(path), std::ios::binary);
  if (!in) return false;
  std::ostringstream ss;
  ss << in.rdbuf();
  *out = ss.str();
  return true;
}

// 写文本产物：显式 UTF-8 + BOM（见上面的说明）
bool WriteFile(const std::string& path, const std::string& content) {
  std::ofstream out(Widen(path), std::ios::binary | std::ios::trunc);
  if (!out) return false;
  out.write(kUtf8Bom, 3);
  out.write(content.data(), static_cast<std::streamsize>(content.size()));
  return static_cast<bool>(out);
}

std::string BaseName(const std::string& path) {
  const size_t slash = path.find_last_of("/\\");
  return slash == std::string::npos ? path : path.substr(slash + 1);
}

// pbr_scene.vert → stage = "vertex"；后缀只认 .vert / .frag
bool StageFromPath(const std::string& path, std::string* stage) {
  if (path.size() >= 5 && path.compare(path.size() - 5, 5, ".vert") == 0) {
    *stage = "vertex";
    return true;
  }
  if (path.size() >= 5 && path.compare(path.size() - 5, 5, ".frag") == 0) {
    *stage = "fragment";
    return true;
  }
  return false;
}

void Usage() {
  std::fprintf(stderr,
               "用法:\n"
               "  单文件模式: mb_glsl2slang --out-dir DIR 源文件.vert|.frag ...\n"
               "  模块模式  : mb_glsl2slang --module-dir DIR\n"
               "  --out-dir DIR     生成的 .slang 写到这里（文件名 = 源文件名 + .slang）\n"
               "  --module-dir DIR  按「一个 .slang = 一条渲染风格管线」生成到 DIR\n"
               "                    源目录由 --shader-dir 指定（默认 DIR 的上级）\n"
               "  --shader-dir DIR  GLSL 源目录（模块模式用，默认 ../shaders 相对 module-dir）\n"
               "  源文件...         shaders/*.vert 或 shaders/*.frag（单文件模式）\n"
               "退出码 0 = 全部成功；1 = 至少一个失败（错误信息走 stderr，带行号）。\n");
}

// ---------------------------------------------------------------- 模块聚合
//
// 「一个 .slang = 一条渲染风格管线」：把同一管线的 VS/FS 放进一个文件，
// 公共类型（顶点流）提取到 common/types.slang 供多个模块 #include。
//
// 为什么不再一 GLSL 一文件：
//   1. 顶点输入必须按**流**拆成多个参数（`MeshVert v, InstAttr i`），拆出来的
//      类型要被 scene / pbr 两条管线**共用**，跨文件做不到定义唯一；
//   2. VS 输出与 FS 输入的 Varying 契约在同一文件里，编译器能直接查匹配；
//   3. 公共常量/函数（pxToNdc、PBR 基函数）只写一份，不再每文件重复。
//
// 分组依据是**顶点契约**而不是层级：l3_scene/l3_scene_textured 完全相同的
// 48B+112B 双流；pbr_scene 也是同样两条流；sky 零顶点输入；overlay 三条是
// 2D 像素坐标；screen 两条零输入程序化几何；debug 三条各有真实顶点流。

struct ModuleEntrySpec {
  const char* source;     // GLSL 源文件名：pbr_scene.vert
  const char* entry_name; // 生成的入口名：pbrSceneVS
};

struct ModuleSpec {
  const char* name;                      // 模块文件名（不含 .slang）：pbr
  const char* style;                     // 渲染风格（写进文件头注释）
  std::vector<ModuleEntrySpec> entries;
};

const std::vector<ModuleSpec>& ModuleSpecs() {
  static const std::vector<ModuleSpec> specs = {
      {"scene", "L3 实例化 3D 图元（48B 顶点流 + 112B 实例流）",
       {{"l3_scene.vert", "l3SceneVS"},
        {"l3_scene.frag", "l3SceneFS"},
        {"l3_scene_textured.vert", "l3SceneTexturedVS"},
        {"l3_scene_textured.frag", "l3SceneTexturedFS"}}},
      {"pbr", "移动端 PBR（与 scene 共用 MeshVert/InstAttr 契约）",
       {{"pbr_scene.vert", "pbrSceneVS"}, {"pbr_scene.frag", "pbrSceneFS"}}},
      {"sky", "方向背景 / 天空盒（零顶点输入，几何程序化生成）",
       {{"sky.vert", "skyVS"}, {"sky.frag", "skyFS"}}},
      {"overlay", "2D 覆盖层：UI / 图形 / 笔迹（像素坐标 + 立即模式）",
       {{"ui_overlay.vert", "uiOverlayVS"},
        {"ui_overlay.frag", "uiOverlayFS"},
        {"overlay2d.vert", "overlay2dVS"},
        {"overlay2d.frag", "overlay2dFS"},
        {"stroke_ribbon.vert", "strokeRibbonVS"},
        {"stroke_ribbon.frag", "strokeRibbonFS"}}},
      {"screen", "屏幕空间程序化几何（零顶点输入，几何由索引推导）",
       {{"fullscreen.vert", "fullscreenVS"},
        {"fullscreen.frag", "fullscreenFS"},
        {"l2_scene.vert", "l2SceneVS"},
        {"l2_scene.frag", "l2SceneFS"}}},
      {"debug", "调试与自检管线（三条各有独立真实顶点流）",
       {{"cube.vert", "cubeVS"},
        {"cube.frag", "cubeFS"},
        {"pixel_regression.vert", "pixelRegressionVS"},
        {"pixel_regression.frag", "pixelRegressionFS"},
        {"solid.vert", "solidVS"},
        {"solid.frag", "solidFS"}}},
      // t26:参数类常数走 uniform buffer 的通道探针。
      //
      // 单独一个模块而不是塞进 debug:它服务的是"UBO 通道成立"这一件事,
      // 不是调试管线的一部分;混进去会让下一次读 debug.slang 的人以为
      // 那里真有一支 UBO 渲染路径。
      {"ubo_probe", "t26 探针:参数类常数经 uniform buffer 到达 GPU(零 push constant)",
       {{"ubo_probe.vert", "uboProbeVS"}, {"ubo_probe.frag", "uboProbeFS"}}},
  };
  return specs;
}

// common/types.slang：顶点流类型定义唯一来源。
//
// 为什么必须提取出来：scene.slang 与 pbr.slang 的顶点流必须**逐字节一致**
// （同一个 Model 的顶点数据要能被两条管线共用），而 stride 里含**对齐填充**，
// 不是成员大小之和（48 = 12+12+16+8 恰好无填充，但 112 = 64+16+16+16 是
// 逐实例的 7 个 vec4）。定义只有一份才不会漂。
bool WriteCommonTypes(const std::string& path, std::string* error) {
  std::string t;
  t += "// 由 MagicBlocks/tools/mb_glsl2slang 自动生成，请勿手改。\n";
  t += "//\n";
  t += "// 顶点流类型的唯一来源。scene.slang 与 pbr.slang 都 #include 本文件，\n";
  t += "// 保证同一个 Model 的顶点数据在两条管线里 stride 逐字节一致。\n";
  t += "//\n";
  t += "// 注意：这里的 [[vk::location]] 是**唯一权威**，引擎那边的 CPU 结构体\n";
  t += "// 必须与之一一对应（见 magicblocks_shader_reflection.h 的 CPU 结构体映射）。\n";
  t += "\n";
  t += "// 逐顶点流（binding 0，stride 48）。\n";
  t += "// CPU 侧对应 primitives::Vertex：position(12) + normal(12) + color(4, 归一化 RGBA8) + uv(8)。\n";
  t += "// color 在 CPU 是 4 字节打包格式，这里声明 float4 是为了让 shader 按 0..1 用起来自然；\n";
  t += "// 装配器按什么格式解码由**管线的顶点布局**决定（struct Vertex 与反射对账），不由这里决定。\n";
  t += "//\n";
  t += "// ★ 这里**不能**用 [[vk::format]] 声明存储宽度：本项目的 Slang 版本\n";
  t += "//   （2026.13.1）不产生 Format 装饰（571）—— `[[vk::format(...)]]` 是 E31000\n";
  t += "//   unknown attribute，`[format(\"rgba8\")]` 只影响图像格式、顶点输入上被忽略。\n";
  t += "//   实测过全部写法，产物里一条 OpDecorate Format 都没有。\n";
  t += "//   存储宽度的事实来源因此是 **CPU 结构体**（include/magicblocks/primitives/\n";
  t += "//   mesh.h 的 Vertex.color 是 uint8_t[4]），由 L1 的\n";
  t += "//   reflect::validate_vertex_layout 与反射出的位置/顺序对账。\n";
  t += "struct MeshVert {\n";
  t += "    [[vk::location(0)]] float3 inPosition;\n";
  t += "    [[vk::location(1)]] float3 inNormal;\n";
  t += "    [[vk::location(2)]] float4 inColor;\n";
  t += "    [[vk::location(3)]] float2 inUv;\n";
  t += "};\n";
  t += "\n";
  t += "// 逐实例流（binding 1，stride 112，instance step）。\n";
  t += "// scene 与 pbr 都必须声明它，即使某个入口暂时不读材质 —— 顶点流契约要一致。\n";
  t += "struct InstAttr {\n";
  t += "    [[vk::location(4)]] float4 inModel0;\n";
  t += "    [[vk::location(5)]] float4 inModel1;\n";
  t += "    [[vk::location(6)]] float4 inModel2;\n";
  t += "    [[vk::location(7)]] float4 inModel3;\n";
  t += "    [[vk::location(8)]] float4 inBaseColor;\n";
  // 材质槽位只有**两个** vec4：location 9 = (emissive.xyz, roughness)，
  // location 10 = (metallic, max_relief)，其余是 CPU 侧 padding。
  // 这与 batch.h 的 InstanceAttribs（112B：model 64 + base_color 16 + 2×16）、
  // 各 .vert 源码的 location 4..10 声明逐字节一致。早先这里多拆了一个
  // location 11，使实例流膨胀到 128B，与 CPU 侧 112B 步长错位 —— 这正是几何
  // 炸开的成因之一。（当时的 kStreamContracts 表已整份删除，见 mb_shader_tool.cpp。）
  t += "    [[vk::location(9)]] float4 inMaterial;\n";
  t += "    [[vk::location(10)]] float4 inMaterial2;\n";
  t += "};\n";
  if (!WriteFile(path, t)) {
    *error = "写不出 " + path;
    return false;
  }
  return true;
}

// 从 GLSL 源路径推 stage
std::string StageOf(const std::string& src) {
  return (src.size() >= 5 && src.compare(src.size() - 5, 5, ".frag") == 0) ? "fragment" : "vertex";
}

// 模块级声明去重。body 是单个入口生成的 Slang 片段，里面文件级声明与入口函数
// 混在一起：struct 声明、`[[vk::binding]]` 描述符、`static` 全局常量、push constant
// 实例、以及 [shader(...)] 标记的入口函数。
//
// 判据只看**顶格**的声明（缩进为 0 的行），函数体内部一律不动 —— 那里同名变量
// 是合法的作用域内遮蔽，去重会改语义。
//
// 名字的取法按行首形态分流：
//   struct X { ... };              → 名字是 X
//   [[vk::binding...]] T name;     → 名字是行末标识符（跳过 `[...]` 里的内容）
//   [[vk::push_constant]] CB<T> n; → 同上
//   static T name[...] = ...;      → 名字是 T 之后、`[` 或 `=` 或 `;` 之前那个标识符
//   [shader("...")]                → 入口函数：名字在下一行的返回类型之后，不记账
//                                     （入口名重复由 slangc 自己报，且它给的错误
//                                      信息比这里能编的更准）
//
// 返回处理后的片段。遇到同名异义时置 *ok = false 并打印两处来源。
static std::string DedupModuleDecls(const std::string& body, const ModuleEntrySpec& ent,
                                    std::map<std::string, std::string>* seen, bool* ok) {
  std::string result;
  size_t pos = 0;
  bool prev_was_shader_attr = false;
  while (pos < body.size()) {
    const size_t nl = body.find('\n', pos);
    const size_t end = (nl == std::string::npos) ? body.size() : nl + 1;
    std::string line = body.substr(pos, end - pos);
    pos = end;

    const bool top_level = !line.empty() && line[0] != ' ' && line[0] != '\t';
    if (!top_level) {
      result += line;
      continue;
    }
    // 入口函数：上一行是 [shader(...)] 属性，这一行是签名 —— 不改不记
    if (prev_was_shader_attr) {
      prev_was_shader_attr = false;
      result += line;
      continue;
    }
    std::string trimmed = line;
    while (!trimmed.empty() && (trimmed.back() == '\n' || trimmed.back() == '\r')) {
      trimmed.pop_back();
    }
    if (trimmed.rfind("[shader(", 0) == 0) {
      prev_was_shader_attr = true;
      result += line;
      continue;
    }

    std::string name;
    if (trimmed.rfind("struct ", 0) == 0) {
      const size_t sp = trimmed.find(' ', 7);
      name = trimmed.substr(7, sp == std::string::npos ? std::string::npos : sp - 7);
      // struct 声明要连花括号体一起记账，单行不够 —— 这里只做"名字级"去重：
      // 名字已出现过且首份是同一 struct 定义，就整段跳过。
      if (!name.empty() && seen->count(name)) {
        const std::string& first = (*seen)[name];
        if (first == trimmed) {
          // 跳过 struct 体直到匹配的 "};"
          while (pos < body.size()) {
            const size_t nl2 = body.find('\n', pos);
            const size_t e2 = (nl2 == std::string::npos) ? body.size() : nl2 + 1;
            const std::string l2 = body.substr(pos, e2 - pos);
            pos = e2;
            std::string t2 = l2;
            while (!t2.empty() && (t2.back() == '\n' || t2.back() == '\r')) t2.pop_back();
            if (t2 == "};") break;
          }
          continue;
        }
        std::fprintf(stderr,
                     "%s: 错误: 模块内重复声明 'struct %s' 且内容不同（另一处来自本模块首个"
                     "同名声明的入口）。模块内所有文件级声明都带入口前缀，出现同名说明"
                     "该入口被重复收录，请检查 --module-dir 的入口表。\n",
                     ent.source, name.c_str());
        *ok = false;
        continue;
      }
      seen->emplace(name, trimmed);
      // struct 体原样输出
      result += line;
      while (pos < body.size()) {
        const size_t nl2 = body.find('\n', pos);
        const size_t e2 = (nl2 == std::string::npos) ? body.size() : nl2 + 1;
        const std::string l2 = body.substr(pos, e2 - pos);
        pos = e2;
        result += l2;
        std::string t2 = l2;
        while (!t2.empty() && (t2.back() == '\n' || t2.back() == '\r')) t2.pop_back();
        if (t2 == "};") break;
      }
      continue;
    }

    // 描述符 / push 实例 / 全局常量：取行末或赋值前的标识符
    if (!trimmed.empty() && trimmed.back() == ';') {
      std::string s = trimmed;
      // 去掉尾部分号，再剥掉可能的 "= ..."（全局常量）与 "[...]"(数组维、属性)
      s.pop_back();
      const size_t eq = s.find('=');
      if (eq != std::string::npos) s = s.substr(0, eq);
      while (!s.empty() && s.back() == ' ') s.pop_back();
      size_t b = s.size();
      while (b > 0 && (std::isalnum(static_cast<unsigned char>(s[b - 1])) || s[b - 1] == '_')) --b;
      name = s.substr(b);
      // `float2 kCorners[6]` → 名字在 `[` 之前
      if (name.empty() || !std::isalpha(static_cast<unsigned char>(name[0]))) name.clear();
    }
    if (name.empty()) {
      result += line;
      continue;
    }
    const auto it = seen->find(name);
    if (it != seen->end()) {
      if (it->second == trimmed) continue;   // 逐字节相同的重复声明，丢一份
      std::fprintf(stderr,
                   "%s: 错误: 模块内重复声明 '%s' 且内容不同：\n  本处：%s\n  先前：%s\n"
                   "模块内文件级声明都带入口前缀，出现同名基本等于该入口被重复收录。\n",
                   ent.source, name.c_str(), trimmed.c_str(), it->second.c_str());
      *ok = false;
      continue;
    }
    seen->emplace(name, trimmed);
    result += line;
  }
  return result;
}

bool RunModuleMode(const std::string& module_dir, const std::string& shader_dir,
                   const std::map<std::string, std::string>& stream_types) {
  std::error_code ec;
  std::filesystem::create_directories(Widen(module_dir + "/common"), ec);
  if (ec) {
    std::fprintf(stderr, "错误: 建不出输出目录 '%s'\n", module_dir.c_str());
    return false;
  }
  std::string err;
  if (!WriteCommonTypes(module_dir + "/common/types.slang", &err)) {
    std::fprintf(stderr, "错误: %s\n", err.c_str());
    return false;
  }
  std::fprintf(stderr, "  common/types.slang 已生成\n");

  bool ok = true;
  for (const ModuleSpec& mod : ModuleSpecs()) {
    std::string out;
    out += "// 由 MagicBlocks/tools/mb_glsl2slang 自动生成，请勿手改。\n";
    out += "//\n";
    out += "// 模块：" + std::string(mod.name) + ".slang\n";
    out += "// 渲染风格：" + std::string(mod.style) + "\n";
    out += "//\n";
    out += "// 一个 .slang = 一条渲染风格管线：本文件里同时包含该管线的 VS 与 FS 入口点，\n";
    out += "// 用 [shader(\"vertex\")] / [shader(\"fragment\")] 区分。这样 VS 输出与 FS 输入\n";
    out += "// 的 Varying 契约在同一编译单元内，编译器能直接查匹配。\n";
    out += "//\n";
    out += "// 转换规则见 tools/mb_glsl2slang.cpp 的文件头（规则 M / A / S / B / P / E / G / I / L / V）。\n";
    out += "// **只做语法翻译，不改算式**：矩阵乘法按规则 M 映射成 mul()（两个操作数对调，\n";
    out += "// 因为 slangc 的 mul 把第一个实参当右操作数 —— 实测见 EmitMul 注释），内建函数只改名不换参。\n";
    out += "\n";
    if (std::string(mod.name) == "scene" || std::string(mod.name) == "pbr") {
      out += "#include \"common/types.slang\"\n\n";
    }

    std::string tail;   // 入口点函数体
    std::set<std::string> mat_helpers;   // 全模块用到的子矩阵辅助函数（并集）
    // 已出现过的文件级声明名（struct / 实例 / 描述符 / 全局常量）。
    // 模块模式下这些名字都带入口前缀，正常情况下不会撞；这里额外做**模块层去重**，
    // 是给"两个入口前缀化后仍然同名"这种真·重复兜底 —— 同名同义（逐字节相同的
    // 声明重复出现）只保留一份，同名异义的直接在转换期报错，绝不静默吞掉。
    //
    // 为什么必须去重而不是盲信前缀：push constant 的结构名/实例名由 GLSL 源里的
    // 块名决定，前缀化后仍是 `<entry><块名>`；一旦同一个 GLSL 文件出现在两个
    // 入口里、或者某个入口的源被 --module-dir 重复收录，就会产出两份同名声明，
    // slangc 报 error[E30200] conflicting declaration 且**只给第 2 份的位置**，
    // 排查起来要从模块头翻到模块尾。
    std::map<std::string, std::string> seen_decls;   // 名 → 首次出现的声明原文
    for (const ModuleEntrySpec& ent : mod.entries) {
      const std::string src_path = shader_dir + "/" + ent.source;
      std::string text;
      if (!ReadFile(src_path, &text)) {
        std::fprintf(stderr, "%s: 错误: 读不到 GLSL 源\n", ent.source);
        ok = false;
        continue;
      }
      std::vector<Token> tokens;
      Diag error;
      Shader shader;
      bool failed = !Lex(text, ent.source, &tokens, &error);
      if (!failed) {
        Parser parser(std::move(tokens), ent.source);
        if (!parser.ParseShader(&shader, &error)) failed = true;
      }
      std::string body;
      if (!failed) {
        Emitter emitter(shader, StageOf(ent.source), ent.source, ent.entry_name, true);
        emitter.SetStreamTypes(stream_types);
        body = emitter.Emit(&error);
        if (body.empty()) {
          failed = true;
        } else {
          // 子矩阵辅助函数的定义由模块层统一生成一次（各入口的并集），
          // 否则同一模块里会重复定义，撞 E30201 "already has a body"。
          mat_helpers.insert(emitter.MatHelpersUsed().begin(), emitter.MatHelpersUsed().end());
        }
      }
      if (failed) {
        std::fprintf(stderr, "%s:%d: 错误: %s\n", error.file.c_str(), error.line,
                     error.message.c_str());
        ok = false;
        continue;
      }
      // 模块层去重：按"声明名 → 原文"记账。逐字节相同 ⇒ 真的重复，丢一份；
      // 不同 ⇒ 同名异义，报错指出两个来源，人类才知道该改哪。
      body = DedupModuleDecls(body, ent, &seen_decls, &ok);
      tail += "\n" + body;
    }
    // 辅助函数定义插在**所有入口之前**：Slang 不要求先声明后使用同一文件内的函数，
    // 但排在前面更易读，且与单文件模式的位置一致。
    Emitter::EmitMatHelperDefs(mat_helpers, &out);
    out += tail;
    const std::string dst = module_dir + "/" + mod.name + ".slang";
    if (!WriteFile(dst, out)) {
      std::fprintf(stderr, "错误: 写不出 '%s'\n", dst.c_str());
      ok = false;
      continue;
    }
    std::fprintf(stderr, "  %s (%zu 字节, %zu 个入口)\n", dst.c_str(), out.size(),
                 mod.entries.size());
  }
  return ok;
}

}  // namespace

// 注意：这里是窄字符 main + 显式 UTF-8 转宽字符，不用 wmain。
//   * 工具链里所有路径都由 CMake 以 UTF-8 传进来；
//   * 用 wmain 会让 CMake/CTest 里对参数的断言变复杂，且 MSVC 下 wmain 需要额外 /entry。
int main(int argc, char** argv) {
  std::string out_dir;
  std::string module_dir;
  std::string shader_dir;
  std::map<std::string, std::string> stream_types;
  std::vector<std::string> sources;
  for (int i = 1; i < argc; ++i) {
    const std::string arg = argv[i];
    if (arg == "--out-dir" && i + 1 < argc) {
      out_dir = argv[++i];
    } else if (arg == "--module-dir" && i + 1 < argc) {
      module_dir = argv[++i];
    } else if (arg == "--shader-dir" && i + 1 < argc) {
      shader_dir = argv[++i];
    } else if (arg == "--stream-type" && i + 1 < argc) {
      // 形如 v=MeshVert,i=InstAttr：流前缀 → 共享类型名（见 CONVENTIONS 第五节）
      std::string spec = argv[++i];
      size_t start = 0;
      while (start <= spec.size()) {
        const size_t comma = spec.find(',', start);
        const std::string item =
            spec.substr(start, comma == std::string::npos ? std::string::npos : comma - start);
        const size_t eq = item.find('=');
        if (eq == std::string::npos || eq == 0 || eq + 1 >= item.size()) {
          std::fprintf(stderr, "错误: --stream-type 需要 '前缀=类型名' 形式，得到 '%s'\n",
                       item.c_str());
          return 1;
        }
        stream_types[item.substr(0, eq)] = item.substr(eq + 1);
        if (comma == std::string::npos) break;
        start = comma + 1;
      }
    } else if (arg == "--help" || arg == "-h") {
      Usage();
      return 0;
    } else if (arg.size() > 1 && arg[0] == '-') {
      std::fprintf(stderr, "错误: 不认识的选项 '%s'\n", arg.c_str());
      Usage();
      return 1;
    } else {
      sources.push_back(arg);
    }
  }
  if (!module_dir.empty()) {
    if (shader_dir.empty()) shader_dir = module_dir + "/../";
    return RunModuleMode(module_dir, shader_dir, stream_types) ? 0 : 1;
  }
  if (out_dir.empty() || sources.empty()) {
    Usage();
    return 1;
  }
  std::error_code ec;
  std::filesystem::create_directories(Widen(out_dir), ec);
  if (ec) {
    std::fprintf(stderr, "错误: 建不出输出目录 '%s'\n", out_dir.c_str());
    return 1;
  }

  bool ok = true;
  for (const std::string& src_path : sources) {
    const std::string file = BaseName(src_path);
    std::string stage;
    if (!StageFromPath(src_path, &stage)) {
      std::fprintf(stderr, "%s:0: 错误: 只接受 .vert / .frag 源文件\n", file.c_str());
      ok = false;
      continue;
    }
    std::string text;
    if (!ReadFile(src_path, &text)) {
      std::fprintf(stderr, "%s:0: 错误: 读不到源文件\n", file.c_str());
      ok = false;
      continue;
    }

    std::vector<Token> tokens;
    Diag error;
    Shader shader;
    bool failed = false;
    if (!Lex(text, file, &tokens, &error)) {
      failed = true;
    } else {
      Parser parser(std::move(tokens), file);
      if (!parser.ParseShader(&shader, &error)) failed = true;
    }
    std::string slang;
    if (!failed) {
      Emitter emitter(shader, stage, file);
      slang = emitter.Emit(&error);
      if (slang.empty()) failed = true;
    }
    if (failed) {
      std::fprintf(stderr, "%s:%d:%d: 错误: %s\n", error.file.c_str(), error.line, error.col,
                   error.message.c_str());
      ok = false;
      continue;
    }
    const std::string dst_path = out_dir + "/" + file + ".slang";
    if (!WriteFile(dst_path, slang)) {
      std::fprintf(stderr, "%s:0: 错误: 写不出 '%s'\n", file.c_str(), dst_path.c_str());
      ok = false;
      continue;
    }
    std::fprintf(stderr, "  %s -> %s (%zu 字节)\n", file.c_str(), dst_path.c_str(), slang.size());
  }
  return ok ? 0 : 1;
}
