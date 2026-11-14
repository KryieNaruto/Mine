# -*- coding: utf-8 -*-
import io
NEW=r"E:\workspace\myspace\Mine\MagicBlocks\src\backend\vulkan\vulkan_pipeline.cpp"
t=io.open(NEW,"rb").read().decode("utf-8")

def rep(old,new,cnt=1):
    global t
    assert t.count(old)>=1, "NOT FOUND: "+old[:60]
    t=t.replace(old,new,cnt)

# 1) rpci: 补 pDependencies，删重复 if(r)
rep('  rpci.dependencyCount = 2;\n'
    '  if (r != VK_SUCCESS) return Status::InitFailed(fmt_err("vkCreateRenderPass(管线)", r));\n'
    '  if (r != VK_SUCCESS) return Status::InitFailed(fmt_err("vkCreateRenderPass(管线)", r));',
    '  rpci.dependencyCount = 2;\n'
    '  rpci.pDependencies = deps;\n'
    '  const VkResult r = vkCreateRenderPass(ctx_.device, &rpci, nullptr, &vk_render_pass_);\n'
    '  if (r != VK_SUCCESS) return Status::InitFailed(fmt_err("vkCreateRenderPass(管线)", r));')

# 2) 重复的分节注释
rep('// ---------------------------------------------------------------- 计算管线\n'
    '\n'
    '// ---------------------------------------------------------------- 计算管线\n',
    '// ---------------------------------------------------------------- 计算管线\n')

# 3) 计算管线：删重复 pcr.size 注释
rep('  pcr.size = push_constant_bytes_;\n'
    '  // 计算管线同样能声明采样纹理槽（判据同图形管线：descriptor_slots_ 非空）。\n'
    '  Status ds = Status::Ok_();',
    '  pcr.size = push_constant_bytes_;\n'
    '  Status ds = Status::Ok_();')

# 4) 计算管线入口名检查：重建完整块
rep('  // 同图形管线：pName 取模块自带入口名，不写死 "main"（见上面那段注释）。\n'
    '  cpci.stage.module = mod;\n'
    '  // 同图形管线：pName 取模块自带入口名，不写死 "main"（见上面那段注释）。\n'
    '  if (desc_.stages.empty() || desc_.stages[0].entry_point == nullptr ||\n'
    '        "用 make_shader_module(symbol) 从反射表取，不要手写");\n'
    '        "PipelineDesc: 计算管线阶段没有入口名（entry_point 为空）——"\n'
    '  cpci.stage.pName = desc_.stages[0].entry_point;',
    '  // 同图形管线：pName 取模块自带入口名，不写死 "main"（见上面那段注释）。\n'
    '  cpci.stage.module = mod;\n'
    '  if (desc_.stages.empty() || desc_.stages[0].entry_point == nullptr ||\n'
    '      desc_.stages[0].entry_point[0] == \'\\0\') {\n'
    '    return Status::Invalid(\n'
    '        "PipelineDesc: 计算管线阶段没有入口名（entry_point 为空）——"\n'
    '        "用 make_shader_module(symbol) 从反射表取，不要手写");\n'
    '  }\n'
    '  cpci.stage.pName = desc_.stages[0].entry_point;')

io.open(NEW,"wb").write(t.encode("utf-8"))
print("OK")