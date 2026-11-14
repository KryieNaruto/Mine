import re, sys, io
sys.stdout = io.TextIOWrapper(sys.stdout.buffer, encoding="utf-8", errors="replace")
gen = r"E:\workspace\myspace\Mine\MagicBlocks\shaders\generated\magicblocks_shaders.h"
txt = open(gen, encoding="utf-8", errors="replace").read()
m = re.search(r"alignas\(4\) inline const std::uint32_t kUiOverlayVS\[\] = \{(.*?)\};", txt, re.S)
hw = [int(w.strip().rstrip("uU"),0) for w in m.group(1).replace("\n"," ").split(",") if w.strip()]
rw = list(__import__("struct").unpack("<%dI" % (1896//4), open(r"E:\workspace\myspace\Mine\MagicBlocks\.probe-tmp\runtime_uiov.bin","rb").read()))
print("header words:", len(hw), " runtime words:", len(rw))
diffs = [(i, hw[i], rw[i]) for i in range(min(len(hw), len(rw))) if hw[i] != rw[i]]
print("diff count:", len(diffs))
for i,h,r in diffs[:20]:
    print("  idx %d: header=%08x runtime=%08x" % (i,h,r))
print("header tail:", " ".join("%08x"%w for w in hw[-10:]))
print("runtime tail:", " ".join("%08x"%w for w in rw[-10:]))