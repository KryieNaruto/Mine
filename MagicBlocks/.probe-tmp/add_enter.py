p = r"E:\workspace\myspace\Mine\MagicBlocks\src\backend\vulkan\vulkan_command.cpp"
t = open(p, encoding="utf-8").read()
old = """Status VulkanCommandList::begin_pass(const RenderPassDesc& pass) {
  if (pass.target == nullptr) {"""
new = """Status VulkanCommandList::begin_pass(const RenderPassDesc& pass) {
  std::fprintf(stderr, "[DIAG-ENTER] begin_pass this=%p in_pass_=%d\\n",
               static_cast<const void*>(this), static_cast<int>(in_pass_));
  std::fflush(stderr);
  if (pass.target == nullptr) {"""
c = t.count(old)
print("count", c)
if c == 1:
    t = t.replace(old, new)
    open(p, "w", encoding="utf-8", newline="\n").write(t)
    print("patched")