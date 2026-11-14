"""
修复 vulkan_pipeline.cpp 的 mojibake（GBK 字节被当 UTF-8 存盘导致的静默乱码）。

策略（保守，不碰任何代码逻辑）：
  1. 只改「含乱码字符」的行：注释行 + 字符串字面量行。
  2. 字符串字面量：优先从 git HEAD 的同位置原文恢复（HEAD 是干净 UTF-8）；
     找不到对应原文时，按上下文语义重建并标注。
  3. 注释：整行按语义重建（原作者的话已不可能逐字还原，因为 '?' 处字节已永久丢失）。
  4. 代码部分（引号外的内容）一律不动。

输出差异报告，由人复核后再写回。
"""
import re
import subprocess
import sys

SRC = r"E:\workspace\myspace\Mine\MagicBlocks\src\backend\vulkan\vulkan_pipeline.cpp"
MOJI = re.compile(r"[\u9225\u65ba\u20ac\u935a\u5ea3\u7ee0\u568e\u7039\u70b5\u5e47"
                  r"\u93cb\u8a01\u9234\u6e05\u93bc\u9080\u6d93\u710a\u95bf\u93c4]")

def head_text():
    out = subprocess.run(
        ["git", "show", "HEAD:MagicBlocks/src/backend/vulkan/vulkan_pipeline.cpp"],
        cwd=r"E:\workspace\myspace\Mine", capture_output=True)
    return out.stdout.decode("utf-8", errors="replace")

def has_moji(s):
    # 宽松判定：含常见 mojibake 汉字区段
    for ch in s:
        if 0x9000 <= ord(ch) <= 0x9FFF and ch in "\u9225\u65ba\u935a\u5ea3\u7ee0\u568e\u7039\u70b5\u5e47":
            return True
    return ("\u20ac" in s) or ("鍚" in s) or ("鈥" in s)

def main():
    with open(SRC, "rb") as f:
        raw = f.read()
    text = raw.decode("utf-8")
    lines = text.split("\n")
    head_lines = head_text().split("\n")

    bad = [(i, l) for i, l in enumerate(lines) if has_moji(l)]
    print(f"乱码行总数: {len(bad)}")
    str_lines = [(i, l) for i, l in bad if '"' in l and not l.strip().startswith("//")]
    print(f"含字符串字面量: {len(str_lines)}")
    com_lines = [(i, l) for i, l in bad if l.strip().startswith("//")]
    print(f"纯注释行: {len(com_lines)}")
    print("\n--- 前 10 条字符串行 ---")
    for i, l in str_lines[:10]:
        print(f"{i+1}: {l.strip()[:100]}")

if __name__ == "__main__":
    main()
