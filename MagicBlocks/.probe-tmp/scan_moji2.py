import io
SRC=r"E:\workspace\myspace\Mine\MagicBlocks\src\backend\vulkan\vulkan_pipeline.cpp"
lines=io.open(SRC,"rb").read().decode("utf-8").split("\n")
MOJI=set("鈥€锛銆鐨鏄鏈闃鍚鍏涓鎴瀹浣浠璇绔鍒鎵鐞缁鍥鎶绠璁鐢闈绂鍑鍜姣鎬缂鏂鐜鏈傚瓨璁炬ā锛")
bad=[i+1 for i,l in enumerate(lines) if any(c in MOJI for c in l)]
print("BAD_COUNT",len(bad))
io.open(r"E:\workspace\myspace\Mine\MagicBlocks\.probe-tmp\bad_lines.txt","w",encoding="utf-8").write("\n".join(map(str,bad)))
print("FIRST",bad[:3],"LAST",bad[-3:])