import os, sys, io
sys.stdout = io.TextIOWrapper(sys.stdout.buffer, encoding="utf-8", errors="replace")
root = r"E:\workspace\myspace\Mine\MagicBlocks"
targets = ("resources/command.h", "resources/pipeline.h", "magicblocks/resources/command.h", "magicblocks/resources/pipeline.h")
hits = []
for dp, dn, fn in os.walk(root):
    dp_l = dp.lower()
    if any(x in dp_l for x in ("build-", ".git", ".cxx", "node_modules", ".probe-tmp")): continue
    for f in fn:
        if not f.endswith((".cpp",".h",".hpp")): continue
        p = os.path.join(dp,f)
        try: t = open(p, encoding="utf-8", errors="replace").read()
        except: continue
        if "resources/command.h" in t or "resources/pipeline.h" in t:
            hits.append(os.path.basename(p))
print(len(hits))
for h in sorted(set(hits)): print(h)