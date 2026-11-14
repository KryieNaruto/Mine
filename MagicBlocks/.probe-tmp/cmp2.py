import re, struct, sys, io
sys.stdout = io.TextIOWrapper(sys.stdout.buffer, encoding="utf-8", errors="replace")
gen = r"E:\workspace\myspace\Mine\MagicBlocks\shaders\generated\magicblocks_shaders.h"
txt = open(gen, encoding="utf-8", errors="replace").read()
m = re.search(r"alignas\(4\) inline const std::uint32_t kUiOverlayVS\[\] = \{(.*?)\};", txt, re.S)
hw = [int(w.strip().rstrip("uU"),0) for w in m.group(1).replace("\n"," ").split(",") if w.strip()]
raw = open(r"E:\workspace\myspace\Mine\MagicBlocks\.probe-tmp\runtime_uiov.bin","rb").read()
rw = list(struct.unpack("<%dI" % (len(raw)//4), raw))
print("header", len(hw), "runtime", len(rw), "diffs:", sum(1 for i in range(min(len(hw),len(rw))) if hw[i]!=rw[i]))
print("runtime tail:", " ".join("%08x"%w for w in rw[-6:]))