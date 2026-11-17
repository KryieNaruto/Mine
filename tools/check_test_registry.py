#!/usr/bin/env python3
"""G-TESTREG 门控:测试登记表防漂移。

## 这道门禁为什么存在

2026-11-17 查明:提交 `81ff884`(说明写的是「refactor(baseline): 固化重构前工作区快照」)
在**同一次改动**里做了两件事 ——

    ├─ 改了 readback_rgba8 的翻行     → golden 对不上    → 会被发现
    └─ 删了 SketchGolden 的用例登记   → 护栏静默消失     → 永远没人发现

第二件把 `tests/magicblocks_l4_sketch_test.cpp` 从 `CMakeLists.txt` 的
`magicblocks_test` 源文件列表里拿掉了,于是那三条用例**在构建里根本不存在**。
跑 `--gtest_filter=SketchGolden.*` 得到的是

    [==========] Running 0 tests from 0 test suites.
    [  PASSED  ] 0 tests.

—— 一个完整的绿色:没有警告、没有跳过标记、退出码 0。README 里整节描述的用例,
自那天起从未被编译过一次。

**「红」是可见的,「消失」是不可见的。** 本项目所有假绿的共同结构都是
「某一环被移除或没执行,而所有计数器都正常」。其它门禁抓的是「执行了但结果不对」,
这一道专门抓「没被执行」—— 它是唯一能让「护栏消失」变成可见信号的机制。

## 判据:两条,方向相反

以**落盘的基线清单** (`tools/test_registry_baseline.json`) 为基准,不取磁盘现状当基准 ——
拿现状当基准等于「删了就等于没约定」,门禁必然假绿(这条教训来自 check_evidence_area.py)。

1. **登记消失**:基线里登记过、现在没登记 ⇒ 红。
   = `81ff884` 那种形态。**必须显式改基线才能通过**,逼改动者回答「少的去哪了」。
2. **幽灵登记**:CMakeLists 里登记了、但磁盘上没有对应文件 ⇒ 红。
   = 文件被删/改名而登记没跟着改,构建会直接失败或空跑。

另有三条辅助检查(同样判红):

3. **基线注水**:基线里记了、但该文件在基线的登记提交里其实不存在 ⇒ 红
   (防止有人往基线里塞一个从未登记过的路径,绕过第 1 条)。
4. **基线过期**:CMakeLists 里出现了基线没记录的新登记 ⇒ 红(提示更新基线)。
   这条保证「新增用例也要走一次显式确认」,否则基线会慢慢失去意义。
5. **基线自身不可读/缺字段** ⇒ 环境错误(exit 2)。

## 为什么基线是 JSON 并且每条都记「上一次登记它的提交」

captain 的要求是输出能直接看懂:**少的是哪个文件、上一次登记它是什么时候。**
所以基线里每个条目都带 `last_commit` / `last_date` / `cmake_line`,由
`--update-baseline` 从 `git log --diff-filter=AM -S` 现算。门禁变红时把这些直接打出来,
读日志的人不需要再去考古。

## 用法

    python tools/check_test_registry.py                    # 判定(门禁用)
    python tools/check_test_registry.py --list             # 打印当前登记清单
    python tools/check_test_registry.py --update-baseline  # 显式更新基线(**唯一**的合法改法)

退出码: 0 通过, 1 违规(漂移), 2 用法/环境错误。
"""

import argparse
import json
import os
import re
import subprocess
import sys

CMAKE_REL = "MagicBlocks/CMakeLists.txt"
TARGETS = ("magicblocks_test", "magicblocks_android_scene_renderer_test")
BASELINE_REL = "tools/test_registry_baseline.json"

_TARGET_RE = re.compile(r"add_executable\(\s*([A-Za-z0-9_-]+)")

