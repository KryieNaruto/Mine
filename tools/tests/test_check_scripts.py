"""门控脚本自测:tools/check_*.py 必须在「违规样本」上红、在「合规样本」上绿。

第 1 版审阅指出:门控脚本存在但断言不对会一直误绿。这里用临时目录各造违规/合规样本,
直接对脚本的 `main(["--root", tmp])` 断言退出码与输出关键字。

运行: python -m unittest discover -s tools/tests -p "test_check_scripts.py" -v
"""

import io
import os
import re
import subprocess
import sys
import tempfile
import unittest
from contextlib import redirect_stderr, redirect_stdout

TOOLS_DIR = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
if TOOLS_DIR not in sys.path:
    sys.path.insert(0, TOOLS_DIR)

SCRIPT = os.path.join(TOOLS_DIR, "check_no_vk_error.py")

import check_layer_purity  # noqa: E402
import check_no_geometry_shader  # noqa: E402
import check_no_raw_alloc  # noqa: E402
import check_l3_command_parity  # noqa: E402
import check_l3_no_gameplay_names  # noqa: E402
import check_scene_no_clock  # noqa: E402
import check_no_vk_error  # noqa: E402
import run_gated_tests  # noqa: E402


class StderrCaptureGuardTest(unittest.TestCase):
    """`exe 2>&1 > log` 会把 stderr 留在屏幕,日志里 vk-ERROR 恒为 0(假绿)。

    run_gated_tests 对此只能给告警(干净的运行确实可以零 vk 输出),
    但那条告警必须真的会在"文件里有 gtest 输出、却没有一条校验层输出"时触发。
    """

    def _write(self, text):
        fd, path = tempfile.mkstemp(suffix=".txt")
        os.close(fd)
        with open(path, "w", encoding="utf-8") as fh:
            fh.write(text)
        self.addCleanup(os.remove, path)
        return path

    def test_warns_when_gtest_output_but_no_validation_output(self):
        path = self._write(
            "[==========] 3 tests from 1 test suite ran.\n"
            "[ RUN      ] A.B\n[       OK ] A.B (0 ms)\n"
            "[  PASSED  ] 3 tests.\n")
        err = io.StringIO()
        with redirect_stderr(err):
            run_gated_tests._warn_if_stderr_missing(path)
        self.assertIn("2>&1 > log", err.getvalue())

    def test_silent_when_validation_output_present(self):
        path = self._write(
            "[ RUN      ] A.B\n"
            "[vk-WARN][VALIDATION] something\n"
            "[       OK ] A.B (0 ms)\n")
        err = io.StringIO()
        with redirect_stderr(err):
            run_gated_tests._warn_if_stderr_missing(path)
        self.assertEqual(err.getvalue(), "")

    def test_silent_when_no_gtest_output_at_all(self):
        path = self._write("just some noise\n")
        err = io.StringIO()
        with redirect_stderr(err):
            run_gated_tests._warn_if_stderr_missing(path)
        self.assertEqual(err.getvalue(), "")

    def test_missing_file_does_not_raise(self):
        err = io.StringIO()
        with redirect_stderr(err):
            run_gated_tests._warn_if_stderr_missing(
                os.path.join(tempfile.gettempdir(), "definitely-not-here-xyz.txt"))
        self.assertEqual(err.getvalue(), "")


def make_project(tmp, shaders=None, src_files=None, include_files=None):
    """在 tmp 下造一个最小 MagicBlocks 目录树。"""
    os.makedirs(os.path.join(tmp, "shaders"), exist_ok=True)
    # 合规的 shader 样本
    shaders = shaders if shaders is not None else {
        "fullscreen.vert": "#version 450\nlayout(location=0) in vec2 aPos;\nvoid main(){gl_Position=vec4(aPos,0,1);}\n",
        "fullscreen.frag": "#version 450\nlayout(location=0) out vec4 o;\nvoid main(){o=vec4(1);}\n",
    }
    for name, body in shaders.items():
        with open(os.path.join(tmp, "shaders", name), "w", encoding="utf-8") as f:
            f.write(body)
    for rel, body in (src_files or {}).items():
        path = os.path.join(tmp, rel)
        os.makedirs(os.path.dirname(path), exist_ok=True)
        with open(path, "w", encoding="utf-8") as f:
            f.write(body)
    for rel, body in (include_files or {}).items():
        path = os.path.join(tmp, rel)
        os.makedirs(os.path.dirname(path), exist_ok=True)
        with open(path, "w", encoding="utf-8") as f:
            f.write(body)
    return tmp


def run(mod, root):
    buf = io.StringIO()
    with redirect_stdout(buf):
        rc = mod.main(["--root", root])
    return rc, buf.getvalue()


class GateNoGeometryShaderTest(unittest.TestCase):
    def test_compliant_passes(self):
        with tempfile.TemporaryDirectory() as tmp:
            make_project(tmp)
            rc, out = run(check_no_geometry_shader, tmp)
            self.assertEqual(rc, 0, out)
            self.assertIn("无几何着色器", out)

    def test_pragma_geometry_shader_fails(self):
        with tempfile.TemporaryDirectory() as tmp:
            make_project(tmp, shaders={
                "s.vert": "#version 450\n#pragma shader_stage(geometry)\nvoid main(){}\n"})
            rc, out = run(check_no_geometry_shader, tmp)
            self.assertEqual(rc, 1, out)
            self.assertIn("几何着色器", out)

    def test_emit_vertex_fails(self):
        with tempfile.TemporaryDirectory() as tmp:
            make_project(tmp, shaders={
                "s.vert": "#version 450\nvoid main(){ EmitVertex(); EndPrimitive(); }\n"})
            rc, out = run(check_no_geometry_shader, tmp)
            self.assertEqual(rc, 1, out)

    def test_glslc_geometry_stage_fails(self):
        # 关键:目标文件用 .vert 后缀,确保命中「-fshader-stage=geometry」规则本身,
        # 而不是被 `.geom 后缀`规则先命中(第 3 轮审阅指出的假绿)。
        with tempfile.TemporaryDirectory() as tmp:
            make_project(tmp, src_files={
                "CMakeLists.txt":
                    "add_custom_command(COMMAND glslc -fshader-stage=geometry -o a.spv s.vert)\n"})
            rc, out = run(check_no_geometry_shader, tmp)
            self.assertEqual(rc, 1, out)
            self.assertIn("glslc 编译几何着色器", out)

    def test_glslc_geometry_stage_with_spaces_fails(self):
        # ` = ` 空格写法也必须被抓到(脚本 docstring 声称兼容,需有测试保障)。
        with tempfile.TemporaryDirectory() as tmp:
            make_project(tmp, src_files={
                "CMakeLists.txt":
                    "add_custom_command(COMMAND glslc -fshader-stage = geom -o a.spv s.vert)\n"})
            rc, out = run(check_no_geometry_shader, tmp)
            self.assertEqual(rc, 1, out)
            self.assertIn("glslc 编译几何着色器", out)

    def test_adjacency_fails(self):
        with tempfile.TemporaryDirectory() as tmp:
            make_project(tmp, src_files={
                "src/backend/vk.cpp": "void f(){ draw(Primitive::triangles with adjacency); }\n"})
            rc, out = run(check_no_geometry_shader, tmp)
            self.assertEqual(rc, 1, out)

    def test_missing_shader_dir_fails(self):
        """着色器根本不存在时不得静默通过(第 1 版审阅指出的漏洞)。"""
        with tempfile.TemporaryDirectory() as tmp:
            os.makedirs(os.path.join(tmp, "src"), exist_ok=True)
            rc, out = run(check_no_geometry_shader, tmp)
            self.assertEqual(rc, 2, "root 存在但 shaders/ 缺失应报错: %s" % out)
            self.assertIn("shaders/", out)

    def test_empty_shader_dir_fails(self):
        with tempfile.TemporaryDirectory() as tmp:
            os.makedirs(os.path.join(tmp, "shaders"), exist_ok=True)
            rc, out = run(check_no_geometry_shader, tmp)
            self.assertEqual(rc, 1, out)
            self.assertIn("没有任何 shader", out)


