import io, contextlib, runpy
src = open(r"E:\workspace\myspace\Mine\MagicBlocks\.probe-tmp\e2e.py", encoding="utf-8").read()
head = src.split("for name, cells in")[0]
g = {}
exec(compile(head, "e2e_head", "exec"), g)
rb = g["render_bbox"]
w,h,cx,cy = rb([(0,0,0),(0,0,1)])
print(f"两格沿 z CPU: 宽={w:.1f} 高={h:.1f} 中心=({cx:.1f},{cy:.1f})   实测: 17x17 中心(161,104)")
w,h,cx,cy = rb([(0,0,0)])
print(f"单格     CPU: 宽={w:.1f} 高={h:.1f} 中心=({cx:.1f},{cy:.1f})   实测: 14x14 中心(159,102)")
