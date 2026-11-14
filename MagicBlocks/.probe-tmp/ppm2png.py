import sys
from PIL import Image

src, dst = sys.argv[1], sys.argv[2]
data = open(src, "rb").read()

# 解析 P6 头：P6 \n <w> <h> \n 255 \n
pos = 0
fields = []
while len(fields) < 4:
    while pos < len(data) and data[pos:pos+1].isspace():
        pos += 1
    start = pos
    while pos < len(data) and not data[pos:pos+1].isspace():
        pos += 1
    fields.append(data[start:pos].decode("ascii"))
pos += 1  # 跳过 255 后的单个空白

w, h = int(fields[1]), int(fields[2])
need = w * h * 3
pix = data[pos:pos + need]
print(f"magic={fields[0]} {w}x{h} payload={len(pix)} need={need}")
assert len(pix) == need, "PPM 数据长度不足"

img = Image.frombytes("RGB", (w, h), pix)
img.save(dst)

# 同时打印包围盒与若干扫描线，便于纯文本判断几何方向
bg = (13, 13, 20)
tol = 6
min_x, max_x, min_y, max_y = 10**9, -1, 10**9, -1
rows = []
for y in range(h):
    cnt = 0
    for x in range(w):
        r, g, b = img.getpixel((x, y))
        if abs(r-bg[0]) > tol or abs(g-bg[1]) > tol or abs(b-bg[2]) > tol:
            cnt += 1
            min_x = min(min_x, x); max_x = max(max_x, x)
            min_y = min(min_y, y); max_y = max(max_y, y)
    rows.append(cnt)

print(f"box x[{min_x},{max_x}] y[{min_y},{max_y}] w={max_x-min_x+1} h={max_y-min_y+1}")
print("每行前景像素数（10 行一采样）:")
for y in range(0, h, 10):
    print(f"  y={y:3d} {rows[y]:4d} " + "#" * min(60, rows[y] // 4))
