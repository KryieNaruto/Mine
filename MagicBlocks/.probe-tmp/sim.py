import re, sys, io
sys.stdout = io.TextIOWrapper(sys.stdout.buffer, encoding="utf-8", errors="replace")
gen = r"E:\workspace\myspace\Mine\MagicBlocks\shaders\generated\magicblocks_shaders.h"
txt = open(gen, encoding="utf-8", errors="replace").read()
m = re.search(r"alignas\(4\) inline const std::uint32_t kUiOverlayVS\[\] = \{(.*?)\};", txt, re.S)
words = [int(w.strip().rstrip("uU"),0) for w in m.group(1).replace("\n"," ").split(",") if w.strip()]
print("len:", len(words))
print("code[462]=%08x code[468]=%08x code[473]=%08x" % (words[462], words[468], words[473]))
# 模拟诊断循环: op = w & 0xFFFF; wc = w >> 16
print("=== 用诊断代码的公式模拟 ===")
last38 = 0
k = 0
guard = 0
while k < len(words):
    op = words[k] & 0xFFFF
    wc = words[k] >> 16
    if words[k] == 0x00010038:
        last38 = k
    k += max(wc, 1)
    guard += 1
    if guard > 2000: break
print("简单逐字扫描 last idx:", max([i for i,w in enumerate(words) if w==0x00010038], default=-1))