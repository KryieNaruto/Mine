# -*- coding: utf-8 -*-
import io
p=r"E:\workspace\myspace\Mine\MagicBlocks\src\backend\vulkan\vulkan_pipeline.cpp"
t=io.open(p,"rb").read().decode("utf-8")
MOJI=set("鈥€锛銆鐨鏄鏈闃鍚鍏涓鎴瀹浣浠璇绔鍒鎵鐞缁鍥鎶绠璁鐢闈绂鍑鍜姣鎬缂鏂鐜傚瓨璁炬ā")
lines=t.replace("\r\n","\n").split("\n")
rows=[(i+1,l) for i,l in enumerate(lines) if any(c in MOJI for c in l)]
print("BAD",len(rows))
io.open(r"E:\workspace\myspace\Mine\MagicBlocks\.probe-tmp\bad3.txt","w",encoding="utf-8").write("\n".join("%d\t%s"%(n,l) for n,l in rows))
for n,l in rows[:5]: print(n,"|",l)