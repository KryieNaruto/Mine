#!/usr/bin/env python3
"""GLSL 基线差分：验证 GLSL → Slang 转换没有改变矩阵乘法的语义。

============================================================================
为什么需要这个工具（先读这段，别绕过它去改代码）
============================================================================

矩阵转置是本项目踩过的**最贵**的一次坑：
    mul(m, v)  在 Slang 里等于 mᵀ·v （不是 m·v）
转换器曾经写成 `mul(M, v)`，于是所有世界矩阵被静默转置。而这一整类错误：

    * 编译通过（0 error / 0 warning）
    * spirv-val 通过
    * 只有画面错

**编译器给不了任何提示。** 所以必须有一道机器检查 —— 靠人眼看不出来。

为什么拿 glslc 产物当基线（而不是"转换器自己打标记再断言标记"）：
    标记和 bug 同构 —— 标记打错了，断言就跟着错，两者一起放过真正的错误。
而 `build-slang/equiv_out/*.glsl.spv` 是**像素回归过的既有正确行为**，
不依赖转换器的任何假设，是唯一"外部"的判据。

============================================================================
两道防线（两道都要过）
============================================================================

① 指令形态（快，能定位到具体哪条）
   抽出两边的 `OpMatrixTimes* / OpVectorTimes*` 序列，比对：
     - 指令种类
     - **矩阵在哪一侧**（关键！）
   只比指令种类是不够的：`OpMatrixTimesMatrix %a %b` 与 `%b %a` 种类相同、
   序列相同，但数学结果互为转置 —— 正是这次坑的形状。

② 数值指纹（权威，不可欺骗）
   给矩阵填不对称的可区分值（m[i][j] = i*10+j），向量填 (1,0,0,0)。
   GLSL 的 `M*v` 必然得到第 0 列；若得到第 0 行，就是被转置了。
   指令形态可能被"看起来对"骗过，数值不会。

============================================================================
白名单机制（这是本工具的安全阀，也是最容易被误用的地方）
============================================================================

**任何未列入白名单的差异都算失败。**

不能写成"差一条就放过"。静默的等价性判断迟早会放过真正的语义差异 ——
因为将来出现真错误时，它看起来和上次那个"已知无害差异"一模一样。

**粒度是 (源文件, 入口, 指令) 三元组，不是整文件。**
整文件豁免会掩盖同一文件里新出现的真实差异：pbr_scene.frag 现在有一条已知的
`* kDirectIntensity`(=1.0) 折叠差异，若按文件豁免，将来有人在**同一个文件**里
引入真正的矩阵乘法错误，diff 会因为"这个文件已豁免"而放行 ——
一条白名单就变成了一张空白支票。

每条白名单必须写明：
    - 匹配什么（源文件、入口、指令种类）
    - **为什么等价**（不是"看起来差不多"，是要真的恒等）
    - 指向证据（源文件行号 / 常量定义）

加白名单条目的门槛：你必须能证明它**对所有输入**都恒等，
而不是"这次跑出来一样"。没有 reason 的条目等于永久后门，三个月后没人敢删。

**豁免条数每次都会打印。** N 变化时人要能看见 ——
某次从 1 条涨到 5 条，那就是"检查在被慢慢架空"的信号。

============================================================================
自检（`--self-test`）：证明这个检查器**真的会报错**
============================================================================

一个从来没有输出过 FAIL 的检查器，**没有证据证明它有效**。
它可能一直 PASS，而判据本身是坏的。

本工具开发时就发生过这种事：最初 `build_id_roles` 只追 OpLoad /
OpCompositeConstruct，导致某条指令一侧是 "unknown"。若两侧都 unknown，
一次转置就变成"两边一模一样"，静默漏过。

所以 `--self-test` 反向验证：把每个入口里第一条**矩阵指令**的两个操作数对调
（这正是 `mul(M,v)` 写成 `mul(v,M)` 的真实错误形态），要求 **100% 检出**。
漏检的入口就是将来静默出错的地方。

注意变异只对矩阵指令做：`OpVectorTimesScalar` 是可交换的，对调操作数
不改变任何数值，拿它做变异会产生假警报。

============================================================================
CI 用法
============================================================================

    python tools/check_matrix_baseline.py \
        --glsl-dir <glslc 产物目录> --slang-dir <slangc 产物目录>

退出码：0=全部通过；1=有差异；2=环境/输入问题。
**CI 里 1 和 2 都必须当失败** —— 2 表示这次检查没有真正执行，
当成通过就等于静默放过。

两侧产物**都不经过 mb_glsl2slang**：GLSL 侧由 glslc 直接编原 GLSL，
Slang 侧是转换器的产物。CI 的价值就是独立校验转换器，不能依赖被校验者。
============================================================================
"""