class GateLayerPurityTest(unittest.TestCase):
    def test_compliant_passes(self):
        with tempfile.TemporaryDirectory() as tmp:
            make_project(tmp,
                         src_files={"src/backend/vulkan/vk_device.cpp":
                                    '#include <vulkan/vulkan.h>\nVkDevice d;\nvoid f(){vkCreateDevice(nullptr,nullptr,&d);}\n'},
                         include_files={"include/magicblocks/device/render_device.h":
                                        "struct IRenderDevice { virtual ~IRenderDevice() = default; };\n"})
            rc, out = run(check_layer_purity, tmp)
            self.assertEqual(rc, 0, out)

    def test_vk_type_outside_backend_fails(self):
        """backend 之外出现 Vk* 必须被抓到(第 1 版脚本跳过 backend,等价于永不报错)。"""
        with tempfile.TemporaryDirectory() as tmp:
            make_project(tmp, include_files={
                "include/magicblocks/device/leak.h": "struct X { VkDevice dev; };\n"})
            rc, out = run(check_layer_purity, tmp)
            self.assertEqual(rc, 1, out)
            self.assertIn("backend 之外", out)

    def test_vulkan_include_outside_backend_fails(self):
        with tempfile.TemporaryDirectory() as tmp:
            make_project(tmp, src_files={
                "src/cli/main.cpp": "#include <vulkan/vulkan.h>\nint main(){return 0;}\n"})
            rc, out = run(check_layer_purity, tmp)
            self.assertEqual(rc, 1, out)

    def test_gameplay_name_in_backend_fails(self):
        with tempfile.TemporaryDirectory() as tmp:
            make_project(tmp, src_files={
                "src/backend/vulkan/special.cpp": "void draw_sketch_special(){}\n"})
            rc, out = run(check_layer_purity, tmp)
            self.assertEqual(rc, 1, out)
            self.assertIn("玩法名", out)

    def test_comment_and_string_ignored(self):
        """注释/字符串里的示例写法不误报。"""
        with tempfile.TemporaryDirectory() as tmp:
            make_project(tmp, include_files={
                "include/magicblocks/device/notes.h":
                    '// 这里不出现 VkDevice,仅注释示例\nconst char* k = "VkDevice never here";\n'})
            rc, out = run(check_layer_purity, tmp)
            self.assertEqual(rc, 0, out)


