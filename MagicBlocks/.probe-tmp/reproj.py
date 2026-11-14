# 复算：一个方块（2x2x3 柱子中的一格）在相机(9,7,9)->(0,1,0) fov45 下的投影
# 目的：判断"星形"是否可能由正确的几何+正确的矩阵产生。
import numpy as np

def look_at(eye, target, up):
    eye = np.array(eye, float); target = np.array(target, float); up = np.array(up, float)
    f = target - eye; f /= np.linalg.norm(f)          # 前向
    s = np.cross(f, up); s /= np.linalg.norm(s)       # 右向
    u = np.cross(s, f)                                 # 上向
    m = np.eye(4)
    m[0, :3] = s; m[1, :3] = u; m[2, :3] = -f
    m[0, 3] = -s.dot(eye); m[1, 3] = -u.dot(eye); m[2, 3] = f.dot(eye)
    return m

def perspective(fovy_deg, aspect, near, far):
    t = 1.0 / np.tan(np.radians(fovy_deg) / 2.0)
    m = np.zeros((4, 4))
    m[0, 0] = t / aspect
    m[1, 1] = t
    m[2, 2] = far / (near - far)
    m[2, 3] = (far * near) / (near - far)
    m[3, 2] = -1.0
    return m

W, H = 320, 240
view = look_at((9, 7, 9), (0, 1, 0), (0, 1, 0))
proj = perspective(45.0, W / H, 0.1, 200.0)
vp = proj @ view

# 一个格：cell_size=0.5, kBlockFillRatio 未知，先按 1.0 与 0.92 两档试
cs = 0.5
for fill in (1.0, 0.92):
    s = cs * fill
    # 格子 (x=-1, y=0, z=-1) 的中心
    cx = (-1 + 0.5) * cs; cy = (0 + 0.5) * cs; cz = (-1 + 0.5) * cs
    M = np.eye(4)
    M[0, 0] = s; M[1, 1] = s; M[2, 2] = s
    M[0, 3] = cx; M[1, 3] = cy; M[2, 3] = cz
    # 立方体 8 角（局部 [-0.5,0.5]）
    corners = np.array([[x, y, z, 1.0] for x in (-0.5, 0.5)
                        for y in (-0.5, 0.5) for z in (-0.5, 0.5)])
    # 方法 A：正确写法（单位阵角点 * M）
    A = (vp @ M @ corners.T).T
    # 方法 B：把 model 当行主序用（错误写法，等价于转置）
    B = (vp @ M.T @ corners.T).T
    for name, P in (("正确", A), ("转置", B)):
        w = P[:, 3]
        ok = w > 1e-6
        ndc = P[ok, :3] / w[ok, None]
        px = (ndc[:, 0] * 0.5 + 0.5) * W
        py = (0.5 - ndc[:, 1] * 0.5) * H
        print(f"fill={fill} {name}: x[{px.min():.1f},{px.max():.1f}] "
              f"y[{py.min():.1f},{py.max():.1f}] "
              f"w={px.max()-px.min():.1f} h={py.max()-py.min():.1f}")
    print()
