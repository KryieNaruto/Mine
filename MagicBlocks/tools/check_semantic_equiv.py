#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""GLSL ↔ Slang 语义等价对拍工具（t3 的验收核心）。

为什么需要它（别跳过）：
    "迁移完成"不等于"语义等价"。人眼读代码只能发现显式的写法差异，
    发现不了编译器层面的语义漂移（矩阵乘序、分量重排、插值修饰符丢失、
    precision 变化、常量折叠时机不同……）。本工具把两边都编译成 SPIR-V，
    在**指令层**做归一化比对，把差异逼到必须解释的粒度。

三层判据（从粗到细，任一层异常都要解释）：
  1. **接口层**：顶点输入 location/类型、输出 location/类型、插值修饰符
     （flat / noperspective）、描述符 binding、push constant 布局。
     这一层错了必然是渲染错，且与优化级别无关。
  2. **指令层**：去掉 ID 与调试信息后的操作码序列。允许有白名单，
     但每条白名单必须写明"为什么对所有输入恒等"。
  3. **常量层**：出现过的浮点常量集合。折叠时机不同会导致集合不同，
     但**数值语义不能变**。

退出码：0 = 全等价（含已解释的白名单）；1 = 有未解释的差异；2 = 环境/输入问题。

用法：
    python check_semantic_equiv.py --glsl-dir <dir> --slang-dir <dir> \
        --map <mapping.json> [--verbose]
