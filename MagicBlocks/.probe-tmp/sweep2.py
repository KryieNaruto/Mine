# -*- coding: utf-8 -*-
import io
import os

ROOT = r"E:\workspace\myspace\Mine\MagicBlocks"
SKIP = {
    "build", "build-integrate", "build-slang", "build-reflect", "build-captain",
    "build-android", "build-connect", "build-r5", ".git", ".probe-tmp", "android", ".cxx",
}
MOJI = set("鈥€锛銆鐨鏄鏈闃鍚鍏涓鎴瀹浣浠璇绔鍒鎵鐞缁鍥鎶绠璁鐢闈绂鍑鍜姣鎬缂鏂鐜傚瓨璁炬ā傦紵")

hits = {}
for root, dirs, files in os.walk(ROOT):
    dirs[:] = [d for d in dirs if d not in SKIP]
    for fn in files:
        if not fn.endswith((".cpp", ".h", ".hpp", ".slang", ".md", ".inc")):
            continue
        p = os.path.join(root, fn)
        try:
            t = io.open(p, "rb").read().decode("utf-8")
        except Exception:
            continue
        c = sum(1 for ch in t if ch in MOJI)
        if c:
            hits[p] = c

for p, c in sorted(hits.items(), key=lambda x: -x[1])[:30]:
    print(c, os.path.relpath(p, ROOT))
print("TOTAL_FILES", len(hits))
