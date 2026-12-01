#!/usr/bin/env python3
"""D1+D13 门控:交换链重建必须收敛成**单一入口**,且先拆后建(t52 P0')。

== 缺陷 ==

真机 XCD1205AF826201978(APK vc=1)上,冷启动 15 秒后:

    GL mtrack   394,368 KB  ->  1,183,248  ->  2,759,240  ->  4,337,796  ->  4,600,460 KB

约 4.2 GB 显存**一次性**涨上去再也不下来,同一时刻 `SurfaceView` 的
BLASTBufferQueue 开始刷 `Failed to acquire a buffer, err=NO_BUFFER_AVAILABLE`
—— 缓冲队列被吸干了。伴随一次 `mb-render` 线程的致命崩溃:

    signal 11 (SIGSEGV), code 1 (SEGV_MAPERR), fault addr 0xc
    VulkanSwapchain::present_current()+288
      <- SceneRenderer::render_frame
      <- nativeRenderFrame

== 根因:两条链,中间零 detach ==

真机日志逐行对应:

    surfaceCreated
      [swapchain] 2160x1440 images=4 preTransform=0x1
      [swapchain] 深度图 4 张 @2160x1440 samples=4
      attachSurface 2160x1440 -> true
    surfaceChanged 2160x1440
      [swapchain] 2160x1440 images=5 preTransform=0x1     <-- 第二条,中间没有任何 detach
      [swapchain] 深度图 5 张 @2160x1440 samples=4
      attachSurface 2160x1440 -> true

旧那 4 张颜色图 + 4 张 4x MSAA 图 + 4 张深度图从此无人释放(D1)。
它持有的 `native_window_` 随旧 surface 失效,`present_current()` 拿它去
`vkQueuePresentKHR` 就是空指针(D13)。

== 规则 ==

扫 `MagicBlocks/android/app/src/main/java/**/*.kt`,对**每一个**触碰交换链
生命周期的函数体:

  R1  **禁止"建新链前不拆旧链"**:同一个函数体里若同时出现
      `session.attachSurface(`(建)与 `renderThread != null` 或 `stopRenderLoop()`
      这类"线程还在"的早退,则 `session.detachSurface()` 必须出现在
      `session.attachSurface(` **之前**,并且中间不得夹一个裸 `return`
      —— 否则就是"新 surface 来了但旧链没拆,照样往下建"。

  R2  **禁止按尺寸跳过重建**:不得出现形如
      `if (width == surfaceWidth && height == surfaceHeight && renderThread != null) { ... return }`
      的分支。它只挡住"尺寸未变"这一种情况,尺寸一变照样走重建路径,
      于是照样双链 —— 这正是 D1 的现形。

  R3  **建链的调用点必须收敛**:`session.attachSurface(` 在 `EngineSurfaceView.kt`
      里只允许出现在 **一个** 函数体内(单一入口 `rebuildSurface`,或其调用的 `attach`)。
      出现第二处就说明又有人在别处手抄了一遍重建流程。

  R4  **返回值不得丢弃**:`session.attachSurface(` 的返回值必须被使用
      (`= session.attachSurface(` 或 `val x = session.attachSurface(`)。
      丢掉之后"建链失败"与"建链成功"下游完全无法区分。

  R5  **销毁路径不得在线程未退出时拆链**:`surfaceDestroyed` / `dispose` 的函数体
      在调用 `detachSurface(` / `session.destroy(` 之前,必须有一个
      `renderThread != null` 的守卫,且守卫分支内以裸 `return` 结束。

  R6  **同一 Surface 上不得重建交换链**（真机 Mali 实测必崩）：
      `rebuildSurface` 函数体内，`session.detachSurface(` 之前必须出现
      `session.reconfigureSurface(`（同一 Surface 的附件级重建分支）；
      `applyMsaa` / `applyRenderScale` 的函数体内不得直接出现 `detachSurface(`。

== 判定口径的三处**故意窄化**(避免把正确写法判红) ==

  · **只认调用,不认定义**。`MbRenderer.kt` 里的 `fun attachSurface(...)` 是 JNI
    转发层的**定义**,不是调用点。门控只看 `session.attachSurface(` /
    `引擎句柄.attachSurface(` 这类"带接收者"的调用形状。
  · **"建链"只认 `session.attachSurface(`**。`EngineSurfaceView.attach(holder)` 是
    单一入口 `rebuildSurface` 的**后半段**(拆完之后的建),它自己不负责拆 —— 拆
    由调用它的 `rebuildSurface` 保证。所以 R1 只对"自己既是建链、又可能是完整
    重建流程"的函数生效,即:函数体里同时出现 `detachSurface(` 的函数,或
    `rebuildSurface` 本身。
  · **R2 要求同一行里既有尺寸比较、又有 `return`**,或紧邻的块内 `return`。
    单纯出现 `surfaceWidth` 变量名不算。

== 为什么用静态门控 ==

`android/app` 没有 `src/test` / `src/androidTest`,也没有 `testImplementation`
依赖。为一个"调用顺序"去新建一整套 JVM 测试脚手架不划算 —— 而这条不变量
恰好是**纯语法层**的:谁在谁之前、有没有早退、有几处调用点。
静态门控判别力是满的,成本几乎为零。

运行时那一半由 `MsaaSwapchain.OnlyOneSwapchainAliveAtATime` 承担
(桌面离屏,断言"建新链之前存活数为 0"与"全程峰值 ≤1")。
两者合起来:静态门控保证**没有别的路径**,运行时用例保证**这条路走对了**。

== 撞车豁免 ==

无。R1~R5 没有任何合法的反例 —— 这个工程的交换链生命周期只有一条路。
"""
import ast
import re
import sys
from pathlib import Path

