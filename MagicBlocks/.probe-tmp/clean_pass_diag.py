import sys, io
sys.stdout = io.TextIOWrapper(sys.stdout.buffer, encoding="utf-8", errors="replace")
p = r"E:\workspace\myspace\Mine\MagicBlocks\src\backend\vulkan\vulkan_command.cpp"
t = open(p, encoding="utf-8").read()
# 1) begin_pass 入口 trace
old1 = """  {
    if (std::FILE* fp = std::fopen("E:\\\\workspace\\\\myspace\\\\Mine\\\\MagicBlocks\\\\.probe-tmp\\\\begin_pass_trace.txt", "a")) {
      std::fprintf(fp, "begin_pass this=%p in_pass_=%d target=%p\\n",
                   static_cast<const void*>(this), static_cast<int>(in_pass_),
                   static_cast<const void*>(pass.target));
      std::fclose(fp);
    }
  }
"""
print("trace block:", t.count(old1))
t = t.replace(old1, "")
# 2) begin_pass 结尾
old2 = """  in_pass_ = true;
  std::fprintf(stderr, "[DIAG-PASS] begin_pass OK this=%p in_pass_=1\\n",
               static_cast<const void*>(this));
  std::fflush(stderr);"""
print("tail block:", t.count(old2))
t = t.replace(old2, "  in_pass_ = true;")
# 3) sampled binding 的检查
old3 = """  if (!in_pass_) {
    std::fprintf(stderr, "[DIAG-PASS] %s: in_pass_=0 recording_=%d this=%p\\n", what,
                 static_cast<int>(recording_), static_cast<const void*>(this));
    std::fflush(stderr);
    return Status::Invalid(std::string("ICommandList::") + what + ": 不在 pass 内");
  }"""
print("check block:", t.count(old3))
t = t.replace(old3, """  if (!in_pass_) return Status::Invalid(std::string("ICommandList::") + what + ": 不在 pass 内");""")
open(p, "w", encoding="utf-8", newline="\n").write(t)
print("remaining DIAG:", t.count("DIAG"), "fopen trace:", t.count("begin_pass_trace"))