from __future__ import annotations

import argparse
import re
import subprocess
import sys
from dataclasses import dataclass, field
from pathlib import Path

# ---------------------------------------------------------------- 配置

MATRIX_OP_RE = re.compile(r"Op(MatrixTimesVector|VectorTimesMatrix|MatrixTimesMatrix)\b")
# 任何"向量/矩阵 × 标量"指令都可能因常量折叠出现或消失，统一交给白名单判定。
SCALAR_OP_RE = re.compile(r"Op(VectorTimesScalar|MatrixTimesScalar|MatrixTimesScalar)\b")


def find_tool(name: str, env_var: str) -> str:
    """按 环境变量 → VULKAN_SDK 的顺序找外部工具，找不到就明确报错。"""
    import os

    exe = name + (".exe" if os.name == "nt" else "")
    for root in (os.environ.get(env_var), os.environ.get("VULKAN_SDK")):
        if root:
            p = Path(root) / "Bin" / exe
            if p.is_file():
                return str(p)
    raise SystemExit(
        f"找不到 {exe}。请设 {env_var} 或 VULKAN_SDK 指向 Vulkan SDK 根目录"
        f"（其中应有 Bin/{exe}）。"
    )


@dataclass(frozen=True)
class MatrixOp:
    """一条矩阵运算指令，带上"矩阵在哪一侧"的判定。

    这是本工具的核心数据结构。为什么不能只存 opcode：
    `OpMatrixTimesMatrix %a %b` 与 `%b %a` 的 opcode 完全相同，
    但数学结果互为转置。必须额外记录两侧的**角色**才能区分。
    """

    opcode: str  # MatrixTimesVector / VectorTimesMatrix / MatrixTimesMatrix
    lhs_role: str  # "matrix" / "vector" / "unknown"
    rhs_role: str

    def __str__(self) -> str:
        return f"{self.opcode}({self.lhs_role} * {self.rhs_role})"


@dataclass
class WhitelistEntry:
    """一条显式的、有理由的允许差异。

    粒度是 (source, entry, opcode) 三元组 —— 见 WHITELIST 上方的说明。
    每条都必须能回答："为什么它对**所有输入**都恒等？"
    没有 reason 的豁免条目等于永久后门，三个月后没人敢删。
    """

    name: str
    source: str  # 匹配哪个源文件（不含 .vert/.frag 扩展名的基本名）
    entry: str  # 匹配哪个入口；空串 = 该文件的任一入口（见 WHITELIST 说明）
    opcode: str  # 哪条多余的指令
    reason: str  # 为什么数值恒等
    evidence: str  # 指向源文件行号或常量定义


