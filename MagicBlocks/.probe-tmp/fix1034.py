import io
SRC=r"E:\workspace\myspace\Mine\MagicBlocks\src\backend\vulkan\vulkan_pipeline.cpp"
lines=io.open(SRC,"rb").read().decode("utf-8").split("\n")
lines[1033]='          "PipelineDesc: 有 shader 阶段没有入口名（entry_point 为空）——"'
lines[1034]='          "用 make_shader_module(symbol) 从反射表取，不要手写");'
io.open(SRC,"wb").write("\n".join(lines).encode("utf-8"))
print("done")
