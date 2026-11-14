#!/usr/bin/env python3
"""VUID 假绿门禁:任何一次测试运行的 stderr 里 `[vk-ERROR]` 必须为 0 次。

## 为什么需要这条门禁

2026-11-14 的失败归因里发现:3 个 `DescriptorSlots.*` 用例**单独跑全绿(exit 0)**,
但 Vulkan 校验层同时在 stderr 报:

    [vk-ERROR][VALIDATION] vkCreateGraphicsPipelines(): pStages[1] shader
      [FRAGMENT] has a push constant buffer Block with range [0, 64]
      which is outside the VkPushConstantRange of [0, 16].

用例只断言了"句柄非空 / 调用返回 Ok",**没有断言"校验层没报错"**,于是:
管线实际创建失败、绘制用的常量根本进不去,而 gtest 仍然 `[  PASSED  ]`。
这就是"编译全绿、测试全绿、画面全空"的假绿通道。

用户 2026-11-14 裁定:此门禁为**强制**——任何一次测试运行的 stderr 里
`[vk-ERROR]` 出现次数必须为 0,否则该次运行整体判失败,不许只数 gtest 的 PASSED。

## 用法

    # 1) 直接检查一段已落盘的输出(ctest 全量日志,或单条用例重定向的输出)
    python tools/check_no_vk_error.py --input build-integrate/ctest-full.txt

    # 2) 亲自跑一条命令并同时检查(vk-ERROR 一律计为失败)
    python tools/check_no_vk_error.py --run "build-integrate/magicblocks_test.exe --gtest_filter=Sky.*"

    # 3) 只看统计,不因 vk-ERROR 判失败(用于摸底,不用于放行)
    python tools/check_no_vk_error.py --input log.txt --report-only

    # 4) 把 gtest 失败也一并纳入判定(默认只看 vk-ERROR)
    python tools/check_no_vk_error.py --input log.txt --also-gtest

## 退出码

* 0 —— 通过(0 次 `[vk-ERROR]`,且启用时 0 条 gtest `[  FAILED  ]`)
* 1 —— 门禁失败(出现 `[vk-ERROR]`,或启用 `--also-gtest` 时出现 gtest 失败,
  **或**输入编码不可信 —— 见下面"编码"一节)
* 2 —— 用法/环境错误(输入文件不存在、命令起不来等)

## 编码（t21 修的假绿通道）

**判定前先验证输出编码;编码不可信就判失败,绝不当成"零错误"。**

* 认 BOM:`FF FE` → UTF-16LE,`FE FF` → UTF-16BE,`EF BB BF` → UTF-8。
* **含 NUL 字节 ⇒ 直接失败(退出码 1),不管有没有 BOM。**
  真实触发场景就是「无 BOM 的 UTF-16LE」—— t8 第一份原始 stderr 正是这种,
  只做 BOM 探测它照样能溜过去。宁可误报也不能放过。
* UTF-8 严格解码,不再用 `errors="replace"`。旧实现用它把 UTF-16LE 的
  NUL 字节悄悄吃掉,`[vk-ERROR]` 永不命中 ⇒ **门禁可被输出编码静默绕过**。

## 设计取舍

* **只认 `[vk-ERROR]` 行首标记**,不做"宽松匹配"。校验层把错误与警告分得很清楚,
  把 `[vk-WARN]` 也算失败会让本门禁立刻变红且难以处理(目前有 2 条 4x MSAA
  loadOp/storeOp 的性能警告),所以 `[vk-WARN]` **只统计、不判失败**,
  但会在输出里列出来,避免"看不见就当没有"。
* **失败时打印前若干条原始行**,带来源文件与行号,方便直接定位;不只给一个数字。
"""

import argparse
import os
import re
import shlex
import subprocess
import sys

# 校验层输出形如: [vk-ERROR][VALIDATION] vkXxx(): ...
# 也兼容不带方括号前缀的变体(某些 loader 版本会裸打印 VUID)。
RE_VK_ERROR = re.compile(r"\[vk-ERROR\]")
RE_VK_WARN = re.compile(r"\[vk-WARN\]")
RE_GTEST_FAILED = re.compile(r"^\[  FAILED  \] [A-Za-z_]")
RE_GTEST_RUN = re.compile(r"^\[ RUN      \] (\S+)")

MAX_REPORTED = 12


def scan_text(text):
    """扫描文本,返回 (vk_error_lines, vk_warn_lines, gtest_failed_lines, current_test_hint)。"""
    errors = []
    warns = []
    gt_failed = []
    last_test = None
    # splitlines() 已吃掉 \n,但 Windows 落盘常留 \r —— 不剥掉会让 `^\[ RUN` 这类
    # 行首锚点全部失配,表现为"明明有 [ RUN ] 却全归到'未知用例'"。必须在解析前剥。
    for lineno, line in enumerate(text.splitlines(), start=1):
        line = line.rstrip("\r")
        if RE_GTEST_RUN.match(line):
            last_test = RE_GTEST_RUN.match(line).group(1)
        if RE_VK_ERROR.search(line):
            errors.append((lineno, last_test, line.rstrip()))
        elif RE_VK_WARN.search(line):
            warns.append((lineno, last_test, line.rstrip()))
        if RE_GTEST_FAILED.match(line):
            gt_failed.append((lineno, line.rstrip()))
    return errors, warns, gt_failed


