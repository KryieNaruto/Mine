# -*- coding: utf-8 -*-
import io
p=r"E:\workspace\myspace\Mine\MagicBlocks\src\backend\vulkan\vulkan_pipeline.cpp"
t=io.open(p,"rb").read().decode("utf-8")
MOJI=set("鈥€锛銆鐨鏄鏈闃鍚鍏涓鎴瀹浣浠璇绔鍒鎵鐞缁鍥鎶绠璁鐢闈绂鍑鍜姣鎬缂鏂鐜傚瓨璁炬ā")
print("moji_chars",sum(1 for c in t if c in MOJI))
print("has_PROBE","WATCHER_PROBE" in t)
print("has_pDependencies","rpci.pDependencies" in t)
print("mask_count",t.count("push_stage_mask_ != 0"))
print("calc_dup",t.count("计算管线阶段没有入口名"))