# 只统计**测试目标**里的源文件。判定用固定后缀(不是白名单)—— 白名单会把
# 「新加了一个测试目标」误判成过期,也会把「目标被改名」漏掉;后缀则涵盖
# magicblocks_test / ..._selftest / ..._smoke_test 等形态。
#
# ⚠️ 两次踩坑都记在这里,因为它们正是本门禁要抓的那类"静默漏检":
#
#   坑 1:用 `_test` 后缀时漏掉了 `mb_shader_tool`(工具,不算)—— 那是对的;
#         但若用 `magicblocks` **前缀**匹配,`magicblocks-l0-cli` 这类 CLI 目标
#         也会命中,基线里混进 `src/ui_cli/main.cpp` 这种根本不是测试的源文件。
#   坑 2:目标名里**可以有连字符**。早一版正则 `([A-Za-z0-9_]+)` 遇到 `-` 就停,
#         拿到 `magicblocks`,于是 9 个 CLI 全被当成测试目标。名字正则必须允许 `-`。
TEST_TARGET_SUFFIX = "_test"

# add_executable(<target> ... ) 的源文件行:`tests/xxx.cpp` 或 `src/.../*_test.cpp`
#
# ⚠️ 末尾必须允许右括号:列表的最后一条源文件行长这样 ——
#       tests/magicblocks_android_scene_renderer_test.cpp)
# 早一版正则用 `\.cpp\s*$` 结尾,把最后一条**静默漏掉**了(-list 只数到 43,
# 而 tests/ 下明确有 44 个 *_test.cpp)。一个「漏检最后一行」的闸门本身
# 就是它要抓的那类毛病,所以 --list 的数字要能与 tests/ 目录对得上才算数。
_SRC_LINE_RE = re.compile(r"^\s*((?:tests|src)/[A-Za-z0-9_/.\-]+\.cpp)\s*\)?\s*$")


def _git(repo, *args):
    try:
        proc = subprocess.run(
            ["git"] + list(args),
            cwd=repo,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
        )
    except OSError:
        return 127, ""
    return proc.returncode, proc.stdout.decode("utf-8", "replace")


def find_repo_root(start):
    cur = os.path.abspath(start)
    while True:
        if os.path.exists(os.path.join(cur, ".git")):
            return cur
        parent = os.path.dirname(cur)
        if parent == cur:
            return None
        cur = parent


def parse_registered(cmake_text, only_test_targets=True):
    """返回 [(source_path, line_no)],对应 `add_executable(<target> ...)` 块里的源文件行。

    只认 `add_executable(...)` 的参数区(到右括号为止),不认注释块里的同名文本 ——
    注释里提到 `tests/xxx.cpp` 不算登记。行内注释与整行注释都跳过。

    `only_test_targets=True`(默认)时只统计目标名以 TEST_TARGET_PREFIX 开头的块;
    传 False 可以列出**所有** add_executable 的源文件(调试用)。
    """
    out = []
    cur_target = None
    depth = 0
    for idx, raw in enumerate(cmake_text.splitlines(), 1):
        line = raw.rstrip()
        stripped = line.strip()

        if cur_target is None:
            m = _TARGET_RE.search(line)
            if m:
                cur_target = m.group(1)
                # 同一行开括号,后续行直到配对的右括号
                depth = line.count("(") - line.count(")")
                if depth <= 0:
                    cur_target = None
                continue
            continue

        # 在 add_executable 块内
        if stripped.startswith("#"):
            depth += 0
        else:
            m = _SRC_LINE_RE.match(line)
            if m and (not only_test_targets
                      or cur_target.endswith(TEST_TARGET_SUFFIX)):
                out.append((m.group(1), idx))
        depth += line.count("(") - line.count(")")
        if depth <= 0:
            cur_target = None
    return out


def registered_targets(cmake_text):
    """CMakeLists 里出现的所有 add_executable 目标名(用于断言目标没被整块删掉)。

    ⚠️ 必须用 `_TARGET_RE.finditer`,不能用 `re.findall(...)`。
    `_TARGET_RE` 本身就带一个捕获组,`findall` 在有捕获组时只返回**组内容**,
    于是 `magicblocks-l0-cli` 变成 `magicblocks-l0-cli` 还好 —— 但一旦以后有人
    给正则再加一个组,`findall` 会静默改成返回元组,比的是「元组 == 字符串」永远为假。
    这段代码踩过一次同类坑(见 _TARGET_RE 上方注释),所以统一走 finditer。
    """
    return [m.group(1) for m in _TARGET_RE.finditer(cmake_text)]


