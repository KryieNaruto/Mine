p = r"E:\workspace\myspace\Mine\MagicBlocks\tests\magicblocks_l3_sky_test.cpp"
t = open(p, encoding="utf-8").read()
old = """    s.pose.up = (i == 2 || i == 3) ? mbp::Vec3{0.0f, 0.0f, -1.0f} : mbp::Vec3{0.0f, 1.0f, 0.0f};"""
new = """    s.pose.up = (i == 2) ? mbp::Vec3{0.0f, 0.0f, -1.0f}
               : (i == 3) ? mbp::Vec3{0.0f, 0.0f, 1.0f}
                          : mbp::Vec3{0.0f, 1.0f, 0.0f};  // [TEMP-TEST] -Y 用 +Z"""
c = t.count(old)
print("count", c)
if c == 1:
    t = t.replace(old, new)
    open(p, "w", encoding="utf-8", newline="\n").write(t)
    print("temporarily set -Y up to +Z")