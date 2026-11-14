# -*- coding: utf-8 -*-
import io,re,os,subprocess
H=r"E:\workspace\myspace\Mine\MagicBlocks\shaders\generated\magicblocks_shaders.h"
t=io.open(H,"rb").read().decode("utf-8")
# 找出所有 k*[VS/FS]Size 与数组
syms=re.findall(r'k(\w+?)(?:VS|FS)[A-Za-z]*Size\s*=\s*(\d+)', t)
print("size_syms", len(syms))
for name,sz in syms[:40]: print(" ", name, sz)