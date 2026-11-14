import re, os, struct
gen = r"E:\workspace\myspace\Mine\MagicBlocks\shaders\generated\magicblocks_shaders.h"
txt = open(gen, encoding="utf-8", errors="replace").read()
m = re.search(r"alignas\(4\) inline const std::uint32_t kUiOverlayVS\[\] = \{(.*?)\};", txt, re.S)
words = [w.strip().rstrip("uU") for w in m.group(1).replace("\n"," ").split(",") if w.strip()]
print("words:", len(words), "bytes:", len(words)*4)
names = {}
decor = []
i = 5
while i < len(words):
    w = int(words[i],0)
    op = w & 0xFFFF
    wc = w >> 16
    if op == 5 and wc >= 2:  # OpName
        tid = int(words[i+1],0)
        s = b""
        for k in range(i+2, i+wc):
            s += int(words[k],0).to_bytes(4,"little")
        names[tid] = s.split(b"\x00")[0].decode("utf-8","replace")
    if op == 71:  # OpDecorate
        tid = int(words[i+1],0); d = int(words[i+2],0)
        decor.append((tid,d))
    i += max(wc,1)
print("--- decorations by name ---")
for tid,d in decor:
    n = names.get(tid, "<type/anon %d>"%tid)
    if d == 24:
        print("NonWritable on", n)
print("total tuples", len(decor))
print("--- check all OpDecorate tid/ord ---")
for tid,d in decor:
    print(tid, names.get(tid,"?"), "->deco", d)