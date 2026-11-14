# 端到端复现：用真实实例矩阵 + 真实 cube 顶点，按 SPIR-V MatrixTimesVector 语义逐顶点算。
# 若结果 ≠ 34x23，说明 GPU 读到的实例数据与 CPU 不一致。
import numpy as np

def look_at(eye, target, up):
    eye = np.array(eye, float); target = np.array(target, float); up = np.array(up, float)
    f = target - eye; f /= np.linalg.norm(f)
    s = np.cross(f, up); s /= np.linalg.norm(s)
    u = np.cross(s, f)
    R = np.eye(4)
    R[0, :3] = s; R[1, :3] = u; R[2, :3] = -f
    R[0, 3] = -s.dot(eye); R[1, 3] = -u.dot(eye); R[2, 3] = f.dot(eye)
    return R

def persp(fovy, aspect, near, far):
    P = np.zeros((4, 4)); t = np.tan(fovy / 2)
    P[0, 0] = 1 / (aspect * t); P[1, 1] = -1 / t
    P[2, 2] = far / (near - far); P[2, 3] = far * near / (near - far); P[3, 2] = -1
    return P

W, H = 320, 240
VP = persp(np.radians(45.0), W / H, 0.1, 200.0) @ look_at((9, 7, 9), (0, 1, 0), (0, 1, 0))

cs, fill = 0.5, 0.92
s = cs * fill

# 真实 cube 24 顶点（每个面 4 角，u×v=n 顺序）；这里取 6 面 24 角即可，位置集合等价于 8 角
cube = np.array([[x, y, z, 1.0] for x in (-0.5, 0.5) for y in (-0.5, 0.5) for z in (-0.5, 0.5)])

def model_of(gx, gy, gz):
    M = np.eye(4)
    M[0, 0] = s; M[1, 1] = s; M[2, 2] = s
    M[0, 3] = (gx + 0.5) * cs
    M[1, 3] = (gy + 0.5) * cs
    M[2, 3] = (gz + 0.5) * cs
    return M

def render_bbox(cells):
    allpx = []
    for (gx, gy, gz) in cells:
        M = model_of(gx, gy, gz)
        for v in cube:
            world = M @ v              # SPIR-V OpMatrixTimesVector 语义 = M·v
            clip = VP @ world
            if clip[3] <= 1e-6:
                continue
            ndc = clip[:3] / clip[3]
            px = (ndc[0] * 0.5 + 0.5) * W
            py = (ndc[1] * 0.5 + 0.5) * H
            allpx.append((px, py))
    a = np.array(allpx)
    return (a[:, 0].max() - a[:, 0].min(), a[:, 1].max() - a[:, 1].min(),
            (a[:, 0].min() + a[:, 0].max()) / 2, (a[:, 1].min() + a[:, 1].max()) / 2)

for name, cells in [
    ("单格", [(0, 0, 0)]),
    ("两格横向", [(0, 0, 0), (1, 0, 0)]),
    ("四格", [(0, 0, 0), (1, 0, 0), (0, 1, 0), (0, 2, 0)]),
]:
    w, h, cx, cy = render_bbox(cells)
    print(f"{name:10s} 宽={w:6.1f} 高={h:6.1f} 中心=({cx:.1f},{cy:.1f})")
