import re, sys, io
sys.stdout = io.TextIOWrapper(sys.stdout.buffer, encoding="utf-8", errors="replace")
gen = r"E:\workspace\myspace\Mine\MagicBlocks\shaders\generated\magicblocks_shaders.h"
txt = open(gen, encoding="utf-8", errors="replace").read()
for sym in ("kUiOverlayVS","kUiOverlayFS","kFullscreenVS","kFullscreenFS"):
    m = re.search(r"alignas\(4\) inline const std::uint32_t %s\[\] = \{(.*?)\};" % sym, txt, re.S)
    body = m.group(1)
    words = [w.strip() for w in body.replace("\n"," ").split(",") if w.strip()]
    print(sym, "declared words =", len(words), "bytes =", len(words)*4)