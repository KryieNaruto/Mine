import numpy as np

def make_look_at(eye, target, up):
    eye = np.array(eye, float); target = np.array(target, float); up = np.array(up, float)
    f = target - eye; f /= np.linalg.norm(f)
    s = np.cross(f, up); s /= np.linalg.norm(s)
    u = np.cross(s, f)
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
    P[1, 1] = -1.0 / t
    P[2, 2] = far / (near - far)
    P[2, 3] = (far * near) / (near - far)
    P[3, 2] = -1.0
    return P

W, H = 320, 240
VP = make_perspective(np.radians(45.0), W / H, 0.1, 200.0) @ make_look_at((9, 7, 9), (0, 1, 0), (0, 1, 0))

cs, fill = 0.5, 0.92
s = cs * fill

def bbox(cells):
    pts = []
    for (gx, gy, gz) in cells:
        cx = (gx + 0.5) * cs; cy = (gy + 0.5) * cs; cz = (gz + 0.5) * cs
        for dx in (-0.5, 0.5):
            for dy in (-0.5, 0.5):
                for dz in (-0.5, 0.5):
                    pts.append([cx + dx * s, cy + dy * s, cz + dz * s, 1.0])
    Q = (VP @ np.array(pts).T).T
    ndc = Q[:, :3] / Q[:, 3:4]
    px = (ndc[:, 0] * 0.5 + 0.5) * W
    py = (ndc[:, 1] * 0.5 + 0.5) * H
    return px.max() - px.min(), py.max() - py.min(), (px.min() + px.max()) / 2, (py.min() + py.max()) / 2

for name, cells in [
    ("单格 (0,0,0)", [(0, 0, 0)]),
    ("两格 y=0", [(0, 0, 0), (1, 0, 0)]),
    ("四格 含三层", [(0, 0, 0), (1, 0, 0), (0, 1, 0), (0, 2, 0)]),
    ("整柱 12 格", [(x, y, z) for y in range(3) for z in range(2) for x in range(2)]),
]:
    w, h, cx, cy = bbox(cells)
    print(f"{name:16s} 宽={w:6.1f} 高={h:6.1f} 中心=({cx:.1f},{cy:.1f})")
