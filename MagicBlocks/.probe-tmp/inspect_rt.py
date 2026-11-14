import struct, re, sys, io
sys.stdout = io.TextIOWrapper(sys.stdout.buffer, encoding="utf-8", errors="replace")
rw = list(struct.unpack("<%dI" % (1896//4), open(r"E:\workspace\myspace\Mine\MagicBlocks\.probe-tmp\runtime_uiov.bin","rb").read()))
# 在运行时数组里找 "Struct" 标志
s = b"".join(w.to_bytes(4,"little") for w in rw)
print("contains 'StructuredBuffer':", b"StructuredBuffer" in s)
print("contains 'uiOverlayVS':", b"uiOverlayVS" in s)
print("first 16:", " ".join("%08x"%w for w in rw[:16]))
print("runtime[0..8] strings:")
import re as R
for m in R.finditer(rb"[ -~]{4,}", s[:600]):
    print("   ", m.start(), m.group().decode())