# ---------------------------------------------------------------- 白名单
#
# ★ 加条目之前请读文件头。默认**不加** —— 不能证明恒等就让它报红。
#
# ★★ 粒度是 (源文件, 入口, 指令) **三元组**，不是整文件。
#    理由比"防止滥用"更硬一条：**整文件豁免会掩盖同一文件里新出现的真实差异**。
#    pbr_scene.frag 现在有一条已知的 `* kDirectIntensity`(=1.0) 折叠差异；
#    若按文件豁免，将来有人在**同一个文件**里引入真正的矩阵乘法错误，
#    diff 会因为"这个文件已豁免"而放行 —— 一条白名单变成一张空白支票。
#    三元组粒度下，同文件的**其他**入口/指令仍然受检。
#
#    关于 entry 字段：目前产物的 SPIR-V 里没有稳定的入口名可提取
#    （glslc / slangc 都只写 "main"），所以这里留空串表示"该文件的任一入口"。
#    等到 CI 能拿到真实入口名（反射头里有），再逐条收紧到具体入口 ——
#    在那之前，**宁可粒度粗一档也不要假装精确**。
WHITELIST: list[WhitelistEntry] = [
    WhitelistEntry(
        name="kDirectIntensity",
        source="pbr_scene.frag",
        entry="",
        opcode="VectorTimesScalar",
        reason=(
            "常量折叠时机差异：GLSL 源第 262 行 `* kDirectIntensity`，而该常量在"
            "第 104 行定义为 1.0。乘以 1.0 对**任何输入**都恒等（x*1.0 == x，"
            "浮点下也严格成立，除 -0.0 的符号位外无数值影响，而该值不参与任何"
            "符号敏感运算）。glslc 在编译期把它折掉，新转换器保留了显式乘法，"
            "于是 VectorTimesScalar 多出一条。数值完全等价。"
        ),
        evidence="shaders/pbr_scene.frag:104 (const float kDirectIntensity = 1.0) 与 :262 (用法)",
    ),
    WhitelistEntry(
        name="half_extent_const_fold",
        source="fullscreen.vert",
        entry="",
        opcode="VectorTimesScalar",
        reason=(
            "常量折叠时机差异：源第 46 行 `cell = vec2(1.0/float(4u), ...)`（4 是 "
            "const uint kCols），第 49 行 `half_extent = cell * 0.42`。"
            "glslc 保留 `VectorTimesScalar(cell, 0.42)` 一条；slangc 把它整条折叠成"
            "`OpConstantComposite(0.104999997, 0.104999997)`，于是 VectorTimesScalar 少一条。"
            "恒等论证：cell 的两个分量都严格等于 0.25（1/4 在二进制浮点里精确），"
            "而 0.25 是 2 的幂 —— 乘以 0.25 只改指数、不改尾数，无舍入。"
            "所以 `f(0.25*0.42)` 是 0.42 舍入成 float 之后再一次精确缩放，"
            "slangc 折叠出的 0x3dd70a3d 与按 glslc 路径逐条算出的值逐位相同。"
            "后续用法只有 `corner * half_extent`（第 52 行），corner 取自 kCorners，"
            "分量为 ±1.0，乘 ±1 同样精确。故对**所有** corner 取值逐位恒等。"
        ),
        evidence=(
            "shaders/fullscreen.vert:46 (cell=1/4) 与 :49 (cell*0.42) 与 :52 (用法)；"
            "实测 build-slang/_pbcheck/fold_equiv.py：cell=0.25, 0.25*0.42 位模式 0x3dd70a3d "
            "与产物常量 float_0_104999997 一致，corner=±1 两条路径逐位相同"
        ),
    ),
    WhitelistEntry(
        name="half_extent_const_fold",
        source="l2_scene.vert",
        entry="",
        opcode="VectorTimesScalar",
        reason="与 fullscreen.vert 同构：本文件的 cell/half_extent/corner 三行是从同一模板复制的，折叠结论完全一致。",
        evidence=(
            "shaders/l2_scene.vert:38 (cell=1/4) 与 :41 (cell*0.42) 与 :44 (用法)；"
            "实测产物 rm/l2_scene.vert.slang.spv 中 `%167 = OpConstantComposite %v2float "
            "%float_0_104999997 %float_0_104999997`，用于 `%68 = OpFMul %v2float %corner %167`"
        ),
    ),
]