KOTLIN_ROOT = Path("MagicBlocks/android/app/src/main/java")

# 触发"建链"的调用。加实例名前缀是为了不误伤别处的同名调用。
ATTACH_CALL = "attachSurface("
DETACH_CALL = "detachSurface("
# 裸早退。只认独立成句的 `return`,不认 `return xxx`(那是在返回值,不是早退)。
BARE_RETURN = re.compile(r"^\s*return\s*$")


def kotlin_files() -> list[Path]:
    if not KOTLIN_ROOT.is_dir():
        return []
    return sorted(KOTLIN_ROOT.rglob("*.kt"))


def strip_comments_and_strings(src: str) -> str:
    """把注释与字符串内容抹成空格,保留行号与字符位置。

    必须抹掉:注释里写着 "surfaceChanged：尺寸未变,跳过重建" 这种**历史代码
    引用**是合法的(我们在注释里解释当初为什么要删),门控不能把它当现行代码判红。
    """
    out = list(src)
    i, n = 0, len(src)
    in_line = in_block = in_str = in_raw = False
    while i < n:
        c = src[i]
        nxt = src[i + 1] if i + 1 < n else ""
        if in_line:
            if c == "\n":
                in_line = False
            else:
                out[i] = " "
        elif in_block:
            if c == "*" and nxt == "/":
                out[i] = out[i + 1] = " "
                in_block = False
                i += 2
                continue
            if c != "\n":
                out[i] = " "
        elif in_raw:
            if c == '"' and nxt == '"' and i + 2 < n and src[i + 2] == '"':
                out[i] = out[i + 1] = out[i + 2] = " "
                in_raw = False
                i += 3
                continue
            if c != "\n":
                out[i] = " "
        elif in_str:
            if c == "\\":
                out[i] = " "
                if nxt and nxt != "\n":
                    out[i + 1] = " "
                    i += 2
                    continue
            elif c == '"':
                in_str = False
            elif c != "\n":
                out[i] = " "
        else:
            if c == "/" and nxt == "/":
                in_line = True
                out[i] = out[i + 1] = " "
                i += 2
                continue
            if c == "/" and nxt == "*":
                in_block = True
                out[i] = out[i + 1] = " "
                i += 2
                continue
            if c == '"' and nxt == '"' and i + 2 < n and src[i + 2] == '"':
                in_raw = True
                out[i] = out[i + 1] = out[i + 2] = " "
                i += 3
                continue
            if c == '"':
                in_str = True
                out[i] = " "
        i += 1
    return "".join(out)


def function_bodies(clean: str) -> list[tuple[str, int, int]]:
    """粗切出 (函数名, 起始行, 结束行)。按 `fun name(` 到下一个顶格 `}` 估。"""
    lines = clean.split("\n")
    out: list[tuple[str, int, int]] = []
    pat = re.compile(r"\bfun\s+(?:<[^>]*>\s*)?([A-Za-z_][A-Za-z0-9_]*)\s*\(")
    for i, ln in enumerate(lines):
        m = pat.search(ln)
        if not m:
            continue
        name = m.group(1)
        # 从 fun 所在行往下找到与函数同缩进的收尾 `}`;Kotlin 用 `}` 结尾。
        indent = len(ln) - len(ln.lstrip())
        end = i
        for j in range(i, len(lines)):
            cur = lines[j]
            if cur.strip() == "}" and (len(cur) - len(cur.lstrip())) <= indent:
                end = j
                break
        else:
            end = len(lines) - 1
        out.append((name, i, end))
    return out


