import os, re, sys, io
sys.stdout = io.TextIOWrapper(sys.stdout.buffer, encoding="utf-8", errors="replace")
root = r"E:\workspace\myspace\Mine\MagicBlocks"
pat = re.compile(r"[\u0080-\u00ff]{2,}|[\ufffd]")
hits = []
for dp, dn, fn in os.walk(root):
    dp_l = dp.lower()
    if any(x in dp_l for x in ("build-integrate","build-",".git","node_modules",".cxx",".probe-tmp")): continue
    for f in fn:
        if not f.endswith((".cpp",".h",".hpp",".slang",".vert",".frag",".md",".py",".cmake",".txt")): continue
        p = os.path.join(dp,f)
        try: t = open(p, encoding="utf-8").read()
        except Exception: continue
        bad = [ (i+1,l) for i,l in enumerate(t.splitlines()) if pat.search(l) ]
        if bad: hits.append((p, bad))
print("files with mojibake:", len(hits))
for p, bad in hits:
    print("---", p, "lines:", len(bad))
    for ln,l in bad[:3]:
        print("   ", ln, l.strip()[:100])