def whitelist_hits(source: str, entry: str, opcode: str) -> list[WhitelistEntry]:
    """返回匹配这条差异的所有白名单条目。

    entry 为空串表示"该文件的任一入口"（见 WHITELIST 上方的说明）。
    """
    return [
        w
        for w in WHITELIST
        if w.source == source
        and (w.entry == "" or w.entry == entry)
        and w.opcode == opcode
    ]


# ---------------------------------------------------------------- SPIR-V 解析


def disassemble(spirv_dis: str, path: Path) -> list[str]:
    out = subprocess.run(
        [spirv_dis, str(path)], capture_output=True, text=True, encoding="utf-8", errors="replace"
    )
    if out.returncode != 0:
        raise SystemExit(f"spirv-dis 失败: {path}\n{out.stderr}")
    return out.stdout.splitlines()


def parse_type_map(lines: list[str]) -> dict[str, str]:
    """从 OpType* 声明里建 ID → 类型类别的映射。

    要能回答"这个 ID 是矩阵还是向量"。矩阵的 ID 往往直接来自
    OpLoad / OpCompositeConstruct，所以还要把"谁产生了这个 ID"追一层。
    """
    types: dict[str, str] = {}
    matrix_types: set[str] = set()
    vector_types: set[str] = set()
    for ln in lines:
        m = re.match(r"\s*(%\w+) = OpTypeMatrix\s+", ln)
        if m:
            matrix_types.add(m.group(1))
        m = re.match(r"\s*(%\w+) = OpTypeVector\s+", ln)
        if m:
            vector_types.add(m.group(1))
    return {"matrix_types": matrix_types, "vector_types": vector_types}  # type: ignore[return-value]


def build_id_roles(lines: list[str]) -> dict[str, str]:
    """ID → "matrix" / "vector" / "unknown"。

    ===== 为什么要追这么深（实测踩过的坑）=====
    最初只追 OpLoad / OpCompositeConstruct，结果 cube.vert 的中间那条指令
    报成 `MatrixTimesVector(matrix * unknown)` —— 右侧是 OpMatrixTimesVector
    的**结果**（`%25`），而 `%25` 的类型是通过 `OpTypeMatrix` → 矩阵类型的
    间接关系得出的，原来的写法没覆盖，于是判定成 unknown。

    这很危险：转置检测**正是靠两侧角色**来分辨 `matrix*vector` 与
    `vector*matrix`。一旦某侧是 unknown，`M*v` 与 `v*M` 就都成了
    `matrix*unknown` / `unknown*matrix`，两者**恰好仍能区分**；但如果
    **两侧都 unknown**，一次转置就变成了"两边一模一样"，静默漏过。

    所以这里要覆盖 SPIR-V 里所有"产生值"的指令形态：
      - 有显式 result-type 的（OpLoad / OpCompositeConstruct / OpMatrixTimes* …）
      - OpAccessChain / OpInBoundsAccessChain：结果类型是**指针**，
        要先经 OpTypePointer 剥一层拿到指向的类型
    """
    declared: dict[str, str] = {}  # 类型 ID → matrix/vector
    pointer_to: dict[str, str] = {}  # 指针类型 ID → 指向的类型 ID
    result_type_of: dict[str, str] = {}  # 值 ID → 类型 ID

    for ln in lines:
        # ---- 类型声明
        m = re.match(r"\s*(%\w+) = OpTypeMatrix\s+", ln)
        if m:
            declared[m.group(1)] = "matrix"
            continue
        m = re.match(r"\s*(%\w+) = OpTypeVector\s+", ln)
        if m:
            declared[m.group(1)] = "vector"
            continue
        # %p = OpTypePointer <storage> <pointee>
        m = re.match(r"\s*(%\w+) = OpTypePointer\s+\w+\s+(%\w+)", ln)
        if m:
            pointer_to[m.group(1)] = m.group(2)
            continue
        # ---- 产生值的指令：`%id = Op<Something> <result-type> ...`
        #
        # 统一按"第一个 %token 是结果类型"来取，覆盖 OpLoad / OpCompositeConstruct /
        # OpMatrixTimes* / OpVectorTimes* / OpFMul / OpDot" 等绝大多数指令。
        # 例外（结果类型的语义不同）单独处理：AccessChain 系列给出的是指针类型。
        m = re.match(r"\s*(%\w+) = Op(InBounds)?AccessChain\s+(%\w+)", ln)
        if m:
            # 存**指针类型**，取 role 时再剥一层
            result_type_of[m.group(1)] = m.group(3)
            continue
        m = re.match(r"\s*(%\w+) = Op\w+\s+(%\w+)", ln)
        if m:
            result_type_of[m.group(1)] = m.group(2)
            continue

    def role(vid: str) -> str:
        t = result_type_of.get(vid)
        if t is None:
            return "unknown"
        # 指针：剥一层拿到指向类型
        seen = set()
        while t in pointer_to and t not in seen:
            seen.add(t)
            t = pointer_to[t]
        return declared.get(t, "unknown")

    return {vid: role(vid) for vid in result_type_of}


