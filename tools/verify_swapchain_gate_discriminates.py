#!/usr/bin/env python3
"""门禁自检:把门禁指向**缺陷版本**的 Kotlin 源码,必须判红。

用法:
    python tools/verify_swapchain_gate_discriminates.py

为什么要这个脚本:

    `check_swapchain_rebuild_single_entry.py` 写完当天就发现它在**缺陷版本**
    上也是绿的 —— 一个永远通过的门禁比没有门禁更糟,因为它会让下一个人
    误以为"这条不变量有人守着"。

    本脚本用 `git show HEAD:<file>` 取出**修复前**的 Kotlin 源码,写进一个
    临时目录(不碰工作树),再让门禁去扫它,断言:
      · 缺陷版本 → 门禁必须失败(exit 1),且报出的规则至少覆盖 R2(按尺寸跳过);
      · 修复版本 → 门禁必须通过(exit 0)。

    两条都成立,才说明这个门禁真的在守东西。
"""
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent
GATE = REPO / "tools" / "check_swapchain_rebuild_single_entry.py"
KT_REL = "MagicBlocks/android/app/src/main/java/com/magicblocks/pad/EngineSurfaceView.kt"
# 缺陷版本所在提交:37c0cdf 是 t52 交付时的 main,那一版 surfaceChanged 里
# 还带着 "尺寸未变，跳过重建" 的早退分支,且 attach() 的返回值被丢弃。
DEFECTIVE_REV = "37c0cdf"


def run_gate_on(kotlin_src: str) -> tuple[int, str]:
    """把 kotlin_src 放进一个仿真的工作树,在那里跑门禁。"""
    with tempfile.TemporaryDirectory() as td:
        root = Path(td)
        dst = root / KT_REL
        dst.parent.mkdir(parents=True, exist_ok=True)
        dst.write_text(kotlin_src, encoding="utf-8")
        # 门禁按 cwd 找 MagicBlocks/android/app/src/main/java,所以 cwd 设到临时根。
        r = subprocess.run(
            [sys.executable, str(GATE)],
            cwd=root,
            capture_output=True,
            text=True,
            encoding="utf-8",
            errors="replace",
        )
        return r.returncode, (r.stdout or "") + (r.stderr or "")


def git_show(rev: str) -> str:
    r = subprocess.run(
        ["git", "show", f"{rev}:{KT_REL}"],
        cwd=REPO,
        capture_output=True,
    )
    if r.returncode != 0:
        raise SystemExit(f"git show {rev}:{KT_REL} 失败: {r.stderr.decode('utf-8', 'replace')}")
    return r.stdout.decode("utf-8", "replace")


def main() -> int:
    ok = True

    print("== 1/2 缺陷版本（%s）→ 门禁必须判红 ==" % DEFECTIVE_REV)
    defective = git_show(DEFECTIVE_REV)
    code, out = run_gate_on(defective)
    if code == 0:
        print("  [FAIL] 门禁在缺陷版本上通过了 —— 这是个假门禁,守不住 D1/D13。")
        print(out)
        ok = False
    else:
        hit_r2 = "[R2]" in out or "[R3]" in out or "[R1]" in out
        print("  [OK] 门禁判红(exit=%d),命中规则项: %s" % (code, hit_r2))
        for line in out.splitlines():
            if line.strip().startswith("MagicBlocks"):
                print("    " + line.strip()[:150])
        if not hit_r2:
            print("  [FAIL] 判红了但没命中任何 R1/R2/R3 规则 —— 报的是别的问题。")
            ok = False

    print("== 2/2 修复版本（工作树当前内容）→ 门禁必须通过 ==")
    fixed = (REPO / KT_REL).read_text(encoding="utf-8", errors="replace")
    code2, out2 = run_gate_on(fixed)
    if code2 != 0:
        print("  [FAIL] 门禁把修复版本判红了 —— 修复本身没达标。")
        print(out2)
        ok = False
    else:
        print("  [OK] 通过(exit=0)")

    print()
    print("结论:" + ("门禁具备判别力(缺陷红 / 修复绿)。" if ok else "门禁**不**具备判别力,见上。"))
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
