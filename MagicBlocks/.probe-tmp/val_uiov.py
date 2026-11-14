import re, subprocess, sys, io
sys.stdout = io.TextIOWrapper(sys.stdout.buffer, encoding="utf-8", errors="replace")
gen = r"E:\workspace\myspace\Mine\MagicBlocks\shaders\generated\magicblocks_shaders.h"
txt = open(gen, encoding="utf-8", errors="replace").read()
m = re.search(r"alignas\(4\) inline const std::uint32_t kUiOverlayVS\[\] = \{(.*?)\};", txt, re.S)
words = [int(w.strip().rstrip("uU"),0) for w in m.group(1).replace("\n"," ").split(",") if w.strip()]
data = b"".join(w.to_bytes(4,"little") for w in words)
p = r"E:\workspace\myspace\Mine\MagicBlocks\.probe-tmp\uiov2.spv"
open(p,"wb").write(data)
for args in ([  "--relax-block-layout","--target-env","vulkan1.1"],
             ["--target-env","vulkan1.3"],
             []):
    r = subprocess.run([r"E:\env\VulkanSDK\1.4.357.0\Bin\spirv-val.exe", p] + args,
                       capture_output=True, text=True)
    print("args", args or "(none)", "rc=", r.returncode)
    if r.stdout.strip(): print("  OUT:", r.stdout.strip()[:300])
    if r.stderr.strip(): print("  ERR:", r.stderr.strip()[:300])