def extract_matrix_ops(lines: list[str]) -> list[MatrixOp]:
    """抽矩阵运算序列，并标注两侧角色。"""
    roles = build_id_roles(lines)
    ops: list[MatrixOp] = []
    for ln in lines:
        m = MATRIX_OP_RE.search(ln)
        if not m:
            continue
        opcode = m.group(1)
        ids = re.findall(r"(%\w+)", ln.split(opcode, 1)[1])
        # OpMatrixTimesX 的三元组是 <result type> <op1> <op2>
        if len(ids) < 3:
            continue
        lhs, rhs = ids[1], ids[2]
        ops.append(MatrixOp(opcode, roles.get(lhs, "unknown"), roles.get(rhs, "unknown")))
    return ops


def count_scalar_ops(lines: list[str]) -> int:
    return sum(1 for ln in lines if SCALAR_OP_RE.search(ln))


# ---------------------------------------------------------------- 数值指纹


def make_fingerprint_shader() -> str:
    """生成一段 compute shader：把 GLSL `M * v` 与 Slang `mul(v, M)` 都算出来。

    用 SSBO 读矩阵，防止常量折叠把测试值折掉（折掉就看不出乘序了）。
    """
    return """
RWStructuredBuffer<float4> gIn;   // [0..3] = M 的四列, [4] = v
RWStructuredBuffer<float4> gOut;  // [0] = GLSL 的 M*v, [1] = Slang 的 mul(v, M)
[shader("compute")]
[numthreads(1,1,1)]
void fp(uint3 t : SV_DispatchThreadID) {
    float4x4 M = float4x4(gIn[0], gIn[1], gIn[2], gIn[3]);
    float4 v = gIn[4];
    gOut[0] = M[0] * v.x + M[1] * v.y + M[2] * v.z + M[3] * v.w;  // GLSL 定义
    gOut[1] = mul(v, M);                                          // Slang 写法
}
"""


def fingerprint_note() -> str:
    return (
        "数值指纹（人工确认项）：给 M 填 m[i][j]=i*10+j、v=(1,0,0,0)，\n"
        "  GLSL 的 M*v 必须等于第 0 列 (0,10,20,30)；若得到 (0,1,2,3) 则是第 0 行 = 被转置。\n"
        "  自动执行需要 Vulkan 运行时，本工具把它列为人工确认项而不是假装跑过。"
    )


# ---------------------------------------------------------------- 主流程


@dataclass
class Result:
    name: str
    ok: bool
    detail: str = ""
    whitelisted: list[str] = field(default_factory=list)


