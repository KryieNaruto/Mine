# 复算整根柱子的包围盒：2x2 格 x 3 层，cell=0.5, fill=0.92
import numpy as np

def make_look_at(eye, target, up):
    eye = np.array(eye, float); target = np.array(target, float); up = np.array(up, float)
    f = target - eye; f /= np.linalg.norm(f)
    s = np.cross(f, up); s /= np.linalg.norm(s)
    u = np.cross(s, f)
    r = np.zeros((4, 4)); r[3, 3] = 1.0
    # Mat4 列主序 m[col*4+row]；types.cpp at(i,j)=m[i*4+j] 即 col=i,row=j
    # 所以数学矩阵 M[row][col] = r.T
    R = np.eye(4)
    R[0, 0] = s[0]; R[1, 0] = s[1]; R[2, 0] = s[2]
    R[0, 1] = u[0]; R[1, 1] = u[1]; R[2, 1] = u[2]
    R[0, 2] = -f[0]; R[1, 2] = -f[1]; R[2, 2] = -f[2]
    R[0, 3] = -s.dot(eye); R[1, 3] = -u.dot(eye); R[2, 3] = f.dot(eye)
    return R

def make_perspective(fovy, aspect, near, far):
    P = np.zeros((4, 4))
    t = np.tan(fovy * 0.5)
    P[0, 0] = 1.0 / (aspect * t)
    P[1, 1] = -1.0 / t          # y 取负（Vulkan NDC y 向下）
    P[2, 2] = far / (near - far)
    P[2, 3] = (far * near) / (near - far)
    P[3, 2] = -1.0
    return P

W, H = 320, 240
VP = make_perspective(np.radians(45.0), W / H, 0.1, 200.0) @ make_look_at((9, 7, 9), (0, 1, 0), (0, 1, 0))

cs, fill = 0.5, 0.92
s = cs * fill
# build_column: y=0..2, z=0..1, x=0..1 -> cell(x-1, y, z-1)
# 即 x 格索引 -1,0；z 格索引 -1,0；y 格索引 0,1,2
pts = []
for y in range(3):
    for z in (-1, 0):
        for x in (-1, 0):
            cx = (x + 0.5) * cs; cy = (y + 0.5) * cs; cz = (z + 0.5) * cs
            for dx in (-0.5, 0.5):
                for dy in (-0.5, 0.5):
                    for dz in (-0.5, 0.5):
                        pts.append([cx + dx * s, cy + dy * s, cz + dz * s, 1.0])
P = np.array(pts)
Q = (VP @ P.T).T
w = Q[:, 3]
ndc = Q[:, :3] / w[:, None]
px = (ndc[:, 0] * 0.5 + 0.5) * W
py = (ndc[:, 1] * 0.5 + 0.5) * H
print(f"柱子包围盒: px[{px.min():.1f},{px.max():.1f}] py[{py.min():.1f},{py.max():.1f}]")
print(f"宽={px.max()-px.min():.1f} 高={py.max()-py.min():.1f}  宽<高 ? {px.max()-px.min() < py.max()-py.min()}")
print(f"中心=({(px.min()+px.max())/2:.1f},{(py.min()+py.max())/2:.1f})  画面中心=(160,120)")
