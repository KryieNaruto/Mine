import sys, io
sys.stdout = io.TextIOWrapper(sys.stdout.buffer, encoding="utf-8", errors="replace")
p = r"E:\workspace\myspace\Mine\MagicBlocks\tests\magicblocks_l1_test.cpp"
t = open(p, encoding="utf-8").read()
lines = t.split("\n")
print("line 1816:", repr(lines[1815]))
old = lines[1815]
new = "    da.vertex_count = 6;          // fullscreen.vert 的 6 顶点四边形"
if "\ufffd" in old or "\u25a1" in old or "四边" in old:
    lines[1815] = new
    t = "\n".join(lines)
    open(p, "w", encoding="utf-8", newline="\n").write(t)
    print("FIXED ->", repr(new))
else:
    print("no mojibake found; left as is")