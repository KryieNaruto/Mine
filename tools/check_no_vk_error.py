#!/usr/bin/env python3
"""VUID 假绿门禁:任何一次测试运行的 stderr 里 `[vk-ERROR]` 必须为 0 次。

## 为什么需要这条门禁

2026-11-14 的失败归因里发现:3 个 `DescriptorSlots.*` 用例**单独跑全绿(exit 0)**,
但 Vulkan 校验层同时在 stderr 报:

    [vk-ERROR][VALIDATION] vkCreateGraphicsPipelines(): pStages[1] shader
      [FRAGMENT] has a push constant buffer Block with range [0, 64]
      which is outside the VkPushConstantRange of [0, 16].

用例只断言了"句柄非空 / 调用返回 Ok",**没有断言"校验层没报错"**,于是:
管线实际创建失败、绘制用的常量根本进不去,而 gtest 仍然 `[  PASSED  ]`。
这就是"编译全绿、测试全绿、画面全空"的假绿通道。

用户 2026-11-14 裁定:此门禁为**强制**——任何一次测试运行的 stderr 里
`[vk-ERROR]` 出现次数必须为 0,否则该次运行整体判失败,不许只数 gtest 的 PASSED。

## 用法

    # 1) 直接检查一段已落盘的输出(ctest 全量日志,或单条用例重定向的输出)
    python tools/check_no_vk_error.py --input build-integrate/ctest-full.txt

    # 2) 亲自跑一条命令并同时检查(vk-ERROR 一律计为失败)
    python tools/check_no_vk_error.py --run "build-integrate/magicblocks_test.exe --gtest_filter=Sky.*"

    # 3) 只看统计,不因 vk-ERROR 判失败(用于摸底,不用于放行)
    python tools/check_no_vk_error.py --input log.txt --report-only

    # 4) 把 gtest 失败也一并纳入判定(默认只看 vk-ERROR)
    python tools/check_no_vk_error.py --input log.txt --also-gtest

## 退出码

* 0 —— 通过(0 次 `[vk-ERROR]`,且启用时 0 条 gtest `[  FAILED  ]`)
* 1 —— 门禁失败(出现 `[vk-ERROR]`,或启用 `--also-gtest` 时出现 gtest 失败,
  **或**输入编码不可信 —— 见下面"编码"一节)
* 2 —— 用法/环境错误(输入文件不存在、命令起不来等)

## 编码（t21 修的假绿通道）

**判定前先验证输出编码;编码不可信就判失败,绝不当成"零错误"。**

* 认 BOM:`FF FE` → UTF-16LE,`FE FF` → UTF-16BE,`EF BB BF` → UTF-8。
* **含 NUL 字节 ⇒ 直接失败(退出码 1),不管有没有 BOM。**
  真实触发场景就是「无 BOM 的 UTF-16LE」—— t8 第一份原始 stderr 正是这种,
  只做 BOM 探测它照样能溜过去。宁可误报也不能放过。
* UTF-8 严格解码,不再用 `errors="replace"`。旧实现用它把 UTF-16LE 的
  NUL 字节悄悄吃掉,`[vk-ERROR]` 永不命中 ⇒ **门禁可被输出编码静默绕过**。

## 设计取舍

* **只认 `[vk-ERROR]` 行首标记**,不做"宽松匹配"。校验层把错误与警告分得很清楚,
  把 `[vk-WARN]` 也算失败会让本门禁立刻变红且难以处理(目前有 2 条 4x MSAA
  loadOp/storeOp 的性能警告),所以 `[vk-WARN]` **只统计、不判失败**,
  但会在输出里列出来,避免"看不见就当没有"。
* **失败时打印前若干条原始行**,带来源文件与行号,方便直接定位;不只给一个数字。

## 判据的正确形态(t46:不是"总数 == 0")

t45/t46 逐条归类本轮 35 条 `vk-ERROR` 之后,判据拆成三条,而不是一个总数硬等于 0:

1. **阳性路径必须为 0。** 除 2 个负面对照(见下)**以外**的任何用例,只要产出一条
   `[vk-ERROR]` 就是缺陷 —— 这一条与旧口径完全一致,一个字都没放松。
2. **未登记的用例不得"贡献"错误计数。** 归属不明的错误一律计入未豁免,不放行。
3. **负面对照允许非零,但必须"证据成立"。** 负面对照是**故意**制造非法调用的用例
   (没有它,阴性断言就是恒真断言)。但它们不是"整条用例免检":只豁免**事先登记好的
   那几种签名**,条数还要对得上。实测少一条(防线失效)或多一条(混进了真缺陷)
   都判失败。这是"允许非零"和"随便放过"的区别。

### 负面对照的豁免表

脚本里 `NEGATIVE_CONTROLS` 逐条登记:用例名 + 允许的签名正则 + 期望条数 + 理由。
**新增一条豁免必须在提交信息里写清"为什么这是故意制造的违规"。**
登记表为空或某条豁免在本轮根本没触发,输出里会显式列出(`命中 0 次`),
避免"豁免还在、防线已经没了"这种沉默的腐烂。
"""

