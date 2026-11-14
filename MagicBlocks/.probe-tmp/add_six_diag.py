p = r"E:\workspace\myspace\Mine\MagicBlocks\tests\magicblocks_l3_sky_test.cpp"
t = open(p, encoding="utf-8").read()
old = """  for (int i = 0; i < 6; ++i) {
    for (int j = i + 1; j < 6; ++j) {
      EXPECT_NE(centers[i], centers[j])"""
new = """  for (int i = 0; i < 6; ++i) {
    std::fprintf(stderr, "[DIAG-SIX] dir %d center=%06x\\n", i, centers[i]);
  }
  std::fflush(stderr);
  for (int i = 0; i < 6; ++i) {
    for (int j = i + 1; j < 6; ++j) {
      EXPECT_NE(centers[i], centers[j])"""
c = t.count(old)
print("count", c)
if c == 1:
    t = t.replace(old, new)
    open(p, "w", encoding="utf-8", newline="\n").write(t)
    print("patched")