def check_one(
    base: str,
    glsl_spv: Path,
    slang_spv: Path,
    spirv_dis: str,
) -> Result:
    glsl_lines = disassemble(spirv_dis, glsl_spv)
    slang_lines = disassemble(spirv_dis, slang_spv)
    g_ops = extract_matrix_ops(glsl_lines)
    s_ops = extract_matrix_ops(slang_lines)

    # ===== 防线 ①：矩阵指令序列 + 矩阵在哪一侧 =====
    #
    # ★ 这一道**不接受任何白名单**。理由：
    #   白名单是为了解释"常量折叠导致某条标量指令消失"这类**不改变数值**的差异。
    #   而矩阵指令序列（含两侧角色）一旦不同，就是语义真的变了 ——
    #   给这类差异开口子，等于给转置错误开口子。
    #   早先这里有一个自相矛盾的分支：先判定序列不一致、又用
    #   `if not g_ops and not s_ops` 才允许白名单放行（两边都没有矩阵指令时才放行），
    #   逻辑上永远走不到想要的结论，是死代码。已删除。
    if g_ops != s_ops:
        return Result(
            base,
            False,
            f"矩阵指令序列不一致（白名单不适用于矩阵指令，见 check_one 注释）\n"
            f"      GLSL : {[str(o) for o in g_ops]}\n"
            f"      Slang: {[str(o) for o in s_ops]}",
        )

    # 附带报出"角色未知"的指令：它不影响本条的通过/失败判定（序列已一致），
    # 但角色未知会让转置检测的灵敏度下降，值得在 verbose 里提示。
    unknown_ops = [str(o) for o in s_ops if "unknown" in str(o)]

    # ===== 防线 ②：标量指令条目数（可白名单解释）=====
    #
    # 白名单粒度是三元组 (source, entry, opcode)。这里 entry 传空串 ——
    # 当前 SPIR-V 里取不到稳定入口名（见 WHITELIST 上方说明）。
    whitelisted: list[str] = []
    g_scalar = count_scalar_ops(glsl_lines)
    s_scalar = count_scalar_ops(slang_lines)
    if s_scalar != g_scalar:
        entries = whitelist_hits(base, "", "VectorTimesScalar") + whitelist_hits(
            base, "", "MatrixTimesScalar"
        )
        if not entries:
            return Result(
                base,
                False,
                f"标量指令条目数不同（GLSL={g_scalar}, Slang={s_scalar}）"
                f"且**没有白名单条目**解释它。\n"
                f"      如果是无害的常量折叠差异，请按文件头的要求加白名单并写明理由"
                f"（必须能证明对**所有输入**恒等，不是「这次跑出来一样」）。",
            )
        whitelisted = [f"{w.name}: {w.reason}（证据 {w.evidence}）" for w in entries]

    return Result(
        base,
        True,
        detail="" if not unknown_ops else f"注意：以下指令有一侧角色未知，转置检测灵敏度下降 {unknown_ops}",
        whitelisted=whitelisted,
    )


