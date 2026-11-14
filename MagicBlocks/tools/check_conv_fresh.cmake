# 检查转换器源码是否比**当前构建实际消费的** .slang 产物更新，更新就硬失败并提示重跑。
#
# 为什么需要这个（一次真实的全团队阻塞）：
#   `mb_glsl2slang` 是**独立可执行文件**，不是 mb_shader_tool 的一部分；
#   `mb_shaders` 目标消费的是**已提交的 shaders/slang/*.slang 成品**，
#   构建期**不会**跑转换器。于是出现这种情况：
#     转换器源码改了、也重编了 → 但没人重跑转换 → .slang 还是旧的
#     → 构建成功（用的旧产物），或者构建失败（旧的 .slang 与新的头契约不符）。
#   两种都是沉默的：前者更危险，因为"构建通过"给了虚假信心。
#
# 为什么用 mtime 检查而不是把转换器接进构建图：
#   接进去意味着每次构建都跑 24 个文件的转换，拖慢增量构建；
#   而这个坑的本质是"忘了手动跑一步"，一条检查就能精确拦住，成本接近零。
#
# ★ 只检查**当前模式实际消费的产物**（由调用方通过 -DMODE 指定），不扫全部。
#   原因是一次真实误报：shaders/slang/ 下同时存在两套产物（24 个单文件 + 6 个模块），
#   当时构建用单文件那套，但检查把两套都算了，于是模块产物被重生成后单文件仍报过期,
#   提示与实际要跑的命令对不上 —— **误导性提示比没有提示更坏**。
#
# 用法：
#   cmake -DTOOL_SRC=<mb_glsl2slang.cpp> -DOUT_DIR=<shaders/slang> \
#         -DMODE=<per-file|modules> -DSTREAM_TYPES=<v=MeshVert,i=InstAttr> \
#         -P check_conv_fresh.cmake
#   MODE=per-file : 消费 <name>.<stage>.slang（每个文件一个 main 入口）
#   MODE=modules  : 消费 <group>.slang + common/types.slang（一个模块多个具名入口）
# 退出码 0 = 新鲜；1 = 过期（并打印与该模式匹配的补救命令）。

if(NOT DEFINED TOOL_SRC OR NOT DEFINED OUT_DIR)
  message(FATAL_ERROR "check_conv_fresh.cmake 需要 -DTOOL_SRC= 和 -DOUT_DIR=")
endif()
if(NOT DEFINED MODE)
  message(FATAL_ERROR "check_conv_fresh.cmake 需要 -DMODE=per-file 或 -DMODE=modules")
endif()

if(NOT EXISTS "${TOOL_SRC}")
  message(FATAL_ERROR "转换器源码不存在: ${TOOL_SRC}")
endif()

file(GLOB _all "${OUT_DIR}/*.slang" "${OUT_DIR}/common/*.slang")

# 按模式挑出**当前构建真正会读**的那些文件。
set(_outputs)
foreach(_f ${_all})
  get_filename_component(_name "${_f}" NAME)
  if(MODE STREQUAL "modules")
    # 模块模式：<group>.slang（无 .vert./.frag. 中缀）与 common/types.slang
    if(_name MATCHES "\\.vert\\.slang$" OR _name MATCHES "\\.frag\\.slang$")
      # 单文件产物，模块构建不消费
    else()
      list(APPEND _outputs "${_f}")
    endif()
  elseif(MODE STREQUAL "per-file")
    # 单文件模式：<name>.<stage>.slang 与 common/types.slang
    # （模块产物不含中缀，单文件构建不消费）
    if(_name MATCHES "\\.vert\\.slang$" OR _name MATCHES "\\.frag\\.slang$" OR _name STREQUAL "types.slang")
      list(APPEND _outputs "${_f}")
    endif()
  else()
    message(FATAL_ERROR "未知 MODE='${MODE}'（只支持 per-file / modules）")
  endif()
endforeach()

if(NOT _outputs)
  # 当前模式还没有任何产物 = 还没生成过，不算"过期"，交给正常构建流程报错。
  return()
endif()

file(TIMESTAMP "${TOOL_SRC}" _src_time "%Y%m%d%H%M%S")

set(_stale)
foreach(_f ${_outputs})
  file(TIMESTAMP "${_f}" _out_time "%Y%m%d%H%M%S")
  if(_out_time LESS _src_time)
    get_filename_component(_name "${_f}" NAME)
    list(APPEND _stale "${_name}")
  endif()
endforeach()

if(_stale)
  list(LENGTH _stale _n)
  list(JOIN _stale ", " _names)

  # ★ 补救命令按**实际模式**生成，不硬编码。硬编码一条与当前模式不符的命令,
  #   会比不提示更坏 —— 它会让人跑错方向，然后以为是别的问题。
  if(MODE STREQUAL "modules")
    set(_cmd "  <build-dir>/mb_glsl2slang.exe --module-dir <repo>/MagicBlocks/shaders/slang \\\n"
             "      --shader-dir <repo>/MagicBlocks/shaders \\\n"
             "      --stream-type ${STREAM_TYPES}")
  else()
    set(_cmd "  <build-dir>/mb_glsl2slang.exe --out-dir <repo>/MagicBlocks/shaders/slang <24 个 .vert/.frag>")
  endif()

  message(FATAL_ERROR
    "转换器源码比 ${_n} 个 .slang 产物新（当前构建模式：${MODE}），构建会用到过期产物：\n"
    "  源码:  ${TOOL_SRC}\n"
    "  过期:  ${_names}\n"
    "\n"
    "mb_glsl2slang 是独立可执行文件，构建期不会自动运行它。请手动重跑：\n"
    "${_cmd}")
endif()
