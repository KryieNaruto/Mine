# MagicBlocks —— blocks-sim 确定性校验（CMake script 模式）
#
# 跑两次同一份意图脚本，要求：
#   1) 两次产出的 PNG **逐字节相同**（design §9.2「录制 vs 回放」判据）；
#   2) 产出与仓库里的 golden 也逐字节相同（防止"稳定地画错了"）。
#
# 为什么不用 `--output x.png` 两个 CTest 再比：那需要 shell 与 diff 工具，
# 在 Windows/MinGW/Android 三套工具链上写法各不相同。用 cmake -P 最省事。

function(run_sim cli script out)
  execute_process(
    COMMAND "${cli}" blocks-sim --width 640 --height 400 --script "${script}" --output "${out}"
    RESULT_VARIABLE rc
    OUTPUT_VARIABLE so
    ERROR_VARIABLE se)
  if(NOT rc EQUAL 0)
    message(FATAL_ERROR "blocks-sim 失败(rc=${rc})\nstdout:\n${so}\nstderr:\n${se}")
  endif()
  if(NOT EXISTS "${out}")
    message(FATAL_ERROR "blocks-sim 声称成功但没有写出 ${out}")
  endif()
endfunction()

run_sim("${CLI}" "${SCRIPT}" "${OUTA}")
run_sim("${CLI}" "${SCRIPT}" "${OUTB}")

file(SHA256 "${OUTA}" hA)
file(SHA256 "${OUTB}" hB)
if(NOT hA STREQUAL hB)
  message(FATAL_ERROR "两次运行结果不一致（不确定性）：\n  ${hA}\n  ${hB}")
endif()

if(EXISTS "${GOLDEN}")
  file(SHA256 "${GOLDEN}" hG)
  if(NOT hA STREQUAL hG)
    message(FATAL_ERROR
      "产出与 golden 不一致：\n  got    ${hA}\n  golden ${hG}\n"
      "若这是**有意的**交互/渲染改动，请同时更新 tests/data/golden_blocks.png。")
  endif()
  message(STATUS "blocks-sim 确定性与 golden 均一致: ${hA}")
else()
  # ⚠️ 这里以前是 `message(STATUS "...（未找到 golden，跳过比对）")` —— 一个**恒真守卫**：
  # 守卫真正的守护对象就是 golden，而 golden 一消失它自己就闭嘴，于是测试照样 PASS。
  # 2026-11-17 实测：`-DGOLDEN=<不存在的路径>` 跑本脚本 → exit 0 / "确定性一致"。
  # 判据必须是「golden 不存在 = 失败」：这条用例的全部意义是"产出与仓库里的 golden 相同"，
  # golden 没了就没有判据，没有判据的绿色等于假绿。
  # 如果 golden 是有意删的，应当连同这条 CTest 一起删 —— 那个动作在 diff 里看得见。
  message(FATAL_ERROR
    "golden 不存在，无法完成比对：${GOLDEN}\n"
    "  · 若是路径写错：修 CMakeLists 里的 -DGOLDEN。\n"
    "  · 若是 golden 被删/改名：把它补回来；**删掉 golden 不等于测试通过**。\n"
    "  · 若是有意废弃这条用例：请连同 magicblocks_blocks_sim_deterministic 一起删，"
    "不要留一条没有判据的绿色。")
endif()
