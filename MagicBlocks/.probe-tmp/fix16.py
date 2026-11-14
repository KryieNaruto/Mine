# -*- coding: utf-8 -*-
import io,subprocess
NEW=r"E:\workspace\myspace\Mine\MagicBlocks\src\backend\vulkan\vulkan_pipeline.cpp"
head=subprocess.run(["git","show","HEAD:MagicBlocks/src/backend/vulkan/vulkan_pipeline.cpp"],
                    cwd=r"E:\workspace\myspace\Mine",capture_output=True).stdout.decode("utf-8")
h=head.replace("\r\n","\n").split("\n")
t=io.open(NEW,"rb").read().decode("utf-8")

cidx=[i for i,l in enumerate(h) if "subpass 依赖" in l][0]
j=cidx
while "VkSubpassDependency dep" not in h[j]: j+=1
comments=h[cidx:j]
good=h[683:713]

sm="  sub.pDepthStencilAttachment = shape_.has_depth ? &depth_ref : nullptr;"
em="  deps[1].dependencyFlags = 0;"
i0=t.index(sm)+len(sm); i1=t.index(em)+len(em)
block="\n"+"\n".join(comments)+"\n"+"\n".join(good)
t=t[:i0]+block+t[i1:]
io.open(NEW,"wb").write(t.encode("utf-8"))
print("OK")