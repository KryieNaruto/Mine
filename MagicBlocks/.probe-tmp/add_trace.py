p = r"E:\workspace\myspace\Mine\MagicBlocks\src\backend\vulkan\vulkan_command.cpp"
t = open(p, encoding="utf-8").read()
old = """  std::fprintf(stderr, "[DIAG-ENTER] begin_pass this=%p in_pass_=%d\\n",
               static_cast<const void*>(this), static_cast<int>(in_pass_));
  std::fflush(stderr);"""
new = """  {
    if (std::FILE* fp = std::fopen("E:\\\\workspace\\\\myspace\\\\Mine\\\\MagicBlocks\\\\.probe-tmp\\\\begin_pass_trace.txt", "a")) {
      std::fprintf(fp, "begin_pass this=%p in_pass_=%d target=%p\\n",
                   static_cast<const void*>(this), static_cast<int>(in_pass_),
                   static_cast<const void*>(pass.target));
      std::fclose(fp);
    }
  }"""
c = t.count(old)
print("count", c)
if c == 1:
    t = t.replace(old, new)
    open(p, "w", encoding="utf-8", newline="\n").write(t)
    print("patched")