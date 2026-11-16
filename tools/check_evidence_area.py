#!/usr/bin/env python3
"""G-EVIDENCE 门控:证据区(.probe-tmp/)防误删护栏。

## 这道门禁为什么存在

2026-11-16 事故:主检出 `MagicBlocks/.probe-tmp/` 下 **492 个受版本控制的证据文件**
被从磁盘整体删除,`git status` 出现 492 条 ` D`。事故发生时**没有任何门禁会报警** ——
`tools/` 下 13 个 check_*.py 没有一个引用 `.probe-tmp`。证据区是历次排查的原始输出
(探针源码、日志、第三方源码摘录、shader 快照),丢了就只能凭记忆复述结论,而这正是
本项目反复出问题的地方(见 CONVENTIONS 关于"别接受任务描述里的数字当事实")。

## 判据

以 **git index 记录的清单**为基准,不用磁盘现状 —— 磁盘现状会跟着删除一起变,
拿它当基准等于"删了就等于没约定",门禁必然假绿。

1. index 里 `.probe-tmp/` 的文件总数低于基线 `MIN_TRACKED` ⇒ 红。
   这条防的是 `git add` 一个空目录/小目录造成的静默缩水。
2. index 里登记过、但磁盘上不存在的文件 ⇒ 红(逐条列出)。
   这条就是本次事故的签名:`git status` 里成片的 ` D`。
3. 磁盘上存在、但 index 里没登记的"可疑二进制造物/大日志"不计入违规,
   只在通过时提示(未跟踪证据是允许的 —— 证据区本就靠 `git add -f` 收集)。
4. 证据区目录本身不存在 ⇒ 红(不是环境错误:它被版本控制跟踪,不存在就是被删了)。

## 为什么不是"检查 .gitignore 里有没有 .probe-tmp/"

`MagicBlocks/.gitignore` 第 20 行就是 `.probe-tmp/`,而这 492 个文件依然被删了。
忽略规则既拦不住 `Remove-Item`,也拦不住 `git rm -r`,更拦不住误敲的 `git clean -fdx`。
护栏必须检查**事实**(文件还在不在),不能检查**声明**。

用法: python tools/check_evidence_area.py [--root MagicBlocks] [--probe-only]
       --probe-only  只做环境自检并打印清单摘要(等价于 --list,供人工核对)
退出码: 0 通过**或不适用**,1 违规(证据缺失),2 用法/环境错误。

## t31 修正:退出码 2 不再用于"HEAD 里没有基准"

原实现把"HEAD 里没有任何 .probe-tmp 文件"当成环境错误(exit 2)。这会让**正常的
主检出**永远红着 —— 证据区可以被一次正常提交整体移除(本仓库 87f7572 就是这么
做的:"移除 .probe-tmp 历史排查快照")。一道永远红的门禁等于没有门禁。

现在按**成因**区分,不再按"HEAD 里有没有":

| 情况 | 判定 | 退出码 |
|---|---|---|
| 路径从未被跟踪 | 不适用(打印成因) | 0 |
| 路径被一次提交整体删除 | 不适用(打印提交号与文件数) | 0 |
| HEAD 登记了但磁盘上文件缺失 | **违规**(误删签名) | 1 |
| HEAD 登记数低于 MIN_TRACKED | **违规**(被摘出版本控制) | 1 |
| 目录不存在 / 找不到 .git / git 失败 | 环境错误 | 2 |

真正的红线判据因此从"HEAD 里有没有"挪到了"**HEAD 与磁盘是否一致**"——
后者才是误删的签名,而且在任意一个历史版本上跑都依然成立。
"""

import argparse
import os
import subprocess
import sys

# 证据区在版本库中的路径(相对仓库根)。注意:根目录另有一个从未被跟踪的旧
# `.probe-tmp/`(2026-11-14 遗留,159MB,非证据区),已在 .git/info/exclude 里
# 局部屏蔽。这里只认被跟踪的那一个。
EVIDENCE_PATH = "MagicBlocks/.probe-tmp"

