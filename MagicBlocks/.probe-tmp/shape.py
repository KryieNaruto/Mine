from PIL import Image

img = Image.open(r"E:\workspace\myspace\Mine\MagicBlocks\.probe-tmp\after_fix.png").convert("RGB")
W, H = img.size
bg = (13, 13, 20)
tol = 6
px = img.load()

cols = []
for y in range(H):
    xs = [x for x in range(W) if max(abs(px[x, y][i] - bg[i]) for i in range(3)) > tol]
    if xs:
        cols.append((y, min(xs), max(xs), len(xs)))

print(f"前景行数={len(cols)}  首行 y={cols[0][0]} 末行 y={cols[-1][0]}")
print("   y  xmin xmax  count")
for y, a, b, n in cols[::4]:
    print(f"{y:5d} {a:5d} {b:5d} {n:6d}")

# 逐列
rows = []
for x in range(W):
    ys = [y for y in range(H) if max(abs(px[x, y][i] - bg[i]) for i in range(3)) > tol]
    if ys:
        rows.append((x, min(ys), max(ys)))
print(f"\n前景列数={len(rows)} 首列 x={rows[0][0]} 末列 x={rows[-1][0]}")
print("   x  ymin ymax")
for x, a, b in rows[::8]:
    print(f"{x:5d} {a:5d} {b:5d}")
