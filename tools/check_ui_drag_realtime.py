#!/usr/bin/env python3
"""D7 门控:Android UI 的滑条拖动**必须实时进引擎**(t52 报告 §六 D7)。

== 缺陷 ==

用户报的原文是「拖动的时候没有实时变化」—— 拖材质/环境光/曝光滑条时，
控件在动、三维画面纹丝不动，松手才"啪"地跳到位。

根因是一行 Kotlin：

    private fun onMaterialParamChange(..., commit: Boolean) {
        ...
        if (!commit) return          # ← 拖动中直接 return，一次 JNI 都不调
        surfaceView.applyMaterialParam(param, value)
    }

`ParamSlider` 的 `onValueChange`（拖动中）传 `commit = false`，
`onValueChangeFinished`（松手）才传 `true`。于是**整段拖动过程对引擎不可见**。

== 为什么用静态门控而不是 Kotlin 单测 ==

本工程 `android/app` 没有 `src/test` / `src/androidTest`，也没有
`testImplementation` 依赖 —— 为一个 boolean 判断去新建一整套 JVM 测试
脚手架(以及它在 CI 里的 NDK/AGP 依赖)不划算。而这条不变量恰好是
**纯语法层**的：`commit` 只能用来做「松手后才做的事」，绝不能用来
「跳过引擎调用」。用静态门控钉它，成本几乎为零、判别力却是满的。

== 规则 ==

在 `MagicBlocks/android/app/src/main/java/**/*.kt` 里，凡是**名字里带
`commit` 的形参**出现的函数，其函数体内：

  R1. 不得出现「`commit` 作为短路条件直接丢掉后续代码」的形状，即
      `if (!commit) return` / `if (!commit) { return }` / `if (commit) return`
      —— 这就是 D7 的原形。`commit` 不是"要不要干活"的开关。
  R2. 不得出现 `if (commit) <引擎调用>` 的形状 —— 把引擎调用放进
      `if (commit)` 分支里，等同"只有松手才生效"，是 D7 的另一种写法。

R1/R2 的**合规反例**（这些是允许的，门控不能把它们判红）：

    if (commit) materialError = null                 # 只做 UI 收尾
    if (commit) materialParams = surfaceView.materialParams()   # 只做回读
    val applied = surfaceView.applyMaterialParam(param, value)  # 无条件调引擎

  也就是说：`commit` 只许用来**追加**松手时才需要的动作（清错误、回读真值），
  不许用来**决定**引擎调用发不发。

== 扫描范围 ==

  `MagicBlocks/android/app/src/main/java/**/*.kt`（只扫 Kotlin UI 源码）。

  `EngineSurfaceView.kt` 里的 `applyMaterialParam` / `applyEnvIntensity` /
  `applyExposure` 是**转发层**，它们本身不带 `commit` 形参，天然不在规则内。

== 撞车豁免（写死、窄、有据） ==

  渲染分辨率滑条**合法地**只认松手值：改它会触发 detach→set→attach 重建整条
  交换链（MSAA 图、深度图、管线全重建），拖动中每帧重建会把设备拖死。

  它当前写成 `onRenderScaleChange = { next, commit -> ... }` 的**内联 lambda**
  （不是具名 `fun`），所以本来就不在本脚本的扫描范围（只认 `fun name(...)`）。
  这里把「为什么不用管它」写清楚，免得后来者以为门控漏了一条：

    渲染分辨率是**唯一**可以拖完再改的参数 —— 它的开销是"重建一条交换链"，
    不是"重传一份实例数据"。

  新增豁免必须在本脚本里加一行并写明理由 —— 这就是"不许随手放宽"的机制。

用法: python tools/check_ui_drag_realtime.py [--root MagicBlocks]
退出码: 0 通过,1 违规,2 用法/环境错误。

已知盲区:
  - 只扫**具名 `fun`**。写在 lambda 里的 `{ next, commit -> ... }` 抓不到。
    当前唯一的 commit lambda 是渲染分辨率（合理豁免），但将来有人把危险
    逻辑写进 lambda 就能绕过 —— 那时应当把它提成具名函数（更好读），
    而不是靠门控去追；
  - 只认 `commit` 这个形参名。有人把它改叫 `isFinal` / `end` 就能绕过 ——
    但那样他是在**主动**绕门控，而门控的价值是拦住"顺手加个 if (!commit) return"；
  - 只做静态形状匹配，不验证运行时真的每帧都调了 JNI。真正的手感验收仍需
    真机/AVD 上拖一次看画面动没动（见 docs/t52-P2-d7-live-drag.md）。
"""

