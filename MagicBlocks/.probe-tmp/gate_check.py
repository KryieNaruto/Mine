import sys, glob, os, re
d = r"E:\workspace\myspace\Mine\MagicBlocks\src\features\stack"
def strip_comments(s):
    s = re.sub(r'/\*.*?\*/', '', s, flags=re.S)
    s = re.sub(r'//[^\n]*', '', s)
    s = re.sub(r'"(?:\\.|[^"\\])*"', '""', s)
    s = re.sub(r"'(?:\\.|[^'\\])*'", "''", s)
    return s
bad = []
files = sorted(glob.glob(os.path.join(d, '*')))
files = [p for p in files if os.path.isfile(p)]
for p in files:
    text = open(p, encoding='utf-8', errors='ignore').read()
    code = strip_comments(text)
    for sym in ['vkCmd', 'VkCommandBuffer', 'CmdDraw', 'vkCreate']:
        if sym in code:
            bad.append(p + ': ' + sym)
if bad:
    print("\n".join(bad)); sys.exit(1)
print('scanned ' + str(len(files)) + ' files')