def last_registration_commit(repo, rel_path):
    """该路径最近一次被 **新增或修改** 的提交 => (sha, iso_date)。

    注意 `-S<path>` 匹配「增删行里含该字符串」的提交,所以它是**改动**史,
    不是「文件在磁盘上何时创建」。登记行被删掉的那次提交也会命中 ——
    对第 1 类违规正好是想要的答案(「最后一次碰它的提交」)。
    """
    needle = os.path.basename(rel_path)
    rc, out = _git(repo, "log", "-1", "--format=%H %cI", "-S" + needle,
                   "--", CMAKE_REL)
    if rc != 0 or not out.strip():
        return None, None
    parts = out.strip().split()
    return parts[0], (parts[1] if len(parts) > 1 else None)


def build_entries(repo, registered):
    return [
        {
            "path": path,
            "cmake_line": line,
            "last_commit": last_registration_commit(repo, path)[0],
            "last_date": last_registration_commit(repo, path)[1],
        }
        for path, line in registered
    ]


def load_baseline(path):
    with open(path, "r", encoding="utf-8") as fh:
        data = json.load(fh)
    if "entries" not in data or not isinstance(data["entries"], list):
        raise ValueError("基线缺 'entries' 数组")
    for e in data["entries"]:
        if "path" not in e:
            raise ValueError("基线条目缺 'path': %r" % (e,))
    return data


