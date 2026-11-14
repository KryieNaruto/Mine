# -*- coding: utf-8 -*-
import io
SRC=r"E:\workspace\myspace\Mine\MagicBlocks\src\backend\vulkan\vulkan_pipeline.cpp"
lines=io.open(SRC,"rb").read().decode("utf-8").split("\n")
before=len(lines)

lines[320]="  // 1) stages 为空 → InvalidArgument(Pipeline.RejectsEmptyStages)"
del lines[323]      # 323 的残留尾巴
del lines[993]      # 提前的 if (r ...)
del lines[1247]     # 计算管线重复第二组
del lines[1246]
del lines[1243]     # 重复注释

io.open(SRC,"wb").write("\n".join(lines).encode("utf-8"))
print("OK", before, "->", len(lines))