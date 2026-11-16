#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""tools/check_evidence_area.py 的自测。

门禁脚本存在但断言不对，会一直假绿（第 1 版审阅指出）。这里在临时目录里
各造一个**真的 git 仓库**（门禁的判据基于 git index，假仓库骗不了它），
分别验证:

  1. 完整仓库             -> 退出码 0
  2. 删掉一个证据文件     -> 退出码 1，且输出点名该文件
  3. 证据区目录整体消失   -> 退出码 1
  4. 基线常数抬高         -> 退出码 1（验证"跟踪数不得低于基线"这一条）
  5. HEAD 里没有该路径    -> 退出码 2（环境错误，不是"通过"）
  6. --probe-only         -> 退出码 0 且不做判定

运行: python -m unittest discover -s tools/tests -p "test_evidence_area_gate.py" -v
"""

import os
import shutil
import subprocess
import sys
import tempfile
import unittest
from contextlib import redirect_stdout
from io import StringIO

TOOLS_DIR = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
if TOOLS_DIR not in sys.path:
    sys.path.insert(0, TOOLS_DIR)

import check_evidence_area  # noqa: E402

EV = check_evidence_area.EVIDENCE_PATH  # "MagicBlocks/.probe-tmp"


def _git(repo, *args):
    return subprocess.run(
        ["git", "-c", "user.name=t29", "-c", "user.email=t29@local"] + list(args),
        cwd=repo, stdout=subprocess.PIPE, stderr=subprocess.PIPE)


def make_repo(files):
    """建临时仓库,写入 files(dict: 相对路径 -> 内容),全部 add 并 commit。"""
    repo = tempfile.mkdtemp(prefix="t29-gate-")
    _git(repo, "init", "-q")
    # 关闭自动换行转换,免得 LF/CRLF 影响内容比较
    _git(repo, "config", "core.autocrlf", "false")
    for rel, text in files.items():
        abs_path = os.path.join(repo, rel.replace("/", os.sep))
        os.makedirs(os.path.dirname(abs_path), exist_ok=True)
        with open(abs_path, "w", encoding="utf-8", newline="\n") as fh:
            fh.write(text)
    _git(repo, "add", "-A")
    _git(repo, "commit", "-q", "-m", "seed")
    return repo


def run_gate(root):
    """跑门禁,返回 (退出码, 输出)。"""
    buf = StringIO()
    with redirect_stdout(buf):
        rc = check_evidence_area.main(["--root", root])
    return rc, buf.getvalue()


class EvidenceAreaGateTest(unittest.TestCase):
    def setUp(self):
        self.repo = None
        self._saved_min = check_evidence_area.MIN_TRACKED

    def tearDown(self):
        check_evidence_area.MIN_TRACKED = self._saved_min
        if self.repo and os.path.isdir(self.repo):
            shutil.rmtree(self.repo, ignore_errors=True)

    def _seed(self, n=3):
        files = {}
        for i in range(n):
            files["%s/ev_%d.txt" % (EV, i)] = "evidence %d\n" % i
        self.repo = make_repo(files)
        # 临时仓库里证据文件数远小于真实基线,把基线降到 1 才谈得上"通过"
        check_evidence_area.MIN_TRACKED = 1
        return os.path.join(self.repo, "MagicBlocks")

    def test_complete_repo_passes(self):
        root = self._seed()
        rc, out = run_gate(root)
        self.assertEqual(rc, 0, out)
        self.assertIn("OK", out)

    def test_single_deleted_file_turns_red(self):
        root = self._seed()
        victim = os.path.join(root, ".probe-tmp", "ev_1.txt")
        os.remove(victim)
        rc, out = run_gate(root)
        self.assertEqual(rc, 1, out)
        # 必须点名是哪一个文件,不能只说"有缺失"
        self.assertIn("ev_1.txt", out)
        self.assertNotIn("ev_0.txt", out)

    def test_whole_dir_gone_turns_red(self):
        root = self._seed()
        shutil.rmtree(os.path.join(root, ".probe-tmp"))
        rc, out = run_gate(root)
        self.assertEqual(rc, 1, out)
        self.assertIn("目录不存在", out)

    def test_tracked_count_below_baseline_turns_red(self):
        root = self._seed()
        # 文件都在磁盘上,但基线要求 999 个 —— 只有"跟踪数"这一条能抓住
        check_evidence_area.MIN_TRACKED = 999
        rc, out = run_gate(root)
        self.assertEqual(rc, 1, out)
        self.assertIn("低于基线", out)

    # ---------------------------------------------------------------- t31 修正后的口径
    #
    # 旧用例叫 test_no_such_path_in_head_is_env_error，断言"HEAD 里没有 .probe-tmp
    # ⇒ rc=2"。t31 把这个口径反过来了：**没有基准是不适用，不是环境错误**。
    # 原口径会让正常主检出永远红着（本仓库 87f7572 就是一次正常的整体移除）。
    # 下面把三种情况分开钉住，其中 (c) 是真正的红线，(a)/(b) 是跳过。

    def test_path_never_tracked_is_not_applicable(self):
        """(a) 从未被跟踪 ⇒ 不适用，rc=0，且必须说清成因。"""
        self.repo = make_repo({"MagicBlocks/src/a.cpp": "int main(){return 0;}\n"})
        root = os.path.join(self.repo, "MagicBlocks")
        rc, out = run_gate(root)
        self.assertEqual(rc, 0, out)
        self.assertIn("不适用", out)
        self.assertIn("从未", out)
        # 关键：不能报成"通过"——"跳过"和"通过"在日志里必须看得见区别
        self.assertNotIn("OK 证据区完整", out)

    def test_path_removed_by_commit_is_not_applicable(self):
        """(b) 被一次提交整体删除 ⇒ 不适用，rc=0，并点名那个提交。"""
        self.repo = make_repo({"%s/ev_0.txt" % EV: "evidence\n",
                               "MagicBlocks/src/a.cpp": "int x;\n"})
        _git(self.repo, "rm", "-r", "-q", "--quiet", EV)
        _git(self.repo, "commit", "-q", "-m", "intentionally remove evidence area")
        root = os.path.join(self.repo, "MagicBlocks")
        check_evidence_area.MIN_TRACKED = 1
        rc, out = run_gate(root)
        self.assertEqual(rc, 0, out)
        self.assertIn("不适用", out)
        self.assertIn("整体删除", out)
        # 必须区分"有意移除"与"从未跟踪"，否则读日志的人无从下手
        self.assertIn("有意为之", out)

    def test_tracked_but_missing_on_disk_is_red_not_green(self):
        """(c) 真正的红线：HEAD 登记了，磁盘上没有 ⇒ rc=1（负向对照）。

        这条是与 (a)/(b) 的对照 —— 同样是"HEAD 里没有要核对的文件消失"这种表象，
        只有这一种必须报红。放进同一个测试类里是为了让后来改口径的人一眼看到
        三条口径的边界在哪。
        """
        root = self._seed()
        for name in ("ev_0.txt", "ev_1.txt", "ev_2.txt"):
            os.remove(os.path.join(root, ".probe-tmp", name))
        rc, out = run_gate(root)
        self.assertEqual(rc, 1, out)
        self.assertIn("ev_0.txt", out)  # 逐条点名

    def test_probe_only_does_not_judge(self):
        root = self._seed()
        shutil.rmtree(os.path.join(root, ".probe-tmp"))
        buf = StringIO()
        with redirect_stdout(buf):
            rc = check_evidence_area.main(["--root", root, "--probe-only"])
        # 目录都没了,但 --probe-only 只做自检,不许判失败
        self.assertEqual(rc, 0, buf.getvalue())


if __name__ == "__main__":
    unittest.main()
