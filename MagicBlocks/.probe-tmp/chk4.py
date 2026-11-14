# -*- coding: utf-8 -*-
import io,hashlib,os,time
p=r"E:\workspace\myspace\Mine\MagicBlocks\src\backend\vulkan\vulkan_pipeline.cpp"
b=io.open(p,"rb").read(); t=b.decode("utf-8")
print("bytes",len(b),"sha",hashlib.sha256(b).hexdigest()[:16])
print("mtime",time.strftime("%H:%M:%S",time.localtime(os.path.getmtime(p))))
MOJI=set("鈥€锛銆鐨鏄鏈闃鍚鍏涓鎴瀹浣浠璇绔鍒鎵鐞缁鍥鎶绠璁鐢闈绂鍑鍜姣鎬缂鏂鐜傚瓨璁炬ā")
def find_moji():
    for i,l in enumerate(t.split("\n")):
        if any(c in MOJI for c in l): yield i+1,l
rows=list(find_moji())
print("BAD_COUNT",len(rows))
io.open(r"E:\workspace\myspace\Mine\MagicBlocks\.probe-tmp\bad2.txt","w",encoding="utf-8").write("\n".join("%d\t%s"%(n,l) for n,l in rows))
for n,l in rows[:6]: print(n,"|",l)