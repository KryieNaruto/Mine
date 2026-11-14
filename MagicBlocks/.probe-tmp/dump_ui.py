import re, subprocess, sys, os
gen = r"E:\workspace\myspace\Mine\MagicBlocks\shaders\generated\magicblocks_shaders.h"
txt = open(gen, encoding="utf-8", errors="replace").read()
# 找 uiOverlay 顶点入口所在的数组
blocks = re.findall(r"const\s+uint32_t\s+(\w*[Uu]iOverlay\w*)\s*\[\]\s*=\s*\{(.*?)\};", txt, re.S)
print("arrays found:", [b[0] for b in blocks])
outdir = r"E:\workspace\myspace\Mine\MagicBlocks\.probe-tmp\spv"
os.makedirs(outdir, exist_ok=True)
for name, body in blocks:
    words = [w.strip() for w in body.replace("\n"," ").split(",") if w.strip()]
    data = b"".join(int(w,0).to_bytes(4,"little") for w in words)
    p = os.path.join(outdir, name + ".spv")
    open(p,"wb").write(data)
    print(name, len(words), "words ->", p)
    r = subprocess.run([r"E:\env\VulkanSDK\1.4.357.0\Bin\spirv-dis.exe", p], capture_output=True, text=True)
    lines = r.stdout.splitlines()
    for i,l in enumerate(lines):
        if "NonWritable" in l or "uiOverlayVSkInstances" in l:
            print("   ", l.strip())