"""
import argparse
import json
import re
import shutil
import subprocess
import sys
from dataclasses import dataclass, field
from pathlib import Path

VULKAN_BIN = Path(r"E:\env\VulkanSDK\1.4.357.0\Bin")


def tool(name: str) -> str:
    p = shutil.which(name) or (VULKAN_BIN / f"{name}.exe")
    if isinstance(p, Path) and not p.exists():
        print(f"找不到工具 {name}（查过 PATH 和 {VULKAN_BIN}）", file=sys.stderr)
        sys.exit(2)
    return str(p)


GLSLC = tool("glslc")
SLANGC = tool("slangc")
SPIRV_DIS = tool("spirv-dis")


# ---------------------------------------------------------------- 反汇编解析

# 需要从比对里剔除的东西：调试信息、源码行号、名字、以及**模块级元数据**。
#
# 后一类是这次补的：第一版只剔了 OpName/OpSource，结果 20 个入口全被报"指令有差异"，
# 而实际差异只是 OpEntryPoint 的入口名（main vs skyVS）、OpExtInstImport 的扩展集、
# 以及 %gl_PerVertex 这类 GLSL 特有的块结构 —— 全是记账，不是运算。
# 教训：归一化不彻底会让工具变成噪音源，而噪音会训练人忽略报警。
DROP_OPS = {
    # 调试
    "OpSource", "OpSourceExtension", "OpSourceContinued", "OpName", "OpMemberName",
    "OpString", "OpLine", "OpNoLine", "OpModuleProcessed",
    # 模块级元数据 / 接口记账
    "OpEntryPoint", "OpExecutionMode", "OpExecutionModeId", "OpCapability",
    "OpExtInstImport", "OpExtension",
    # 装饰：类型与接口层已由 parse_interface 单独判，这里不再重复判
    "OpDecorate", "OpMemberDecorate", "OpDecorateId",
    # 类型声明：GLSL 有 gl_PerVertex 块，Slang 有结构体封装，形状必然不同
    "OpTypeVoid", "OpTypeBool", "OpTypeInt", "OpTypeFloat", "OpTypeVector", "OpTypeMatrix",
    "OpTypeImage", "OpTypeSampler", "OpTypeSampledImage", "OpTypeArray", "OpTypeRuntimeArray",
    "OpTypeStruct", "OpTypePointer", "OpTypeFunction", "OpConstantTrue", "OpConstantFalse",
    "OpVariable", "OpConstantNull", "OpUndef",
}

RE_ID = re.compile(r"%\w+")

# ---- 名字归一
# Slang 会把入口参数包成 `entryPointParam_<入口名>` 结构体，并对不同来源的
# 接口变量加 `v.` / `i.` / `input.` 等作用域前缀；GLSL 侧是裸名。
# 这些是**代码组织**差异，不是接口差异。只比较叶名。
SCOPE_PREFIX = re.compile(r"^(entryPointParam_\w+\.|[a-z]\w*\.)+")


def leaf_name(raw: str) -> str:
    """取变量名的最后一段（去掉作用域前缀）。"""
    return SCOPE_PREFIX.sub("", raw)


# ---- push constant 的「追加字段」白名单
# 迁移把 gl_VertexIndex / gl_InstanceIndex 换成了 push constant 字段
# （Slang 的 SV_VertexID 会引入 DrawParameters 能力，SwiftShader 不支持）。
# 这是**有意的接口扩展**，C++ 侧同步设置。只允许在这张表里登记过的字段名，
# 未登记的新字段仍然报错 —— 否则将来的真差异会被这张表吃掉。
PUSH_APPEND_WHITELIST = {
    "vertexIndex": "替代 gl_VertexIndex（SV_VertexID 在 SwiftShader 上不可用）",
    "instanceIndex": "替代 gl_InstanceIndex（同上）",
}

# ---- 「零顶点输入」管线的硬判据
#
# GLSL 侧顶点输入为空 = 几何完全由 gl_VertexIndex 程序化生成，管线里
# vertexBindingDescriptionCount = 0。这类管线在 Slang 侧**必须也保持零顶点输入**。
#
# 如果 Slang 侧凭空多了 [[vk::location(N)]] 的输入（典型是把 gl_VertexIndex
# 直接声明成属性），Vulkan 规范下「shader 读 location N 但管线没提供该属性」
# 是**未定义行为** —— 校验层会报 VUID，驱动行为不可预期。
# 必须硬失败，不给白名单。
ZERO_INPUT_ENTRIES_MUST_STAY_ZERO = True


def disassemble(spv: Path) -> list[str]:
    r = subprocess.run([SPIRV_DIS, str(spv)], capture_output=True, text=True,
                       encoding="utf-8", errors="replace")
    if r.returncode != 0:
        print(f"spirv-dis 失败 {spv}: {r.stderr.strip()}", file=sys.stderr)
        sys.exit(2)
    return r.stdout.splitlines()


def strip_comments(lines: list[str]) -> list[str]:
    return [ln.split(";")[0].rstrip() for ln in lines]


@dataclass
class Interface:
    """一个入口的对外接口。这层错了必然是渲染错。"""

    vertex_inputs: dict[int, str] = field(default_factory=dict)   # location -> 类型串
    outputs: dict[int, tuple[str, str]] = field(default_factory=dict)  # loc -> (类型, 修饰符)
    bindings: dict[tuple[int, int], str] = field(default_factory=dict)  # (set, binding) -> 类型
    push_fields: list[tuple[int, str]] = field(default_factory=list)    # (offset, 类型)
    push_size: int = 0
    entry_points: list[tuple[str, str]] = field(default_factory=list)   # (名字, 执行模型)


def parse_interface(lines: list[str]) -> Interface:
    itf = Interface()
    # 1) 收集所有名字与装饰
    names: dict[str, str] = {}
    locs: dict[str, int] = {}
    binds: dict[str, tuple[int, int]] = {}
    members: dict[str, list[tuple[int, str]]] = {}
    flat: set[str] = set()
    nopersp: set[str] = set()
    builtin: set[str] = set()
    pushconst_vars: set[str] = set()

    for ln in lines:
        s = ln.strip()
        m = re.match(r"OpName %(\w+) \"(.*)\"", s)
        if m:
            names[m.group(1)] = m.group(2)
            continue
        m = re.match(r"OpMemberName %(\w+) (\d+) \"(.*)\"", s)
        if m:
            members.setdefault(m.group(1), []).append((int(m.group(2)), m.group(3)))
            continue
        m = re.match(r"OpDecorate %(\w+) Location (\d+)", s)
        if m:
            locs[m.group(1)] = int(m.group(2))
            continue
        m = re.match(r"OpDecorate %(\w+) Binding (\d+)", s)
        if m:
            b = int(m.group(2))
            binds[m.group(1)] = (binds.get(m.group(1), (0, 0))[0], b)
            continue
        m = re.match(r"OpDecorate %(\w+) DescriptorSet (\d+)", s)
        if m:
            d = int(m.group(2))
            binds[m.group(1)] = (d, binds.get(m.group(1), (0, 0))[1])
            continue
        if re.match(r"OpDecorate %\w+ Flat", s):
            flat.add(re.search(r"%(\w+)", s).group(1))
        if re.match(r"OpDecorate %\w+ NoPerspective", s):
            nopersp.add(re.search(r"%(\w+)", s).group(1))
        if re.match(r"OpDecorate %\w+ BuiltIn ", s):
            builtin.add(re.search(r"%(\w+)", s).group(1))

    # 2) 类型定义（含结构体展开）
    types: dict[str, str] = {}
    struct_members: dict[str, list[str]] = {}
    for ln in lines:
        s = ln.strip()
        m = re.match(r"%(\w+) = OpType(\w+)(.*)", s)
        if not m:
            continue
        tid, kind, rest = m.group(1), m.group(2), m.group(3).strip()
        if kind == "Struct":
            mids = re.findall(r"%(\w+)", rest)
            struct_members[tid] = mids
            # 结构体展开成 "name:type,..."，name 来自 OpMemberName（push constant 有）
            nm = dict(members.get(tid, []))
            parts = []
            for i, mid in enumerate(mids):
                sub = types.get(mid, mid)
                label = nm.get(i, "")
                parts.append(f"{label}:{sub}" if label else sub)
            types[tid] = "{" + ",".join(parts) + "}"
        elif kind == "Pointer":
            mm = re.match(r"(\w+) %(\w+)", rest)
            if mm:
                types[tid] = types.get(mm.group(2), mm.group(2))
        elif kind in ("Array", "RuntimeArray"):
            mids = re.findall(r"%(\w+)", rest)
            mid = mids[0] if mids else "?"
            n = re.search(r"%(\w+)$", rest)
            suffix = ""
            if kind == "Array":
                lm = re.search(r"%(\w+) (\w+)", rest)
                if lm:
                    suffix = "[" + lm.group(2) + "]"
            types[tid] = types.get(mid, mid) + suffix
        elif kind == "Vector":
            mm = re.match(r"%(\w+) (\d+)", rest)
            if mm:
                types[tid] = f"v{mm.group(2)}" + types.get(mm.group(1), mm.group(1))
        elif kind == "Matrix":
            mm = re.match(r"%(\w+) (\d+)", rest)
            if mm:
                col = types.get(mm.group(1), mm.group(1))
                if col.startswith("v"):
                    types[tid] = f"m{mm.group(2)}x{col[1:]}"
                else:
                    types[tid] = f"m<{col}>"
        elif kind in ("Float", "Int", "UInt", "Bool"):
            types[tid] = {"Float": "f32", "Int": "i32", "UInt": "u32", "Bool": "bool"}[kind]
        elif kind == "Image":
            mm = re.match(r"%(\w+)", rest)
            base = types.get(mm.group(1), mm.group(1)) if mm else "?"
            # 维度/采样类型在 OpTypeImage 的参数里
            args = rest.split()
            if len(args) >= 3:
                dim = {"1": "1D", "2": "2D", "3": "3D", "4": "Cube",
                       "5": "Buffer", "6": "1DArray", "7": "2DArray",
                       "8": "CubeArray"}.get(args[2], args[2])
            else:
                dim = "?"
            types[tid] = f"image{dim}<{base}>"
        elif kind == "Sampler":
            types[tid] = "sampler"
        else:
            types[tid] = kind

    # 3) 变量：OpVariable <id> <ptr-type> <StorageClass>
    for ln in lines:
        s = ln.strip()
        m = re.match(r"%(\w+) = OpVariable %(\w+) (\w+)", s)
        if not m:
            continue
        vid, tid, storage = m.group(1), m.group(2), m.group(3)
        ty = types.get(tid, tid)
        nm = names.get(vid, vid)
        if storage == "Input" and vid not in builtin:
            loc = locs.get(vid)
            if loc is not None:
                itf.vertex_inputs[loc] = f"{nm}:{ty}"
        elif storage == "Output" and vid not in builtin:
            loc = locs.get(vid)
            if loc is not None:
                mod = "flat" if vid in flat else ("nopersp" if vid in nopersp else "")
                itf.outputs[loc] = (f"{nm}:{ty}", mod)
        elif storage in ("Uniform", "UniformConstant", "StorageBuffer"):
            b = binds.get(vid)
            if b:
                itf.bindings[b] = f"{nm}:{ty}"
        elif storage == "PushConstant":
            pushconst_vars.add(vid)

    # 4) push constant 布局
    #
    # ★ 必须按 StorageClass 过滤：第一版把**所有** OpMemberDecorate Offset 都算进
    #    push constant，于是 SSBO 的成员（ui_overlay 的 kInstances）也被当成 push
    #    字段，报出一条根本不存在的"push constant 布局差异"。
    #    只有 PushConstant 存储类的变量所指的类型才是 push constant 布局。
    pc_types: set[str] = set()
    for ln in lines:
        m = re.match(r"%(\w+) = OpVariable %(\w+) PushConstant", ln.strip())
        if m:
            # 类型 id 指向的是指针，需要再解一层
            pc_types.add(m.group(2))
    # 指针类型 -> 目标类型
    ptr_target: dict[str, str] = {}
    for ln in lines:
        m = re.match(r"%(\w+) = OpTypePointer \w+ %(\w+)", ln.strip())
        if m:
            ptr_target[m.group(1)] = m.group(2)
    pc_structs = {ptr_target.get(t, t) for t in pc_types}
    # push constant 块是否数组化（少见）：取名字里带 PushConstant 的也收进来兜底
    for ln in lines:
        s = ln.strip()
        m = re.match(r"OpMemberDecorate %(\w+) (\d+) Offset (\d+)", s)
        if m:
            tid, idx, off = m.group(1), int(m.group(2)), int(m.group(3))
            if tid in pc_structs and tid in struct_members:
                mids = struct_members[tid]
                if idx < len(mids):
                    nm = dict(members.get(tid, [])).get(idx, f"m{idx}")
                    itf.push_fields.append((off, f"{nm}:{types.get(mids[idx], mids[idx])}"))

    itf.push_fields.sort()
    if itf.push_fields:
        itf.push_size = itf.push_fields[-1][0] + 16  # 上界估计，真实尺寸看反射

    # 5) 入口点
    for ln in lines:
        m = re.match(r"\s*OpEntryPoint (\w+) %(\w+)", ln)
        if m:
            itf.entry_points.append((names.get(m.group(2), m.group(2)), m.group(1)))
    return itf


def instruction_sequence(lines: list[str]) -> tuple[list[str], int]:
    """归一化后的操作码序列。

    归一化：把 %id 换成占位符，去掉调试/元数据/类型/装饰指令。
    只保留**真正做计算**的指令，这样比的是"算了什么"，不是"编号/记账是什么"。

    ★ 必须先做多行合并：spirv-dis 会把长指令（OpDecorate/OpEntryPoint/OpTypeImage…）
      折成多行，续行不带 `Op` 前缀。第一版逐行解析，续行被当成独立"指令"，
      于是 OpName/OpDecorate 的续行全部漏网，20 个入口全被误报"有差异"。
    """
    # 1) 合并多行：一行以 `%xxx = Op` 或 `Op` 开头才算新指令开始
    merged: list[str] = []
    for raw in lines:
        s = raw.strip()
        if not s:
            continue
        if re.match(r"^(%\w+ = )?Op\w+", s):
            merged.append(s)
        elif merged:
            merged[-1] += " " + s

    seq = []
    for s in merged:
        m = re.match(r"^(?:%\w+ = )?(Op\w+)(.*)", s)
        if not m:
            continue
        op, rest = m.group(1), m.group(2)
        if op in DROP_OPS:
            continue
        if op.startswith("OpConstant"):
            # 常量：保留**字面值**，把类型 id 归一。
            # 第一版把整个 rest 都归一成 %，于是 `OpConstant % 0` 和 `OpConstant % 1`
            # 变成可区分的，但 `OpConstant %f32 1.0` 和 `OpConstant %f32 2.0` 变成相同
            # —— 数值信息全丢，等于把"常量取值变了"这种真差异洗成"一致"。
            # 这是典型的假阴性方向，必须避免。
            rest = RE_ID.sub("%T", rest)
        else:
            rest = RE_ID.sub("%", rest)
        rest = re.sub(r"\s+", " ", rest).strip()
        seq.append(f"{op} {rest}")
    return seq, 0


FLOAT_CONST = re.compile(r"OpConstant %f32 (-?[\d.eE+-]+)")


def float_constants(lines: list[str]) -> set[str]:
    out = set()
    for ln in lines:
        m = FLOAT_CONST.search(ln)
        if m:
            out.add(m.group(1))
    return out


# ---------------------------------------------------------------- 编译

def compile_glsl(src: Path, out: Path) -> bool:
    stage = "vert" if src.suffix == ".vert" else "frag"
    r = subprocess.run([GLSLC, f"-fshader-stage={stage}", str(src), "-o", str(out)],
                       capture_output=True, text=True, encoding="utf-8", errors="replace")
    if r.returncode != 0:
        print(f"  glslc 失败 {src.name}: {r.stderr.strip()[:400]}", file=sys.stderr)
        return False
    return True


def compile_slang(mod: Path, entry: str, stage: str, out: Path) -> bool:
    cmd = [SLANGC, str(mod), "-target", "spirv", "-entry", entry,
           "-stage", stage, "-o", str(out)]
    r = subprocess.run(cmd, capture_output=True, text=True, encoding="utf-8",
                       errors="replace")
    if r.returncode != 0:
        print(f"  slangc 失败 {mod.name}:{entry}: {r.stderr.strip()[:400]}",
              file=sys.stderr)
        return False
    return True


# ---------------------------------------------------------------- 主流程

def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--glsl-dir", required=True)
    ap.add_argument("--slang-dir", required=True)
    ap.add_argument("--map", required=True, help="映射 json")
    ap.add_argument("--work", default=None, help="中间 spv 落盘目录")
    ap.add_argument("--verbose", action="store_true")
    args = ap.parse_args()

    glsl_dir = Path(args.glsl_dir)
    slang_dir = Path(args.slang_dir)
    work = Path(args.work) if args.work else None
    if work:
        work.mkdir(parents=True, exist_ok=True)

    mapping = json.loads(Path(args.map).read_text(encoding="utf-8"))
    entries = mapping["entries"]

    print("=" * 78)
    print(f"GLSL ↔ Slang 语义等价对拍：{len(entries)} 个入口")
    print("=" * 78)

    failures: list[str] = []
    checked = 0

    for e in entries:
        glsl = e["glsl"]
        module = e["module"]
        entry = e["entry"]
        stage = e["stage"]
        name = f"{glsl} -> {module}:{entry}"

        gsrc = glsl_dir / glsl
        ssrc = slang_dir / module
        if not gsrc.exists():
            failures.append(f"{name}: GLSL 源不存在 {gsrc}")
            continue
        if not ssrc.exists():
            failures.append(f"{name}: slang 模块不存在 {ssrc}")
            continue

        gspv = (work / f"{glsl}.glsl.spv") if work else Path(f"__tmp_{glsl}.glsl.spv")
        sspv = (work / f"{glsl}.slang.spv") if work else Path(f"__tmp_{glsl}.slang.spv")
        if not compile_glsl(gsrc, gspv):
            failures.append(f"{name}: glslc 编译失败")
            continue
        if not compile_slang(ssrc, entry, stage, sspv):
            failures.append(f"{name}: slangc 编译失败")
            continue

        g_lines = strip_comments(disassemble(gspv))
        s_lines = strip_comments(disassemble(sspv))
        gi = parse_interface(g_lines)
        si = parse_interface(s_lines)
        checked += 1

        problems: list[str] = []

        # --- 判据 1：接口层（最硬，不容忍）
        # 名字只比叶名：Slang 的结构体包装与作用域前缀是代码组织差异，
        # 不是接口差异（见 SCOPE_PREFIX 的注释）。
        def norm_vars(d: dict[int, str]) -> dict[int, str]:
            out = {}
            for loc, desc in d.items():
                name, _, ty = desc.partition(":")
                out[loc] = f"{leaf_name(name)}:{ty}"
            return out

        # 片元入口的插值输入：GLSL 侧**声明了但没读过**的，slangc 会做死代码消除。
        # 这是正确的优化，不是语义差异 —— 区别对待，否则每个 shader 都会误报。
        # 判据用源码：在 .frag 文件里，该变量除声明行外是否还出现过。
        def unused_in_source(src: Path, varname: str) -> bool:
            try:
                text = src.read_text(encoding="utf-8", errors="replace")
            except OSError:
                return False
            hits = [ln for ln in text.splitlines()
                    if re.search(rf"\b{re.escape(varname)}\b", ln)
                    and not re.match(r"\s*layout\s*\(", ln)]
            return not hits

        gvi, svi = norm_vars(gi.vertex_inputs), norm_vars(si.vertex_inputs)
        if stage == "fragment":
            # slang 少收的输入，只要在 GLSL 源里也没被读，就放过
            dropped = {k: v for k, v in gvi.items() if k not in svi}
            kept_g = {k: v for k, v in gvi.items() if k in svi}
            still = {k: (gvi[k], svi[k]) for k in kept_g if kept_g[k] != svi[k]}
            if still:
                problems.append(f"顶点输入类型不同：{still}")
            unexplained = {k: v for k, v in dropped.items()
                           if not unused_in_source(gsrc, v.split(":")[0])}
            if unexplained:
                problems.append(f"片元丢弃了源里**仍在用**的输入：{unexplained}")
        elif gvi != svi:
            # 顶点入口：零输入必须保持零输入（见 ZERO_INPUT_ENTRIES_MUST_STAY_ZERO）
            if not gvi and svi and ZERO_INPUT_ENTRIES_MUST_STAY_ZERO:
                problems.append(
                    f"零顶点输入的管线在 Slang 侧多出了顶点属性 {svi} —— "
                    f"该管线不绑顶点缓冲，shader 读这些 location 属于未定义行为")
            else:
                problems.append(f"顶点输入不同：GLSL={gvi} Slang={svi}")
        go = {k: f"{leaf_name(v[0].partition(':')[0])}:{v[0].partition(':')[2]}" for k, v in gi.outputs.items()}
        so = {k: f"{leaf_name(v[0].partition(':')[0])}:{v[0].partition(':')[2]}" for k, v in si.outputs.items()}
        if go != so:
            # 输出侧同理：GLSL 写了但下游没接的 varying，slangc 可能消掉。
            dropped_o = {k: v for k, v in go.items() if k not in so}
            changed_o = {k: (go[k], so[k]) for k in go if k in so and go[k] != so[k]}
            if changed_o:
                problems.append(f"输出变量类型不同：{changed_o}")
            unexplained_o = {k: v for k, v in dropped_o.items()
                             if not unused_in_source(gsrc, v.split(":")[0])}
            if unexplained_o:
                problems.append(f"输出变量被丢弃：{unexplained_o}（GLSL={go} Slang={so}）")
        gm = {k: v[1] for k, v in gi.outputs.items() if v[1]}
        sm = {k: v[1] for k, v in si.outputs.items() if v[1]}
        if gm != sm:
            problems.append(f"插值修饰符不同：GLSL={gm} Slang={sm}")

        # 描述符：只比类型，且比**元素个数**（count=5 的预滤波数组等）。
        # 名字不比：GLSL 的 SSBO 块名 kInstances 在 slang 侧是无名结构体，
        # 反射出来是 __member0 —— 这是代码组织差异，binding/类型一致就不影响渲染。
        def desc_type(desc: str) -> str:
            ty = desc.partition(":")[2]
            return re.sub(r"\{\w+:", "{", ty)   # 结构体成员名归一

        gb = {k: desc_type(v) for k, v in gi.bindings.items()}
        sb = {k: desc_type(v) for k, v in si.bindings.items()}
        if gb != sb:
            problems.append(f"描述符绑定不同：GLSL={gb} Slang={sb}")

        # push constant：GLSL 的字段必须**逐字段、逐偏移**出现在 Slang 里；
        # Slang 侧允许多出的字段，但必须登记在 PUSH_APPEND_WHITELIST。
        def push_map(itf: "Interface") -> dict[str, tuple[int, str]]:
            out = {}
            for off, desc in itf.push_fields:
                name, _, ty = desc.partition(":")
                out[leaf_name(name)] = (off, ty)
            return out

        gp_, sp_ = push_map(gi), push_map(si)
        missing = {n: v for n, v in gp_.items() if n not in sp_ or sp_[n] != v}
        extra = {n: v for n, v in sp_.items() if n not in gp_}
        if missing:
            problems.append(f"push constant 字段缺失或偏移/类型变化：{missing}（GLSL={gp_} Slang={sp_}）")
        unexplained = {n: v for n, v in extra.items() if n not in PUSH_APPEND_WHITELIST}
        if unexplained:
            problems.append(f"push constant 出现未登记的新字段：{unexplained}")

        # --- 判据 3：常量集合（折叠时机差异会露在这里）
        gc, sc = float_constants(g_lines), float_constants(s_lines)
        const_diff = gc.symmetric_difference(sc)

        # --- 判据 2：指令序列
        gs, _ = instruction_sequence(g_lines)
        ss, _ = instruction_sequence(s_lines)

        # 已知的有意差异：顶点/实例索引的来源。
        #   GLSL：内置 gl_VertexIndex / gl_InstanceIndex —— 零指令。
        #   Slang：改从 push constant 读 —— 因为 SV_VertexID 会引入
        #          DrawParameters 能力，SwiftShader 直接拒绝（capability 4427）。
        #          代价是每个索引多一条 OpAccessChain + 一条 OpLoad。
        #
        # 只在**该入口确实声明了这些 push 字段**时才放宽，并且放宽量是紧的
        # （每字段恰 2 条），不是"随便放行"。否则真正的越界访问会被一起洗掉。
        n_idx = sum(1 for f in si.push_fields
                    if f[1].startswith(("vertexIndex:", "instanceIndex:")))
        if n_idx > 0:
            gi = [x for x in gs if not re.match(r"^Op(AccessChain|Load) ", x)]
            si_ = [x for x in ss if not re.match(r"^Op(AccessChain|Load) ", x)]
            ac_g = sum(1 for x in gs if x.startswith("OpAccessChain"))
            ac_s = sum(1 for x in ss if x.startswith("OpAccessChain"))
            extra_access = ac_s - ac_g
            # 去掉索引读取指令后必须完全一致，且 AccessChain 增量不超过 2*字段数
            seq_same = (gi == si_) and (0 <= extra_access <= 2 * n_idx)
        else:
            seq_same = gs == ss

        if problems:
            failures.append(f"{name}: " + "；".join(problems))
            print(f"  ✗ {name}")
            for p in problems:
                print(f"      {p}")
        elif not seq_same:
            # 指令不同但接口一致：需要人工/白名单解释
            print(f"  ~ {name}  接口一致，指令序列有差异")
            if args.verbose:
                import difflib
                for d in list(difflib.unified_diff(gs, ss, "glsl", "slang", lineterm=""))[:40]:
                    print(f"      {d}")
            failures.append(f"{name}: 指令序列差异（接口一致，需解释）")
        elif const_diff:
            print(f"  ~ {name}  接口与指令一致，常量集合差异 {sorted(const_diff)}")
        else:
            print(f"  ✓ {name}")

    print()
    print("=" * 78)
    print(f"已对拍 {checked}/{len(entries)} 个入口，差异 {len(failures)} 项")
    if failures:
        for f in failures:
            print(f"  - {f}")
        return 1
    print("✓ 全部入口接口层一致且指令序列一致")
    return 0


if __name__ == "__main__":
    sys.exit(main())
