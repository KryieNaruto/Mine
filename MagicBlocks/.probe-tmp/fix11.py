# -*- coding: utf-8 -*-
import io
SRC=r"E:\workspace\myspace\Mine\MagicBlocks\src\backend\vulkan\vulkan_pipeline.cpp"
lines=io.open(SRC,"rb").read().decode("utf-8").split("\n")

# 321 注释
lines[320]="  // 1) stages 为空 → InvalidArgument(Pipeline.RejectsEmptyStages)"

# 删除 324（第 324 行是 323 的残留尾巴）
assert lines[323].strip().endswith("Compute)");").replace("x","x"), repr(lines[323])
del lines[323]

# 删除 995(idx 993) 之前的提前 if(r)：即 idx 993 是 if，idx 994 是 const
assert lines[993].lstrip().startswith("if (r != VK_SUCCESS)"), repr(lines[993])
assert lines[994].lstrip().startswith("const VkResult r"), repr(lines[994])
del lines[993]

# 计算管线：idx 1246..1248 是第二组重复(0-based 1246,1247)，删除
assert "计算管线阶段没有入口名" in lines[1246], repr(lines[1246])
assert "计算管线阶段没有入口名" in lines[1247], repr(lines[1247])
del lines[1247]
del lines[1246]

# 删除 idx 1243 的重复注释（0-based）
assert "同图形管线" in lines[1243], repr(lines[1243])
del lines[1243]

io.open(SRC,"wb").write("\n".join(lines).encode("utf-8"))
print("OK")