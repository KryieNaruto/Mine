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
  message(STATUS "blocks-sim 确定性一致: ${hA}（未找到 golden，跳过比对）")
endif()