import argparse
import os
import re
import shlex
import subprocess
import sys

# 校验层输出形如: [vk-ERROR][VALIDATION] vkXxx(): ...
# 也兼容不带方括号前缀的变体(某些 loader 版本会裸打印 VUID)。
RE_VK_ERROR = re.compile(r"\[vk-ERROR\]")
RE_VK_WARN = re.compile(r"\[vk-WARN\]")
RE_GTEST_FAILED = re.compile(r"^\[  FAILED  \] [A-Za-z_]")
RE_GTEST_RUN = re.compile(r"^\[ RUN      \] (\S+)")

MAX_REPORTED = 12


# ---------------------------------------------------------------------------
# 负面对照豁免表(t46)
# ---------------------------------------------------------------------------
#
# 每条 = 一个**故意制造非法 Vulkan 调用**的用例。它们存在的意义是证明对应的
# 阴性断言不是恒真断言 —— 所以它们的 `[vk-ERROR]` 是**产物**,不是回归。
#
# 但豁免必须同时满足三件事,缺一条就不给豁免:
#   1. 用例名精确匹配(不做前缀/通配,防止"整族"被放过);
#   2. 每条错误必须命中 `patterns` 里的某条已知签名 —— 换了错误类型说明
#      "故意造的那种非法"没发生,而发生了别的(真缺陷),那必须红;
#   3. 命中条数必须落在 `expected` 区间内 —— 少于下限 = 防线失效(阴性断言变恒真),
#      多于上限 = 混进了计划外的错误。
#
# 想加豁免?先回答:这条用例**故意**违反了哪条 VUID、为什么必须故意违反?
# 答不上来就不许加。判据不是"总数 == 0",但也不是"把它们藏起来"。
NEGATIVE_CONTROLS = [
    {
        "test": "DescriptorSlots.UnflushedTextureDrawRaisesLayoutError",
        "patterns": [
            # 故意不 flush 就直接 draw:图还停在 UNDEFINED 就被当采样源读。
            r"expects VkImage .* to be in layout VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL",
        ],
        # 只豁免 1 条,尽管这条用例"名下"共 2 条。
        #
        # 实测(t46,单独 gtest_filter 跑,不是从全量日志里猜的):
        #   1 条 vkQueueSubmit expects VkImage ... SHADER_READ_ONLY_OPTIMAL  ← 故意造的
        #   1 条 vkBindImageMemory memoryTypeBits 不兼容                       ← 计划外的
        # 那第 2 条来自 2D 纹理/离屏目标的图像页线程本地缺陷
        # (`VulkanTexture::create_image_object` → `bind_image_memory` 走的是
        #  HostVisible 的 Texture 桶页,而不是按图像 memoryTypeBits 要的图像页),
        # 与这条用例要验的东西毫无关系。它出现在这里**纯属宿主**,不是阴性对照。
        # 所以上限就是 1:出现第 2 条立刻红 —— 这正是"允许非零"与"随便放过"的界线。
        "expected": (1, 1),
        "why": (
            "阴性对照(magicblocks_l1_descriptor_test.cpp:1098)。故意走 submit_flush=false 的"
            "绘制,证明上一条 FlushedTextureDrawsWithoutLayoutError 的『0 条』不是恒真的。"
            "少了这一条,那条阳性用例的判据就没有判别力。"),
    },
    {
        "test": "DescriptorSlots.WrongDescriptorTypeIsObservable",
        "patterns": [
            # 故意把 UBO 的 descriptorType 写成 SSBO。
            r"vkUpdateDescriptorSets\(\): pDescriptorWrites\[0\]\.descriptorType "
            r"\(VK_DESCRIPTOR_TYPE_STORAGE_BUFFER\) is different from pBindings\[0\]",
            r"descriptorType is VK_DESCRIPTOR_TYPE_STORAGE_BUFFER",
        ],
        "expected": (2, 2),
        "why": (
            "阴性对照 B(magicblocks_l1_descriptor_test.cpp:1519)。write_storage_type_instead"
            "=true 故意把 buffer 的类型写错,证明『descriptorType 必须匹配』这道约束真的在起作用。"),
    },
    {
        "test": "L1ShaderProgramDevice.NoDescriptorProgramReportsZeroSets",
        "patterns": [
            r"uses descriptor \[Set 0, Binding 0, variable \"l3SceneVSpc\"\] but the "
            r"binding was not declared",
        ],
        "expected": (1, 1),
        "why": (
            "阴性对照(magicblocks_l1_shader_program_test.cpp 的 NoDescriptorProgramReportsZeroSets)。"
            "它证明的是『descriptor_set_count==0 这个结论是验证过的,不是碰巧』——做法是"
            "**故意**清空反射给出的槽位表,让 l3SceneVS 的 l3SceneVSpc 常量块在 layout 里"
            "真的不存在。Vulkan 必须报 07988(『uses descriptor ... but the binding was not "
            "declared』),而 vkCreateGraphicsPipelines 照样返回成功 —— 这条错误正是该用例要"
            "展示的『无描述符形态的代价』。没有它,那条『0 个集合』的断言就没有判别力。"
            "t52 D12 之前 l3Scene 的**每一条**用例都报同一条错误(共 9 条),现在只有这一条故意报。"),
    },
    {
        "test": "Command.RejectsInvalidRecordingOrder",
        "patterns": [
            # 故意在"开了 pass 但没 end_pass"的状态下提交。
            r"vkQueueSubmit\(\): pSubmits\[0\]\.pCommandBuffers\[0\] VkCommandBuffer \S+ "
            r"is unrecorded and contains no commands",
            # 同一状态被收尾/析构时撞上的第二面：缓冲已不可能再录制。
            r"vkEndCommandBuffer\(\): was called in VkCommandBuffer \S+ which is now in an "
            r"invalid state",
        ],
        "expected": (2, 2),
        "why": (
            "阴性对照(magicblocks_l1_test.cpp 的 Command.RejectsInvalidRecordingOrder)。"
            "它证明『未 end_pass 就提交必须被拒绝(InvalidArgument)』这条录制期校验真的在起作用"
            "—— 做法是**故意**提交半个 pass。校验层随之报的这两条(缓冲仍是 unrecorded 态 / "
            "已不可能再录制)正是那次故意违规的直接后果，不是被测系统的缺陷："
            "被测系统**确实拒绝了**那次提交，用例本身断言了返回值。"
            "用例结尾补一次 end_pass 收尾，所以不会自留额外的 00060/00070。"),
    },
]


