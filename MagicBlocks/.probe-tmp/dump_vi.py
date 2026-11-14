import re,io,sys
p=r'shaders\generated\magicblocks_shader_reflection.h'
t=io.open(p,encoding='utf-8',errors='replace').read()
i=t.find('kVertexInputSpecs')
print(t[i:i+3000])