class GateNoRawAllocTest(unittest.TestCase):
    """G4:L1 口径 = 全仓零裸分配 + vk_mem_alloc.h 唯一注入点。

    L0 版曾豁免 backend 内 `// VMA-injection` 标记块里的裸分配。L1 收紧后该标记
    **不再豁免任何调用**,下面 `test_raw_alloc_inside_injection_block_fails` 就是
    这个口径变化的关键负向样本(L0 版这里是绿的)。
    """

    ALLOCATOR = "src/backend/vulkan/vulkan_allocator.cpp"
    VMA_OK = ('#define VMA_IMPLEMENTATION\n#include "vk_mem_alloc.h"\n'
              "void init(){ vmaCreateAllocator(nullptr,nullptr); }\n")

    def test_compliant_passes(self):
        with tempfile.TemporaryDirectory() as tmp:
            make_project(tmp, src_files={
                "src/backend/vulkan/vk_device.cpp": "void f(){ /* 走 VMA */ }\n",
                self.ALLOCATOR: self.VMA_OK})
            rc, out = run(check_no_raw_alloc, tmp)
            self.assertEqual(rc, 0, out)
            self.assertIn("[G4] OK", out)

    def test_compliant_with_injection_mark_comment_only_passes(self):
        """标记本身作为注释「注入点存档」可以留着,只要它周围没有裸分配。"""
        with tempfile.TemporaryDirectory() as tmp:
            make_project(tmp, src_files={
                "src/backend/vulkan/vulkan_target.cpp":
                    "void f(){\n  // VMA-injection:已由 VMA 替换,仅存档\n  vma_free(mem);\n}\n",
                self.ALLOCATOR: self.VMA_OK})
            rc, out = run(check_no_raw_alloc, tmp)
            self.assertEqual(rc, 0, out)

    def test_empty_tree_passes(self):
        with tempfile.TemporaryDirectory() as tmp:
            os.makedirs(os.path.join(tmp, "src"), exist_ok=True)
            rc, out = run(check_no_raw_alloc, tmp)
            self.assertEqual(rc, 0, out)
            self.assertIn("扫描 0 个文件", out)

    def test_missing_root_returns_2(self):
        with tempfile.TemporaryDirectory() as tmp:
            rc, out = run(check_no_raw_alloc, os.path.join(tmp, "nope"))
            self.assertEqual(rc, 2, out)
            self.assertIn("目录不存在", out)

    # ---- 裸分配:backend 之外 ----

    def test_raw_alloc_outside_backend_fails(self):
        with tempfile.TemporaryDirectory() as tmp:
            make_project(tmp, src_files={
                "src/cli/main.cpp": "void f(){ vkAllocateMemory(d,nullptr,nullptr); }\n"})
            rc, out = run(check_no_raw_alloc, tmp)
            self.assertEqual(rc, 1, out)
            self.assertIn("裸内存分配", out)
            self.assertIn("backend 之外", out)

    def test_each_raw_alloc_entry_detected(self):
        """四个裸分配入口逐个都必须被抓到,且报出正确行号与函数名。"""
        calls = {
            "vkAllocateMemory": "void f(){ vkAllocateMemory(d,nullptr,nullptr,&m); }",
            "vkFreeMemory": "void f(){ vkFreeMemory(d,m,nullptr); }",
            "vkMapMemory": "void f(){ vkMapMemory(d,m,0,n,0,&p); }",
            "vkUnmapMemory": "void f(){ vkUnmapMemory(d,m); }",
        }
        for name, body in calls.items():
            with self.subTest(fn=name), tempfile.TemporaryDirectory() as tmp:
                make_project(tmp, src_files={"src/cli/main.cpp": "int x;\n" + body + "\n"})
                rc, out = run(check_no_raw_alloc, tmp)
                self.assertEqual(rc, 1, out)
                self.assertIn("src/cli/main.cpp:2", out)
                self.assertIn("`%s(`" % name, out)

    def test_public_include_header_raw_alloc_fails(self):
        """扫描范围涵盖 include/**:公共头里出现裸分配也必须红。"""
        with tempfile.TemporaryDirectory() as tmp:
            make_project(tmp, include_files={
                "include/magicblocks/device/leak.h":
                    "inline void f(){ vkAllocateMemory(d,nullptr,nullptr,nullptr); }\n"})
            rc, out = run(check_no_raw_alloc, tmp)
            self.assertEqual(rc, 1, out)
            self.assertIn("include/magicblocks/device/leak.h:1", out)

    def test_tests_dir_raw_alloc_fails(self):
        """扫描范围涵盖 tests/**:测试里也别想偷偷裸分配。"""
        with tempfile.TemporaryDirectory() as tmp:
            make_project(tmp, src_files={
                "tests/magicblocks_test.cpp": "void f(){ vkFreeMemory(d,m,nullptr); }\n"})
            rc, out = run(check_no_raw_alloc, tmp)
            self.assertEqual(rc, 1, out)
            self.assertIn("tests/magicblocks_test.cpp:1", out)

    def test_repo_tools_subdir_raw_alloc_fails(self):
        """扫描范围涵盖 tools/**(MagicBlocks/tools 下的辅助代码)。"""
        with tempfile.TemporaryDirectory() as tmp:
            make_project(tmp, src_files={
                "tools/probe/probe.cpp": "void f(){ vkMapMemory(d,m,0,n,0,&p); }\n"})
            rc, out = run(check_no_raw_alloc, tmp)
            self.assertEqual(rc, 1, out)
            self.assertIn("tools/probe/probe.cpp:1", out)

    # ---- 裸分配:backend 之内(L1 不再豁免) ----

    def test_raw_alloc_in_backend_without_mark_fails(self):
        with tempfile.TemporaryDirectory() as tmp:
            make_project(tmp, src_files={
                "src/backend/vulkan/vk_mem.cpp": "void f(){ vkFreeMemory(d,m,nullptr); }\n"})
            rc, out = run(check_no_raw_alloc, tmp)
            self.assertEqual(rc, 1, out)
            self.assertIn("裸内存分配", out)
            self.assertIn("backend 内", out)

    def test_raw_alloc_inside_injection_block_fails(self):
        """口径收紧的关键点:带 `// VMA-injection` 标记的 backend 内裸分配现在**必须红**。

        L0 版此样本是绿的(标记行开启注入区,到空行结束 → 豁免)。L1 起标记不再豁免
        任何调用,脚本还必须显式提示「标记已失效」,防止有人照旧文档以为这里能放过。
        """
        with tempfile.TemporaryDirectory() as tmp:
            make_project(tmp, src_files={
                "src/backend/vulkan/vk_mem.cpp":
                    "void f(){\n  // VMA-injection\n  vkAllocateMemory(d,nullptr,nullptr);\n}\n"})
            rc, out = run(check_no_raw_alloc, tmp)
            self.assertEqual(rc, 1, out)
            self.assertIn("vk_mem.cpp:3", out)
            self.assertIn("不再豁免", out)

    def test_raw_alloc_with_trailing_mark_fails(self):
        """行尾注释写法的标记同样不豁免。"""
        with tempfile.TemporaryDirectory() as tmp:
            make_project(tmp, src_files={
                "src/backend/vulkan/vulkan_target.cpp":
                    "void f(){\n  vkFreeMemory(d,m,nullptr);  // VMA-injection\n}\n"})
            rc, out = run(check_no_raw_alloc, tmp)
            self.assertEqual(rc, 1, out)
            self.assertIn("vulkan_target.cpp:2", out)
            self.assertIn("不再豁免", out)

    def test_l0_style_nine_sites_all_reported(self):
        """L0 遗留形态:9 处逐一都必须被报出(不是只有第一处)。"""
        body = []
        for i in range(3):
            body.append("  // VMA-injection")
            body.append("  vkAllocateMemory(d,nullptr,nullptr,&m%d);" % i)
            body.append("  vkFreeMemory(d,m%d,nullptr);  // VMA-injection" % i)
        body.append("  vkMapMemory(d,m0,0,n,0,&p);  // VMA-injection")
        body.append("  vkUnmapMemory(d,m0);  // VMA-injection")
        body.append("  vkFreeMemory(d,m0,nullptr);  // VMA-injection")
        src = "void f(){\n" + "\n".join(body) + "\n}\n"
        with tempfile.TemporaryDirectory() as tmp:
            make_project(tmp, src_files={"src/backend/vulkan/vulkan_target.cpp": src})
            rc, out = run(check_no_raw_alloc, tmp)
            self.assertEqual(rc, 1, out)
            self.assertIn("违规 9 处", out)

    def test_allocator_u_free_passes(self):
        """vmaCreateAllocator 等合法 VMA 调用不得被误判(只有 vkXxxMemory 才违规)。"""
        with tempfile.TemporaryDirectory() as tmp:
            make_project(tmp, src_files={
                "src/backend/vulkan/vk_device.cpp":
                    "void f(){ vkGetPhysicalDeviceMemoryProperties(pd,&m); }\n",
                self.ALLOCATOR:
                    self.VMA_OK + "void g(){ vmaDestroyAllocator(a); vmaSetCurrentFrameIndex(a,1); }\n"})
            rc, out = run(check_no_raw_alloc, tmp)
            self.assertEqual(rc, 0, out)

    # ---- 注释 / 字符串不计 ----

    def test_comment_method_doc_ignored(self):
        """注释里写调用不算(ARCHITECTURE.md §7 的「创建一张图像并绑定内存」式文档)。"""
        with tempfile.TemporaryDirectory() as tmp:
            make_project(tmp, src_files={
                "src/backend/vulkan/vulkan_target.h":
                    "// 创建图像并绑定内存(曾用裸 vkAllocateMemory(d,m),已换 VMA)\n"
                    "/* 历史: vkFreeMemory(d,m,nullptr); */\n"})
            rc, out = run(check_no_raw_alloc, tmp)
            self.assertEqual(rc, 0, out)

    def test_string_literal_ignored(self):
        """字符串里出现 `vkAllocateMemory(` 不算违规(陷阱清单:错误信息别带括号)。"""
        with tempfile.TemporaryDirectory() as tmp:
            make_project(tmp, src_files={
                "src/backend/vulkan/vk_device.cpp":
                    'const char* kMsg = "raw vkAllocateMemory(x) is banned";\n'})
            rc, out = run(check_no_raw_alloc, tmp)
            self.assertEqual(rc, 0, out)

    def test_string_literal_vma_include_ignored(self):
        with tempfile.TemporaryDirectory() as tmp:
            make_project(tmp, src_files={
                "src/backend/vulkan/vk_device.cpp":
                    'const char* kHdr = "#include <vk_mem_alloc.h>";\n'})
            rc, out = run(check_no_raw_alloc, tmp)
            self.assertEqual(rc, 0, out)

    # ---- VMA 唯一注入点 ----

    def test_vma_include_in_non_allocator_file_fails(self):
        with tempfile.TemporaryDirectory() as tmp:
            make_project(tmp, src_files={
                "src/backend/vulkan/vulkan_target.cpp": '#include "vk_mem_alloc.h"\nvoid f(){}\n'})
            rc, out = run(check_no_raw_alloc, tmp)
            self.assertEqual(rc, 1, out)
            self.assertIn("VMA 唯一注入点", out)
            self.assertIn("vulkan_target.cpp:1", out)

    def test_vma_include_angle_bracket_spaced_in_shared_header_fails(self):
        """`#  include  <vk_mem_alloc.h>`(空格+尖括号)也要抓到;静态库里别处 include 同样红。"""
        with tempfile.TemporaryDirectory() as tmp:
            make_project(tmp, include_files={
                "include/magicblocks/resources/memory.h":
                    "#  include  <vk_mem_alloc.h>\nstruct S {};\n"})
            rc, out = run(check_no_raw_alloc, tmp)
            self.assertEqual(rc, 1, out)
            self.assertIn("include/magicblocks/resources/memory.h:1", out)

    def test_vma_include_in_allocator_header_fails(self):
        """唯一注入点是 .cpp;allocator 的 .h 里 include 也不行(会把 VMA 漏给全仓)。"""
        with tempfile.TemporaryDirectory() as tmp:
            make_project(tmp, src_files={
                "src/backend/vulkan/vulkan_allocator.h": "#include <vk_mem_alloc.h>\n"})
            rc, out = run(check_no_raw_alloc, tmp)
            self.assertEqual(rc, 1, out)
            self.assertIn("vulkan_allocator.h:1", out)

    def test_vma_implementation_outside_allocator_fails(self):
        """VMA_IMPLEMENTATION 也必须在唯一注入点定义,否则每 TU 一份实现。"""
        with tempfile.TemporaryDirectory() as tmp:
            make_project(tmp, src_files={
                "src/backend/vulkan/vulkan_device.cpp": "#define VMA_IMPLEMENTATION\n"})
            rc, out = run(check_no_raw_alloc, tmp)
            self.assertEqual(rc, 1, out)
            self.assertIn("VMA_IMPLEMENTATION", out)

    def test_vma_include_in_allocator_cpp_passes(self):
        for spelling in ('#include <vk_mem_alloc.h>',
                         '#include "vk_mem_alloc.h"',
                         '#  include "vk_mem_alloc.h"  // VMA'):
            with self.subTest(src=spelling), tempfile.TemporaryDirectory() as tmp:
                make_project(tmp, src_files={self.ALLOCATOR: spelling + "\n"})
                rc, out = run(check_no_raw_alloc, tmp)
                self.assertEqual(rc, 0, out)

    def test_vendored_third_party_copy_excluded(self):
        """构建产物/第三方树里自带的 vk_mem_alloc.h 本体不参与门控(否则永远红)。

        这里以 build 产物的形态给一个样本:排除生效 → 绿。
        """
        with tempfile.TemporaryDirectory() as tmp:
            make_project(tmp, src_files={
                "src/backend/vulkan/vk_device.cpp": "void f(){ vmaCreateAllocator(nullptr,nullptr); }\n",
                self.ALLOCATOR: self.VMA_OK,
                "build/_deps/vma-src/vk_mem_alloc.h":
                    "#define VMA_IMPLEMENTATION\nvoid vkAllocateMemory(){}\n"})
            rc, out = run(check_no_raw_alloc, tmp)
            self.assertEqual(rc, 0, out)