def main() -> int:
    ap = argparse.ArgumentParser(
        description="GLSL 基线差分：矩阵乘法语义校验（GLSL 产物 vs Slang 产物）",
        epilog=(
            "退出码：0=全部通过；1=有差异；2=环境/输入问题（找不到工具、缺产物等）。\n"
            "CI 里请把 1 和 2 都当失败 —— 2 表示这次检查**没有真正执行**，"
            "当成通过就等于静默放过。"
        ),
    )
    ap.add_argument("--glsl-dir", required=True, help="glslc 产物目录（*.glsl.spv）")
    ap.add_argument("--slang-dir", required=True, help="slangc 产物目录（*.slang.spv）")
    ap.add_argument(
        "--self-test",
        action="store_true",
        help=(
            "对每个入口做操作数对调变异，确认本工具确实能抓到转置错误后退出。"
            "（检查器从没失败过 = 没有证据它有效）"
        ),
    )
    ap.add_argument("--verbose", action="store_true")
    args = ap.parse_args()

    try:
        spirv_dis = find_tool("spirv-dis", "VULKAN_SDK")
    except SystemExit as exc:
        print(f"✗ {exc}", file=sys.stderr)
        return 2

    glsl_dir = Path(args.glsl_dir)
    slang_dir = Path(args.slang_dir)
    if not glsl_dir.is_dir():
        print(f"✗ GLSL 基线目录不存在: {glsl_dir}", file=sys.stderr)
        return 2
    if not slang_dir.is_dir():
        print(f"✗ Slang 产物目录不存在: {slang_dir}", file=sys.stderr)
        return 2

    bases = sorted(p.name[: -len(".glsl.spv")] for p in glsl_dir.glob("*.glsl.spv"))
    if not bases:
        print(f"✗ {glsl_dir} 里没有 *.glsl.spv，无法做基线差分", file=sys.stderr)
        return 2

    if args.self_test:
        return run_self_test(bases, glsl_dir, slang_dir, spirv_dis)

    results: list[Result] = []
    for base in bases:
        g = glsl_dir / f"{base}.glsl.spv"
        # slang 产物的命名两种都认：<base>.slang.spv（推荐）或 <base>.spv（历史）。
        s = slang_dir / f"{base}.slang.spv"
        if not s.is_file():
            s = slang_dir / f"{base}.spv"
        if not s.is_file():
            results.append(Result(base, False, f"缺少 slang 产物（找过 {base}.slang.spv / {base}.spv）"))
            continue
        results.append(check_one(base, g, s, spirv_dis))

    bad = [r for r in results if not r.ok]
    wl = [r for r in results if r.ok and r.whitelisted]

    print("=" * 74)
    print(f"GLSL 基线差分：{len(results)} 个入口")
    print("=" * 74)
    for r in results:
        mark = "PASS" if r.ok else "FAIL"
        extra = " [白名单]" if r.whitelisted else ""
        print(f"  [{mark}] {r.name}{extra}")
        if r.detail:
            print(f"      -> {r.detail}")
        if args.verbose and r.whitelisted:
            for w in r.whitelisted:
                print(f"      白名单: {w}")
    print()
    print(fingerprint_note())
    print()
    # ★ 豁免条数必须每次打印。N 变化时人要能看见 ——
    #   某次从 1 条涨到 5 条，那就是"检查在被慢慢架空"的信号。
    print(f"白名单：全库共 {len(WHITELIST)} 条，本次命中 {len(wl)} 个入口。")
    if wl:
        for r in wl:
            print(f"    - {r.name}: {len(r.whitelisted)} 条豁免")
    print()
    if bad:
        print(f"✗ {len(bad)} 个入口失败：矩阵乘法语义与 GLSL 基线不一致。")
        print("  这一类错误编译全绿、spirv-val 全过，只有画面错 —— 不要放过。")
        return 1
    print(f"✓ 全部 {len(results)} 个入口通过（其中 {len(wl)} 个含白名单差异）。")
    return 0


# ---------------------------------------------------------------- 自检


