import os
import sys
import unittest
from unittest import mock

sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
from deps_lib import mirror


class TestMirrorUrl(unittest.TestCase):
    def test_mirror_url_prepends_prefix(self):
        self.assertEqual(
            mirror.mirror_url("https://github.com/glfw/glfw.git", "https://ghproxy.net/"),
            "https://ghproxy.net/https://github.com/glfw/glfw.git",
        )

    def test_mirror_url_none_prefix_returns_original(self):
        self.assertEqual(
            mirror.mirror_url("https://github.com/glfw/glfw.git", None),
            "https://github.com/glfw/glfw.git",
        )


class TestPickMirrorPrefix(unittest.TestCase):
    def test_returns_fastest_reachable(self):
        with mock.patch.object(mirror, "_probe", side_effect=[3.0, 0.2]):
            self.assertEqual(mirror.pick_mirror_prefix(), "https://gh-proxy.com/")

    def test_returns_none_when_all_unreachable(self):
        with mock.patch.object(mirror, "_probe", return_value=None):
            self.assertIsNone(mirror.pick_mirror_prefix())

    def test_returns_none_when_no_prefixes(self):
        with mock.patch.object(mirror, "MIRROR_PREFIXES", []):
            self.assertIsNone(mirror.pick_mirror_prefix())


class TestProbe(unittest.TestCase):
    def test_probe_returns_elapsed_on_success(self):
        # 用 MagicMock:with urlopen(...) 走上下文管理器协议,普通 Mock 不支持 __enter__
        fake = mock.MagicMock()
        fake.read.return_value = b""
        with mock.patch("deps_lib.mirror.urllib.request.urlopen", return_value=fake):
            t = mirror._probe("https://ghproxy.net/", 3.0)
        self.assertIsInstance(t, float)
        self.assertGreaterEqual(t, 0.0)
        # 不能用 > 0:mock 的 urlopen 立即返回时,两次 time.monotonic() 可能落在同一个
        # 时钟刻度上,差值正好 0.0(实测踩到过,报 "0.0 not greater than 0")。
        # 被测契约是「成功时返回一个非负的耗时秒数」,0.0 合法;真取反/取错对象会是负数,
        # 仍被这条断言挡下。见下方 test_probe_negative_elapsed_is_contract_violation。

    def test_probe_returns_none_on_error(self):
        with mock.patch("deps_lib.mirror.urllib.request.urlopen",
                        side_effect=OSError("unreachable")):
            self.assertIsNone(mirror._probe("https://ghproxy.net/", 3.0))

    def test_probe_zero_elapsed_is_accepted(self):
        # 上一条断言的「能过」半边:时钟不前进(同一刻度)时必须判过,这是原来 > 0 会红的场景。
        fake = mock.MagicMock()
        fake.read.return_value = b""
        with mock.patch("deps_lib.mirror.urllib.request.urlopen", return_value=fake), \
                mock.patch("deps_lib.mirror.time.monotonic", side_effect=[5.0, 5.0]):
            t = mirror._probe("https://ghproxy.net/", 3.0)
        self.assertEqual(t, 0.0)
        self.assertGreaterEqual(t, 0.0)

    def test_probe_equal_clock_is_not_none(self):
        # 0.0 不能被 None 吞掉:0.0 是合法结果,None 才表示不可达。选镜像逻辑靠这一点区分
        # 「0ms 可达」与「不可达」,否则 pick_mirror_prefix 会把最快镜像当失败跳过。
        fake = mock.MagicMock()
        fake.read.return_value = b""
        with mock.patch("deps_lib.mirror.urllib.request.urlopen", return_value=fake), \
                mock.patch("deps_lib.mirror.time.monotonic", side_effect=[1.0, 1.0]):
            t = mirror._probe("https://ghproxy.net/", 3.0)
        self.assertIsNotNone(t)
        with mock.patch.object(mirror, "_probe", side_effect=[0.0, 0.5]):
            self.assertEqual(mirror.pick_mirror_prefix(), "https://ghproxy.net/")

    def test_zero_and_none_are_not_conflated(self):
        # 反向对照:同一条断言下,负数(时钟回拨/取反)必须红;None 直接不可比较,也必须红。
        # 证明 assertGreaterEqual(t, 0.0) 不是「恒真」装饰。
        for bad, expected in ((-0.5, AssertionError), (None, TypeError)):
            with self.assertRaises(expected):
                self.assertGreaterEqual(bad, 0.0)

    def test_probe_negative_elapsed_is_contract_violation(self):
        # 端到端反向对照:monotonic 回拨时 _probe 会返回负数,原契约断言必须拦住它。
        fake = mock.MagicMock()
        fake.read.return_value = b""
        with mock.patch("deps_lib.mirror.urllib.request.urlopen", return_value=fake), \
                mock.patch("deps_lib.mirror.time.monotonic", side_effect=[7.5, 7.0]):
            t = mirror._probe("https://ghproxy.net/", 3.0)
        self.assertEqual(t, -0.5)
        with self.assertRaises(AssertionError):
            self.assertGreaterEqual(t, 0.0)
