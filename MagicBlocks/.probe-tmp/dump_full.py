# -*- coding: utf-8 -*-
import io
p=r"E:\workspace\myspace\Mine\MagicBlocks\src\backend\vulkan\vulkan_pipeline.cpp"
lines=io.open(p,"rb").read().decode("utf-8").replace("\r\n","\n").split("\n")
MOJI=set("鈥€锛銆鐨鏄鏈闃鍚鍏涓鎴瀹浣浠璇绔鍒鎵鐞缁鍥鎶绠璁鐢闈绂鍑鍜姣鎬缂鏂鐜傚瓨璁炬ā")
out=[]
for i,l in enumerate(lines):
    if any(c in MOJI for c in l):
        out.append("%d\t%s"%(i+1,l))
io.open(r"E:\workspace\myspace\Mine\MagicBlocks\.probe-tmp\bad_full.txt","w",encoding="utf-8").write("\n".join(out))
print("WROTE",len(out))