def check_file(path: Path) -> list[str]:
    raw = path.read_text(encoding="utf-8", errors="replace")
    clean = strip_comments_and_strings(raw)
    lines = clean.split("\n")
    problems: list[str] = []
    rebuild_entry_functions: list[tuple[str, int]] = []

    for name, start, end in function_bodies(clean):
        body = "\n".join(lines[start:end + 1])

        # 只认真实调用:`session.attachSurface(` —— 带接收者的那种。
        # `fun attachSurface(` 是 MbRenderer 里的转发层定义,不是调用点。
        has_call = ATTACH_CALL in body
        if not has_call:
            continue

        # R1 只对"一个完整重建流程"生效。判据:
        #   ① 函数名就叫 rebuildSurface(唯一入口);或
        #   ② 函数体里自己也有 detachSurface(说明它想自己管拆建两头)。
        #
        # `EngineSurfaceView.attach()` 两类都不属于 —— 它是单一入口的后半段,
        # 拆由调用方 rebuildSurface 负责。把它判红就是误报。
        owns_full_cycle = (name == "rebuildSurface") or (DETACH_CALL in body)
        if owns_full_cycle:
            rebuild_entry_functions.append((name, start + 1))

        # R4:返回值不得丢弃(只查**调用**,不查函数定义)。
        for k in range(start, end + 1):
            ln = lines[k]
            if ATTACH_CALL not in ln:
                continue
            # 函数定义行 `fun attachSurface(...)` 不是调用点,跳过。
            if re.search(r"\bfun\s+" + re.escape(ATTACH_CALL[:-1]) + r"\s*\(", ln):
                continue
            stripped = ln.strip()
            before = stripped.split(ATTACH_CALL)[0]
            # 合规:`val built = session.attachSurface(...)` —— 赋值号在接收者之前。
            # 违规:`session.attachSurface(...)` 独自成句。
            if "=" not in before:
                problems.append(
                    f"{path}:{k+1}: [R4] `{ATTACH_CALL}` 的返回值被丢弃 —— "
                    f"建链失败与成功在下游就无法区分,建链失败会被记成\"已挂好\","
                    f"于是下一次 surface 事件被幂等判据挡掉、永远不重试。"
                )

        # R1:先拆后建(只查完整重建流程)。
        if owns_full_cycle:
            attach_lines = [k for k in range(start, end + 1) if ATTACH_CALL in lines[k]]
            if attach_lines:
                first_attach = attach_lines[0]
                detach_before = [
                    k for k in range(start, first_attach)
                    if DETACH_CALL in lines[k]
                ]
                if not detach_before:
                    problems.append(
                        f"{path}:{first_attach+1}: [R1] 函数 `{name}` 在建链之前没有 "
                        f"`{DETACH_CALL}` —— 旧交换链不会被销毁,它的颜色图/MS 图/深度图"
                        f"永久悬空(D1 的 4.2 GB),失效的 native_window_ 被 present 用到"
                        f"就是 D13 的空指针崩溃。"
                    )
                else:
                    last_detach = detach_before[-1]
                    for k in range(last_detach + 1, first_attach):
                        if BARE_RETURN.match(lines[k]):
                            problems.append(
                                f"{path}:{k+1}: [R1] `{DETACH_CALL}` 与 `{ATTACH_CALL}` "
                                f"之间有一条裸 `return` —— 早退会让本轮既不建也不拆,"
                                f"但调用方以为已经重建完了。这种\"半途撒手\"是 D1/D13 的温床。"
                            )

    # R2:禁止"尺寸未变就跳过重建"的分支。
    # 判据收紧:同一行里必须**同时**有 width 与 height 的比较,且有 return;
    # 或者紧随其后 3 行内出现裸 return。只出现变量名不算。
    for i, ln in enumerate(lines):
        if "surfaceWidth" not in ln or "surfaceHeight" not in ln:
            continue
        if "==" not in ln:
            continue
        same_line_return = "return" in ln
        nearby_bare = any(BARE_RETURN.match(lines[k]) for k in range(i, min(i + 4, len(lines))))
        if same_line_return or nearby_bare:
            problems.append(
                f"{path}:{i+1}: [R2] 出现\"尺寸未变就跳过重建\"的分支 —— "
                f"它只挡住尺寸不变这一种情况,尺寸一变照样建第二条链,"
                f"这正是 D1 的现形。重建必须无条件走单一入口。"
            )

    # R5:surfaceDestroyed / dispose 在线程没停干净时不得销毁 native 侧。
    #
    # 判据:这两个函数体内第一次出现 detachSurface( / session.destroy( 之前,
    # 必须有一个 `renderThread != null` 的守卫,并且守卫与销毁语句之间有一条
    # 裸 `return` —— 即"线程还在就提前返回,不往下销毁"。
    for name, start, end in function_bodies(clean):
        if name not in ("surfaceDestroyed", "dispose"):
            continue
        destroy_lines = [
            k for k in range(start, end + 1)
            if DETACH_CALL in lines[k] or "session.destroy(" in lines[k]
        ]
        if not destroy_lines:
            continue
        first_destroy = destroy_lines[0]
        guard = None
        for k in range(start, first_destroy):
            if "renderThread != null" in lines[k]:
                guard = k
        if guard is None or not any(
            BARE_RETURN.match(lines[k]) for k in range(guard + 1, first_destroy)
        ):
            problems.append(
                f"{path}:{first_destroy+1}: [R5] 函数 `{name}` 在销毁 native 侧之前"
                f"没有 `renderThread != null` + 早退守卫 —— 渲染线程卡在 present 时"
                f"销毁交换链/窗口会让它 use-after-free(D13)。"
            )

    # R6:同一 Surface 上不得重建交换链。
    #
    # 真机 XCD1205AF826201978（Mali-G57, Android 14）实测：同一 Surface 上
    # 销毁/重建 VkSwapchainKHR 后，新链第一帧 present 必 SIGSEGV
    # （libui Fence::waitForever ← BufferQueueProducer::queueBuffer）。
    # 应用侧已排除 surface/旧链生存期、oldSwapchain 交接、延迟、image 数量；
    # 换一块 Surface 新建交换链则完全正常。所以：
    #   · 同一 Surface 的参数变化只允许 reconfigureSurface(（附件级重建）；
    #   · detach→attach 只允许出现在"Surface 身份变了"的路径上。
    if path.name == "EngineSurfaceView.kt":
        for name, start, end in function_bodies(clean):
            if name == "rebuildSurface":
                detach_at = [k for k in range(start, end + 1) if DETACH_CALL in lines[k]]
                if not detach_at:
                    continue
                first_detach = detach_at[0]
                if not any("reconfigureSurface(" in lines[k] for k in range(start, first_detach)):
                    problems.append(
                        f"{path}:{first_detach + 1}: [R6] `rebuildSurface` 在 "
                        f"`{DETACH_CALL}` 之前没有 `reconfigureSurface(` 分支 —— "
                        f"同一 Surface 上的 MSAA/参数变化会走 detach→attach，"
                        f"真机上重建交换链后第一帧 present 必崩。"
                    )
            if name in ("applyMsaa", "applyRenderScale"):
                for k in range(start, end + 1):
                    if DETACH_CALL in lines[k]:
                        problems.append(
                            f"{path}:{k + 1}: [R6] 函数 `{name}` 里直接调用了 "
                            f"`{DETACH_CALL}` —— 必须交给 `rebuildSurface()` 的 "
                            f"`reconfigureSurface(` 分支，禁止自己 detach→attach。"
                        )

    # R3:建链调用点必须收敛到一处。
    if path.name == "EngineSurfaceView.kt" and len(rebuild_entry_functions) > 1:
        where = ", ".join(f"`{n}`(第 {l} 行)" for n, l in rebuild_entry_functions)
        problems.append(
            f"{path}: [R3] 有 {len(rebuild_entry_functions)} 个函数在管重建: {where} —— "
            f"重建交换链必须收敛成单一入口(rebuildSurface)。每多一处手抄,"
            f"就多一处会忘记 detach 的地方。"
        )
    return problems


def main() -> int:
    files = kotlin_files()
    if not files:
        print(f"[D1D13] 扫描失败: {KOTLIN_ROOT} 下没有 Kotlin 源码 —— "
              f"路径不对时门控必须报错,不能静默通过。")
        return 1

    problems: list[str] = []
    for f in files:
        problems.extend(check_file(f))

    if problems:
        print(f"[D1D13] 失败: {len(problems)} 处违反「先拆后建 + 单一入口」")
        for p in problems:
            print("  " + p)
        return 1

    print(f"[D1D13] OK 交换链重建/销毁路径已收敛: 扫描 {len(files)} 个 Kotlin 文件,")
    print("[D1D13]    未发现\"建新链不拆旧链\"、\"按尺寸跳过重建\"、\"多处置建链\"、")
    print("[D1D13]    \"丢弃 attachSurface 返回值\"、\"线程未退出就销毁\" 六类问题。")
    return 0


if __name__ == "__main__":
    sys.exit(main())
