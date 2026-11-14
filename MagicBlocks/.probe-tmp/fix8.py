# -*- coding: utf-8 -*-
import io
SRC=r"E:\workspace\myspace\Mine\MagicBlocks\src\backend\vulkan\vulkan_pipeline.cpp"
raw=io.open(SRC,"rb").read().decode("utf-8")
had_crlf = raw.count("\r\n")
lines=raw.replace("\r\n","\n").replace("\r","\n").split("\n")
# 先统一为 LF 处理，最后按原来多数行尾还原
print("CRLF_before",had_crlf,"total_lines",len(lines))

# 修复 321（注释乱码已被 FIX 覆盖但行尾丢了）—— 干脆整行重写
lines[320]='  // 1) stages 为空 → InvalidArgument(Pipeline.RejectsEmptyStages)'

# 修复 994：这是"提前的 if(r)"+ 995 的真语句；删除 994，保留 995/996 顺序正确
assert 'if (r != VK_SUCCESS)' in lines[993] and 'const VkResult r' in lines[994]
del lines[993]

# 修复 1246-1249：保留一组，删掉重复
assert 'desc_.stages[0].entry_point' in lines[1244]
del lines[1247]   # 原 1248
del lines[1246]   # 原 1247 —— 删除顺序：先删后面的，再删前面的
io.open(SRC,"wb").write("\n".join(lines).encode("utf-8"))
print("OK")