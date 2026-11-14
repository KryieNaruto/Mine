p = r"E:\workspace\myspace\Mine\MagicBlocks\tests\magicblocks_l3_sky_test.cpp"
t = open(p, encoding="utf-8").read()
old = "    s.desc.fov_y_degrees = 90.0f;"
new = "    s.desc.fov_y_degrees = 60.0f;  // [TEMP-TEST]"
c = t.count(old)
print("count", c)
if c == 1:
    t = t.replace(old, new)
    open(p, "w", encoding="utf-8", newline="\n").write(t)
    print("temporarily set fov=60")