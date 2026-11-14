import io
SRC=r"E:\workspace\myspace\Mine\MagicBlocks\src\backend\vulkan\vulkan_pipeline.cpp"
lines=io.open(SRC,"rb").read().decode("utf-8").split("\n")
bad=set(int(x) for x in io.open(r"E:\workspace\myspace\Mine\MagicBlocks\.probe-tmp\bad_lines.txt",encoding="utf-8").read().split())
out=[]
prev=0
for n in sorted(bad):
    out.append("%d\t%s" % (n, lines[n-1]))
io.open(r"E:\workspace\myspace\Mine\MagicBlocks\.probe-tmp\bad_dump.txt","w",encoding="utf-8").write("\n".join(out))
print("OK", len(out))