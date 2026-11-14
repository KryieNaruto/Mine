"""
修复 vulkan_pipeline.cpp 中 11 处含乱码的中文字符串字面量。

原则：
  * 只替换引号内的中文文本，引号外的代码（类型名、函数调用、运算符）一律不动。
  * 每条替换都给出依据：HEAD 原文 / 语义重建。
  * 替换前校验"替换前后除中文外的 ASCII 骨架一致"，不一致就中止——防止破坏代码。
"""
import re
import subprocess
import sys

SRC = r"E:\workspace\myspace\Mine\MagicBlocks\src\backend\vulkan\vulkan_pipeline.cpp"

# (行号1基, 原文乱码片段, 修正后中文, 依据)
FIXES = [
    (323, "stages 涓虹┖(鍥惧舰绠＄嚎闇€瑕?Vertex+Fragment,璁＄畻绠＄嚎闇€瑕?",
     "stages 为空(图形管线需要 Vertex+Fragment,计算管线需要 ", "HEAD 原文"),
    (331, " 鐨?SPIR-V 鏃犳晥(绌烘寚閽?/ 闀垮害涓嶈冻 / 涓嶆槸 4 鐨勫€嶆暟)",
     " 的 SPIR-V 无效(空指针 / 长度不足 / 不是 4 的倍数)", "HEAD 原文"),
    (388, "PipelineDesc: 灞炴€?location=",
     "PipelineDesc: 属性 location=", "HEAD 原文"),
    (393, "PipelineDesc: 灞炴€?location=",
     "PipelineDesc: 属性 location=", "HEAD 原文"),
    (398, "PipelineDesc: 灞炴€?location=",
     "PipelineDesc: 属性 location=", "HEAD 原文"),
    (403, "PipelineDesc: 灞炴€?location=",
     "PipelineDesc: 属性 location=", "HEAD 原文"),
    (435, "PipelineDesc: push_constant_bytes 蹇呴』鏄?4 鐨勫€嶆暟",
     "PipelineDesc: push_constant_bytes 必须是 4 的倍数", "HEAD 原文"),
    (453, "PipelineDesc: sampled_texture_slots 涓?descriptorSlots 涓嶈兘鍚屾椂澹版槑",
     "PipelineDesc: sampled_texture_slots 与 descriptorSlots 不能同时声明", "语义重建(HEAD 无此句)"),
    (454, "锛堝墠鑰?single binding 鏁扮粍锛屽悗鑰?姣?binding 涓€涓Ы锛屽悓涓€ set 鐨勪袱绉嶈鏉曪級",
     "（前者 single binding 数组，后者 每 binding 一个槽，同一 set 的两种说法）", "语义重建"),
    (1034, "PipelineDesc: 鏈?shader 闃舵娌℃湁鍏ュ彛鍚嶏紙entry_point 涓虹┖锛夆€斺€?",
     "PipelineDesc: 有 shader 阶段没有入口名（entry_point 为空）——", "语义重建"),
]


def ascii_skeleton(s: str) -> str:
    """去掉所有非 ASCII 字符后的骨架，用于校验替换没动代码。"""
    return "".join(ch for ch in s if ord(ch) < 128)


def main():
    with open(SRC, "rb") as f:
        text = f.read().decode("utf-8")
    lines = text.split("\n")

    applied, failed = 0, []
    for lineno, old, new, basis in FIXES:
        idx = lineno - 1
        if idx >= len(lines):
            failed.append((lineno, "行号越界"))
            continue
        line = lines[idx]
        if old not in line:
            failed.append((lineno, "未找到目标片段"))
            continue
        cand = line.replace(old, new, 1)
        if ascii_skeleton(line) != ascii_skeleton(cand):
            failed.append((lineno, "ASCII 骨架不一致，拒绝替换"))
            continue
        lines[idx] = cand
        applied += 1
        print(f"OK  行{lineno}  [{basis}]")
        print(f"    旧: {old[:60]}")
        print(f"    新: {new[:60]}")

    print(f"\n应用 {applied} / {len(FIXES)}")
    if failed:
        print("失败:")
        for n, r in failed:
            print(f"  行{n}: {r}")
        sys.exit(1)

    with open(SRC, "wb") as f:
        f.write("\n".join(lines).encode("utf-8"))
    print("已写回。")


if __name__ == "__main__":
    main()
