# -*- coding: utf-8 -*-
import io
SRC=r"E:\workspace\myspace\Mine\MagicBlocks\src\backend\vulkan\vulkan_pipeline.cpp"
raw=io.open(SRC,"rb").read().decode("utf-8")
lines=raw.split("\n")
# 统一保留 LF（原文件已多为 LF），逐条修复
i=[k for k,l in enumerate(lines) if l.startswith("  // 1) stages")]
print("comment321 at", [k+1 for k in i], [repr(lines[k]) for k in i])
lines[i[0]]="  // 1) stages 为空 → InvalidArgument(Pipeline.RejectsEmptyStages)"
# 323/324 合并
j=[k for k,l in enumerate(lines) if 'Vertex+Fragment,计算管线需要 Compute");' in l]
print("line323 idx", [k+1 for k in j])
k=j[0]
if lines[k+1].strip()=='"Compute)");':
    lines[k]=lines[k].rstrip()+'"');'
    del lines[k+2-1+0]  # 删除下一行
    del lines[k+1]
# 994 提前 if(r)
m=[k for k,l in enumerate(lines) if l.strip().startswith("if (r != VK_SUCCESS) return Status::InitFailed(fmt_err(\"vkCreateRenderPass(")]
print("renderpass if idx", [k+1 for k in m])
# 删除紧跟在其后的重复 if(r)（即 const VkResult r 之前的那个）
for k in m:
    if lines[k+1].strip().startswith("const VkResult r = vkCreateRenderPass"):
        del lines[k]
        break
# 计算管线重复块
blk='        "PipelineDesc: 计算管线阶段没有入口名（entry_point 为空）——"'
c=[k for k,l in enumerate(lines) if l==blk and l.strip()]
print("calc blk idx", [k+1 for k in c])
if len(c)>=2:
    # 删掉后一组两行
    del lines[c[1]+1]
    del lines[c[1]]
# 1244 重复注释
cc='  // 同图形管线：pName 取模块自带入口名，不写死 "main"（见上面那段注释）。'
d=[k for k,l in enumerate(lines) if l==cc]
print("calc comment idx", [k+1 for k in d])
if len(d)>=2:
    del lines[d[1]]
io.open(SRC,"wb").write("\n".join(lines).encode("utf-8"))
print("OK")