# -*- coding: utf-8 -*-
import io

P = r"E:\workspace\myspace\Mine\MagicBlocks\src\backend\vulkan\vulkan_ui_overlay.cpp"
lines = io.open(P, "rb").read().decode("utf-8").replace("\r\n", "\n").split("\n")

lines[35] = "// <windows.h> 的 min/max 宏会把 std::min/std::max 拆坏(C2589)。"
lines[404] = "    capacity_ = max_instances;  // 上限就是调用方给的值，不再扩容"
lines[646] = "  // 1) 实例数据 -> 持久映射的实例缓冲(不 map/unmap，直接 memcpy)"

io.open(P, "wb").write("\n".join(lines).encode("utf-8"))
print("OK")
