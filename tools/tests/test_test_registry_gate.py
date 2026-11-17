"""G-TESTREG 闸门自测(CTA: 闸门自己也要有负向对照)。

每个用例都在临时副本上跑,不碰仓库里的 CMakeLists。
"""
import io
import json
import os
import shutil
import subprocess
import sys
import tempfile
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
GATE = os.path.join(os.path.dirname(os.path.dirname(HERE)), "tools",
                    "check_test_registry.py")


def _run(args, cwd=None):
    # ⚠️ 必须显式给子进程 UTF-8 环境:Windows 默认走 ACP(中文机 = GBK),
    # 门禁打印的中文在这一侧 decode("utf-8") 会变成替换字符,
    # 于是 `assertIn("消失", out)` 全线失败 —— 而**门禁本身是对的**。
    # 这个坑在 ctest 下更隐蔽:py 的 sys.stdout 继承了 ACP,连 assertIn 的字面量都编码坏了。
    env = dict(os.environ)
    env["PYTHONIOENCODING"] = "utf-8"
    env["PYTHONUTF8"] = "1"
    proc = subprocess.run([sys.executable, GATE] + args,
                          cwd=cwd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                          env=env)
    return proc.returncode, proc.stdout.decode("utf-8", "replace")


class TestTestRegistryGate(unittest.TestCase):
    """闸门在「登记消失 / 幽灵登记 / 基线过期 / 注水」四种形态下都必须变红。"""

    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.mkdtemp(prefix="t37-testreg-")
        cls.mb = os.path.join(cls.tmp, "MagicBlocks")
        os.makedirs(os.path.join(cls.mb, "tests"))

        # 两个真实存在的测试文件
        for name in ("a_test.cpp", "b_test.cpp"):
            open(os.path.join(cls.mb, "tests", name), "w").close()

        # `other` 目标:名字不以 _test 结尾,门禁必须**忽略**它(CLI/工具目标)
        cls.cmake_body = (
            "add_executable(other\n"
            "  src/x.cpp)\n"
            "add_executable(magicblocks_test\n"
            "  tests/a_test.cpp\n"
            "  tests/b_test.cpp)\n"
        )
        cls._write_cmake(cls.cmake_body)

        # 最小 .git,让 --update-baseline 能跑(退化为 last_commit=None)
        os.makedirs(os.path.join(cls.tmp, ".git"), exist_ok=True)

        cls.baseline = os.path.join(cls.tmp, "base.json")
        rc, out = _run(["--root", cls.mb, "--baseline", cls.baseline,
                        "--update-baseline"])
        assert rc == 0, out

    @classmethod
    def _write_cmake(cls, body):
        with open(os.path.join(cls.mb, "CMakeLists.txt"), "w", encoding="utf-8",
                  newline="\n") as fh:
            fh.write(body)

    @classmethod
    def tearDownClass(cls):
        shutil.rmtree(cls.tmp, ignore_errors=True)

    def setUp(self):
        self._write_cmake(self.cmake_body)

    def _gate(self):
        return _run(["--root", self.mb, "--baseline", self.baseline])

    # ---------------------------------------------------------------- 基线态
    def test_green_when_unchanged(self):
        rc, out = self._gate()
        self.assertEqual(rc, 0, out)
        self.assertIn("OK", out)

    # ---------------------------------------------------------------- 1 登记消失
    def test_red_when_registration_removed(self):
        self._write_cmake(self.cmake_body.replace("  tests/b_test.cpp)", ")"))
        rc, out = self._gate()
        self.assertEqual(rc, 1, out)
        self.assertIn("b_test.cpp", out)
        self.assertIn("消失", out)

    def test_red_when_last_registration_line_deleted(self):
        """删掉列表最后一行、把右括号补到上一行 —— 条目集合看着没变,只少一份。

        这是自测抓到的真漏检:早一版只比「路径集合」,这条形完全看不见。
        """
        self._write_cmake(self.cmake_body.replace(
            "  tests/a_test.cpp\n  tests/b_test.cpp)", "  tests/a_test.cpp)"))
        rc, out = self._gate()
        self.assertEqual(rc, 1, out)
        self.assertIn("缩水", out)
        self.assertIn("magicblocks_test", out)

    def test_red_when_registration_commented_out(self):
        # captain 要求的那个动作:注释掉一条登记
        self._write_cmake(self.cmake_body.replace(
            "  tests/b_test.cpp", "  # tests/b_test.cpp"))
        rc, out = self._gate()
        self.assertEqual(rc, 1, out)
        self.assertIn("b_test.cpp", out)

    # ---------------------------------------------------------------- 2 幽灵登记
    def test_red_when_ghost_registration(self):
        # 登记行指向一个不存在的文件
        self._write_cmake(self.cmake_body.replace(
            "  tests/b_test.cpp)", "  tests/b_test.cpp\n  tests/gone_test.cpp)"))
        rc, out = self._gate()
        self.assertEqual(rc, 1, out)
        self.assertIn("gone_test.cpp", out)
        self.assertIn("幽灵", out)

    def test_ghost_file_missing_on_disk(self):
        self._write_cmake(self.cmake_body.replace(
            "  tests/b_test.cpp", "  tests/b_test.cpp\n  tests/gone_test.cpp"))
        rc, out = self._gate()
        self.assertEqual(rc, 1, out)
        self.assertIn("gone_test.cpp", out)
        self.assertIn("幽灵", out)

    # ---------------------------------------------------------------- 4 基线过期
    def test_red_when_new_registration_not_in_baseline(self):
        open(os.path.join(self.mb, "tests", "c_test.cpp"), "w").close()
        self._write_cmake(self.cmake_body.replace(
            "  tests/b_test.cpp)", "  tests/b_test.cpp\n  tests/c_test.cpp)"))
        rc, out = self._gate()
        self.assertEqual(rc, 1, out)
        self.assertIn("c_test.cpp", out)

    # ---------------------------------------------------------------- 3 基线注水
    def test_red_when_baseline_watered(self):
        doc = json.load(open(self.baseline, encoding="utf-8"))
        doc["entries"].append({"path": "tests/never_existed_test.cpp",
                               "cmake_line": 1, "last_commit": None,
                               "last_date": None})
        doc["count"] = len(doc["entries"])
        bad = os.path.join(self.tmp, "watered.json")
        json.dump(doc, open(bad, "w", encoding="utf-8", newline="\n"),
                  ensure_ascii=False, indent=2)
        rc, out = _run(["--root", self.mb, "--baseline", bad])
        self.assertEqual(rc, 1, out)
        self.assertIn("never_existed_test.cpp", out)

    # ---------------------------------------------------------------- 环境错误
    def test_env_error_when_baseline_missing(self):
        rc, out = _run(["--root", self.mb,
                        "--baseline", os.path.join(self.tmp, "nope.json")])
        self.assertEqual(rc, 2, out)

    def test_env_error_when_nothing_parsed(self):
        self._write_cmake("add_executable(other\n  src/x.cpp)\n")
        rc, out = self._gate()
        self.assertEqual(rc, 2, out)

    # ---------------------------------------------------------------- 解析正确性
    def test_last_source_line_with_closing_paren_is_parsed(self):
        """列表最后一条源文件行带右括号 —— 漏掉它 = 闸门自己也漏检。"""
        rc, out = _run(["--root", self.mb, "--list"])
        self.assertEqual(rc, 0, out)
        self.assertIn("tests/b_test.cpp", out)


if __name__ == "__main__":
    unittest.main(verbosity=2)
