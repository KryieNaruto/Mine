# -*- coding: utf-8 -*-
import io
NEW=r"E:\workspace\myspace\Mine\MagicBlocks\src\backend\vulkan\vulkan_pipeline.cpp"
t=io.open(NEW,"rb").read().decode("utf-8").replace("\r\n","\n").replace("\r","\n")
lines=t.split("\n")
MOJI=set("鈥€锛銆鐨鏄鏈闃鍚鍏涓鎴瀹浣浠璇绔鍒鎵鐞缁鍥鎶绠璁鐢闈绂鍑鍜姣鎬缂鏂鐜傚瓨璁炬ā锛绠＄嚎璁＄畻鍚屽浘褰㈢")
for i,l in enumerate(lines):
    if any(c in MOJI for c in l): print("%d|%s"%(i+1,l))