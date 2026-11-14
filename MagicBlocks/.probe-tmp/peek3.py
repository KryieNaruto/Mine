# -*- coding: utf-8 -*-
import io
SRC=r"E:\workspace\myspace\Mine\MagicBlocks\src\backend\vulkan\vulkan_pipeline.cpp"
lines=io.open(SRC,"rb").read().decode("utf-8").split("\n")
print("--- 321 raw repr ---"); print(repr(lines[320]))
print("--- 990-996 raw ---")
for n in range(988,997): print(n, repr(lines[n-1]))
print("--- 1244-1250 raw ---")
for n in range(1244,1251): print(n, repr(lines[n-1]))