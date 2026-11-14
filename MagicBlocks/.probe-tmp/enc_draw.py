import sys, io
sys.stdout = io.TextIOWrapper(sys.stdout.buffer, encoding="utf-8", errors="replace")
p = r"E:\workspace\myspace\Mine\MagicBlocks\src\backend\vulkan\vulkan_draw.cpp"
raw = open(p,"rb").read()
print("size", len(raw))
print("head bytes:", raw[:80])
for enc in ("utf-8","gbk","utf-8-sig"):
    try:
        raw.decode(enc); print(enc, "OK")
    except Exception as e: print(enc, "FAIL", str(e)[:100])
# 是否有 UTF-8 非法序列
t = raw.decode("utf-8", errors="replace")
bad = t.count("\ufffd")
print("replacement chars:", bad)
lines = t.splitlines()
n = 0
for i,l in enumerate(lines,1):
    if "\ufffd" in l:
        n += 1
        if n <= 5: print(i, l.strip()[:100])
print("bad lines:", n, "of", len(lines))