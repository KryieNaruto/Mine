# -*- coding: utf-8 -*-
import io
SRC=r"E:\workspace\myspace\Mine\MagicBlocks\src\backend\vulkan\vulkan_pipeline.cpp"
lines=io.open(SRC,"rb").read().decode("utf-8").split("\n")
lines[826]="  // 这样 `descriptor_slots_.empty()` 就等价于\"本管线不声明任何描述符\"；set layout /"
lines[827]="  // pool / write_sampled_texture / descriptor_slot / 命令层的 descriptor_slot_kind"
lines[828]="  // 全部读同一份，不会出现两把尺子对不上。"
del lines[828]   # 原行829 已被合并
io.open(SRC,"wb").write("\n".join(lines).encode("utf-8"))
print("OK")