def _match_control(control, line):
    # ⚠️ 这里踩过一个真实的坑:测试行里含有 `[vk-ERROR]` 这样的方括号,如果不去掉
    #    就直接 `re.search(line[:60], ...)` 这类局部切片做调试,切点可能落在括号中间,
    #    正则就会看到一个不完整的串。匹配一律对**整行**做,不做任何截断。
    for pat in control["patterns"]:
        if re.search(pat, line):
            return True
    return False


def split_controls(errors, tests_seen=None):
    """把错误分成 (豁免命中, 未豁免);未豁免里每条都带"为什么没豁免"。

    `tests_seen`(可选)= 本次输出里**跑到过**的用例名集合。给了它,就能区分
    "这条负面对照跑了而且触发符合预期" 与 "这条负面对照根本没跑 / 一条都没触发"。
    后者是**防线失效的信号**:阴性断言若是恒真,它同样一条错误都不产。
    """
    by_test = {}
    for item in errors:
        by_test.setdefault(item[1], []).append(item)

    exempted = []
    remaining = []
    silent = []
    for control in NEGATIVE_CONTROLS:
        hits = by_test.pop(control["test"], [])
        ran = (tests_seen is None) or (control["test"] in tests_seen)
        if not hits:
            if ran:
                # 跑到了一条错误都没有 = 阴性断言可能已成恒真断言。
                silent.append(control)
            continue
        off_signature = [h for h in hits if not _match_control(control, h[2])]
        matched = [h for h in hits if _match_control(control, h[2])]
        lo, hi = control["expected"]
        # 只有"签名全对上、条数正好落在区间内"才算豁免成立。
        ok = (not off_signature) and (lo <= len(matched) <= hi)
        if ok:
            exempted.append((control, matched))
            continue
        # 豁免不成立 → 该用例的全部错误一律按未豁免计(连"看起来对得上"的那几条
        # 也不放过:用例形态已经变了,不能再拿旧理由给它背书)。
        reason = []
        if off_signature:
            reason.append("%d 条签名不在豁免范围内(出现了计划外的违规)" % len(off_signature))
        if len(matched) < lo:
            reason.append("只命中 %d 条,少于期望下限 %d(防线可能失效)" % (len(matched), lo))
        elif len(matched) > hi:
            reason.append("命中 %d 条,多于期望上限 %d(混进了计划外的错误)" % (len(matched), hi))
        for item in hits:
            remaining.append(item + ("负面对照 %s 的豁免不成立:%s"
                                     % (control["test"], ";".join(reason)),))

    for test, items in by_test.items():
        for item in items:
            remaining.append(item + ("用例 %s 不在负面对照豁免表内 —— "
                                     "阳性路径必须 0 条" % (test or "<未知>"),))
    remaining.sort(key=lambda r: r[0])
    return exempted, remaining, silent