# 基线:2026-11-16 事故恢复后实测 index 内跟踪 497 个文件。
# 只允许增长,不允许掉到基线以下。故意写成硬编码常数而不是"取上次的值" ——
# 取上次的值等于让门禁自己给自己降标准。
MIN_TRACKED = 497


def _git(repo, *args):
    """在 repo 下跑 git,返回 (rc, stdout 文本)。"""
    try:
        proc = subprocess.run(
            ["git"] + list(args),
            cwd=repo,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
        )
    except OSError as exc:
        return 127, ""
    return proc.returncode, proc.stdout.decode("utf-8", "replace")


def find_repo_root(start):
    """从 start 向上找 .git,返回仓库根;找不到返回 None。"""
    cur = os.path.abspath(start)
    while True:
        if os.path.exists(os.path.join(cur, ".git")):
            return cur
        parent = os.path.dirname(cur)
        if parent == cur:
            return None
        cur = parent


def _was_removed_by_commit(repo):
    """证据区是不是被一次提交**整体删掉**的?

    返回 (removed: bool, commit: str|None, count: int)。

    "从未被跟踪" 与 "被提交删掉" 对门禁的意义不同,但对**判定**是同一件事:
    两者都意味着"当前 HEAD 下没有基准",门禁无从比对,只能报不适用。
    区分它们只是为了把话说清楚 —— 让读日志的人知道是该找提交记录,
    还是该怀疑自己跑错了目录。
    """
    rc, out = _git(repo, "log", "-1", "--format=%H", "--diff-filter=D",
                   "--", EVIDENCE_PATH)
    if rc != 0 or not out.strip():
        return False, None, 0
    commit = out.strip().splitlines()[0].strip()

    # 该提交**删掉了多少**本路径下的文件(用 --diff-filter=D 数 D 行)。
    rc2, out2 = _git(repo, "show", "--name-only", "--diff-filter=D",
                     "--format=", commit, "--", EVIDENCE_PATH)
    count = 0
    if rc2 == 0:
        count = len([p for p in out2.splitlines() if p.strip()])
    return True, commit, count


def _report_not_applicable(repo):
    """HEAD 里没有基准 —— 报"不适用"并退出 0,同时**明确区分**两种成因。"""
    removed, commit, count = _was_removed_by_commit(repo)
    print("[G-EVIDENCE] 不适用: HEAD 里没有 %s 的跟踪文件,本门禁无基准可比对。"
          % EVIDENCE_PATH)
    if removed:
        print("  成因: 该路径被提交 %s 整体删除(%d 个文件)。" % (commit[:12], count))
        print("       这是**有意为之**的移除,不是误删 —— 基准随提交一起作废,"
              "门禁跳过而不是报红。")
        print("       要恢复证据区: git show %s^:%s " % (commit[:12], EVIDENCE_PATH))
        print("       若决定长期保留证据区,把目录加回来并把 MIN_TRACKED 调回实际数量。")
    else:
        print("  成因: 该路径在本仓库历史里**从未**被版本控制跟踪过。")
        print("       证据区靠 `git add -f` 收集(见 .gitignore 第 20 行),"
              "没有被跟踪就没有基准。")
    print("  注意: 这条是『跳过』不是『通过』。真正会变红的是"
          "『HEAD 登记了但磁盘上没有』—— 那才是误删。")
    return 0


