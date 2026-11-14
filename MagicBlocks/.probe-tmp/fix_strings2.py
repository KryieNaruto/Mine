"""
修复 vulkan_pipeline.cpp 中含乱码的中文字符串字面量（v2：按引号内切分）。

v1 失败原因：乱码里混有 ASCII 残留（'?'、'€'），整行骨架比对必然不一致。
v2 做法：把行按 "..." 切分，**只处理引号内的片段**，引号外原样保留。
        对每个引号内片段，若含乱码则整段替换为修正文本。
        校验：替换前后该行的引号数量一致、引号外字符完全一致。
"""
import re
import sys

SRC = r"E:\workspace\myspace\Mine\MagicBlocks\src\backend\vulkan\vulkan_pipeline.cpp"

MOJI_CHARS = "\u9225\u65ba\u20ac\u935a\u5ea3\u7ee0\u568e\u7039\u70b5\u5e47" \
             "\u93cb\u8a01\u9234\u6e05\u93bc\u9080\u6d93\u710a\u95bf\u93c4" \
             "\u9593\u951b\u93b4\u7f04\u93c5\u9358\u9203\u6222"

# 行号(1基) -> [(引号内乱码片段, 修正后中文)]  按出现顺序
FIXES = {
    323: [("PipelineDesc: stages 涓虹┖(鍥惧舰绠＄嚎闇€瑕?Vertex+Fragment,璁＄畻绠＄嚎闇€瑕?",
           "PipelineDesc: stages 为空(图形管线需要 Vertex+Fragment,计算管线需要 ")],
    331: [(" 鐨?SPIR-V 鏃犳晥(绌烘寚閽?/ 闀垮害涓嶈冻 / 涓嶆槸 4 鐨勫€嶆暟)",
           " 的 SPIR-V 无效(空指针 / 长度不足 / 不是 4 的倍数)")],
    388: [("PipelineDesc: 灞炴€?location=", "PipelineDesc: 属性 location=")],
    393: [("PipelineDesc: 灞炴€?location=", "PipelineDesc: 属性 location=")],
    398: [("PipelineDesc: 灞炴€?location=", "PipelineDesc: 属性 location=")],
    403: [("PipelineDesc: 灞炴€?location=", "PipelineDesc: 属性 location=")],
    435: [("PipelineDesc: push_constant_bytes 蹇呴』鏄?4 鐨勫€嶆暟",
           "PipelineDesc: push_constant_bytes 必须是 4 的倍数")],
    453: [("PipelineDesc: sampled_texture_slots 涓?descriptorSlots 涓嶈兘鍚屾椂澹版槑",
           "PipelineDesc: sampled_texture_slots 与 descriptorSlots 不能同时声明")],
    1034: [("PipelineDesc: 鏈?shader 闃舵娌℃湁鍏ュ彛鍚嶏紙entry_point 涓虹┖锛夆€斺€?",
            "PipelineDesc: 有 shader 阶段没有入口名（entry_point 为空）——")],
}

QUOTED = re.compile(r'"([^"\\]*(?:\\.[^"\\]*)*)"')


def has_moji(s: str) -> bool:
    return any(ch in MOJI_CHARS for ch in s) or "\u20ac" in s


def main():
    with open(SRC, "rb") as f:
        text = f.read().decode("utf-8")
    lines = text.split("\n")

    applied = 0
    for lineno, pairs in sorted(FIXES.items()):
        idx = lineno - 1
        if idx >= len(lines):
            print(f"SKIP 行{lineno}: 越界")
            continue
        line = lines[idx]
        n_quotes_before = line.count('"')

        def repl(m):
            inner = m.group(1)
            for old, new in pairs:
                if old in inner:
                    return '"' + new + '"'
            if has_moji(inner):
                # 引号内含乱码但不在 FIXES 里：明确报出来，不静默
                print(f"  !! 行{lineno} 引号内含未预期乱码: {inner[:60]}")
            return m.group(0)

        cand = QUOTED.sub(repl, line)

        # 校验 1：引号数量不变
        if cand.count('"') != n_quotes_before:
            print(f"ABORT 行{lineno}: 引号数量变了 {n_quotes_before} -> {cand.count(chr(34))}")
            sys.exit(1)
        # 校验 2：引号外的部分逐字节一致
        outside_a = QUOTED.sub('""', line)
        outside_b = QUOTED.sub('""', cand)
        if outside_a != outside_b:
            print(f"ABORT 行{lineno}: 引号外内容变了")
            print(f"  {outside_a!r}")
            print(f"  {outside_b!r}")
            sys.exit(1)
        if cand != line:
            lines[idx] = cand
            applied += 1
            print(f"OK 行{lineno}")

    print(f"\n应用 {applied} 行")
    with open(SRC, "wb") as f:
        f.write("\n".join(lines).encode("utf-8"))
    print("已写回。")


if __name__ == "__main__":
    main()