def scan_text(text):
    """扫描文本,返回 (vk_error_lines, vk_warn_lines, gtest_failed_lines, tests_seen)。

    `tests_seen` = 本份输出里出现过 `[ RUN      ]` 的用例名集合。它是"这条负面对照
    到底有没有跑"的唯一依据 —— 没有它,"一条错误都没触发"就无法与"根本没跑"区分开,
    而这两件事在判据上必须一红一不红。
    """
    errors = []
    warns = []
    gt_failed = []
    tests_seen = set()
    last_test = None
    # splitlines() 已吃掉 \n,但 Windows 落盘常留 \r —— 不剥掉会让 `^\[ RUN` 这类
    # 行首锚点全部失配,表现为"明明有 [ RUN ] 却全归到'未知用例'"。必须在解析前剥。
    for lineno, line in enumerate(text.splitlines(), start=1):
        line = line.rstrip("\r")
        m_run = RE_GTEST_RUN.match(line)
        if m_run:
            last_test = m_run.group(1)
            tests_seen.add(last_test)
        if RE_VK_ERROR.search(line):
            errors.append((lineno, last_test, line.rstrip()))
        elif RE_VK_WARN.search(line):
            warns.append((lineno, last_test, line.rstrip()))
        if RE_GTEST_FAILED.match(line):
            gt_failed.append((lineno, line.rstrip()))
    return errors, warns, gt_failed, tests_seen


