# -*- coding: utf-8 -*-
import io

P = r"E:\workspace\myspace\Mine\MagicBlocks\src\backend\vulkan\vulkan_pipeline.cpp"
lines = io.open(P, "rb").read().decode("utf-8").replace("\r\n", "\n").split("\n")

# 321: 注释残留乱码
lines[320] = "  // 1) stages 为空 → InvalidArgument(Pipeline.RejectsEmptyStages)"

# 324: 多余的字符串尾部残片
assert lines[323].strip() == '"Compute)");', repr(lines[323])
del lines[323]

io.open(P, "wb").write("\n".join(lines).encode("utf-8"))
print("OK lines", len(lines))
