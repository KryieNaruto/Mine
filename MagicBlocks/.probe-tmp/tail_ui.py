import re, sys, io
sys.stdout = io.TextIOWrapper(sys.stdout.buffer, encoding="utf-8", errors="replace")
gen = r"E:\workspace\myspace\Mine\MagicBlocks\shaders\generated\magicblocks_shaders.h"
txt = open(gen, encoding="utf-8", errors="replace").read()
m = re.search(r"alignas\(4\) inline const std::uint32_t kUiOverlayVS\[\] = \{(.*?)\};", txt, re.S)
words = [int(w.strip().rstrip("uU"),0) for w in m.group(1).replace("\n"," ").split(",") if w.strip()]
print("count:", len(words))
print("tail 12:", " ".join("%08x"%w for w in words[-12:]))
print("head 12:", " ".join("%08x"%w for w in words[:12]))
# 找最后一个 OpFunctionEnd(0x38) / OpReturn(0xfd)
print("idx of word 0x44 occurrences (short):", [i for i,w in enumerate(words) if w==0x44])
print("idx where (w&0xffff)==0x38 and (w>>16)==1:", [i for i,w in enumerate(words) if (w&0xffff)==0x38])