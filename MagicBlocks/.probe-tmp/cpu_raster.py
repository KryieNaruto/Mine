# CPU 端真值光栅化：用与 GPU 完全相同的输入（view_proj / 12 个 model 矩阵 /
# 立方体 24 顶点 36 索引），按 Vulkan 约定（NDC y 向下、视口变换）算出
# 每个实例每个三角形的屏幕坐标与面积，输出包围盒和每实例的 6 个面中心。
#
# 目的：把"GPU 画成了星形"定位到"哪个三角形丢了 / 哪个顶点的实例数据错"。
import math

W, H = 320, 240

# 测试里打印的真实 view_proj（列主序，与 Mat4::m 同序：m[col*4+row]）
VP = [
    1.280, 0.728, -0.640, -0.640,
    0.000, -2.184, -0.427, -0.426,
    -1.280, 0.728, -0.640, -0.640,
    0.000, 2.184, 14.405, 14.498,
]

# mesh_factory::cube() 的 24 个顶点（每面 4 个），半边长 0.5。
# 与 mesh_factory.cpp 的 kFaces 表完全一致：+X,+Y,+Z,-X,-Y,-Z
FACES = [
    ("+X", (1, 0, 0), (0, 1, 0), (0, 0, 1)),
    ("+Y", (0, 1, 0), (0, 0, 1), (1, 0, 0)),
    ("+Z", (0, 0, 1), (1, 0, 0), (0, 1, 0)),
    ("-X", (-1, 0, 0), (0, 0, 1), (0, 1, 0)),
    ("-Y", (0, -1, 0), (1, 0, 0), (0, 0, 1)),
    ("-Z", (0, 0, -1), (0, 1, 0), (1, 0, 0)),
]

half = 0.5
verts = []
for name, n, u, v in FACES:
    c = tuple(n[i] * half for i in range(3))
    hu = tuple(u[i] * half for i in range(3))
    hv = tuple(v[i] * half for i in range(3))
    for (a, b) in ((0, 0), (1, 0), (1, 1), (0, 1)):
        # p = c + hu*(2a-1) + hv*(2b-1)
        p = tuple(c[i] + hu[i] * (2 * a - 1) + hv[i] * (2 * b - 1) for i in range(3))
        verts.append(p)


def project(x, y, z):
    # 列主序乘列向量：out[row] = sum_col VP[col*4+row] * v[col]
    ox = VP[0] * x + VP[4] * y + VP[8] * z + VP[12]
    oy = VP[1] * x + VP[5] * y + VP[9] * z + VP[13]
    ow = VP[3] * x + VP[7] * y + VP[11] * z + VP[15]
    ndcx = ox / ow
    ndcy = oy / ow
    sx = (ndcx * 0.5 + 0.5) * W
    sy = (ndcy * 0.5 + 0.5) * H
    return sx, sy, ow


CELLS = [(x, y, z) for y in range(3) for z in (-1, 0) for x in (-1, 0)]

# GridSpec 的 cell_size / origin 由测试的 render_grid() 给出；从打印的平移反推：
# t = origin + (cell + 0.5) * cs，t(0,0,0)=(-0.25,0.25,-0.25) ⇒ cs*0.5=0.25 ⇒ cs=0.5，origin=(0,0,0)
CS = 0.5
FILL = 0.92
GLOBAL_MINX, GLOBAL_MAXX, GLOBAL_MINY, GLOBAL_MAXY = 1e9, -1e9, 1e9, -1e9

for (cx, cy, cz) in CELLS:
    s = CS * FILL
    tx = (cx + 0.5) * CS
    ty = (cy + 0.5) * CS
    tz = (cz + 0.5) * CS
    scr = []
    for (lx, ly, lz) in verts:
        scr.append(project(tx + s * lx, ty + s * ly, tz + s * lz))
    fminx, fmaxx = min(p[0] for p in scr), max(p[0] for p in scr)
    fminy, fmaxy = min(p[1] for p in scr), max(p[1] for p in scr)
    GLOBAL_MINX = min(GLOBAL_MINX, fminx)
    GLOBAL_MAXX = max(GLOBAL_MAXX, fmaxx)
    GLOBAL_MINY = min(GLOBAL_MINY, fminy)
    GLOBAL_MAXY = max(GLOBAL_MAXY, fmaxy)
    faces = []
    for fi, (name, _n, _u, _v) in enumerate(FACES):
        q = scr[fi * 4:fi * 4 + 4]
        fx = sum(p[0] for p in q) / 4
        fy = sum(p[1] for p in q) / 4
        # 该面两个三角形的有向面积（NDC y 向下，屏幕上顺时针为正）
        def area(i0, i1, i2):
            a, b, c = q[i0], q[i1], q[i2]
            return ((b[0] - a[0]) * (c[1] - a[1]) - (b[1] - a[1]) * (c[0] - a[0])) * 0.5
        faces.append((name, fx, fy, area(0, 1, 2), area(0, 2, 3)))
    print("cell(%2d,%2d,%2d) s=%.3f t=(%+.2f,%+.2f,%+.2f) box x[%.1f,%.1f] y[%.1f,%.1f]" %
          (cx, cy, cz, s, tx, ty, tz, fminx, fmaxx, fminy, fmaxy))
    for (name, fx, fy, a1, a2) in faces:
        print("     %s center=(%6.1f,%6.1f) tri_area=(%+7.1f,%+7.1f)" % (name, fx, fy, a1, a2))

print()
print("CPU 全柱包围盒 x[%.1f,%.1f] y[%.1f,%.1f] = %.1f x %.1f" %
      (GLOBAL_MINX, GLOBAL_MAXX, GLOBAL_MINY, GLOBAL_MAXY,
       GLOBAL_MAXX - GLOBAL_MINX, GLOBAL_MAXY - GLOBAL_MINY))
print("GPU 实测       x[111,208] y[130,200] = 98 x 71")
