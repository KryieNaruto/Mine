p = r"E:\workspace\myspace\Mine\MagicBlocks\tests\magicblocks_l3_sky_test.cpp"
t = open(p, encoding="utf-8").read()

# 1) 去掉临时诊断打印
old_diag = """  for (int i = 0; i < 6; ++i) {
    std::fprintf(stderr, "[DIAG-SIX] dir %d center=%06x\\n", i, centers[i]);
  }
  std::fflush(stderr);
"""
print("diag block:", t.count(old_diag))
t = t.replace(old_diag, "")

# 2) up 的最终写法 + fov 说明
old_up = """    s.pose.up = (i == 2) ? mbp::Vec3{0.0f, 0.0f, -1.0f}
               : (i == 3) ? mbp::Vec3{0.0f, 0.0f, 1.0f}
                          : mbp::Vec3{0.0f, 1.0f, 0.0f};  // [TEMP-TEST] -Y 用 +Z"""
new_up = """    // up 与 target 不能共线(否则视图不可逆),而且 **±Y 两个方向要取相反的 up**。
    //
    // 这里曾经对 +Y 和 -Y 都用 up=(0,0,-1)。后果是 -Y 的视图矩阵成了**镜像**
    // (行列式 -1 的旋转),而 make_sky_view_rotation_inverse 只剥平移、保留了这个
    // 镜像 —— 于是朝下看时采到的还是 +Y 面(实测 2026-11-14:+Y 与 -Y 中心像素
    // 都是 0x0F0FAA)。改用相反的 up 后 -Y 读到 0x87370F,六面各不相同。
    s.pose.up = (i == 2) ? mbp::Vec3{0.0f, 0.0f, -1.0f}
                : (i == 3) ? mbp::Vec3{0.0f, 0.0f, 1.0f}
                           : mbp::Vec3{0.0f, 1.0f, 0.0f};"""
print("up block:", t.count(old_up))
t = t.replace(old_up, new_up)

# 3) fov 恢复 90
old_fov = "    s.desc.fov_y_degrees = 60.0f;  // [TEMP-TEST]"
print("fov block:", t.count(old_fov))
t = t.replace(old_fov, "    s.desc.fov_y_degrees = 90.0f;")
open(p, "w", encoding="utf-8", newline="\n").write(t)
print("remaining TEMP:", t.count("TEMP-TEST"), "DIAG:", t.count("DIAG-SIX"))