import sys
from PIL import Image
img = Image.open(r'.probe-tmp\after_fix.png').convert('RGB')
w,h = img.size
bg=(13,13,20); tol=6
px = img.load()
def is_fg(p):
    return abs(p[0]-bg[0])>tol or abs(p[1]-bg[1])>tol or abs(p[2]-bg[2])>tol
# 完整 98x71 的 ASCII 缩略图（每 2x2 取一个）
minx,maxx,miny,maxy = 999,-1,999,-1
for y in range(h):
    for x in range(w):
        if is_fg(px[x,y]):
            minx=min(minx,x); maxx=max(maxx,x); miny=min(miny,y); maxy=max(maxy,y)
print("box", minx,maxx,miny,maxy)
for y in range(miny, maxy+1, 2):
    line=""
    for x in range(minx, maxx+1, 2):
        line += "#" if is_fg(px[x,y]) else "."
    print("%3d %s" % (y, line))
