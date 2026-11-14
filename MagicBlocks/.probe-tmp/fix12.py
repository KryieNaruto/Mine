# -*- coding: utf-8 -*-
import io
SRC=r"E:\workspace\myspace\Mine\MagicBlocks\src\backend\vulkan\vulkan_pipeline.cpp"
lines=io.open(SRC,"rb").read().decode("utf-8").split("\n")

lines[320]="  // 1) stages 为空 → InvalidArgument(Pipeline.RejectsEmptyStages)"

tail='Compute)");'
assert tail in lines[323], repr(lines[323])
del lines[323]

assert lines[993].lstrip().startswith("if (r != VK_SUCCESS)"), repr(lines[993])
assert lines[994].lstrip().startswith("const VkResult r"), repr(lines[994])
del lines[993]

assert "计算管线阶段没有入口名" in lines[1246], repr(lines[1246])
assert "计算管线阶段没有入口名" in lines[1247], repr(lines[1247])
del lines[1247]
del lines[1246]

assert "同图形管线" in lines[1243], repr(lines[1243])
del lines[1243]

io.open(SRC,"wb").write("\n".join(lines).encode("utf-8"))
print("OK lines=",len(lines))