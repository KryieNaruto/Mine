# 用 MagicBlocks 真实公式复算：make_look_at + make_perspective（Vulkan 约定、y 翻转、z∈[0,1]）
import numpy as np

def at(m, i, j, v):  # 与 Mat4::at 一致：m[i][j]，i 是列、j 是行（按 types.cpp 用法推断后验证）
    m[i, j] = v

def make_look_at(eye, target, up):
    eye = np.array(eye, float); target = np.array(target, float); up = np.array(up, float)
    f = target - eye; f /= np.linalg.norm(f)
    s = np.cross(f, up); s /= np.linalg.norm(s)
    u = np.cross(s, f)
    r = np.eye(4)
    at(r, 0, 0, s[0]); at(r, 0, 1, u[0]); at(r, 0, 2, -f[0])
    at(r, 1, 0, s[1]); at(r, 1, 1, u[1]); at(r, 1, 2, -f[1])
    at(r, 2, 0, s[2]); at(r, 2, 1, u[2]); at(r, 2, 2, -f[2])
    at(r, 3, 0, -s.dot(eye)); at(r, 3, 1, -u.dot(eye)); at(r, 3, 2, f.dot(eye))
    return r

def make_perspective(fovy, aspect, near, far):
    r = np.zeros((4, 4))
    t = np.tan(fovy * 0.5)
    at(r, 0, 0, 1.0 / (aspect * t))
    at(r, 1, 1, -1.0 / t)
    at(r, 2, 2, far / (near - far))
    at(r, 3, 2, (far * near) / (near - far))
    at(r, 2, 3, -1.0)
    return r

W, H = 320, 240
V = make_look_at((9, 7, 9), (0, 1, 0), (0, 1, 0))
P = make_perspective(np.radians(45.0), W / H, 0.1, 200.0)
# Mat4 的 m 是列主序一维数组：m[col*4+row]。at(i,j)=m[i*4+j] 即 col=i,row=j，
# 所以矩阵元素 M[row][col] = r[i][j] => M = r.T
Vt, Pt = V.T, P.T
VP = Pt @ Vt

cs = 0.5
for fill in (1.0, 0.92):
    s = cs * fill
    cx = (-1 + 0.5) * cs; cy = (0 + 0.5) * cs; cz = (-1 + 0.5) * cs
    M = np.eye(4)
    M[0, 0] = s; M[1, 1] = s; M[2, 2] = s
    M[0, 3] = cx; M[1, 3] = cy; M[2, 3] = cz
    corners = np.array([[x, y, z, 1.0] for x in (-0.5, 0.5)
                        for y in (-0.5, 0.5) for z in (-0.5, 0.5)])
    for name, MM in (("正确M", M), ("转置M", M.T)):
        Q = (VP @ MM @ corners.T).T
        w = Q[:, 3]
        ok = w > 1e-6
        ndc = Q[ok, :3] / w[ok, None]
        px = (ndc[:, 0] * 0.5 + 0.5) * W
        py = (ndc[:, 1] * 0.5 + 0.5) * H      # 相机已把 NDC y 翻成向下
        print(f"fill={fill} {name}: px[{px.min():6.1f},{px.max():6.1f}] "
              f"py[{py.min():6.1f},{py.max():6.1f}] w={px.max()-px.min():5.1f} h={py.max()-py.min():5.1f}")
    print()
