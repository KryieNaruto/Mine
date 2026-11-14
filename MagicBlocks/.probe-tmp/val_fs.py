import re, subprocess
gen = r"E:\workspace\myspace\Mine\MagicBlocks\shaders\generated\magicblocks_shaders.h"
txt = open(gen, encoding="utf-8", errors="replace").read()
for sym in ("kFullscreenVS","kFullscreenFS"):
    m = re.search(r"alignas\(4\) inline const std::uint32_t %s\[\] = \{(.*?)\};" % sym, txt, re.S)
    words = [w.strip().rstrip("uU") for w in m.group(1).replace("\n"," ").split(",") if w.strip()]
    data = b"".join(int(w,0).to_bytes(4,"little") for w in words)
    p = r"E:\workspace\myspace\Mine\MagicBlocks\.probe-tmp\%s.spv" % sym
    open(p,"wb").write(data)
    r = subprocess.run([r"E:\env\VulkanSDK\1.4.357.0\Bin\spirv-val.exe", p,
                        "--relax-block-layout","--target-env","vulkan1.1"], capture_output=True, text=True)
    print(sym, len(words)*4, "bytes rc=", r.returncode)
    if r.stdout.strip(): print("  OUT:", r.stdout.strip()[:400])
    if r.stderr.strip(): print("  ERR:", r.stderr.strip()[:400])
    r2 = subprocess.run([r"E:\env\VulkanSDK\1.4.357.0\Bin\spirv-dis.exe","--no-color",p],capture_output=True,text=True)
    opnames = [l.split()[0] for l in r2.stdout.splitlines() if l.startswith("Op")]
    print("  ops:", opnames[:12], "... total", len(opnames))
    print("  has OpFunctionEnd:", "OpFunctionEnd" in r2.stdout)