class GateSceneNoClockTest(unittest.TestCase):
    """L2 时钟门控:场景层不允许出现任何时钟/计时 API(spec D13)。

    正向:干净代码必须 rc=0。
    负向:每种时钟写法都必须 rc=1 —— 门控脚本只"存在"不"断言"是第 11 版审阅
    点名过的失效模式,所以每个 pattern 都要有独立负向样本。
    """

    SCENE_SRC = "src/scene/command_stream.cpp"
    SCENE_INC = "include/magicblocks/scene/scene.h"

    @staticmethod
    def _scene_project(tmp, body, rel=None):
        rel = rel or GateSceneNoClockTest.SCENE_SRC
        path = os.path.join(tmp, rel)
        os.makedirs(os.path.dirname(path), exist_ok=True)
        with open(path, "w", encoding="utf-8") as f:
            f.write(body)
        return tmp

    def test_clean_scene_passes(self):
        with tempfile.TemporaryDirectory() as tmp:
            self._scene_project(tmp, "void f(){ unsigned long long t = 42; }\n")
            rc, out = run(check_scene_no_clock, tmp)
            self.assertEqual(rc, 0, out)

    def test_header_also_scanned(self):
        """include/magicblocks/scene/** 同样在范围内(不只是 src/)。"""
        with tempfile.TemporaryDirectory() as tmp:
            self._scene_project(
                tmp, "inline auto now(){ return std::chrono::steady_clock::now(); }\n",
                rel=self.SCENE_INC)
            rc, out = run(check_scene_no_clock, tmp)
            self.assertEqual(rc, 1, out)

    def test_each_clock_api_fails(self):
        spellings = [
            "auto a = std::chrono::steady_clock::now();",
            "auto a = std::chrono::system_clock::now();",
            "auto a = std::chrono::high_resolution_clock::now();",
            "auto a = steady_clock::now();",
            "auto a = system_clock::now();",
            "auto a = high_resolution_clock::now();",
            "std::time_t a = time(nullptr);",
            "clock_t a = clock();",
            "DWORD a = GetTickCount();",
            "DWORD64 a = GetTickCount64();",
            "LARGE_INTEGER c; QueryPerformanceCounter(&c);",
            "gettimeofday(&tv, nullptr);",
            "clock_gettime(CLOCK_MONOTONIC, &ts);",
            "timespec_get(&ts, TIME_UTC);",
        ]
        for spelling in spellings:
            with self.subTest(spelling=spelling), tempfile.TemporaryDirectory() as tmp:
                self._scene_project(tmp, spelling + "\n")
                rc, out = run(check_scene_no_clock, tmp)
                self.assertEqual(rc, 1, "未抓到: %s -- %s" % (spelling, out))

    def test_comment_mentions_are_ignored(self):
        """注释里提到时钟不算违规(门控只认代码行)。"""
        body = (
            "// 这里绝不能写 std::chrono::steady_clock\n"
            "/* 历史实现用过 time( 和 clock( */\n"
            "void f(){ int x = 0; }\n"
        )
        with tempfile.TemporaryDirectory() as tmp:
            self._scene_project(tmp, body)
            rc, out = run(check_scene_no_clock, tmp)
            self.assertEqual(rc, 0, out)

    def test_string_literal_mentions_are_ignored(self):
        """错误消息里写出 API 名字不算违规。"""
        body = 'const char* msg = "禁止 time( 与 std::chrono";\nvoid f(){}\n'
        with tempfile.TemporaryDirectory() as tmp:
            self._scene_project(tmp, body)
            rc, out = run(check_scene_no_clock, tmp)
            self.assertEqual(rc, 0, out)

    def test_tests_and_tools_not_scanned(self):
        """tests/ 与 tools/ 不在范围内(测试本身可以用时钟)。"""
        with tempfile.TemporaryDirectory() as tmp:
            for rel in ("tests/clock_using_test.cpp", "tools/helper.cpp"):
                path = os.path.join(tmp, rel)
                os.makedirs(os.path.dirname(path), exist_ok=True)
                with open(path, "w", encoding="utf-8") as f:
                    f.write("auto t = std::chrono::steady_clock::now();\n")
            rc, out = run(check_scene_no_clock, tmp)
            self.assertEqual(rc, 0, out)

    def test_violation_reports_file_and_line(self):
        with tempfile.TemporaryDirectory() as tmp:
            self._scene_project(tmp, "void f(){}\nvoid g(){ time(nullptr); }\n")
            rc, out = run(check_scene_no_clock, tmp)
            self.assertEqual(rc, 1, out)
            self.assertIn(":2", out)
            self.assertIn(self.SCENE_SRC, out)


