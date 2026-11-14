# -*- coding: utf-8 -*-
import io
SRC=r"E:\workspace\myspace\Mine\MagicBlocks\src\backend\vulkan\vulkan_pipeline.cpp"
t=io.open(SRC,"rb").read().decode("utf-8")

# 1) 321 注释乱码整行重写
old1="  // 1) stages \u7edb?\u2192?InvalidArgument(Pipeline.RejectsEmptyStages)"
assert old1 in t, "321 not found"
t=t.replace(old1,"  // 1) stages 为空 → InvalidArgument(Pipeline.RejectsEmptyStages)")

# 2) 323/324 合并成一行
old2=('    return Status::Invalid("PipelineDesc: stages 为空(图形管线需要 Vertex+Fragment,计算管线需要 Compute)");\r\n'
      '                           "Compute)");')
assert old2 in t, "323/324 not found"
t=t.replace(old2,'    return Status::Invalid("PipelineDesc: stages 为空(图形管线需要 Vertex+Fragment,计算管线需要 Compute)");')

# 3) 994 提前的 if(r)
old3=('  if (r != VK_SUCCESS) return Status::InitFailed(fmt_err("vkCreateRenderPass(管线)", r));\r\n'
      '  const VkResult r = vkCreateRenderPass(ctx_.device, &rpci, nullptr, &vk_render_pass_);')
assert old3 in t, "994 not found"
t=t.replace(old3,"  const VkResult r = vkCreateRenderPass(ctx_.device, &rpci, nullptr, &vk_render_pass_);")

# 4) 计算管线的重复四行 -> 一组
dup=('        "PipelineDesc: 计算管线阶段没有入口名（entry_point 为空）——"\r\n'
     '        "用 make_shader_module(symbol) 从反射表取，不要手写");\r\n'
     '        "PipelineDesc: 计算管线阶段没有入口名（entry_point 为空）——"\r\n'
     '        "用 make_shader_module(symbol) 从反射表取，不要手写");\r\n')
one=('        "PipelineDesc: 计算管线阶段没有入口名（entry_point 为空）——"\r\n'
     '        "用 make_shader_module(symbol) 从反射表取，不要手写");\r\n')
assert dup in t, "dup calc not found"
t=t.replace(dup,one)

# 5) 1242/1244 重复注释
dup2=('  // 同图形管线：pName 取模块自带入口名，不写死 "main"（见上面那段注释）。\r\n'
      '  cpci.stage.module = mod;\r\n'
      '  // 同图形管线：pName 取模块自带入口名，不写死 "main"（见上面那段注释）。\r\n')
assert dup2 in t, "dup2 not found"
t=t.replace(dup2,'  // 同图形管线：pName 取模块自带入口名，不写死 "main"（见上面那段注释）。\r\n'
                 '  cpci.stage.module = mod;\r\n')

io.open(SRC,"wb").write(t.encode("utf-8"))
print("OK")