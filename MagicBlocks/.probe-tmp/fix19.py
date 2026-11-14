# -*- coding: utf-8 -*-
import io
NEW=r"E:\workspace\myspace\Mine\MagicBlocks\src\backend\vulkan\vulkan_pipeline.cpp"
t=io.open(NEW,"rb").read().decode("utf-8").replace("\r\n","\n").replace("\r","\n")

# 1) 括号内乱码 "绠＄嚎" -> "管线"（字符串字面量，共2处相关）
n1=t.count("绠＄嚎")
t=t.replace("绠＄嚎","管线")
print("fixed_绠＄嚎",n1)

# 2) 重复的分节注释
dup="// ---------------------------------------------------------------- 计算管线\n\n// ---------------------------------------------------------------- 计算管线\n"
assert dup in t
t=t.replace(dup,"// ---------------------------------------------------------------- 计算管线\n",1)

# 3) 计算管线 pcr.size 后的重复注释
dup2="  pcr.size = push_constant_bytes_;\n  // 计算管线同样能声明采样纹理槽（判据同图形管线：descriptor_slots_ 非空）。\n  Status ds = Status::Ok_();"
assert dup2 in t
t=t.replace(dup2,"  pcr.size = push_constant_bytes_;\n  Status ds = Status::Ok_();",1)

io.open(NEW,"wb").write(t.encode("utf-8"))
print("OK")