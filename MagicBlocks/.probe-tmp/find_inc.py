import re, sys, io, os
sys.stdout = io.TextIOWrapper(sys.stdout.buffer, encoding="utf-8", errors="replace")
root = r"E:\workspace\myspace\Mine\MagicBlocks"
inc = []
for dp, dn, fn in os.walk(root):
    if any(x in dp.lower() for x in ("build-", ".git", ".cxx", "node_modules", ".probe-tmp")): continue
    for f in fn:
        if f.endswith((".cpp",".h",".hpp")):
            p = os.path.join(dp,f)
            try: t = open(p, encoding="utf-8", errors="replace").read()
            except: continue
            if "magicblocks_shaders.h" in t:
                inc.append((p, t.count("magicblocks_shaders.h")))
for p,c in inc: print(c, p)