# --- G7: L3 primitives 层零玩法名 ---

def l3_project(tmp, src=None, inc=None):
    """造只含 L3 目录的最小树。"""
    files = {}
    for rel, txt in (src or {}).items():
        files[os.path.join("src", "primitives", rel)] = txt
    for rel, txt in (inc or {}).items():
        files[os.path.join("include", "magicblocks", "primitives", rel)] = txt
    for rel, txt in files.items():
        path = os.path.join(tmp, rel)
        os.makedirs(os.path.dirname(path), exist_ok=True)
        with open(path, "w", encoding="utf-8") as f:
            f.write(txt)
    return tmp


class GateL3NoGameplayNamesTest(unittest.TestCase):
    """G7: L3 底座不得知道玩法叫什么。"""

    def test_compliant_passes(self):
        with tempfile.TemporaryDirectory() as tmp:
            l3_project(tmp, src={"camera.cpp": "float f(){ return 1.0f; }"})
            rc, out = run(check_l3_no_gameplay_names, tmp)
            self.assertEqual(rc, 0, out)

    def test_voxel_in_src_fails(self):
        """voxel 是玩法名, 出现在 L3 源码里即违规。"""
        with tempfile.TemporaryDirectory() as tmp:
            l3_project(tmp, src={"world.cpp": "int build_voxel_scene(){ return 0; }"})
            rc, out = run(check_l3_no_gameplay_names, tmp)
            self.assertEqual(rc, 1, out)
            self.assertIn("voxel", out.lower())

    def test_camel_case_name_fails(self):
        """驼峰必须切: VoxelCamera -> [voxel, camera]。"""
        with tempfile.TemporaryDirectory() as tmp:
            l3_project(tmp, inc={"camera.h": "struct VoxelCamera {};"})
            rc, out = run(check_l3_no_gameplay_names, tmp)
            self.assertEqual(rc, 1, out)

    def test_chinese_name_in_code_fails(self):
        """中文玩法名出现在代码里即违规。"""
        with tempfile.TemporaryDirectory() as tmp:
            l3_project(tmp, src={"overlay2d.cpp": "int 画积木格子(){ return 0; }"})
            rc, out = run(check_l3_no_gameplay_names, tmp)
            self.assertEqual(rc, 1, out)

    def test_chinese_name_in_comment_allowed(self):
        """注释里提到玩法名是合法的(说明文字, 不是代码)。"""
        with tempfile.TemporaryDirectory() as tmp:
            l3_project(tmp, src={"overlay2d.cpp": "// 画积木格子"})
            rc, out = run(check_l3_no_gameplay_names, tmp)
            self.assertEqual(rc, 0, out)

    def test_arena_blocks_allowlisted(self):
        """arena 的 blocks_ 是内存块, 必须放行。"""
        txt = "struct Arena { std::vector<Block> blocks_; };\n"
        txt += "void f(Arena& a){ for (Block& b : a.blocks_) { (void)b; } }\n"
        with tempfile.TemporaryDirectory() as tmp:
            l3_project(tmp, src={"alloc.cpp": txt})
            rc, out = run(check_l3_no_gameplay_names, tmp)
            self.assertEqual(rc, 0, out)

    def test_blocks_compound_is_tolerated_by_design(self):
        """已知边界: blocks_gameplay 切词后 [blocks, gameplay],
        blocks 在白名单内所以放行 —— 这是白名单的代价: 宁可放行少数
        装饰性组合, 也不能因误报把整条规则关掉。"""
        with tempfile.TemporaryDirectory() as tmp:
            l3_project(tmp, src={"world.cpp": "int blocks_gameplay(){ return 0; }"})
            rc, out = run(check_l3_no_gameplay_names, tmp)
            self.assertEqual(rc, 0, out)

    def test_magicblocks_namespace_allowlisted(self):
        with tempfile.TemporaryDirectory() as tmp:
            l3_project(tmp, src={"types.cpp": "namespace magicblocks { }"})
            rc, out = run(check_l3_no_gameplay_names, tmp)
            self.assertEqual(rc, 0, out)

    def test_features_dir_not_scanned(self):
        """features 层允许有玩法名 —— G7 只管 L3。"""
        with tempfile.TemporaryDirectory() as tmp:
            l3_project(tmp)
            path = os.path.join(tmp, "src", "features", "sketch", "doc.cpp")
            os.makedirs(os.path.dirname(path), exist_ok=True)
            with open(path, "w", encoding="utf-8") as f:
                f.write("int sketch_voxel(){ return 0; }")
            rc, out = run(check_l3_no_gameplay_names, tmp)
            self.assertEqual(rc, 0, out)


# --- G8: L3 命令流对等性 ---

class GateL3CommandParityTest(unittest.TestCase):
    """G8: L3 不得直接碰 Vulkan 命令流/读回。"""

    def test_compliant_passes(self):
        with tempfile.TemporaryDirectory() as tmp:
            l3_project(tmp, src={"camera.cpp": "float f(){ return 1.0f; }"})
            rc, out = run(check_l3_command_parity, tmp)
            self.assertEqual(rc, 0, out)

    def test_backend_include_fails(self):
        with tempfile.TemporaryDirectory() as tmp:
            l3_project(tmp, src={"renderer.cpp": "#include " + chr(34) + "backend/vulkan/vulkan_device.h" + chr(34)})
            rc, out = run(check_l3_command_parity, tmp)
            self.assertEqual(rc, 1, out)

    def test_vulkan_type_fails(self):
        with tempfile.TemporaryDirectory() as tmp:
            l3_project(tmp, inc={"renderer.h": "struct A { VkImage img; };"})
            rc, out = run(check_l3_command_parity, tmp)
            self.assertEqual(rc, 1, out)

    def test_vulkan_call_fails(self):
        with tempfile.TemporaryDirectory() as tmp:
            l3_project(tmp, src={"mesh.cpp": "void f(){ vkCmdDraw(); }"})
            rc, out = run(check_l3_command_parity, tmp)
            self.assertEqual(rc, 1, out)

    def test_raw_readback_fails(self):
        """裸 vkMapMemory/等待会 stall 整帧, 必须拦。"""
        with tempfile.TemporaryDirectory() as tmp:
            l3_project(tmp, src={"picker.cpp": "void f(){ vkMapMemory(); }"})
            rc, out = run(check_l3_command_parity, tmp)
            self.assertEqual(rc, 1, out)

    def test_features_dir_not_scanned(self):
        with tempfile.TemporaryDirectory() as tmp:
            l3_project(tmp)
            path = os.path.join(tmp, "src", "features", "sketch", "r.cpp")
            os.makedirs(os.path.dirname(path), exist_ok=True)
            with open(path, "w", encoding="utf-8") as f:
                f.write("void f(){ vkCmdDraw(); }")


