#!/usr/bin/env python3
"""门控:既有 tools/tests 全绿(spec §7 check_deps_tests)。

本次 MagicBlocks/L0 改动不得破坏工作空间 `tools/tests` 的既有行为。脚本:
  1. 用 `python -m unittest discover -s tools/tests -p "test_*.py"` 跑全部用例;
  2. 断言发现到的用例文件数 **精确等于** 预期(默认 14),防"用例被删/被改名"造成的假绿;
  3. 任一失败 / 错误 / 跳过 > 0 即判失败(测试门只认 0 失败 0 跳过)。

## 期望值 14 的来历(t46 更新)

默认值改到 14 不是"脚本过期了所以跟着改数字",那个理由站不住(它会让这道门
永远追着现状跑,永远绿)。逐条查过 tools/tests 每个文件的引入提交:

    1601b51 (2026-08-28) test_mirror.py            ← 镜像测速层
    2c67cd6 (2026-08-23) test_fetch.py             ← 第三方源码拉取
    8984813 (2026-08-23) test_pool.py              ← pool 路径/状态
    ...
    20dd05e (2026-11-03) test_check_scripts.py 等   ← 各 gate 的自测
    6d36be2 (2026-11-16) test_evidence_area_gate.py ← 证据区 gate 的自测
    124e63c (2026-11-17) test_test_registry_gate.py ← 删测试登记 gate 的自测

14 个文件**每一个都是有意加的**,没有一个是误提交的孤儿文件(判据:每个文件都
有对应被测脚本、都被 `test_*.py` 的 discover 真正跑到、且引入提交的说明里写明
了"为哪个 gate 加自测")。所以期望值从 13 调到 14 是对的。

⚠️ 但"每次加一个测试文件就把常量改大一位"是**脆弱**的:它把"防用例被静默删除"
守成了"记得改常量"。更好的做法是让这份清单自己说出来 —— 见下面的 `EXPECTED_FILES`。
清单是显式的:删文件 → 集合对不上 → 红;加文件却不登记 → 也红,并告诉你该登记谁。

用法: python tools/check_deps_tests.py [--expect-files 14]
退出码: 0 通过,1 失败(有失败/跳过/用例文件数不符),2 用法/环境错误。
"""

import argparse
import os
import re
import subprocess
import sys

# 逐个登记 tools/tests 下的用例文件(只登记 test_*.py)。
# 新增文件必须写进这里 —— 它会顺带逼你想清楚"这个自测是给哪个脚本加的"。
EXPECTED_FILES = [
    "test_android.py",
    "test_build_deps.py",
    "test_check_scripts.py",
    "test_cmake_driver.py",
    "test_evidence_area_gate.py",
    "test_fetch.py",
    "test_manifest.py",
    "test_mirror.py",
    "test_msvc_env.py",
    "test_new_project.py",
    "test_pool.py",
    "test_project_gen.py",
    "test_test_registry_gate.py",
    "test_ui_check_scripts.py",
]


def main(argv):
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--expect-files", type=int, default=len(EXPECTED_FILES),
                    help="tools/tests 期望的 test_*.py 文件数(精确相等,防止用例被静默删除)。"
                         "默认取自 EXPECTED_FILES 的长度(%d)" % len(EXPECTED_FILES))
    args = ap.parse_args(argv)

    here = os.path.dirname(os.path.abspath(__file__))
    tests_dir = os.path.join(here, "tests")
    if not os.path.isdir(tests_dir):
        print("[deps-tests] 目录不存在: %s" % tests_dir)
        return 2

    files = sorted(n for n in os.listdir(tests_dir)
                   if n.startswith("test_") and n.endswith(".py"))
    # 精确相等断言(第 3 轮审阅指出:只判 >= 时删掉一个用例文件仍会绿)。
    if len(files) != args.expect_files:
        print("[deps-tests] FAIL 用例文件数 %d != 预期 %d:%s"
              % (len(files), args.expect_files, files))
        return 1
    # 计数对上还不够:换了名字 / 拿另一个文件顶替,计数照样是 14。
    # 逐名比对才能把"删一个、加一个"这种**等价替换**也拦下来。
    missing = sorted(set(EXPECTED_FILES) - set(files))
    extra = sorted(set(files) - set(EXPECTED_FILES))
    if missing or extra:
        print("[deps-tests] FAIL 用例文件集合与 EXPECTED_FILES 不符")
        if missing:
            print("  缺失(被删或被改名): %s" % missing)
        if extra:
            print("  多出(新加的请登记进 EXPECTED_FILES 并列明它给哪个脚本做自测): %s" % extra)
        return 1
    print("[deps-tests] 发现 %d 个用例文件,与 EXPECTED_FILES 逐名一致" % len(files))

    cmd = [sys.executable, "-m", "unittest", "discover", "-s", tests_dir, "-p", "test_*.py", "-v"]
    # 子进程 cwd 用工作空间根,保证用例里的相对路径假设成立
    root = os.path.dirname(here)
    proc = subprocess.run(cmd, cwd=root, capture_output=True, text=True, encoding="utf-8", errors="replace")
    out = (proc.stdout or "") + (proc.stderr or "")

    m = re.search(r"^Ran (\d+) tests?", out, re.M)
    ran = int(m.group(1)) if m else 0
    failed = 0
    skipped = 0
    mf = re.search(r"^FAILED \((.*)\)$", out, re.M)
    if mf:
        fm = re.search(r"failures=(\d+)", mf.group(1))
        em = re.search(r"errors=(\d+)", mf.group(1))
        failed = (int(fm.group(1)) if fm else 0) + (int(em.group(1)) if em else 0)
    ms = re.search(r"skipped=(\d+)", out)
    if ms:
        skipped = int(ms.group(1))

    tail = "\n".join(out.strip().splitlines()[-25:])
    if proc.returncode != 0 or failed > 0 or skipped > 0 or ran == 0:
        print("[deps-tests] FAIL rc=%d ran=%d failed=%d skipped=%d" % (proc.returncode, ran, failed, skipped))
        print(tail)
        return 1

    print("[deps-tests] OK ran=%d failed=0 skipped=0" % ran)
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