import argparse
import os
import re
import sys

TAG = "[D7]"

# `commit` 作为短路条件直接丢掉后续代码 —— D7 的原形。
#   if (!commit) return
#   if (!commit) { return }
#   if (commit) return          （同样错：把"松手"当成"唯一该干活"的时刻）
RE_EARLY_RETURN = re.compile(
    r"\bif\s*\(\s*(!:?\s*)?commit\s*\)\s*\{?\s*return\b")

# `if (commit) <引擎调用>` —— 把引擎调用关进"只有松手"的分支里。
# 引擎调用 = surfaceView.apply* / session.set* / session.apply* / native*
RE_ENGINE_CALL = re.compile(
    r"\b(?:surfaceView|session)\s*\.\s*(?:apply|set)[A-Z]\w*\s*\(|"
    r"\bnative(?:Set|Apply)[A-Z]\w*\s*\(")
RE_IF_COMMIT = re.compile(r"\bif\s*\(\s*!?\s*commit\s*\)")

# 函数名白名单：改了要重建交换链的，只认松手值是**正确**行为。
# 目前为空 —— 渲染分辨率那条是内联 lambda，本来就不在扫描范围（见 docstring）。
WHITELIST = {}

CODE_EXTS = {".kt"}
SKIP_DIRS = {"build", ".git", ".gradle", ".kotlin", "localrepo"}

# `fun name(...)` 起始行（Kotlin，允许跨行参数表）
RE_FUN_START = re.compile(r"\bfun\s+(\w+)\s*\(")


def strip_comments_and_strings(lines):
    """去行注释 / 块注释 / 字符串字面量（Kotlin：`//`、`/* */`、`\"\"\"...\"\"\"`）。"""
    out = []
    in_block = False
    in_triple = False
    for raw in lines:
        s = raw
        if in_triple:
            end = s.find('"""')
            if end == -1:
                out.append("")
                continue
            s = s[end + 3:]
            in_triple = False
        while True:
            start = s.find('"""')
            if start == -1:
                break
            end = s.find('"""', start + 3)
            if end == -1:
                s = s[:start]
                in_triple = True
                break
            s = s[:start] + '""' + s[end + 3:]
        if in_block:
            end = s.find("*/")
            if end == -1:
                out.append("")
                continue
            s = s[end + 2:]
            in_block = False
        while True:
            start = s.find("/*")
            if start == -1:
                break
            end = s.find("*/", start + 2)
            if end == -1:
                s = s[:start]
                in_block = True
                break
            s = s[:start] + s[end + 2:]
        s = s.split("//", 1)[0]
        s = re.sub(r'"(\\.|[^"\\])*"', '""', s)
        out.append(s)
    return out


def iter_kt_files(base):
    for dirpath, dirnames, filenames in os.walk(base):
        dirnames[:] = sorted(d for d in dirnames if d not in SKIP_DIRS)
        for name in sorted(filenames):
            if os.path.splitext(name)[1].lower() in CODE_EXTS:
                yield os.path.join(dirpath, name)


