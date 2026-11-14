import re, hashlib, struct
p = r"E:\workspace\myspace\Mine\MagicBlocks\shaders\generated\magicblocks_shaders.h"
src = open(p, encoding="utf-8").read()
for name in ("kL3SceneVS", "kL3SceneTexturedVS"):
    m = re.search(name + r"\[\]\s*=\s*\{(.*?)\};", src, re.S)
    words = [int(x, 16) if x.lower().startswith("0x") else int(x)
             for x in re.findall(r"0x[0-9a-fA-F]+|\b\d+\b", m.group(1))]
    data = b"".join(struct.pack("<I", w) for w in words)
    print(name, "words=", len(words), "sha256=", hashlib.sha256(data).hexdigest().upper())
