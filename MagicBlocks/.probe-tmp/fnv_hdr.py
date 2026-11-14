import re
gen = r"E:\workspace\myspace\Mine\MagicBlocks\shaders\generated\magicblocks_shaders.h"
txt = open(gen, encoding="utf-8", errors="replace").read()
for sym in ("kFullscreenVS","kFullscreenFS"):
    m = re.search(r"alignas\(4\) inline const std::uint32_t %s\[\] = \{(.*?)\};" % sym, txt, re.S)
    words = [int(w.strip().rstrip("uU"),0) for w in m.group(1).replace("\n"," ").split(",") if w.strip()]
    h = 1469598103934665603
    for w in words:
        h ^= w; h = (h * 1099511628211) & 0xFFFFFFFFFFFFFFFF
    n = len(words)
    print(sym, "bytes=%d words=%d fnv=%016x magic=%08x last=%08x" % (n*4, n, h, words[0], words[-1]))
    print("   head:", " ".join("%08x"%w for w in words[:8]))
    print("   tail:", " ".join("%08x"%w for w in words[n-8:]))