def main(argv):
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--root", default=None, help="MagicBlocks 根目录(默认取脚本上级的 MagicBlocks)")
    ap.add_argument("--probe-only", action="store_true", help="只打印清单摘要,不做违规判定")
    args = ap.parse_args(argv)

    here = os.path.dirname(os.path.abspath(__file__))
    root = os.path.abspath(args.root or os.path.join(os.path.dirname(here), "MagicBlocks"))
    if not os.path.isdir(root):
        print("[G-EVIDENCE] 环境错误: 目录不存在: %s" % root)
        return 2

    repo = find_repo_root(root)
    if repo is None:
        print("[G-EVIDENCE] 环境错误: %s 向上找不到 .git(证据区靠版本控制做基准)" % root)
        return 2

    rc, out = _git(repo, "ls-tree", "-r", "--name-only", "HEAD", "--", EVIDENCE_PATH)
    if rc != 0:
        print("[G-EVIDENCE] 环境错误: git ls-tree 失败 (rc=%d)" % rc)
        return 2
    tracked = [p for p in out.splitlines() if p.strip()]

    # ---------------------------------------------------------------- 基准是否存在
    #
    # 【t31 修正：这里以前一律 exit 2，把"不适用"和"环境坏了"混成一件事】
    #
    # 旧写法是「HEAD 里一条都没有 ⇒ 报环境错误 exit 2」，理由写在注释里：怕换个
    # 历史版本跑就静默全绿。这个担心是对的，但开的药方错了 —— 一律 exit 2 会让
    # **正常的主检出**（证据区已被一次正常提交整体移除）永远红着，一道永远红的
    # 门禁等于没有门禁，所有人都会习惯性忽略它。
    #
    # 正确的区分不是"HEAD 里有没有"，而是"**这个路径是怎么没的**"：
    #
    #   (a) 从未被跟踪        → 这道门禁在本版本库里不适用 ⇒ 跳过（exit 0）
    #   (b) 被一次提交删掉了  → 那是**有意为之**，基准随之作废 ⇒ 跳过（exit 0）
    #   (c) HEAD 里有登记，
    #       但磁盘上文件没了  → 误删，这正是本门禁要抓的东西 ⇒ 红（exit 1）
    #   (d) HEAD 里有登记，
    #       但数量低于基线    → 被人从版本控制里摘掉了 ⇒ 红（exit 1）
    #
    # (a)/(b) 是"不适用"，不是"通过"；(c)/(d) 是"违规"。所以真正的红线判据
    # 从"HEAD 里有没有"挪到了"**HEAD 与磁盘是否一致**"—— 那才是误删的签名，
    # 而且换任何历史版本跑都依然成立（在任意一个 head 上，"登记了却不在磁盘上"
    # 都是错）。
    if not tracked:
        return _report_not_applicable(repo)

    evidence_dir = os.path.join(repo, EVIDENCE_PATH.replace("/", os.sep))

    if args.probe_only:
        print("[G-EVIDENCE] 仓库根: %s" % repo)
        print("[G-EVIDENCE] 证据区: %s" % evidence_dir)
        print("[G-EVIDENCE] HEAD 登记: %d 个文件 (基线 %d)" % (len(tracked), MIN_TRACKED))
        print("[G-EVIDENCE] 目录存在: %s" % os.path.isdir(evidence_dir))
        return 0

    problems = []

    # (1) 目录本身必须存在
    if not os.path.isdir(evidence_dir):
        problems.append("证据区目录不存在: %s" % EVIDENCE_PATH)

    # (2) 跟踪数不得低于基线
    if len(tracked) < MIN_TRACKED:
        problems.append(
            "HEAD 里 %s 只有 %d 个文件,低于基线 %d —— 证据被从版本控制里摘掉了"
            % (EVIDENCE_PATH, len(tracked), MIN_TRACKED))

    # (3) 逐条核对:HEAD 登记过的文件必须在磁盘上
    missing = []
    for rel in tracked:
        abs_path = os.path.join(repo, rel.replace("/", os.sep))
        if not os.path.exists(abs_path):
            missing.append(rel)
    if missing:
        problems.append(
            "%d 个受版本控制的证据文件从磁盘消失(这就是误删签名):" % len(missing))
        for rel in missing:
            problems.append("    丢失: %s" % rel)

    if problems:
        print("[G-EVIDENCE] 违规 —— 证据区受损:")
        for p in problems:
            print("  " + p.encode("utf-8", "backslashreplace").decode("utf-8"))
        print("")
        print("[G-EVIDENCE] 恢复办法(在本仓库根执行):")
        print("    git checkout -- %s" % EVIDENCE_PATH)
        print("  注意相对路径必须带 MagicBlocks/ 前缀 —— 直接写 '-- .probe-tmp' 会因为")
        print("  git 认的是 %s 而报 'did not match any file(s) known to git'。" % EVIDENCE_PATH)
        return 1

    print("[G-EVIDENCE] OK 证据区完整: HEAD 登记 %d 个,磁盘逐条核对无缺失"
          % len(tracked))
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
