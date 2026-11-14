p = r"E:\workspace\myspace\Mine\MagicBlocks\src\backend\vulkan\vulkan_command.cpp"
t = open(p, encoding="utf-8").read()
old = """                                                 BindSide side) {
  if (!in_pass_) return Status::Invalid(std::string("ICommandList::") + what + ": 不在 pass 内");"""
new = """                                                 BindSide side) {
  if (!in_pass_) {
    std::fprintf(stderr, "[DIAG-PASS] %s: in_pass_=0 recording_=%d this=%p\\n", what,
                 static_cast<int>(recording_), static_cast<const void*>(this));
    std::fflush(stderr);
    return Status::Invalid(std::string("ICommandList::") + what + ": 不在 pass 内");
  }"""
c = t.count(old)
print("count", c)
if c == 1:
    t = t.replace(old, new)
    open(p, "w", encoding="utf-8", newline="\n").write(t)
    print("patched")
else:
    # 打印附近上下文
    i = t.find("BindSide side) {")
    print(repr(t[i-100:i+400]))