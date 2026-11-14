p = r"E:\workspace\myspace\Mine\MagicBlocks\src\backend\vulkan\vulkan_command.cpp"
t = open(p, encoding="utf-8").read()
anchor = """  // bind_sampled_texture / bind_sampled_texture_at / bind_sampled_cube 的公共实现。"""
i = t.find(anchor)
print("anchor at", i)
seg = t[i:i+3000]
old = """  if (!in_pass_) return Status::Invalid(std::string("ICommandList::") + what + ": 不在 pass 内");"""
j = seg.find(old)
print("check at rel", j)
if j != -1:
    new = """  if (!in_pass_) {
    std::fprintf(stderr, "[DIAG-PASS] %s: in_pass_=0 recording_=%d this=%p\\n", what,
                 static_cast<int>(recording_), static_cast<const void*>(this));
    std::fflush(stderr);
    return Status::Invalid(std::string("ICommandList::") + what + ": 不在 pass 内");
  }"""
    seg2 = seg[:j] + new + seg[j+len(old):]
    t = t[:i] + seg2 + t[i+3000:]
    open(p, "w", encoding="utf-8", newline="\n").write(t)
    print("patched sampled check")
# begin_pass 结尾
old2 = """  last_pass_ = pass;
  in_pass_ = true;"""
c2 = t.count(old2)
print("begin_pass tail count", c2)
if c2 == 1:
    t = t.replace(old2, """  last_pass_ = pass;
  in_pass_ = true;
  std::fprintf(stderr, "[DIAG-PASS] begin_pass OK this=%p in_pass_=1\\n",
               static_cast<const void*>(this));
  std::fflush(stderr);""")
    open(p, "w", encoding="utf-8", newline="\n").write(t)
    print("patched begin_pass tail")