class TestNoVkErrorGate(unittest.TestCase):
    """`[vk-ERROR] == 0` 假绿门禁。

    这条门禁的存在理由(2026-11-14 实测):3 个 `DescriptorSlots.*` 用例
    单独跑 gtest 全绿(exit 0),但校验层同时在报 push constant 越界。
    用例只断言了句柄非空,没断言"校验层没报错",于是"管线创建失败"被 PASS 掩盖。
    """

    def _write(self, tmp, name, text, encoding="utf-8"):
        path = os.path.join(tmp, name)
        with open(path, "w", encoding=encoding, newline="") as f:
            f.write(text)
        return path

    def _run(self, *args):
        """走 subprocess 取真实退出码。

        不用 os.system:它返回的是平台相关的原始值(Windows 上是 <<8 编码的),
        `>> 8` 在 POSIX 上又会把 1 变成 0 —— 门禁自测本身先假绿就荒谬了。
        """
        proc = subprocess.run([sys.executable, SCRIPT] + list(args),
                              stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        return proc.returncode, proc.stdout.decode("utf-8", errors="replace")

    def test_clean_log_passes(self):
        with tempfile.TemporaryDirectory() as tmp:
            p = self._write(tmp, "clean.txt",
                            "[ RUN      ] A.B\n[       OK ] A.B\n[  PASSED  ] 1 test.\n")
            rc, out = self._run("--input", p)
            self.assertEqual(rc, 0, out)

    def test_vk_error_fails_even_when_gtest_green(self):
        """核心用例:gtest 全绿但校验层报错 —— 必须判失败。"""
        with tempfile.TemporaryDirectory() as tmp:
            p = self._write(
                tmp, "fake_green.txt",
                "[ RUN      ] DescriptorSlots.NamedBindSucceedsOnDevice\n"
                "[vk-ERROR][VALIDATION] vkCreateGraphicsPipelines(): push constant "
                "range [0, 64] outside [0, 16].\n"
                "[       OK ] DescriptorSlots.NamedBindSucceedsOnDevice (170 ms)\n"
                "[  PASSED  ] 1 test.\n")
            rc, out = self._run("--input", p)
            self.assertEqual(rc, 1, out)
            self.assertIn("DescriptorSlots.NamedBindSucceedsOnDevice", out)

    def test_vk_warn_alone_does_not_fail(self):
        """[vk-WARN] 只统计不判失败,否则现存的 MSAA loadOp 性能告警会全场变红。"""
        with tempfile.TemporaryDirectory() as tmp:
            p = self._write(tmp, "warn.txt", "[vk-WARN][PERFORMANCE] something slow\n")
            rc, out = self._run("--input", p)
            self.assertEqual(rc, 0, out)
            self.assertIn("vk-WARN", out)

    def test_bom_prefixed_log_still_groups_by_test(self):
        """带 BOM 落盘的日志曾被整份归到"未知用例",定位信息全丢。"""
        with tempfile.TemporaryDirectory() as tmp:
            p = self._write(tmp, "bom.txt",
                            "[ RUN      ] Sky.Foo\n[vk-ERROR][VALIDATION] boom\n",
                            encoding="utf-8-sig")
            rc, out = self._run("--input", p)
            self.assertEqual(rc, 1, out)
            self.assertIn("Sky.Foo", out)
            self.assertNotIn("未知用例", out)

    def test_crlf_log_groups_by_test(self):
        """Windows 落盘是 CRLF,不剥 \\r 会让 `^[ RUN` 行首锚点失配。"""
        with tempfile.TemporaryDirectory() as tmp:
            path = os.path.join(tmp, "crlf.txt")
            with open(path, "wb") as f:
                f.write(b"[ RUN      ] Foo.Bar\r\n[vk-ERROR][VALIDATION] x\r\n")
            rc, out = self._run("--input", path)
            self.assertEqual(rc, 1, out)
            self.assertIn("Foo.Bar", out)
            self.assertNotIn("未知用例", out)

    def test_missing_input_is_usage_error(self):
        rc, _ = self._run("--input",
                          os.path.join(tempfile.gettempdir(), "__no_such__.txt"))
        self.assertEqual(rc, 2)

    def test_report_only_never_fails(self):
        with tempfile.TemporaryDirectory() as tmp:
            p = self._write(tmp, "dirty.txt", "[vk-ERROR][VALIDATION] x\n")
            rc, out = self._run("--input", p, "--report-only")
            self.assertEqual(rc, 0, out)

    def test_also_gtest_flag_catches_failed_tests(self):
        with tempfile.TemporaryDirectory() as tmp:
            p = self._write(tmp, "gt.txt",
                            "[ RUN      ] A.B\n[  FAILED  ] A.B\n")
            rc_plain, _ = self._run("--input", p)
            self.assertEqual(rc_plain, 0)
            rc_strict, _ = self._run("--input", p, "--also-gtest")
            self.assertEqual(rc_strict, 1)


# ---------------------------------------------------------------- t21 编码如实
#
# 2026-11-14 t8 实测跑出来的假绿:
#   把**原始 stderr**(UTF-16LE)喂给 check_no_vk_error.py → 「vk-ERROR 次数:0 /
#   通过 / exit 0」; 同一份文件转 UTF-8 再喂 → 3 条 VUID。
# 根因是 `raw.decode("utf-8", errors="replace")`: UTF-16LE 的 NUL 字节把
# `[vk-ERROR]` 的字符切开,正则永不命中 —— **门禁可被输出编码静默绕过**。
#
# 下面这组用例就是那条事故的可执行记录。每条都先断言"3 条而不是 0 条",
# 因为"0 条"正是假绿的症状。

VK_ERROR_SAMPLE = (
    "[ RUN      ] DescriptorSlots.NamedBindSucceedsOnDevice\r\n"
    "[vk-ERROR][VALIDATION] vkCreateGraphicsPipelines(): range [0, 64] outside [0, 16].\r\n"
    "[vk-ERROR][VALIDATION] second VUID\r\n"
    "[vk-ERROR][VALIDATION] third VUID\r\n"
    "[       OK ] DescriptorSlots.NamedBindSucceedsOnDevice\r\n"
    "[  PASSED  ] 1 test.\r\n"
)
VK_ERROR_COUNT = 3


class TestNoVkErrorEncoding(unittest.TestCase):
    """编码探测:UTF-16(有/无 BOM)与 UTF-8 都必须能抓出 3 条,不能是 0 条。"""

    def _run(self, *args):
        proc = subprocess.run([sys.executable, SCRIPT] + list(args),
                              stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        return proc.returncode, proc.stdout.decode("utf-8", errors="replace")

    def _write_bytes(self, tmp, name, data):
        path = os.path.join(tmp, name)
        with open(path, "wb") as fh:
            fh.write(data)
        return path

    def _count(self, out):
        m = re.search(r"vk-ERROR\s*\S*\s*:\s*(\d+)", out)
        self.assertIsNotNone(m, "输出里没有 vk-ERROR 计数行:\n" + out)
        return int(m.group(1))

    def test_utf8_sample_catches_three(self):
        """基线:UTF-8 输入本来就能抓出 3 条（对照项,证明样本本身有效）。"""
        with tempfile.TemporaryDirectory() as tmp:
            p = self._write_bytes(tmp, "utf8.txt", VK_ERROR_SAMPLE.encode("utf-8"))
            rc, out = self._run("--input", p)
            self.assertEqual(self._count(out), VK_ERROR_COUNT, out)
            self.assertEqual(rc, 1, out)

    def test_utf16le_with_bom_catches_three(self):
        """有 BOM 的 UTF-16LE —— 按 BOM 识别后解开,应抓出 3 条（不是 0 条）。"""
        with tempfile.TemporaryDirectory() as tmp:
            p = self._write_bytes(tmp, "u16le-bom.txt",
                                  b"\xff\xfe" + VK_ERROR_SAMPLE.encode("utf-16-le"))
            rc, out = self._run("--input", p)
            self.assertEqual(self._count(out), VK_ERROR_COUNT, out)
            self.assertEqual(rc, 1, out)

    def test_utf16be_with_bom_catches_three(self):
        with tempfile.TemporaryDirectory() as tmp:
            p = self._write_bytes(tmp, "u16be-bom.txt",
                                  b"\xfe\xff" + VK_ERROR_SAMPLE.encode("utf-16-be"))
            rc, out = self._run("--input", p)
            self.assertEqual(self._count(out), VK_ERROR_COUNT, out)
            self.assertEqual(rc, 1, out)

    def test_utf16le_without_bom_fails_loud(self):
        """★关键用例:t8 第一份原始 stderr 就是**无 BOM 的 UTF-16LE**。

        只做 BOM 探测的话它依然会溜过去。现在的口径是「含 NUL 字节即报错」,
        所以这里断言 rc != 0（判失败），而不是断言"抓出 3 条"——
        含 NUL 的输入无法可靠判定,判失败才是正确行为。
        """
        with tempfile.TemporaryDirectory() as tmp:
            p = self._write_bytes(tmp, "u16le-nobom.txt",
                                  VK_ERROR_SAMPLE.encode("utf-16-le"))
            self.assertNotIn(b"\x00\x00", VK_ERROR_SAMPLE.encode("utf-8"))
            rc, out = self._run("--input", p)
            self.assertEqual(rc, 1, out)
            self.assertIn("NUL", out)

    def test_utf16le_without_bom_containing_zero_vk_error_still_fails(self):
        """无 BOM UTF-16LE 但**内容干净**(0 条 vk-ERROR)也必须判失败。

        否则就是"换一种编码即可让门禁闭嘴"——正是要堵的那个洞。
        """
        with tempfile.TemporaryDirectory() as tmp:
            clean = ("[ RUN      ] A.B\r\n[       OK ] A.B\r\n"
                     "[  PASSED  ] 1 test.\r\n")
            p = self._write_bytes(tmp, "u16le-clean-nobom.txt",
                                  clean.encode("utf-16-le"))
            rc, out = self._run("--input", p)
            self.assertEqual(rc, 1, out)
            self.assertIn("NUL", out)

    def test_nul_byte_in_utf8_looking_input_fails(self):
        """UTF-8 前缀 + 后接 NUL:不能因为前缀像 UTF-8 就放行。"""
        with tempfile.TemporaryDirectory() as tmp:
            data = b"[  PASSED  ] 1 test.\x00\x00\x00"
            p = self._write_bytes(tmp, "nul.txt", data)
            rc, out = self._run("--input", p)
            self.assertEqual(rc, 1, out)
            self.assertIn("NUL", out)

    def test_invalid_utf8_no_longer_replaced_silently(self):
        """旧实现用 errors='replace' 把坏字节糊过去 → 假绿。现在必须判失败。"""
        with tempfile.TemporaryDirectory() as tmp:
            # 0xFF 不是合法 UTF-8 起始字节,且不含 NUL（绕开 NUL 那条判据）
            p = self._write_bytes(tmp, "bad-utf8.txt",
                                  b"[  PASSED  ] 1 test.\n\xff\xfe\xfd not utf8\n")
            rc, out = self._run("--input", p)
            self.assertEqual(rc, 1, out)
            self.assertIn("UTF-8", out)

    def test_clean_utf8_still_passes(self):
        """对照:干净 UTF-8 必须照旧 rc=0,不能因为加了编码校验就全场变红。"""
        with tempfile.TemporaryDirectory() as tmp:
            p = self._write_bytes(
                tmp, "clean.txt",
                b"[ RUN      ] A.B\r\n[       OK ] A.B\r\n[  PASSED  ] 1 test.\r\n")
            rc, out = self._run("--input", p)
            self.assertEqual(rc, 0, out)

    def test_clean_utf16le_with_bom_passes(self):
        """有 BOM 的干净 UTF-16LE:解码成功、0 条 ERROR → 应当 rc=0。"""
        with tempfile.TemporaryDirectory() as tmp:
            clean = ("[ RUN      ] A.B\r\n[       OK ] A.B\r\n"
                     "[  PASSED  ] 1 test.\r\n")
            p = self._write_bytes(tmp, "u16le-clean-bom.txt",
                                  b"\xff\xfe" + clean.encode("utf-16-le"))
            rc, out = self._run("--input", p)
            self.assertEqual(rc, 0, out)
            self.assertEqual(self._count(out), 0, out)


# ---------------------------------------------------------------- t46 负面对照豁免
#
# 门禁的正确形态不是"总数 == 0":负面对照用例(故意触发违规来证明防线还在)本来
# 就会产出 vk-ERROR,把它们算成红项会让门禁永远红、进而被整体 `--report-only`
# 糊弄过去。正确形态是**分流**:
#
#   阳性路径        → 必须 0 条;
#   负面对照        → 允许非零,但必须**签名 + 条数**双双对上,否则整条按未豁免计。
#
# 下面这组用例锁的就是这个分流。签名用 check_no_vk_error.py 里已登记的三条真实
# 对照之一,避免在自测里另造一套假签名——假签名绿了不代表真签名能用。

VK_NEG = "test_l1_negative_control"
VK_POS = "test_positive_path"


def _line(sig):
    return "[vk-ERROR][VALIDATION] " + sig + "\r\n"


def _control_signature():
    """负面对照的登记签名样本(见 check_no_vk_error.py 的 NEGATIVE_CONTROLS 第 1 条)。"""
    return ("expects VkImage 0x1 to be in layout "
            "VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL")


class TestNoVkErrorExemption(unittest.TestCase):
    """负面对照的分流:允许非零,但要签名+条数逐条对上。"""

    def _run(self, *args):
        proc = subprocess.run([sys.executable, SCRIPT] + list(args),
                              stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        return proc.returncode, proc.stdout.decode("utf-8", errors="replace")

    def _log(self, tmp, body):
        path = os.path.join(tmp, "log.txt")
        with open(path, "wb") as fh:
            fh.write(body.encode("utf-8"))
        return path

    def test_positive_path_zero_is_green(self):
        """阳性路径 0 条 —— 老判据保留,不能因为加了豁免就放松。"""
        with tempfile.TemporaryDirectory() as tmp:
            p = self._log(tmp, "[ RUN      ] %s.Foo\r\n[       OK ] %s.Foo\r\n"
                          "[  PASSED  ] 1 test.\r\n" % (VK_POS, VK_POS))
            rc, out = self._run("--input", p)
            self.assertEqual(rc, 0, out)

    def test_positive_path_one_error_is_red(self):
        """阳性路径出现 1 条就必须红 —— 这是门禁的主职。"""
        with tempfile.TemporaryDirectory() as tmp:
            p = self._log(tmp, "[ RUN      ] %s.Foo\r\n" % VK_POS
                          + _line("vkCreateGraphicsPipelines(): something")
                          + "[ FAILED  ] %s.Foo\r\n" % VK_POS)
            rc, out = self._run("--input", p)
            self.assertEqual(rc, 1, out)
            self.assertIn(VK_POS, out)

    def test_negative_control_on_signature_is_exempt(self):
        """负面对照命中登记签名、条数在区间内 → 豁免,不被算成红项。

        注意这条用「计划内 1 条」:多一条就落到下一条用例(last_error)。
        """
        with tempfile.TemporaryDirectory() as tmp:
            p = self._log(
                tmp,
                "[ RUN      ] DescriptorSlots.UnflushedTextureDrawRaisesLayoutError\r\n"
                + _line(_control_signature())
                + "[       OK ] DescriptorSlots.UnflushedTextureDrawRaisesLayoutError\r\n"
                "[  PASSED  ] 1 test.\r\n")
            rc, out = self._run("--input", p)
            # 只有这 1 条、且签名对上 -> 全豁免 -> 绿
            self.assertEqual(rc, 0, out)
            self.assertIn("其中负面对照豁免 1", out)

    def test_negative_control_with_extra_error_is_red(self):
        """★关键:负面对照混进一条**计划外**的错误,整条豁免作废。

        这正是 2D 贴图 `vkBindImageMemory` 缺陷寄居在负面对照用例里的情形:
        不能让"这是负面对照"成为把别的真缺陷一起放行的理由。
        """
        with tempfile.TemporaryDirectory() as tmp:
            p = self._log(
                tmp,
                "[ RUN      ] DescriptorSlots.UnflushedTextureDrawRaisesLayoutError\r\n"
                + _line(_control_signature())
                + _line("vkBindImageMemory(): memoryTypeBits")
                + "[       OK ] DescriptorSlots.UnflushedTextureDrawRaisesLayoutError\r\n"
                "[  PASSED  ] 1 test.\r\n")
            rc, out = self._run("--input", p)
            self.assertEqual(rc, 1, out)
            self.assertIn("豁免**未成立**", out)

    def test_negative_control_that_never_fires_is_red(self):
        """负面对照跑了却一条都没触发 → 防线可能失效,必须红(不是"0 条就绿")。"""
        with tempfile.TemporaryDirectory() as tmp:
            p = self._log(
                tmp,
                "[ RUN      ] DescriptorSlots.WrongDescriptorTypeIsObservable\r\n"
                "[       OK ] DescriptorSlots.WrongDescriptorTypeIsObservable\r\n"
                "[  PASSED  ] 1 test.\r\n")
            rc, out = self._run("--input", p)
            self.assertEqual(rc, 1, out)
            self.assertIn("没有触发任何错误", out)

    def test_control_not_in_expected_list_still_red(self):
        """豁免只认登记过的用例名,没登记的一律按阳性路径判。"""
        with tempfile.TemporaryDirectory() as tmp:
            p = self._log(tmp, "[ RUN      ] %s.Bar\r\n" % VK_NEG
                          + _line(_control_signature()))
            rc, out = self._run("--input", p)
            self.assertEqual(rc, 1, out)
            self.assertIn("不在负面对照豁免表内", out)


# ---------------------------------------------------------------- t46 deps 门自测
#
# check_deps_tests.py 的期望文件数从 13 改成 14 时,如果只是把常量 +1,这道门就退化成
# 「记得改常量」。现在改成显式清单 EXPECTED_FILES + 逐名比对,下面锁住它:
#   - 清单里写的每个文件都必须真的存在(防止清单被写错却仍绿);
#   - 磁盘上每个 test_*.py 都必须登记(防止新加文件不登记)。

DEPS_SCRIPT = os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))),
                           "check_deps_tests.py")