class UndecodableOutput(Exception):
    """输出无法安全解码 —— 此时**判定必须失败**,不能当"没有错误"。"""


def decode_output(raw, source="输入"):
    """把原始字节解码成文本;无法安全解码时抛 UndecodableOutput。

    ## 为什么不能直接 `raw.decode("utf-8", errors="replace")`（t21 的真实事故）

    2026-11-14 t8 实测:把**原始 stderr**（Windows 上 PowerShell 重定向落盘是
    UTF-16LE）喂给本门禁,输出「vk-ERROR 次数 : 0 / 通过 / exit 0」；
    同一个文件转成 UTF-8 再喂,是 **3 条 VUID**。

    根因:UTF-16LE 里每个 ASCII 字符后面跟一个 NUL 字节,`[vk-ERROR]` 的字符
    之间全插着 `\\x00`,`re` 永远匹配不上 → **整个门禁可以被输出编码静默绕过**。
    `errors="replace"` 不但没救,还把这个事实藏了起来（它只报"解码有点问题",
    但门禁只关心"匹配到几条",而这里恰好是 0 条 —— 看起来像"很干净"）。

    ## 现在的口径（宁可误报,绝不放过）

    1. **BOM 探测**:`FF FE` → UTF-16LE,`FE FF` → UTF-16BE,`EF BB BF` → UTF-8。
    2. **NUL 字节 = 硬失败**,不管有没有 BOM。这是关键的一条:t8 第一份原始
       stderr 正是**没有 BOM 的 UTF-16LE**,只做 BOM 探测的话它依然溜得过去。
       正常文本日志里不该出现 NUL,出现了就说明编码不可信。
    3. UTF-8 解码失败也硬失败（以前的 `errors="replace"` 会把不可解码的字节
       悄悄变成"没有错误"）。
    """
    # ---- 1) BOM 探测
    if raw.startswith(b"\xff\xfe"):
        try:
            return _strip_leading_bom(raw[2:].decode("utf-16-le"))
        except UnicodeDecodeError as exc:
            raise UndecodableOutput(
                "%s 以 UTF-16LE BOM 开头但内容不是合法 UTF-16LE: %s" % (source, exc))
    if raw.startswith(b"\xfe\xff"):
        try:
            return _strip_leading_bom(raw[2:].decode("utf-16-be"))
        except UnicodeDecodeError as exc:
            raise UndecodableOutput(
                "%s 以 UTF-16BE BOM 开头但内容不是合法 UTF-16BE: %s" % (source, exc))
    utf8_bom_cut = 3 if raw.startswith(b"\xef\xbb\xbf") else 0

    # ---- 2) NUL 字节一律硬失败（BOM 已排除后的剩余字节）
    #
    #     ★ 这是"无 BOM 的 UTF-16LE"的唯一拦截点。判定放在解码**之前**,
    #       因为 UTF-16 内容可能恰好能按 UTF-8 解出来（纯 ASCII 部分），
    #       那样就又是一次静默绕过。
    nul_at = raw.find(b"\x00", utf8_bom_cut)
    if nul_at >= 0:
        raise UndecodableOutput(
            "%s 含有 NUL 字节（偏移 %d）。正常的文本日志不会出现 NUL —— "
            "这几乎一定是 UTF-16 输出（无 BOM）或截断的二进制。"
            "本门禁的判据是文本里的 [vk-ERROR] 子串，含 NUL 的输入无法可靠判定，"
            "因此直接判失败而不是当作'零错误'。"
            "请把输出转成 UTF-8（PowerShell 可用 "
            "`... 2>&1 | Out-File -Encoding utf8`）后重试。" % (source, nul_at))

    # ---- 3) UTF-8 严格解码
    try:
        text = raw[utf8_bom_cut:].decode("utf-8")
    except UnicodeDecodeError as exc:
        raise UndecodableOutput(
            "%s 不是合法 UTF-8（%s）。旧实现用 errors='replace' 把它糊过去,"
            "结果不可解码的字节被当成'没有错误'—— 那是假绿。"
            "请先确认输出编码（UTF-8 / UTF-16）再重试。" % (source, exc))
    return _strip_leading_bom(text)


def _strip_leading_bom(text):
    """去掉 UTF-8 BOM 残留的 \ufeff。

    带 BOM 时首行会变成 "\\ufeff[ RUN ...]",行首锚点失配,于是所有 vk-ERROR
    都被归到"未知用例"——定位信息全丢。
    """
    if text.startswith("\ufeff"):
        text = text[1:]
    return text


def read_input(path):
    with open(path, "rb") as fh:
        raw = fh.read()
    return decode_output(raw, source=path)


