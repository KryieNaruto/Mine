import sys, io
sys.stdout = io.TextIOWrapper(sys.stdout.buffer, encoding="utf-8", errors="replace")
for p in (r"E:\workspace\myspace\Mine\MagicBlocks\src\backend\vulkan\vulkan_pipeline.cpp",
          r"E:\workspace\myspace\Mine\MagicBlocks\src\backend\vulkan\vulkan_draw.cpp",
          r"E:\workspace\myspace\Mine\MagicBlocks\src\backend\vulkan\vulkan_ui_overlay.cpp"):
    t = open(p, encoding="utf-8").read()
    print(p.split("\\")[-1], "DIAG:", t.count("DIAG"), "fflush:", t.count("std::fflush(stderr)"),
          "replacement:", t.count("\ufffd"))
    # 检查 vkCreateShaderModule 调用点是否完整
    for i,l in enumerate(t.splitlines(),1):
        if "vkCreateShaderModule" in l and "//" not in l[:l.find("vkCreateShaderModule")]:
            print("   ", i, l.strip()[:110])