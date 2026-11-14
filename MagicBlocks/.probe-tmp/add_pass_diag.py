p = r"E:\workspace\myspace\Mine\MagicBlocks\src\backend\vulkan\vulkan_command.cpp"
t = open(p, encoding="utf-8").read()
old = """  if (!in_pass_) return Status::Invalid(std::string("ICommandList::") + what + ": 不在 pass 内");"""
new = """  if (!in_pass_) {
    std::fprintf(stderr, "[DIAG-PASS] %s: in_pass_=0 recording_=%d vk_recording_=%d this=%p\\n",
                 what, static_cast<int>(recording_), static_cast<int>(vk_recording_),
                 static_cast<const void*>(this));
    std::fflush(stderr);
    return Status::Invalid(std::string("ICommandList::") + what + ": 不在 pass 内");
  }"""
c = t.count(old)
print("count", c)
if c == 1:
    t = t.replace(old, new)
    # 给 begin_pass 结尾加诊断
    old2 = """  last_pass_ = pass;
  in_pass_ = true;"""
    new2 = """  last_pass_ = pass;
  in_pass_ = true;
  std::fprintf(stderr, "[DIAG-PASS] begin_pass OK this=%p in_pass_=1 recording_=%d\\n",
               static_cast<const void*>(this), static_cast<int>(recording_));
  std::fflush(stderr);"""
    c2 = t.count(old2)
    print("count2", c2)
    if c2 == 1:
        t = t.replace(old2, new2)
    open(p, "w", encoding="utf-8", newline="\n").write(t)
    print("patched")