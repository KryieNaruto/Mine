# -*- coding: utf-8 -*-
import io,hashlib
for p in [r"E:\workspace\myspace\Mine\MagicBlocks\.probe-tmp\vulkan_pipeline.cpp",
          r"E:\workspace\myspace\Mine\MagicBlocks\src\backend\vulkan\vulkan_pipeline.cpp"]:
    b=io.open(p,"rb").read()
    t=b.decode("utf-8")
    MOJI=set("鈥€锛銆鐨鏄鏈闃鍚鍏涓鎴瀹浣浠璇绔鍒鎵鐞缁鍥鎶绠璁鐢闈绂鍑鍜姣鎬缂鏂鐜傚瓨璁炬ā")
    bad=sum(1 for c in t if c in MOJI)
    print(p.split("\\")[-3:], "bytes",len(b),"lines",t.count("\n")+1,"moji_chars",bad,"sha",hashlib.sha256(b).hexdigest()[:16])
    print("   has_pDependencies:", "rpci.pDependencies" in t)
    print("   push_stage_mask_!=0:", t.count("push_stage_mask_ != 0"))