class UndecodableOutput(Exception):
    """输出无法安全解码 —— 此时**判定必须失败**,不能当"没有错误"。"""


def decode_output(raw, source="输入"):
    """把原始字节解码成文本;无法安全解码时抛 UndecodableOutput。

    ## 为什么不能直接 `raw.decode("utf-8", errors="replace")`（t21 的真实事故）

    2026-11-14 t8 实测:把**原始 stderr**（Windows 上 PowerShell 重定向落盘是
    UTF-16LE）喂给本门禁,输出「vk-ERROR 次数 : 0 / 通过 / exit 0」；
    同一个文件转成 UTF-8 再喂,是 **3 条 VUID**。

    根因:UTF-16LE 里每个 ASCII 字符后面跟一个 NUL 字节,`[vk-ERROR]` 的字符
    之间全插着 `\\x00`,`re` 永远匹配不上 → **整个门禁可以被输出编码静默绕过**。
    `errors="replace"` 不但没救,还把这个事实藏了起来（它只报"解码有点问题",
    但门禁只关心"匹配到几条",而这里恰好是 0 条 —— 看起来像"很干净"）。

    ## 现在的口径（宁可误报,绝不放过）

    1. **BOM 探测**:`FF FE` → UTF-16LE,`FE FF` → UTF-16BE,`EF BB BF` → UTF-8。
    2. **NUL 字节 = 硬失败**,不管有没有 BOM。这是关键的一条:t8 第一份原始
       stderr 正是**没有 BOM 的 UTF-16LE**,只做 BOM 探测的话它依然溜得过去。
       正常文本日志里不该出现 NUL,出现了就说明编码不可信。
    3. UTF-8 解码失败也硬失败（以前的 `errors="replace"` 会把不可解码的字节
       悄悄变成"没有错误"）。
    """
    # ---- 1) BOM 探测
    if raw.startswith(b"\xff\xfe"):
        try:
            return _strip_leading_bom(raw[2:].decode("utf-16-le"))
        except UnicodeDecodeError as exc:
            raise UndecodableOutput(
                "%s 以 UTF-16LE BOM 开头但内容不是合法 UTF-16LE: %s" % (source, exc))
    if raw.startswith(b"\xfe\xff"):
        try:
            return _strip_leading_bom(raw[2:].decode("utf-16-be"))
        except UnicodeDecodeError as exc:
            raise UndecodableOutput(
                "%s 以 UTF-16BE BOM 开头但内容不是合法 UTF-16BE: %s" % (source, exc))
    utf8_bom_cut = 3 if raw.startswith(b"\xef\xbb\xbf") else 0

    # ---- 2) NUL 字节一律硬失败（BOM 已排除后的剩余字节）
    #
    #     ★ 这是"无 BOM 的 UTF-16LE"的唯一拦截点。判定放在解码**之前**,
    #       因为 UTF-16 内容可能恰好能按 UTF-8 解出来（纯 ASCII 部分），
    #       那样就又是一次静默绕过。
    nul_at = raw.find(b"\x00", utf8_bom_cut)
    if nul_at >= 0:
        raise UndecodableOutput(
            "%s 含有 NUL 字节（偏移 %d）。正常的文本日志不会出现 NUL —— "
            "这几乎一定是 UTF-16 输出（无 BOM）或截断的二进制。"
            "本门禁的判据是文本里的 [vk-ERROR] 子串，含 NUL 的输入无法可靠判定，"
            "因此直接判失败而不是当作'零错误'。"
            "请把输出转成 UTF-8（PowerShell 可用 "
            "`... 2>&1 | Out-File -Encoding utf8`）后重试。" % (source, nul_at))

    # ---- 3) UTF-8 严格解码
    try:
        text = raw[utf8_bom_cut:].decode("utf-8")
    except UnicodeDecodeError as exc:
        raise UndecodableOutput(
            "%s 不是合法 UTF-8（%s）。旧实现用 errors='replace' 把它糊过去,"
            "结果不可解码的字节被当成'没有错误'—— 那是假绿。"
            "请先确认输出编码（UTF-8 / UTF-16）再重试。" % (source, exc))
    return _strip_leading_bom(text)


