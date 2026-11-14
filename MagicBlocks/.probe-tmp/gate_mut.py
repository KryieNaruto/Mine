import re
def strip_comments(s):
    s = re.sub(r'/\*.*?\*/', '', s, flags=re.S)
    s = re.sub(r'//[^\n]*', '', s)
    return s
# 注释里的 vkCmd -> 不该命中
print("comment case:", 'vkCmd' in strip_comments("// VUID-vkCmdPushConstants-offset-01795"))
# 真实代码 -> 必须命中
print("code case:", 'vkCmd' in strip_comments("vkCmdDraw(cmd, 3, 1, 0, 0);"))