def main(argv):
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--root", default=None,
                    help="MagicBlocks 根目录(默认取脚本上级的 MagicBlocks)")
    ap.add_argument("--baseline", default=None, help="基线文件路径(默认 tools/test_registry_baseline.json)")
    ap.add_argument("--list", action="store_true", help="只打印当前登记清单")
    ap.add_argument("--update-baseline", action="store_true",
                    help="用当前 CMakeLists 重写基线(显式动作;改完必须重跑门禁)")
    args = ap.parse_args(argv)

    here = os.path.dirname(os.path.abspath(__file__))
    root = os.path.abspath(args.root or os.path.join(os.path.dirname(here), "MagicBlocks"))
    if not os.path.isdir(root):
        print("[G-TESTREG] 环境错误: 目录不存在: %s" % root)
        return 2

    repo = find_repo_root(root)
    if repo is None:
        print("[G-TESTREG] 环境错误: %s 向上找不到 .git(基线靠提交史取「上次登记时间」)" % root)
        return 2

    cmake_abs = os.path.join(root, "CMakeLists.txt")
    if not os.path.isfile(cmake_abs):
        print("[G-TESTREG] 环境错误: 找不到 %s" % cmake_abs)
        return 2
    with open(cmake_abs, "r", encoding="utf-8", errors="replace") as fh:
        cmake_text = fh.read()

    registered = parse_registered(cmake_text)
    if not registered:
        print("[G-TESTREG] 环境错误: 在 %s 里一条用例登记都没解析到 —— "
              "要么解析规则与文件结构已脱节,要么 add_executable 被整个删了。" % CMAKE_REL)
        return 2

    # 目标断言:基线里记的目标必须都还在(目标被整块删掉/改名 = 用例全没了)
    targets_now = registered_targets(cmake_text)

    # 「登记消失」必须比「条目少了」更严:块内源文件列表整体缩水、但删掉的那行
    # 恰好又是列表最后一条时,右括号会跑到上一行,条目数看着没变 ——
    # 早一版就漏检过这种形态(自测 test_red_when_registration_removed 抓到了)。
    # 所以除了「集合差」之外,再量**每个块的登记数**:比基线少就红。
    #
    # ⚠️ 比的是「登记条目数」,不是「行数跨度」。行跨度里夹着注释,
    # 删掉一行源文件时跨度只变 1,而注释行数的正常波动会把判断搅浑。
    # 条目数则是这条门禁真正关心的东西:登记了几份用例。
    #
    # 目标归属:按 add_executable 块顺序**只进不退**地跟踪当前目标。源文件行一定
    # 在它所属目标之后、下一个目标之前,所以「行号 > 最近那个 add 行」就是归属。
    # 早一版遍历全部目标、取最后一个匹配的,结果 44 条全算到了 `/CMakeLists.txt`
    # 末尾那个 `mb_shader_tool` 头上(基线里 counts 写成 {'mb_shader_tool': 44})。
    counts_now = {}
    _add_lines = {}
    cur_target = None
    for idx, raw in enumerate(cmake_text.splitlines(), 1):
        m = _TARGET_RE.search(raw)
        if m:
            cur_target = m.group(1)
            _add_lines[cur_target] = idx
            continue
        m = _SRC_LINE_RE.match(raw.rstrip())
        if m and cur_target and cur_target.endswith(TEST_TARGET_SUFFIX):
            counts_now[cur_target] = counts_now.get(cur_target, 0) + 1

    baseline_path = os.path.abspath(args.baseline or os.path.join(repo, BASELINE_REL))

    # ------------------------------------------------------------ --update-baseline
    if args.update_baseline:
        entries = build_entries(repo, registered)
        doc = {
            "_comment": (
                "测试登记基线。**只允许**通过 `python tools/check_test_registry.py "
                "--update-baseline` 生成。手工编辑会让门禁失去意义。"
                "每次更新都必须在提交说明里回答:「原来几条、现在几条、少的去哪了」。"
            ),
            "cmake": CMAKE_REL,
            "targets": targets_now,
            # counts:每个 add_executable 目标登记了几份用例。用它量「块有没有缩水」,
            # 补上「条目数不变但内容被删」这个盲区。
            "counts": counts_now,
            "count": len(entries),
            "entries": entries,
        }
        with open(baseline_path, "w", encoding="utf-8", newline="\n") as fh:
            json.dump(doc, fh, ensure_ascii=False, indent=2, sort_keys=False)
            fh.write("\n")
        print("[G-TESTREG] 基线已更新: %s (%d 条)" % (baseline_path, len(entries)))
        for e in entries:
            print("    %-58s %s (%s)" % (e["path"], (e["last_commit"] or "?")[:12],
                                         e["last_date"] or "?"))
        print("[G-TESTREG] 注意: 更新基线**不是**门禁通过。请重跑本脚本确认,"
              "并在提交说明里写明增删理由。")
        return 0

    # ------------------------------------------------------------ --list
    if args.list:
        print("[G-TESTREG] 仓库根: %s" % repo)
        print("[G-TESTREG] %s 里共 %d 条登记:" % (CMAKE_REL, len(registered)))
        for path, line in registered:
            print("  :%-5d %s" % (line, path))
        return 0

    # ------------------------------------------------------------ 判定
    try:
        baseline = load_baseline(baseline_path)
    except (OSError, ValueError) as exc:
        print("[G-TESTREG] 环境错误: 基线不可用 (%s): %s" % (baseline_path, exc))
        return 2

    base_map = {e["path"]: e for e in baseline["entries"]}
    cur_map = {p: ln for p, ln in registered}

    problems = []

    # (0) 目标消失
    for tgt in baseline.get("targets", []):
        if tgt not in targets_now:
            problems.append("add_executable 目标 '%s' 不见了(整个目标的用例全没了)" % tgt)

    # (1) 登记消失 —— 81ff884 那种形态
    removed = sorted(set(base_map) - set(cur_map))
    if removed:
        problems.append(
            "%d 条用例登记从 CMakeLists.txt 里消失了(护栏静默消失):" % len(removed))
        for path in removed:
            e = base_map[path]
            problems.append("    消失: %s" % path)
            problems.append("          基线记录: 在 CMakeLists.txt:%s 登记,"
                            "最后一次登记它的提交 %s (%s)"
                            % (e.get("cmake_line", "?"),
                               (e.get("last_commit") or "?")[:12],
                               e.get("last_date") or "?"))

    # (1b) 块缩水:条目集合没变,但某个目标登记的份数比基线少
    base_counts = baseline.get("counts") or {}
    shrunken = [(t, base_counts[t], counts_now.get(t, 0))
                for t in base_counts
                if t in targets_now and counts_now.get(t, 0) < base_counts[t]]
    if shrunken:
        problems.append("%d 个 add_executable 块登记的用例份数比基线少"
                        "(源文件列表被整行删掉、条目集合却看着没变):" % len(shrunken))
        for tgt, n_base, n_now in shrunken:
            problems.append("    缩水: %s  基线 %d 份,现在 %d 份" % (tgt, n_base, n_now))

    # (2) 幽灵登记
    #
    # 注意 join 的基准是 **MagicBlocks/**(root),而 cmake 里写的相对路径有两种形态:
    #   tests/xxx.cpp                       -> MagicBlocks/tests/xxx.cpp
    #   src/backend/vulkan/xxx_test.cpp     -> MagicBlocks/src/backend/vulkan/xxx_test.cpp
    # 早一版只拼了 `root/path`,对 `src/...` 恰好也对;但若把 root 误当成仓库根,
    # 所有条目都会变成"幽灵"。所以这里显式断言一次:只要有一条 src/ 条目被报成幽灵
    # 而文件其实在,就说明基准拼错了 —— 直接报环境错误,不要把它当成违规。
    ghosts = []
    for path, line in registered:
        if not os.path.isfile(os.path.join(root, path.replace("/", os.sep))):
            ghosts.append((path, line))
    if ghosts:
        misrooted = [p for p, _ in ghosts
                     if p.startswith("src/") and os.path.isfile(
                         os.path.join(repo, "MagicBlocks", p.replace("/", os.sep)))]
        if len(misrooted) == len([p for p, _ in ghosts if p.startswith("src/")]) and misrooted:
            print("[G-TESTREG] 环境错误: 幽灵检查的路径基准不对(src/ 条目在 %s 下其实存在)"
                  % os.path.join(repo, "MagicBlocks"))
            return 2
    if ghosts:
        problems.append("%d 条登记指向不存在的文件(构建会失败或空跑):" % len(ghosts))
        for path, line in ghosts:
            problems.append("    幽灵: %s  (CMakeLists.txt:%d,磁盘上没有 %s)"
                            % (path, line, path))

    # (3) 基线注水:基线记了,但在它自己记的登记提交里并不存在
    watered = []
    for path, e in base_map.items():
        sha = e.get("last_commit")
        if not sha:
            continue
        rc, out = _git(repo, "ls-tree", "-r", "--name-only", sha, "--", "MagicBlocks/" + path)
        if rc == 0 and not out.strip():
            # 该提交里这条路径不在 CMakeLists 的 add_executable 里(或路径根本不存在)
            rc2, body = _git(repo, "show", "%s:%s" % (sha, CMAKE_REL))
            if rc2 == 0 and os.path.basename(path) not in body:
                watered.append((path, sha))
    if watered:
        problems.append("%d 条基线记录在它声称的登记提交里其实不存在(基线被注水):"
                        % len(watered))
        for path, sha in watered:
            problems.append("    注水: %s (声称登记于 %s)" % (path, sha[:12]))

    # (4) 新增登记但基线没记录
    added = sorted(set(cur_map) - set(base_map))
    if added:
        problems.append("%d 条用例登记是基线里没有的(基线过期,需显式确认):" % len(added))
        for path in added:
            problems.append("    新增: %s  (CMakeLists.txt:%d)" % (path, cur_map[path]))

    if problems:
        print("[G-TESTREG] 违规 —— 测试登记表与基线不一致:")
        for p in problems:
            print("  " + p)
        print("")
        print("[G-TESTREG] 怎么处理:")
        print("  · 如果删/加登记是**有意**的: 在提交说明里回答")
        print("      「原来几条 / 现在几条 / 少的去哪了、它守护的东西由谁接管」,")
        print("    然后跑 `python tools/check_test_registry.py --update-baseline`")
        print("    把基线一起改掉 —— 这一动作本身就是存档。")
        print("  · 如果是**误删**: 把登记加回 %s,不要动基线。" % CMAKE_REL)
        print("  · 如果是幽灵登记: 删除该登记行,或把文件补回来。")
        return 1

    print("[G-TESTREG] OK 测试登记表与基线一致: %d 条(基线 %d 条),"
          "无消失、无幽灵、无注水、无过期、无缩水"
          % (len(registered), baseline.get("count", len(base_map))))
    return 0


if __name__ == "__main__":
    # Windows 默认把 stdout 按 ACP(中文机 = GBK)编码。本脚本的输出是给人读的、
    # 也是给门禁自测 assertIn 断言的,两边都按 UTF-8 走才不会出现
    # 「门禁判对了、测试却说没看到那几个字」。errors="replace" 保证绝不因编码崩掉。
    try:
        sys.stdout.reconfigure(encoding="utf-8", errors="replace")
        sys.stderr.reconfigure(encoding="utf-8", errors="replace")
    except (AttributeError, ValueError):
        pass
    sys.exit(main(sys.argv[1:]))
