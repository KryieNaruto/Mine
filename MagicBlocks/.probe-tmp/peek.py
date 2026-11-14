import io, sys
SRC=r"E:\workspace\myspace\Mine\MagicBlocks\src\backend\vulkan\vulkan_pipeline.cpp"
lines=io.open(SRC,"rb").read().decode("utf-8").split("\n")
for n in [806,807,808,815,816,817,818,819,820,821,822,869,870,871,872]:
    print("%d|%s" % (n, lines[n-1]))