# -*- coding: utf-8 -*-
import io,re,struct,subprocess,tempfile,os
H=r"E:\workspace\myspace\Mine\MagicBlocks\shaders\generated\magicblocks_shaders.h"
t=io.open(H,"rb").read().decode("utf-8")
def extract(name):
    m=re.search(r'k'+name+r'\[\]\s*=\s*\{(.*?)\};', t, re.S)
    if not m: return None
    body=m.group(1)
    return [int(x,16) if x.lower().startswith("0x") else int(x) for x in re.findall(r'0x[0-9a-fA-F]+|\b\d+\b', body)]
SPIRV_DIS=r"E:\env\VulkanSDK\1.4.357.0\Bin\spirv-val.exe"
os.makedirs(r"E:\workspace\myspace\Mine\MagicBlocks\.probe-tmp\spv", exist_ok=True)
for nm in ["FullscreenVS","FullscreenFS"]:
    w=extract(nm)
    if w is None: print(nm,"NOT FOUND"); continue
    raw=b"".join(struct.pack("<I",x) for x in w)
    p=os.path.join(r"E:\workspace\myspace\Mine\MagicBlocks\.probe-tmp\spv", nm+".spv")
    io.open(p,"wb").write(raw)
    magic = w[0] if w else 0
    r=subprocess.run([SPIRV_DIS,"--target-env","vulkan1.1",p],capture_output=True)
    print(nm, "words",len(w), "bytes",len(raw), "magic",hex(magic), "val_exit",r.returncode)
    err=r.stderr.decode("utf-8","replace").strip().splitlines()
    for e in err[:4]: print("    ",e)