def run_self_test(
    bases: list[str], glsl_dir: Path, slang_dir: Path, spirv_dis: str
) -> int:
    """变异测试：把每个入口里第一条矩阵指令的两个操作数对调，确认能被检出。

    ============ 为什么必须做这件事 ============
    一个从来没有报过 FAIL 的检查器，**没有证据证明它有效**。
    它可能一直在运行、一直在打 PASS，而判据本身是坏的（本次开发中就出现过：
    早先只追 OpLoad/OpCompositeConstruct，导致某条指令的一侧是 "unknown"，
    如果两侧都 unknown，一次转置就会变成"两边一模一样"，静默漏过）。

    所以自检的逻辑是反向的：**先人为制造错误，再确认工具报错**。
    对调 `OpMatrixTimes*` 的两个操作数，正是 `mul(M, v)` 写成
    `mul(v, M)` 的真实错误形态（矩阵被转置）。

    要求：**每一个含矩阵指令的入口都必须被检出**。检出率低于 100% 就是失败 ——
    漏检的那个入口就是将来静默出错的地方。
    """
    import shutil
    import tempfile

    try:
        spirv_as = find_tool("spirv-as", "VULKAN_SDK")
    except SystemExit as exc:
        print(f"✗ 自检需要 spirv-as：{exc}", file=sys.stderr)
        return 2

    tmp = Path(tempfile.mkdtemp(prefix="mb_baseline_selftest_"))
    try:
        mutated: list[str] = []
        skipped: list[str] = []
        for base in bases:
            s = slang_dir / f"{base}.slang.spv"
            if not s.is_file():
                s = slang_dir / f"{base}.spv"
            if not s.is_file():
                skipped.append(base)
                continue
            lines = disassemble(spirv_dis, s)
            idx = None
            for i, ln in enumerate(lines):
                # ★ 只变异**矩阵指令**，不能把 OpVectorTimesScalar 算进来。
                #   自检第一版用了 `Op(MatrixTimes|VectorTimes)\w+`，把
                #   `OpVectorTimesScalar` 也匹配了 —— 而向量×标量是**可交换**的，
                #   对调两个操作数不改变任何数值，于是那 10 个入口被误判成"漏检"。
                #   误判的方向很糟：它让自检本身给出了假警报，差点引导我去改
                #   一个本来正确的检查器。变异测试的变异**必须真的改变语义**。
                if re.search(
                    r"= Op(MatrixTimesVector|VectorTimesMatrix|MatrixTimesMatrix)\b", ln
                ):
                    idx = i
                    break
            if idx is None:
                skipped.append(f"{base}(无矩阵指令)")
                continue
            ids = re.findall(r"%\w+", lines[idx])
            # Op<Mul> <result-type> <op1> <op2>：对调 op1 与 op2
            if len(ids) < 3:
                skipped.append(f"{base}(解析失败)")
                continue
            new_line = lines[idx].replace(ids[1], "\0TMP\0").replace(ids[2], ids[1])
            new_line = new_line.replace("\0TMP\0", ids[2])
            lines[idx] = new_line
            dis_path = tmp / f"{base}.dis"
            dis_path.write_text("\n".join(lines), encoding="utf-8")
            spv_path = tmp / f"{base}.spv"
            proc = subprocess.run(
                [spirv_as, "--target-env", "vulkan1.1", str(dis_path), "-o", str(spv_path)],
                capture_output=True,
                text=True,
            )
            if proc.returncode != 0:
                skipped.append(f"{base}(汇编失败)")
                continue
            mutated.append(base)

        if not mutated:
            print("✗ 自检没有变异任何入口 —— 无法证明工具有效", file=sys.stderr)
            return 2

        # 检出率分母只算"变异过的"，不算"缺产物的"
        detected = 0
        missed: list[str] = []
        for base in mutated:
            r = check_one(base, glsl_dir / f"{base}.glsl.spv", tmp / f"{base}.spv", spirv_dis)
            if not r.ok:
                detected += 1
            else:
                missed.append(base)

        print("=" * 74)
        print(f"自检（变异测试）：{len(mutated)} 个入口被对调操作数")
        print("=" * 74)
        if skipped:
            print(f"  跳过 {len(skipped)} 个：{', '.join(skipped)}")
        print(f"  检出 {detected} / {len(mutated)}")
        if missed:
            print(f"\n✗ 以下入口的转置错误**没有被检出** —— 检查器在这些入口上是坏的：")
            for b in missed:
                print(f"      {b}")
            print("  这比没有检查器更危险：它会给虚假的 PASS。")
            return 1
        print(f"\n✓ 自检通过：{detected}/{len(mutated)} 全部检出。")
        return 0
    finally:
        shutil.rmtree(tmp, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())