def find_commit_functions(code_lines):
    """返回 [(start_idx, func_name, end_idx)]：形参表里带 `commit` 的函数体范围。

    用大括号配对找函数体的结束行 —— Kotlin 的 `fun f(...) {` 或 `fun f(...) = expr`
    两种形态；后者没有函数体块，直接跳过（表达式体不可能写出 D7 那种早退）。
    """
    out = []
    i = 0
    n = len(code_lines)
    while i < n:
        m = RE_FUN_START.search(code_lines[i])
        if not m:
            i += 1
            continue
        name = m.group(1)
        # 从 `fun` 开始收集参数表，直到括号闭合（允许跨行）。
        depth = 0
        started = False
        sig = ""
        j = i
        while j < n:
            for ch in code_lines[j]:
                if ch == "(":
                    depth += 1
                    started = True
                elif ch == ")":
                    depth -= 1
            sig += code_lines[j]
            if started and depth == 0:
                break
            j += 1
        if not re.search(r"\bcommit\s*:", sig):
            i = j + 1
            continue
        # 找函数体起始 `{`
        k = j
        body_start = None
        while k < n:
            seg = code_lines[k]
            if "{" in seg:
                body_start = k
                break
            if "=" in seg and "->" not in seg:
                break  # 表达式体，跳过
            k += 1
        if body_start is None:
            i = j + 1
            continue
        # 大括号配对找函数体结束
        depth = 0
        end = body_start
        while end < n:
            depth += code_lines[end].count("{") - code_lines[end].count("}")
            if depth <= 0 and end >= body_start:
                break
            end += 1
        out.append((i, name, min(end, n - 1)))
        i = end + 1
    return out


def main(argv):
    try:
        sys.stdout.reconfigure(encoding="utf-8", errors="replace")
    except (AttributeError, OSError):
        pass

    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--root", default=None, help="MagicBlocks 根目录")
    args = ap.parse_args(argv)

    here = os.path.dirname(os.path.abspath(__file__))
    root = os.path.abspath(args.root or os.path.join(os.path.dirname(here), "MagicBlocks"))
    if not os.path.isdir(root):
        print("%s 目录不存在: %s" % (TAG, root))
        return 2

    kt_base = os.path.join(root, "android", "app", "src", "main", "java")
    if not os.path.isdir(kt_base):
        print("%s 找不到 Kotlin 源码目录: %s" % (TAG, kt_base))
        return 2

    violations = []
    scanned_files = 0
    scanned_funcs = 0
    whitelisted = []

    for path in iter_kt_files(kt_base):
        rel = os.path.relpath(path, root).replace(os.sep, "/")
        try:
            with open(path, "r", encoding="utf-8", errors="replace") as f:
                code_lines = strip_comments_and_strings(f.read().splitlines())
        except OSError as exc:
            print("%s 读取失败: %s (%s)" % (TAG, path, exc))
            return 2
        scanned_files += 1

        for start, name, end in find_commit_functions(code_lines):
            scanned_funcs += 1
            if name in WHITELIST:
                whitelisted.append("%s:%d %s()" % (rel, start + 1, name))
                continue
            engine_in_commit_if = []
            for idx in range(start, end + 1):
                code = code_lines[idx]
                if not code.strip():
                    continue
                if RE_EARLY_RETURN.search(code):
                    violations.append(
                        "%s:%d %s(): commit 被当成「要不要干活」的开关 —— "
                        "`if (!commit) return` 会让整段拖动对引擎不可见(D7 原形)"
                        % (rel, idx + 1, name))
                if RE_IF_COMMIT.search(code):
                    # 向后看 3 行（含同行），判断这个 if 分支里是不是引擎调用
                    window = " ".join(code_lines[idx:min(idx + 4, end + 1)])
                    if RE_ENGINE_CALL.search(window):
                        engine_in_commit_if.append(
                            "%s:%d %s(): 引擎调用被关在 `if (commit)` 分支里 —— "
                            "拖动中不会生效，等于 D7 的另一种写法"
                            % (rel, idx + 1, name))
            violations.extend(engine_in_commit_if)

    if violations:
        print("%s 违规 %d 处(拖动必须实时):" % (TAG, len(violations)))
        for v in violations:
            print("  " + v)
        print("  提示:引擎调用必须**无条件**发生；commit 只允许用来追加"
              "「松手才需要」的收尾动作(清错误、回读真值)。")
        print("  详见 docs/t52-P2-d7-live-drag.md")
        return 1

    print("%s OK 扫描 %d 个 Kotlin 文件,%d 个带 commit 形参的函数全部"
          "无条件调用引擎(白名单豁免 %d 个%s)"
          % (TAG, scanned_files, scanned_funcs, len(whitelisted),
             ": " + ", ".join(whitelisted) if whitelisted else ""))
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