def _strip_leading_bom(text):
    """去掉 UTF-8 BOM 残留的 \ufeff。

    带 BOM 时首行会变成 "\\ufeff[ RUN ...]",行首锚点失配,于是所有 vk-ERROR
    都被归到"未知用例"——定位信息全丢。
    """
    if text.startswith("\ufeff"):
        text = text[1:]
    return text


def read_input(path):
    with open(path, "rb") as fh:
        raw = fh.read()
    return decode_output(raw, source=path)


def run_command(cmd):
    """跑命令并同时收 stdout+stderr(合并),返回 (exit_code, text|None)。

    text 为 None 表示子进程输出无法安全解码 —— 调用方必须判失败。
    """
    argv = shlex.split(cmd, posix=False)
    argv = [a.strip('"') for a in argv]
    try:
        proc = subprocess.run(argv, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    except OSError as exc:
        print(">> 命令无法启动: %s" % exc, file=sys.stderr)
        return None, None
    try:
        text = decode_output(proc.stdout, source="子进程输出")
    except UndecodableOutput as exc:
        print(">> %s" % exc, file=sys.stderr)
        return proc.returncode, None
    return proc.returncode, text


def report(errors, warns, gt_failed, also_gtest, tests_seen=None):
    print("=" * 68)
    print("VUID 假绿门禁  [vk-ERROR] 阳性路径 == 0(负面对照见豁免表)")
    print("=" * 68)
    exempted, unexpected, silent = split_controls(errors, tests_seen)
    exempt_n = sum(len(m) for _, m in exempted)
    print("vk-ERROR 次数 : %d  (其中负面对照豁免 %d,未豁免 %d)"
          % (len(errors), exempt_n, len(unexpected)))
    print("vk-WARN  次数 : %d   (只统计,不判失败)" % len(warns))
    print("gtest 失败条数 : %d%s" % (len(gt_failed), "" if also_gtest else "   (未纳入判定)"))

    print("\n负面对照豁免(逐条核对签名与条数):")
    if not NEGATIVE_CONTROLS:
        print("  (豁免表为空 —— 一个都不放过)")
    for control in NEGATIVE_CONTROLS:
        hit = next((m for c, m in exempted if c is control), None)
        if hit is not None:
            lo, hi = control["expected"]
            print("  ✓ %s 命中 %d 条(期望 %d..%d)" % (control["test"], len(hit), lo, hi))
            continue
        if control in silent:
            print("  ✗ %s **跑了但一条都没触发** —— 阴性断言可能已成恒真断言,判失败"
                  % control["test"])
        elif tests_seen is not None and control["test"] not in tests_seen:
            # 没跑到(比如这次只跑了 --gtest_filter 子集):不算失败,但也不许当"豁免生效"。
            print("  · %s 本次输出里没跑到(不计入豁免,也不判失败)" % control["test"])
        else:
            print("  ✗ %s 豁免**未成立**,按未豁免计" % control["test"])

    if unexpected:
        by_test = {}
        for _, test, _, why in unexpected:
            key = test or "<未知用例/非 gtest 输出>"
            by_test.setdefault(key, []).append(why)
        print("\n未豁免的 vk-ERROR 按用例分组:")
        for key in sorted(by_test, key=lambda k: -len(by_test[k])):
            print("  %3d  %s   —— %s" % (len(by_test[key]), key, by_test[key][0]))

        print("\n前 %d 条原始行:" % min(len(unexpected), MAX_REPORTED))
        for lineno, test, line, why in unexpected[:MAX_REPORTED]:
            where = (" | " + test) if test else ""
            print("  L%-6d%s" % (lineno, where))
            print("      %s" % line)
        if len(unexpected) > MAX_REPORTED:
            print("  ... 其余 %d 条同类,略" % (len(unexpected) - MAX_REPORTED))

    if warns:
        print("\n[vk-WARN] 汇总(供参考,不影响判定):")
        seen = {}
        for _, test, line in warns:
            key = re.sub(r"0x[0-9a-fA-F]+", "0xADDR", line)[:120]
            seen[key] = seen.get(key, 0) + 1
        for key in sorted(seen, key=lambda k: -seen[k]):
            print("  %3d  %s" % (seen[key], key))

    ok = not unexpected and not silent
    if also_gtest and gt_failed:
        ok = False
        print("\ngtest 失败用例:")
        for _, line in gt_failed:
            print("  %s" % line)

    print("-" * 68)
    if ok:
        print("结果: 通过 —— 阳性路径零 [vk-ERROR];负面对照 %d 条全部落在豁免表内%s"
              % (exempt_n, ",零 gtest 失败" if also_gtest else ""))
    else:
        reason = []
        if unexpected:
            reason.append("%d 次未豁免的 [vk-ERROR](共 %d 次,其中负面对照 %d)"
                          % (len(unexpected), len(errors), exempt_n))
        if silent:
            reason.append("%d 条负面对照跑了却没有触发任何错误(防线可能失效)"
                          % len(silent))
        if also_gtest and gt_failed:
            reason.append("%d 条 gtest 失败" % len(gt_failed))
        print("结果: 失败 —— " + ",".join(reason))
    return 0 if ok else 1


def main():
    parser = argparse.ArgumentParser(
        description="VUID 假绿门禁:测试输出中 [vk-ERROR] 必须为 0 次")
    src = parser.add_mutually_exclusive_group(required=True)
    src.add_argument("--input", "-i", help="已落盘的输出文件路径")
    src.add_argument("--run", "-r", help="要执行的命令行(合并捕获 stdout+stderr)")
    parser.add_argument("--also-gtest", action="store_true",
                        help="同时要求 0 条 gtest [  FAILED  ]")
    parser.add_argument("--report-only", action="store_true",
                        help="只报告,始终退出 0(摸底用,不可用于放行)")
    args = parser.parse_args()

    if args.input:
        if not os.path.isfile(args.input):
            print(">> 输入文件不存在: %s" % args.input, file=sys.stderr)
            return 2
        try:
            text = read_input(args.input)
        except UndecodableOutput as exc:
            # ★ 编码不可信 ⇒ 判失败(退出码 1,不是 2:这不是"用法错误",
            #   而是"这份输出不能作为放行证据")。--report-only 也不豁免:
            #   摸底时更需要看到"这份日志根本没法判定"。
            print("=" * 68)
            print("VUID 假绿门禁  [vk-ERROR] == 0")
            print("=" * 68)
            print("结果: 失败 —— 输出编码不可信,无法判定")
            print("  %s" % exc)
            print("-" * 68)
            return 1
        print(">> 输入: %s (%d bytes)" % (args.input, os.path.getsize(args.input)))
        child_rc = None
    else:
        print(">> 执行: %s" % args.run)
        child_rc, text = run_command(args.run)
        if child_rc is None:
            return 2
        if text is None:
            print("=" * 68)
            print("VUID 假绿门禁  [vk-ERROR] == 0")
            print("=" * 68)
            print("结果: 失败 —— 子进程输出编码不可信,无法判定")
            print("-" * 68)
            return 1
        print(">> 子进程退出码: %d   (非 0 不代表失败:校验层会往 stderr 写)"
              % child_rc)

    errors, warns, gt_failed, tests_seen = scan_text(text)
    rc = report(errors, warns, gt_failed, args.also_gtest, tests_seen)
    if args.report_only:
        print(">> --report-only:忽略判定结果,退出 0")
        return 0
    return rc


if __name__ == "__main__":
    sys.exit(main())
