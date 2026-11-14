import re, sys, io
sys.stdout = io.TextIOWrapper(sys.stdout.buffer, encoding="utf-8", errors="replace")

# 1) vulkan_ui_overlay.cpp: 恢复备份（备份是加 DIAG-UI 之前的版本）
p = r"E:\workspace\myspace\Mine\MagicBlocks\src\backend\vulkan\vulkan_ui_overlay.cpp"
bak = r"E:\workspace\myspace\Mine\MagicBlocks\.probe-tmp\ui_ov_before_diag.cpp"
src = open(bak, encoding="utf-8").read()
# 备份里 make_module 是否干净？
print("backup clean:", "[DIAG" not in src)
open(p, "w", encoding="utf-8", newline="\n").write(src)
print("restored ui_overlay from backup")