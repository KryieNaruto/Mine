# -*- coding: utf-8 -*-
import io
NEW=r"E:\workspace\myspace\Mine\MagicBlocks\src\backend\vulkan\vulkan_pipeline.cpp"
HEADF=r"E:\workspace\myspace\Mine\MagicBlocks\.probe-tmp\vp_head.cpp"
t=io.open(NEW,"rb").read().decode("utf-8")
head=io.open(HEADF,"rb").read().decode("utf-8-sig")

h=head.split("\n")
cm=[i for i,l in enumerate(h) if "subpass 依赖" in l]
cidx=cm[0]
j=cidx
while "VkSubpassDependency dep" not in h[j]:
    j+=1
comments=h[cidx:j]
good=h[683:713]

start_marker="  sub.pDepthStencilAttachment = shape_.has_depth ? &depth_ref : nullptr;"
end_marker="  deps[1].dependencyFlags = 0;"
i0=t.index(start_marker)+len(start_marker)
i1=t.index(end_marker)+len(end_marker)
block="\n"+"\n".join(comments)+"\n"+"\n".join(good)
t=t[:i0]+block+t[i1:]
io.open(NEW,"wb").write(t.encode("utf-8"))
print("BLOCK_DONE comments=",len(comments),"code=",len(good))