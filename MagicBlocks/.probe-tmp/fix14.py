# -*- coding: utf-8 -*-
import io,re
NEW=r"E:\workspace\myspace\Mine\MagicBlocks\src\backend\vulkan\vulkan_pipeline.cpp"
t=io.open(NEW,"rb").read().decode("utf-8")

# --- 1) create_render_pass 的 subpass 依赖整段重建 ---
head=io.open(r"E:\workspace\myspace\Mine\MagicBlocks\.probe-tmp\vp_head.cpp",encoding="utf-8").read()
h=head.split("\n")
# HEAD 936..945 是 subpass 依赖注释块（"// subpass 依赖" 起）
s=[i for i,l in enumerate(h) if "subpass 依赖" in l][0]
comment_exit=h[s]  # "// subpass 依赖：**不能省**。"
# 组装正确原文（来自 HEAD 684..713，行尾统一 LF）
good_lines=h[683:713]

start_marker="  sub.pDepthStencilAttachment = shape_.has_depth ? &depth_ref : nullptr;"
end_marker="  deps[1].dependencyFlags = 0;"
i0=t.index(start_marker)+len(start_marker)
i1=t.index(end_marker)+len(end_marker)
# 保留原注释块？乱码已删。用 HEAD 的注释 + 代码重建
# HEAD 里 subpass 依赖注释在 dep{} 之前，取之
cm=[i for i,l in enumerate(h) if l.strip().startswith("// subpass 依赖")]
if not cm:
    cm=[i for i,l in enumerate(h) if "不能省" in l]
cidx=cm[0]
# 向后取到 dep{} 之前
j=cidx
while "VkSubpassDependency dep" not in h[j]:
    j+=1
comments=h[cidx:j]

block = "\n" + "\n".join(comments) + "\n" + "\n".join(good_lines)
t = t[:i0] + block + t[i1:]
io.open(NEW,"wb").write(t.encode("utf-8"))
print("BLOCK_DONE")