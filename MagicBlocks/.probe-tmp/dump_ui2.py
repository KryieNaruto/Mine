import re, subprocess, os
gen = r"E:\workspace\myspace\Mine\MagicBlocks\shaders\generated\magicblocks_shaders.h"
txt = open(gen, encoding="utf-8", errors="replace").read()
m = re.search(r"alignas\(4\) inline const std::uint32_t kUiOverlayVS\[\] = \{(.*?)\};", txt, re.S)
print("found:", bool(m))
body = m.group(1)
words = [w.strip().rstrip("uU") for w in body.replace("\n"," ").split(",") if w.strip()]
print("words:", len(words))
data = b"".join(int(w,0).to_bytes(4,"little") for w in words)
p = r"E:\workspace\myspace\Mine\MagicBlocks\.probe-tmp\uiov.spv"
open(p,"wb").write(data)
r = subprocess.run([r"E:\env\VulkanSDK\1.4.357.0\Bin\spirv-dis.exe", p], capture_output=True, text=True)
for l in r.stdout.splitlines():
    if any(k in l for k in ("NonWritable","uiOverlayVSkInstances","DescriptorSet","Binding","Decorate","MemberDecorate")):
        print(l.rstrip())