def run_command(cmd):
    """跑命令并同时收 stdout+stderr(合并),返回 (exit_code, text|None)。

    text 为 None 表示子进程输出无法安全解码 —— 调用方必须判失败。
    """
    argv = shlex.split(cmd, posix=False)
    argv = [a.strip('"') for a in argv]
    try:
        proc = subprocess.run(argv, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    except OSError as exc:
        print(">> 命令无法启动: %s" % exc, file=sys.stderr)
        return None, None
    try:
        text = decode_output(proc.stdout, source="子进程输出")
    except UndecodableOutput as exc:
        print(">> %s" % exc, file=sys.stderr)
        return proc.returncode, None
    return proc.returncode, text


def report(errors, warns, gt_failed, also_gtest):
    print("=" * 68)
    print("VUID 假绿门禁  [vk-ERROR] == 0")
    print("=" * 68)
    print("vk-ERROR 次数 : %d" % len(errors))
    print("vk-WARN  次数 : %d   (只统计,不判失败)" % len(warns))
    print("gtest 失败条数 : %d%s" % (len(gt_failed), "" if also_gtest else "   (未纳入判定)"))

    if errors:
        by_test = {}
        for _, test, _ in errors:
            key = test or "<未知用例/非 gtest 输出>"
            by_test[key] = by_test.get(key, 0) + 1
        print("\n按用例分组:")
        for key in sorted(by_test, key=lambda k: -by_test[k]):
            print("  %3d  %s" % (by_test[key], key))

        print("\n前 %d 条原始行:" % min(len(errors), MAX_REPORTED))
        for lineno, test, line in errors[:MAX_REPORTED]:
            where = (" | " + test) if test else ""
            print("  L%-6d%s" % (lineno, where))
            print("      %s" % line)
        if len(errors) > MAX_REPORTED:
            print("  ... 其余 %d 条同类,略" % (len(errors) - MAX_REPORTED))

    if warns:
        print("\n[vk-WARN] 汇总(供参考,不影响判定):")
        seen = {}
        for _, test, line in warns:
            key = re.sub(r"0x[0-9a-fA-F]+", "0xADDR", line)[:120]
            seen[key] = seen.get(key, 0) + 1
        for key in sorted(seen, key=lambda k: -seen[k]):
            print("  %3d  %s" % (seen[key], key))

    ok = not errors
    if also_gtest and gt_failed:
        ok = False
        print("\ngtest 失败用例:")
        for _, line in gt_failed:
            print("  %s" % line)

    print("-" * 68)
    if ok:
        print("结果: 通过 —— 零 [vk-ERROR]%s" % (",零 gtest 失败" if also_gtest else ""))
    else:
        reason = []
        if errors:
            reason.append("%d 次 [vk-ERROR]" % len(errors))
        if also_gtest and gt_failed:
            reason.append("%d 条 gtest 失败" % len(gt_failed))
        print("结果: 失败 —— " + ",".join(reason))
    return 0 if ok else 1


def main():
    parser = argparse.ArgumentParser(
        description="VUID 假绿门禁:测试输出中 [vk-ERROR] 必须为 0 次")
    src = parser.add_mutually_exclusive_group(required=True)
    src.add_argument("--input", "-i", help="已落盘的输出文件路径")
    src.add_argument("--run", "-r", help="要执行的命令行(合并捕获 stdout+stderr)")
    parser.add_argument("--also-gtest", action="store_true",
                        help="同时要求 0 条 gtest [  FAILED  ]")
    parser.add_argument("--report-only", action="store_true",
                        help="只报告,始终退出 0(摸底用,不可用于放行)")
    args = parser.parse_args()

    if args.input:
        if not os.path.isfile(args.input):
            print(">> 输入文件不存在: %s" % args.input, file=sys.stderr)
            return 2
        try:
            text = read_input(args.input)
        except UndecodableOutput as exc:
            # ★ 编码不可信 ⇒ 判失败(退出码 1,不是 2:这不是"用法错误",
            #   而是"这份输出不能作为放行证据")。--report-only 也不豁免:
            #   摸底时更需要看到"这份日志根本没法判定"。
            print("=" * 68)
            print("VUID 假绿门禁  [vk-ERROR] == 0")
            print("=" * 68)
            print("结果: 失败 —— 输出编码不可信,无法判定")
            print("  %s" % exc)
            print("-" * 68)
            return 1
        print(">> 输入: %s (%d bytes)" % (args.input, os.path.getsize(args.input)))
        child_rc = None
    else:
        print(">> 执行: %s" % args.run)
        child_rc, text = run_command(args.run)
        if child_rc is None:
            return 2
        if text is None:
            print("=" * 68)
            print("VUID 假绿门禁  [vk-ERROR] == 0")
            print("=" * 68)
            print("结果: 失败 —— 子进程输出编码不可信,无法判定")
            print("-" * 68)
            return 1
        print(">> 子进程退出码: %d   (非 0 不代表失败:校验层会往 stderr 写)"
              % child_rc)

    errors, warns, gt_failed = scan_text(text)
    rc = report(errors, warns, gt_failed, args.also_gtest)
    if args.report_only:
        print(">> --report-only:忽略判定结果,退出 0")
        return 0
    return rc


if __name__ == "__main__":
    sys.exit(main())
