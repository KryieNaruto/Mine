import re, sys, io, subprocess
sys.stdout = io.TextIOWrapper(sys.stdout.buffer, encoding="utf-8", errors="replace")
gen = r"E:\workspace\myspace\Mine\MagicBlocks\shaders\generated\magicblocks_shaders.h"
txt = open(gen, encoding="utf-8", errors="replace").read()
# 打印完整反汇编，看有没有非法指令
m = re.search(r"alignas\(4\) inline const std::uint32_t kUiOverlayVS\[\] = \{(.*?)\};", txt, re.S)
words = [int(w.strip().rstrip("uU"),0) for w in m.group(1).replace("\n"," ").split(",") if w.strip()]
data = b"".join(w.to_bytes(4,"little") for w in words)
p = r"E:\workspace\myspace\Mine\MagicBlocks\.probe-tmp\uiov3.spv"
open(p,"wb").write(data)
r = subprocess.run([r"E:\env\VulkanSDK\1.4.357.0\Bin\spirv-dis.exe", p], capture_output=True, text=True)
lines = r.stdout.splitlines()
print("disassembly lines:", len(lines))
print("=== tail 25 lines ===")
for l in lines[-25:]: print(l)