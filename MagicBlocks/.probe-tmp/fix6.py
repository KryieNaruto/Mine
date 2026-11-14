# -*- coding: utf-8 -*-
import io
SRC=r"E:\workspace\myspace\Mine\MagicBlocks\src\backend\vulkan\vulkan_pipeline.cpp"
lines=io.open(SRC,"rb").read().decode("utf-8").split("\n")
lines[827]="  // 全部读同一份，不会出现两把尺子对不上。"
lines.insert(828,"  // pool / write_sampled_texture / descriptor_slot / 命令层的 descriptor_slot_kind")
io.open(SRC,"wb").write("\n".join(lines).encode("utf-8"))
print("OK")