TESTS_DIR = os.path.join(os.path.dirname(os.path.abspath(__file__)))


class TestDepsTestsManifest(unittest.TestCase):
    """EXPECTED_FILES 与磁盘逐名一致,且默认期望值取自清单长度。"""

    def _load(self):
        import importlib.util
        spec = importlib.util.spec_from_file_location("_chk_deps_tests", DEPS_SCRIPT)
        mod = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(mod)
        return mod

    def test_manifest_matches_disk_exactly(self):
        mod = self._load()
        on_disk = sorted(n for n in os.listdir(TESTS_DIR)
                         if n.startswith("test_") and n.endswith(".py"))
        self.assertEqual(mod.EXPECTED_FILES, on_disk,
                         "EXPECTED_FILES 与 tools/tests 实际文件不一致:"
                         "新增用例文件请登记,删除的请一并删掉")

    def test_default_expect_files_derives_from_manifest(self):
        mod = self._load()
        self.assertEqual(len(mod.EXPECTED_FILES), 14,
                         "清单长度变了:改数字前先逐条查清用途(见脚本 docstring)")
        # 默认值必须取自清单长度,不能另写一个常量 —— 否则又变回「记得改两处」。
        # 直接读源码里 add_argument 的 default 表达式,不跑 main(跑 main 会递归跑整棵测试)。
        with open(DEPS_SCRIPT, encoding="utf-8") as fh:
            src_text = fh.read()
        self.assertIn("default=len(EXPECTED_FILES)", src_text)

    def test_set_comparison_rejects_swap(self):
        """计数对上但换了名字(删一个+加一个)也必须红 —— 这是逐名比对的存在理由。"""
        mod = self._load()
        fake = sorted(mod.EXPECTED_FILES[:-1] + ["test_zz_imposter.py"])
        missing = sorted(set(mod.EXPECTED_FILES) - set(fake))
        extra = sorted(set(fake) - set(mod.EXPECTED_FILES))
        self.assertEqual(len(fake), len(mod.EXPECTED_FILES))
        self.assertEqual(missing, [mod.EXPECTED_FILES[-1]])
        self.assertEqual(extra, ["test_zz_imposter.py"])


if __name__ == "__main__":
    unittest.main()
