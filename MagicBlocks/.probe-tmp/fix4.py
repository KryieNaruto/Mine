# -*- coding: utf-8 -*-
import io
SRC=r"E:\workspace\myspace\Mine\MagicBlocks\src\backend\vulkan\vulkan_pipeline.cpp"
lines=io.open(SRC,"rb").read().decode("utf-8").split("\n")
# 删除行 823(重复)、829(重复)、832(重复) —— 从后往前删
for n in [832,829,823]:
    del lines[n-1]
io.open(SRC,"wb").write("\n".join(lines).encode("utf-8"))
print("OK")