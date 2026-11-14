import io,re,sys
SRC=r"E:\workspace\myspace\Mine\MagicBlocks\src\backend\vulkan\vulkan_pipeline.cpp"
txt=io.open(SRC,"rb").read().decode("utf-8")
lines=txt.split("\n")
# 检测乱码：出现这些 GBK->UTF8 双重编码残留高位字符
MOJI=set("鈥€锛銆鐨鏄鏈闃鍚鍏涓鎴瀹浣浠璇绔鍒鎵鐞缁鍥鎶绠璁鐢闈绂鍑鍜姣鎬缂鏂鐜鏈鍒傚涓涘瓨璁炬ā")
bad=[]
for i,l in enumerate(lines):
    # 只看非 ASCII 部分是否全为乱码字符集
    hi=[c for c in l if ord(c)>127]
    if not hi: continue
    n=sum(1 for c in hi if c in MOJI)
    if n>=max(2,len(hi)*0.5):
        bad.append(i+1)
print("BAD_COUNT",len(bad))
io.open(r"E:\workspace\myspace\Mine\MagicBlocks\.probe-tmp\bad_lines.txt","w",encoding="utf-8").write("\n".join(map(str,bad)))
print(",".join(map(str,bad[:40])))