# -*- coding: utf-8 -*-
import io,re
H=r"E:\workspace\myspace\Mine\MagicBlocks\shaders\generated\magicblocks_shaders.h"
t=io.open(H,"rb").read().decode("utf-8")
for nm in ["kFullscreenVS","kFullscreenFS"]:
    m=re.search(r'alignas\(4\) inline const std::uint32_t '+nm+r'\[\]\s*=\s*\{(.*?)\};', t, re.S)
    body=m.group(1)
    words=[x for x in re.findall(r'0x[0-9a-fA-F]+|\b\d+\b', body)]
    print(nm,"count_words",len(words))
m=re.search(r'inline constexpr std::size_t kFullscreenVSSize\s*=\s*([^;]+);', t)
print("VSSize =",m.group(1))
m=re.search(r'inline constexpr std::size_t kFullscreenFSSize\s*=\s*([^;]+);', t)
print("FSSize =",m.group(1))