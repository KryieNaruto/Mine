# -*- coding: utf-8 -*-
import io
NEW=r"E:\workspace\myspace\Mine\MagicBlocks\src\backend\vulkan\vulkan_pipeline.cpp"
t=io.open(NEW,"rb").read().decode("utf-8").replace("\r\n","\n").replace("\r","\n")
i=t.index("rpci.dependencyCount")
print(repr(t[i-40:i+320]))