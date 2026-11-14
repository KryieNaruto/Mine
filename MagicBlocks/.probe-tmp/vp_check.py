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

VP = persp(np.radians(45.0), 320 / 240, 0.1, 200.0) @ look_at((9, 7, 9), (0, 1, 0), (0, 1, 0))
# Mat4::m 是列主序 m[col*4+row]
flat = [VP[r, c] for c in range(4) for r in range(4)]
print("CPU 按列主序展开的 view_proj:")
for i in range(0, 16, 4):
    print("  " + " ".join(f"{v:8.3f}" for v in flat[i:i+4]))
print()
print("GPU 实测:")
print("   1.280    0.728   -0.640   -0.640")
print("   0.000   -2.184   -0.427   -0.426")
print("  -1.280    0.728   -0.640   -0.640")
print("   0.000    2.184   14.405   14.498")
