cmake_minimum_required(VERSION 3.22)
project(MagicBlocks C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

if(MSVC)
  # 源码含中文注释;MSVC 默认按系统代码页(中文 Windows 为 936/GBK)解读,非 ASCII 字节
  # 会把字符串字面量拆散(C2001/C2143)。/utf-8 与 GCC/Clang 默认行为对齐。
  add_compile_options(/utf-8)
endif()

# 池根:优先取缓存变量,否则推导 MINE_ROOT
set(MINE_ROOT "$ENV{MINE_ROOT}" CACHE PATH "Mine workspace root")
if(NOT MINE_ROOT)
  set(MINE_ROOT "${CMAKE_CURRENT_LIST_DIR}/..")
endif()

# 变体解析:CMAKE_BUILD_TYPE(单配置生成器)→ 池产物子目录(release/debug)。
# 多配置生成器(VS)下 CMAKE_BUILD_TYPE 恒空,按 CMAKE_CONFIGURATION_TYPES 识别。
string(TOLOWER "${CMAKE_BUILD_TYPE}" _variant)
if(NOT _variant)
  string(TOLOWER "${CMAKE_CONFIGURATION_TYPES}" _variant)
endif()
if(NOT _variant)
  set(_variant "release")
endif()
file(GLOB _pool_dirs LIST_DIRECTORIES true "${MINE_ROOT}/third_party/_install/*/${_variant}")
list(APPEND CMAKE_PREFIX_PATH ${_pool_dirs})

# CONFIG 模式 find_package 只认池前缀:关掉 PATH 派生/环境/系统/注册表几条旁路,
# 防止误命中系统里的同名包(与 EasyPainter 同口径)。
set(_pool_only
  NO_CMAKE_ENVIRONMENT_PATH
  NO_SYSTEM_ENVIRONMENT_PATH
  NO_CMAKE_SYSTEM_PATH
  NO_CMAKE_PACKAGE_REGISTRY
  NO_CMAKE_SYSTEM_PACKAGE_REGISTRY)

find_package(Python3 REQUIRED COMPONENTS Interpreter)
# Android 交叉编译：不构建测试、不用 find_package(Vulkan)（Vulkan 头在 NDK sysroot 里）。
option(MB_BUILD_TESTS "构建单元测试（Android 交叉编译时关掉）" ON)
if(ANDROID)
  set(MB_BUILD_TESTS OFF CACHE BOOL "" FORCE)
endif()

# 池里 googletest 导出的是 GTest CONFIG 包,target 为 GTest::gtest / GTest::gtest_main
if(MB_BUILD_TESTS)
  find_package(GTest CONFIG REQUIRED ${_pool_only})
endif()
if(NOT ANDROID)
  find_package(Vulkan REQUIRED)
endif()

# --- VMA v3.5.0(spec C7 / M1 的唯一分配器实现) ---
# 纯头文件库:池里只产出 include/vk_mem_alloc.h,没有 CMake 包。
# 约定:只有 src/backend/vulkan/vulkan_allocator.cpp 可以 include 它(门控 G4 断言),
# 且 VMA_IMPLEMENTATION 也必须只在该 TU 定义 —— 这里只把 include 路径给出去。
set(MB_VMA_INCLUDE "${MINE_ROOT}/third_party/_install/vma-v3.5.0/${_variant}/include")
if(NOT EXISTS "${MB_VMA_INCLUDE}/vk_mem_alloc.h")
  message(FATAL_ERROR "缺少 VMA 头:${MB_VMA_INCLUDE}/vk_mem_alloc.h\n"
                      "先运行 tools/build-deps.py --variant ${_variant} 产出 vma-v3.5.0")
endif()
message(STATUS "MagicBlocks: variant=${_variant} vma=${MB_VMA_INCLUDE}")

# --- shader:GLSL → (构建期) Slang → SPIR-V + 反射 → 内嵌 C++ 头 ---
#
# 只有 Vertex / Fragment 两种 stage(G1:禁止几何着色器)。
#
# 为什么改成 Slang 而不是继续用 glslc:
#   glslc 只给出 SPIR-V,顶点布局/描述符绑定只能靠在 C++ 里手写常量维护 ——
#   早就出现过"手写的 48B 步长 vs 立方体 36B 顶点"对不上、几何炸开的事故。
#   Slang 自带反射,可以让 toolchain 从 shader 源直接输出**真值**。
#
# 为什么反射必须在**构建期**算完、把结果烤成头文件:
#   Android NDK 里没有 slangc / slang.dll / slang.lib,设备端做不了反射。
#   两端共读同一份构建期产物,是唯一可行形态。
#
# 数据流(two-step,刻意不做成"一步到底"):
#   1. 源 GLSL(shaders/*.vert|frag) --mb_glsl2slang(host)--> shaders/slang/*.slang
#      这一步是**一次性迁移**产物,已入库;构建时只在源更新时才重跑。
#      保留 .slang 文本是为了让迁移规则可逐条 review —— 黑盒转换不可接受。
#   2. shaders/slang/*.slang --mb_shader_tool(host, in-process Slang)-->
#        ${CMAKE_CURRENT_BINARY_DIR}/magicblocks_shaders.h          (SPIR-V 内嵌,符号名契约不变)
#        ${CMAKE_CURRENT_BINARY_DIR}/magicblocks_shader_reflection.h (反射真值)
#
# 两个工具都**只在 host 构建**(它们链接 host 的 slang.lib)。Android 交叉编译时
# 不能在同一个 CMake 工程里直接编它们 —— 交叉工具链会把你导向 NDK 的目标编译器。
# 因此约定:Android 侧**只消费**已经生成好的两个头文件(由 host 构建产物提供),
# 见 MB_PREGENERATED_SHADER_HEADER 的说明。
set(MB_SHADER_DIR "${CMAKE_CURRENT_SOURCE_DIR}/shaders")
set(MB_SLANG_DIR "${MB_SHADER_DIR}/slang")
set(MB_TOOLS_DIR "${CMAKE_CURRENT_SOURCE_DIR}/tools")

# cube.* 是 demo 用着色器（不属于 SDK 的任何层），证明 L0~L3 已能渲染透视 3D。
# l3_scene_textured.* 是 P0 纹理采样通道用的一对（F-ST 印章：颜色+深度双贴图）。
#
# ★ 已迁移到「一个 .slang = 一条渲染风格管线」的模块形态：
#   每个 .slang 同时容纳该管线的 VS 与 FS 入口，用 [shader("vertex")] /
#   [shader("fragment")] 标注。24 个 shader 收敛成 6 个模块。
#   入口名带模块前缀（l3SceneVS / skyFS …），因此一个模块里的多个入口
#   天然拥有互不冲突的 C++ 符号名（mb_shader_tool 按入口名出符号）。
#
# 入口规格："<相对 MB_SLANG_DIR 的路径>:<stage>:<entry>"
#   scene.slang   : L3 场景（平涂 + 纹理印章）        4 入口
#   pbr.slang     : 移动端 PBR                        2 入口
#   sky.slang     : 天空盒                            2 入口
#   overlay.slang : UI 叠加层 / 2D 叠加 / 描边条      6 入口
#   screen.slang  : 全屏三角形 / L2 场景              4 入口
#   debug.slang   : 立方体 / 像素回归 / 纯色          6 入口
#   ubo_probe.slang: 参数类常数走 UBO 的通道探针       2 入口 (t26)
set(MB_SHADER_SPECS
  "scene.slang:vertex:l3SceneVS"
  "scene.slang:fragment:l3SceneFS"
  "scene.slang:vertex:l3SceneTexturedVS"
  "scene.slang:fragment:l3SceneTexturedFS"

  "pbr.slang:vertex:pbrSceneVS"
  "pbr.slang:fragment:pbrSceneFS"

  "sky.slang:vertex:skyVS"
  "sky.slang:fragment:skyFS"

  "overlay.slang:vertex:uiOverlayVS"
  "overlay.slang:fragment:uiOverlayFS"
  "overlay.slang:vertex:overlay2dVS"
  "overlay.slang:fragment:overlay2dFS"
  "overlay.slang:vertex:strokeRibbonVS"
  "overlay.slang:fragment:strokeRibbonFS"

  "screen.slang:vertex:fullscreenVS"
  "screen.slang:fragment:fullscreenFS"
  "screen.slang:vertex:l2SceneVS"
  "screen.slang:fragment:l2SceneFS"

  "debug.slang:vertex:cubeVS"
  "debug.slang:fragment:cubeFS"
  "debug.slang:vertex:pixelRegressionVS"
  "debug.slang:fragment:pixelRegressionFS"
  "debug.slang:vertex:solidVS"
  "debug.slang:fragment:solidFS"

  # t26:参数类常数走 uniform buffer 的**通道探针**(用户裁定 #3)。
  # 不服务任何真实渲染路径 —— 它存在的唯一理由是让"参数 → UBO → GPU"这条路
  # 有一支可以被像素值断言的 shader,而不是只证明"layout 能建出来"。
  "ubo_probe.slang:vertex:uboProbeVS"
  "ubo_probe.slang:fragment:uboProbeFS"
)

# 转换器产物模式，必须与 MB_SHADER_SPECS 指向的那一代产物一致：
#   per-file : <name>.<stage>.slang，一文件一入口（main）
#   modules  : <group>.slang，一模块多具名入口
#
# ★ 从 MB_SHADER_SPECS 推导，不让人手动填第二遍。
#   手填的第二处必然与第一处不同步，而不同步的表现是"检查通过但构建用了错的产物"，
#   正是 tools/check_conv_fresh.cmake 要防的那类沉默错误在更高一层的重演。
#   判据：spec 的文件名是否含 ".vert.slang" / ".frag.slang"。
#   两代混用是错误状态（会各生成一份 SPIR-V、符号名可能撞），直接硬失败。
set(MB_CONV_MODE "")
set(_mb_perfile_hits 0)
set(_mb_module_hits 0)
foreach(_spec ${MB_SHADER_SPECS})
  if(_spec MATCHES "^(.*/)?[^/:]+\\.(vert|frag)\\.slang:")
    math(EXPR _mb_perfile_hits "${_mb_perfile_hits} + 1")
  else()
    math(EXPR _mb_module_hits "${_mb_module_hits} + 1")
  endif()
endforeach()
if(_mb_perfile_hits GREATER 0 AND _mb_module_hits GREATER 0)
  message(FATAL_ERROR
    "MB_SHADER_SPECS 混用了两代 .slang 产物（per-file ${_mb_perfile_hits} 条 / "
    "modules ${_mb_module_hits} 条）。两代并存会各生成一份 SPIR-V 且符号名可能相撞。"
    "请让全部 spec 指向同一代产物，并删除另一代的 .slang 文件。")
elseif(_mb_perfile_hits GREATER 0)
  set(MB_CONV_MODE "per-file")
else()
  set(MB_CONV_MODE "modules")
endif()
message(STATUS "MagicBlocks: 转换器模式 ${MB_CONV_MODE}（${_mb_perfile_hits} per-file / ${_mb_module_hits} modules）")


# 顶点流类型映射（仅 modules 模式的转换器需要；per-file 模式下不参与）。
# 形式 "v=<MeshVert>,i=<InstAttr>"：告诉转换器按哪些名字切分流参数。
set(MB_STREAM_TYPES "v=MeshVert,i=InstAttr")

set(MB_SHADER_HEADER "${CMAKE_CURRENT_BINARY_DIR}/magicblocks_shaders.h")
set(MB_REFLECTION_HEADER "${CMAKE_CURRENT_BINARY_DIR}/magicblocks_shader_reflection.h")

# --- Android:不编工具,直接消费 host 预生成的头 ---
#
# NDK 里没有 slangc/slang.dll/slang.lib,设备端做不了反射;所以在 host 上把反射
# 算好、把结果烤成头文件,Android 侧只 include 它。这不是"降级",而是这个约束下
# 唯一成立的形态:反射的**输入**是 shader 源,源不变则结果不变,天然可缓存。
#
# 头文件放仓库内(shaders/generated/),随源码一起提交,保证:
#   - APK 里不会带 slang 二进制(体积 + 许可都干净)
#   - 没有 Vulkan SDK 的构建机上也能编 Android
#   - 生成物可 diff、可 review(与 .slang 源一起构成可审计契约)
set(MB_GENERATED_DIR "${MB_SHADER_DIR}/generated")
if(ANDROID)
  set(MB_SHADER_HEADER "${MB_GENERATED_DIR}/magicblocks_shaders.h")
  set(MB_REFLECTION_HEADER "${MB_GENERATED_DIR}/magicblocks_shader_reflection.h")
  foreach(_h ${MB_SHADER_HEADER} ${MB_REFLECTION_HEADER})
    if(NOT EXISTS "${_h}")
      message(FATAL_ERROR
        "缺少预生成的 shader 头:${_h}\n"
        "Android 构建不编译 mb_shader_tool(NDK 里没有 Slang)。请在 host 上先跑:\n"
        "  cmake --build <host-build-dir> --target mb_shaders\n"
        "它会把两个头生成到 MagicBlocks/shaders/generated/,再回来编 Android。")
    endif()
  endforeach()
  message(STATUS "MagicBlocks: Android 使用预生成 shader 头 ${MB_GENERATED_DIR}")
  add_custom_target(mb_shaders)
else()
  # --- host:构建期工具 mb_shader_tool,链接 host 的 slang.lib ---
  set(MB_SLANG_ROOT "" CACHE PATH "Slang SDK 根目录(含 Bin/slang.dll、Include/slang、Lib/slang.lib)")
  if(NOT MB_SLANG_ROOT)
    if(DEFINED ENV{VULKAN_SDK})
      set(MB_SLANG_ROOT "$ENV{VULKAN_SDK}")
    endif()
  endif()
  if(NOT MB_SLANG_ROOT OR NOT EXISTS "${MB_SLANG_ROOT}/Include/slang/slang.h")
    message(FATAL_ERROR
      "找不到 Slang SDK:MB_SLANG_ROOT='${MB_SLANG_ROOT}'\n"
      "需要 <root>/Include/slang/slang.h、<root>/Lib/slang.lib、<root>/Bin/slang.dll。\n"
      "Vulkan SDK 1.4+ 自带 slang;可用 -DMB_SLANG_ROOT=<VulkanSDK 路径> 指定。")
  endif()
  message(STATUS "MagicBlocks: slang=${MB_SLANG_ROOT}")

  # 生成物落到 shaders/generated/,与 Android 侧消费的是同一路径 ——
  # host 编一次、Android 直接用,不存在"两边各烤一份可能不一致"的窗口。
  set(MB_SHADER_HEADER "${MB_GENERATED_DIR}/magicblocks_shaders.h")
  set(MB_REFLECTION_HEADER "${MB_GENERATED_DIR}/magicblocks_shader_reflection.h")

  add_executable(mb_shader_tool "${MB_TOOLS_DIR}/mb_shader_tool.cpp")
  # t52-D5:工具现在直接 #include 真实的 CPU 顶点结构体头文件(mesh.h / overlay2d.h /
  # painter.h / batch.h),用 sizeof / offsetof 取真值 —— 不再自己手抄一份字段台账。
  # 这些头是 G3 保证的"零 Vk*"层(include/magicblocks/{primitives,resources}),
  # host 侧编译不需要 Vulkan SDK,所以工具可以直接吃它们。
  target_include_directories(mb_shader_tool PRIVATE
    "${MB_SLANG_ROOT}/Include/slang"
    "${CMAKE_CURRENT_SOURCE_DIR}/include")
  target_compile_features(mb_shader_tool PRIVATE cxx_std_20)
  if(MSVC)
    target_compile_options(mb_shader_tool PRIVATE /utf-8 /EHsc)
  endif()
  target_link_libraries(mb_shader_tool PRIVATE "${MB_SLANG_ROOT}/Lib/slang.lib")
  # 运行期要能找到 slang.dll(Windows 上不在同目录会直接 0xC0000135)
  if(WIN32)
    add_custom_command(TARGET mb_shader_tool POST_BUILD
      COMMAND ${CMAKE_COMMAND} -E copy_if_different
              "${MB_SLANG_ROOT}/Bin/slang.dll" "$<TARGET_FILE_DIR:mb_shader_tool>/slang.dll"
      VERBATIM)
  endif()

  # 反射头依赖"所有 .slang"。用显式 DEPENDS 而不是依赖目录内容 ——
  # 依赖目录不会因内容变化触发重跑,这类坑很难查。
  set(MB_SLANG_SOURCES)
  foreach(_spec ${MB_SHADER_SPECS})
    string(REGEX REPLACE ":.*$" "" _rel "${_spec}")
    list(APPEND MB_SLANG_SOURCES "${MB_SLANG_DIR}/${_rel}")
  endforeach()

  # 两个头是**消费方 .cpp 直接 #include** 的文件，而它们又是构建期才生成的。
  # 这件事在本项目踩过两次坑，都写在这里，别删：
  #   1) 头在首次生成前 MSVC 扫不到（/showIncludes 只有头存在时才有那条记录）；
  #   2) 头生成后，ninja 的 .ninja_deps 里这条 .cpp 记录实测是 "#deps 0" ——
  #      文件级依赖**根本没进图**，于是头重生成后使用方不重编。表现是：反射头
  #      换成新内容，magicblocks-cube-demo 里内嵌的仍是旧 SPIR-V（1.4），
  #      只有运行期 spirv-val 才炸，删掉 exe 才暴露。
  # 所以顺序与重编都不能靠扫描器，必须显式声明（见下面 mb_shader_headers）。
  # ★ 防坑检查：转换器源码比 .slang 产物新 → 硬失败，提示重跑。
  #
  # 背景（一次真实的全团队阻塞）：mb_glsl2slang 是独立可执行文件，不在构建图里；
  # mb_shaders 消费的是已提交的 .slang 成品。所以"改了转换器源码但没重跑转换"
  # 会让构建用旧产物 —— 更糟的是构建**照样成功**，给人虚假信心。
  # 详见 tools/check_conv_fresh.cmake 的文件头。
  #
  # 用 target 而不是 add_custom_command(OUTPUT ...)：后者需要产物才能挂依赖，
  # 而这里要的是"每次 mb_shaders 之前都查一遍"，与产物是否存在无关。
  add_custom_target(mb_check_converter
    COMMAND ${CMAKE_COMMAND}
            -DTOOL_SRC=${MB_TOOLS_DIR}/mb_glsl2slang.cpp
            -DOUT_DIR=${MB_SLANG_DIR}
            -DMODE=${MB_CONV_MODE}
            -DSTREAM_TYPES=${MB_STREAM_TYPES}
            -P ${MB_TOOLS_DIR}/check_conv_fresh.cmake
    COMMENT "检查 mb_glsl2slang 产物是否过期"
    VERBATIM)

  add_custom_command(
    OUTPUT ${MB_SHADER_HEADER} ${MB_REFLECTION_HEADER}
    COMMAND mb_shader_tool
            --out-shaders ${MB_SHADER_HEADER}
            --out-reflection ${MB_REFLECTION_HEADER}
            --source-root ${MB_SLANG_DIR}
            ${MB_SHADER_SPECS}
    DEPENDS mb_shader_tool ${MB_SLANG_SOURCES} "${MB_TOOLS_DIR}/mb_shader_tool.cpp"
    COMMENT "Slang 编译 + 反射:${MB_GENERATED_DIR}"
    VERBATIM)
  add_custom_target(mb_shaders DEPENDS ${MB_SHADER_HEADER} ${MB_REFLECTION_HEADER})
  # 恢复挂载（2026-11-13 收工）：转换器已冻结，迁移期结束。
  #
  # 这一行不是"锦上添花"，它拦的是一类**构建照样成功**的静默错误：
  # 改了转换器源码 → 重编了转换器 → 但没重跑转换 → mb_shaders 拿旧 .slang
  # 去编 → 产物里的东西和源码里的规则对不上，而构建报成功。
  # 本次规则 I 改载体时就真的踩到一次：.slang 停在 20:50，转换器是 22:11 才编的，
  # 构建"通过"但 skyVS 仍是 push=4B/streams=0 的旧契约。
  add_dependencies(mb_shaders mb_check_converter)
endif()

# 谁 include 这两个 shader 头，就得先有它们、并且头一变就要重编。
# include 目录、构建顺序、重编触发三件事都收在这一个 INTERFACE 目标里，
# 使用方只需要 mb_use_shader_headers(<target>)。
add_library(mb_shader_headers INTERFACE)
target_include_directories(mb_shader_headers INTERFACE "${MB_GENERATED_DIR}")
if(TARGET mb_shaders)
  add_dependencies(mb_shader_headers mb_shaders)
  # ★ 把头本身当成使用方的**源文件**列进去。这一条是唯一能在 ninja 里"让头变成
  #   使用方的输入"的写法：add_dependencies 只表达"先构建谁"，不表达"谁比谁新"；
  #   而扫描器那条路已经证明不可靠（见上面 do-not-delete 的说明）。
  #   副作用为零：.h 不会被编译，也不会被塞进静态库的接口头集合。
  set(MB_SHADER_HEADER_FILES ${MB_SHADER_HEADER} ${MB_REFLECTION_HEADER})
  set_source_files_properties(${MB_SHADER_HEADER_FILES} PROPERTIES
    HEADER_FILE_ONLY ON
    GENERATED ON)
endif()

# 把 mb_shader_headers 挂到某个 target 上。PUBLIC：include 目录要传给它的
# 下游（magicblocks → 各 CLI 的 .cpp 也直接 #include 这两个头）。
function(mb_use_shader_headers target)
  target_link_libraries(${target} PUBLIC mb_shader_headers)
  if(TARGET mb_shaders)
    add_dependencies(${target} mb_shaders)
  endif()
endfunction()

# --- magicblocks:渲染引擎 SDK 核心库(本轮只有 L0 device/ + Vulkan 后端) ---
#
# 平台 surface TU:按 OS 选编实际实现;另一侧的 *_stub.cpp 提供"本平台不支持"的
# 同签名定义,这样 VulkanSwapchain::init() 不需要 #if,也不会出现未解析符号。
set(MB_SURFACE_SRC)
if(ANDROID)
  # Android：真实 Android surface + 另两个平台的 stub（保证符号齐全）
  set(MB_SURFACE_SRC
    src/backend/vulkan/vulkan_swapchain_android.cpp
    src/backend/vulkan/vulkan_swapchain_android.h
    src/backend/vulkan/vulkan_swapchain_win32_stub.cpp
    src/backend/vulkan/vulkan_swapchain_xcb_stub.cpp)
elseif(WIN32)
  set(MB_SURFACE_SRC
    src/backend/vulkan/vulkan_swapchain_win32.cpp
    src/backend/vulkan/vulkan_swapchain_win32.h
    src/backend/vulkan/vulkan_swapchain_xcb_stub.cpp)
elseif(UNIX AND NOT APPLE)
  set(MB_SURFACE_SRC
    src/backend/vulkan/vulkan_swapchain_xcb.cpp
    src/backend/vulkan/vulkan_swapchain_xcb.h
    src/backend/vulkan/vulkan_swapchain_win32_stub.cpp)
endif()

add_library(magicblocks STATIC
  include/magicblocks/device/types.h
  include/magicblocks/device/result.h
  include/magicblocks/device/events.h
  include/magicblocks/device/lifecycle.h
  include/magicblocks/device/render_device.h
  include/magicblocks/device/swapchain.h
  include/magicblocks/device/render_target.h
  include/magicblocks/device/frame_sync.h
  include/magicblocks/resources/handles.h
  include/magicblocks/resources/memory.h
  include/magicblocks/resources/buffer.h
  include/magicblocks/resources/texture.h
  include/magicblocks/resources/pipeline.h
  include/magicblocks/resources/command.h
  # 命名槽位表(DescriptorSlot):additive 扩 X1 的单 binding 纹理数组模型,
  # 让 PBR/IBL 能把"天空盒 cube / 辐照度 cube / 预滤波 cube / BRDF LUT"分槽。
  include/magicblocks/resources/descriptor.h
  # L3:Radiance HDR(.hdr / RGBE)解码 —— 天空盒/PBR 的环境贴图来源
  include/magicblocks/resources/hdr_image.h
  # --- L2 场景层(spec §4 L2 S1-S9):公开头 ---
  include/magicblocks/scene/types.h
  include/magicblocks/scene/scene.h
  include/magicblocks/scene/submit_queue.h
  include/magicblocks/scene/render_graph.h
  include/magicblocks/scene/command_stream.h
  include/magicblocks/scene/feature.h
  include/magicblocks/scene/recorder.h
  # --- UI 消费层(spec ui-consumer-design §2):公开头 ---
  include/magicblocks/ui/types.h
  include/magicblocks/ui/sdk_stub.h
  include/magicblocks/ui/scene_stub.h
  include/magicblocks/ui/overlay.h
  include/magicblocks/ui/frame_renderer.h
  include/magicblocks/ui/input.h
  include/magicblocks/ui/hud.h
  include/magicblocks/ui/router.h
  include/magicblocks/ui/perf.h
  include/magicblocks/ui/frame_renderer.h
  include/magicblocks/ui/ui_app.h
  src/backend/vulkan/vk_common.h
  src/backend/vulkan/vulkan_instance.h
  src/backend/vulkan/vulkan_instance.cpp
  src/backend/vulkan/vulkan_device.cpp
  src/backend/vulkan/vulkan_target.h
  src/backend/vulkan/vulkan_target.cpp
  src/backend/vulkan/vulkan_allocator.h
  src/backend/vulkan/vulkan_allocator.cpp
  # L1 资源与命令对象层(spec R1-R5)
  src/backend/vulkan/vulkan_resource_common.h
  src/backend/vulkan/vulkan_resource_common.cpp
  src/backend/vulkan/vulkan_buffer.h
  src/backend/vulkan/vulkan_buffer.cpp
  src/backend/vulkan/vulkan_texture.h
  src/backend/vulkan/vulkan_texture.cpp
  # L1 立方体贴图(R1 扩展):纹理侧能力,命名中立,不含任何使用方语义
  src/backend/vulkan/vulkan_cubemap.h
  src/backend/vulkan/vulkan_cubemap.cpp
  src/backend/vulkan/vulkan_pipeline.h
  src/backend/vulkan/vulkan_pipeline.cpp
  # L1 t2:Shader 抽象的后端落点(不带 render pass 的管线 + 按 in-flight 槽位的描述符环)。
  # 头文件对上层只暴露 create_shader_program / shader_program_hash 两个不透明入口。
  src/backend/vulkan/vulkan_program.h
  src/backend/vulkan/vulkan_program.cpp
  # t2:render pass 形状/创建/共享缓存(原先藏在 vulkan_device_frame.cpp 的匿名命名空间里)。
  # 提出来是因为管线创建期也必须拿到提交期会用的**同一张** pass(见该头说明)。
  src/backend/vulkan/vulkan_pass.h
  src/backend/vulkan/vulkan_pass.cpp
  src/backend/vulkan/vulkan_command.h
  src/backend/vulkan/vulkan_command.cpp
  src/backend/vulkan/vulkan_frame_sync.h
  src/backend/vulkan/vulkan_frame_sync.cpp
  # L0 多帧并行同步核心:N 槽 image_available/render_finished 信号量 + submit fence +
  # 持久命令缓冲 + 帧内对象延迟销毁栈(取代 vulkan_render_device 里的 fence 轮转池)。
  src/backend/vulkan/vulkan_sync_core.h
  src/backend/vulkan/vulkan_sync_core.cpp
  src/backend/vulkan/vulkan_swapchain.h
  src/backend/vulkan/vulkan_swapchain.cpp
  src/backend/vulkan/vulkan_swapchain_android.cpp
  src/backend/vulkan/vulkan_swapchain_android.h
  src/backend/vulkan/vulkan_draw.h
  src/backend/vulkan/vulkan_draw.cpp
  src/backend/vulkan/vulkan_render_device.h
  src/backend/vulkan/vulkan_render_device.cpp
  # L3 设备帧提交器：把已录制的命令真正编码成 vkCmd* 并提交。
  src/backend/vulkan/vulkan_device_frame.h
  src/backend/vulkan/vulkan_device_frame.cpp
  # UI 叠加层后端(Vk* 只允许出现在 src/backend/**,门控 G3)
  src/backend/vulkan/vulkan_ui_overlay.h
  src/backend/vulkan/vulkan_ui_overlay.cpp
  # L2 场景层本体(不含任何 Vk* 符号;门控 G3 按 backend 之外零 Vk 扫)
  src/scene/scene_internal.h
  src/scene/command_stream.cpp
  src/scene/scene_impl.cpp
  src/scene/submit_queue_impl.cpp
  src/scene/render_graph_impl.cpp
  src/scene/feature_registry.cpp
  src/scene/recorder.cpp
  # L1 描述符槽位表的纯逻辑部分(校验/查找;与后端无关,故放在 resources 层)
  src/resources/descriptor.cpp
  # L3 Radiance HDR 解码(纯 CPU,零 Vk*;与资源层同处 L3)
  src/resources/hdr_image.cpp
  # L1 shader 反射契约: 构建期烘焙的顶点输入/描述符/push constant 表 + 校验器。
  # 表本体在 src/resources/shader_reflection_table.h(与 .cpp 同目录的私有头)。
  # 这一层是"顶点布局的机器可对账来源",取代各处手写 VertexLayout。
  src/resources/shader_reflection.cpp
  # L1 t2:Shader 抽象的纯逻辑部分(描述校验 / 计划 / 反射构建器 / 后端注入表)。
  # 零 Vk* —— G3 会扫这一层,任何 Vk 符号漏进去都会判红。
  src/resources/shader_program.cpp
  # UI 消费层本体(不含任何 Vk* 符号)
  src/ui/overlay_impl.h
  src/ui/overlay_renderer.cpp
  src/ui/hud.cpp
  src/ui/input_router.cpp
  src/ui/router.cpp
  src/ui/perf_governor.cpp
  src/ui/scene_frame.cpp
  src/ui/scene_sink_host.h
  src/ui/scene_sink_host.cpp
  src/ui/scene_offscreen.cpp
  src/ui/offscreen_target.h
  src/ui/ui_app_internal.h
  src/ui/ui_app.cpp
  ${MB_SURFACE_SRC}
  # L3 primitives 层本体（不含任何 Vk* 符号；门控 G3/G7/G8 按此目录扫）
  src/primitives/types.cpp
  src/primitives/camera.cpp
  src/primitives/shader_library.cpp
  src/primitives/material.cpp
  src/primitives/alloc.cpp
  src/primitives/batch.cpp
  src/primitives/mesh.cpp
  src/primitives/mesh_factory.cpp
  src/primitives/mesh_loader.cpp
  src/primitives/world_storage.h
  src/primitives/world.cpp
  src/primitives/painter.cpp
  src/primitives/primitive_renderer.cpp
  src/primitives/overlay2d.cpp
  src/primitives/picker.cpp
  src/primitives/gizmo.cpp
  # L3 方向背景(sky):相机朝向相关的通用原语(不含玩法语义)
  include/magicblocks/primitives/sky.h
  src/primitives/sky.cpp
  # L3 预设模型目录:扫描/加载/上传(模型名是数据,UI 不认识)
  include/magicblocks/primitives/model_catalog.h
  src/primitives/model_catalog.cpp
  # L3 世界网格:格点占用查询 + 沿 +Y 洪水找空位(总 spec P10,F-BL/F-VX/印章共用)
  include/magicblocks/primitives/world_grid.h
  src/primitives/world_grid.cpp
  # L3 基于图像的照明(IBL):漫反射辐照度/镜面预过滤/BRDF LUT 的 CPU 侧生成 + 上传
  include/magicblocks/primitives/ibl.h
  src/primitives/ibl.cpp
  # L3 等距柱状 HDR → 六面 RGBA8(天空盒/环境贴图的 HDR 来源)
  include/magicblocks/primitives/equirect.h
  src/primitives/equirect.cpp
  # L3 天空盒：HDR/六面 PNG → 显示贴图 + IBL 输入（唯一选源入口）
  include/magicblocks/primitives/sky_box.h
  src/primitives/sky_box.cpp
  # L3 材质预设集合:命名 PBR 预设 + 查询/校验/序列化(UI 材质面板的数据源)
  include/magicblocks/primitives/material_presets.h
  src/primitives/material_presets.cpp
  src/core/device_factory.cpp
  src/core/image_io.h
  src/core/image_io.cpp
  # L1: pipeline-factory indirection (G8) - plain value table, no backend/Vk symbols
  src/core/pipeline_factory_table.cpp
  # ---- L4 玩法层：魔法涂鸦(F-SK) ----
  src/features/sketch/sketch_document.cpp
  src/features/sketch/sketch_pipeline.cpp
  src/features/sketch/sketch_canvas.cpp
  # ---- L4 玩法层：魔法叠叠乐(F-VX) ----
  src/features/stack/block_set.cpp
  src/features/stack/block_brush.cpp
  src/features/stack/stack_render.cpp
  src/features/stack/grid_overlay.cpp
  src/features/stack/color_mode.cpp
  src/features/stack/shape_template.cpp
  src/features/stack/stack_command.cpp
  src/features/stack/stack_session.cpp
  # ---- L4 玩法层：魔法积木(F-BL) ----
  # 只依赖 L3 的 world_grid.h 取 Cell/GridSpec(design Q-BL-9),
  # 不依赖设备与相机,所以这些模块能脱离引擎做纯逻辑单测。
  src/features/blocks/block_document.cpp
  src/features/blocks/block_placement.cpp
  src/features/blocks/block_meshes.cpp
  src/features/blocks/block_scene.cpp
  src/features/blocks/block_render.cpp
  src/features/blocks/block_session.cpp)
target_include_directories(magicblocks PUBLIC include PRIVATE src ${CMAKE_CURRENT_BINARY_DIR} ${MB_VMA_INCLUDE})
# shader 头（magicblocks_shaders.h / magicblocks_shader_reflection.h）的消费者。
# PUBLIC：这两个头是被各 CLI 的 .cpp 直接 #include 的，库自己的 PRIVATE include
# 不会传给 exe；构建顺序与"头变了就重编"也随 INTERFACE 目标一起传播。
mb_use_shader_headers(magicblocks)
# Android：池里的 tess2 是 Windows 二进制，不能链进 arm64。直接从源码编。
if(ANDROID)
  set(_tess2_root "${MINE_ROOT}/third_party/_src/libtess2-v1.0.2")
  if(NOT EXISTS "${_tess2_root}/Source/tess.c")
    message(FATAL_ERROR "缺少 tess2 源码：${_tess2_root}/Source/tess.c")
  endif()
  add_library(tess2 STATIC
    "${_tess2_root}/Source/bucketalloc.c"
    "${_tess2_root}/Source/dict.c"
    "${_tess2_root}/Source/geom.c"
    "${_tess2_root}/Source/mesh.c"
    "${_tess2_root}/Source/priorityq.c"
    "${_tess2_root}/Source/sweep.c"
    "${_tess2_root}/Source/tess.c")
  target_include_directories(tess2 PUBLIC "${_tess2_root}/Include")
  set(_tess2_inc "${_tess2_root}/Include")
  set(_tess2_lib tess2)
endif()

# tess2：池里的 config 导出的 INTERFACE_INCLUDE_DIRECTORIES 是错的
#   <prefix>/lib/cmake/tess2/../../include == <prefix>/lib/include
# 而头文件实际在 <prefix>/include，CMake 会因 "non-existent path" 直接失败。
# 改为按池目录直接拼路径，不用 find_package。
# 另：mesh_factory.cpp 用 `#include <tesselator.h>`（尖括号），而池里的包把 include
# 目录标成 SYSTEM（生成 /external:I），MSVC 只在加 /external:anglebrackets 时
# 才搜 /external:I。所以这里加的是**普通 -I**。
if(NOT ANDROID)
  set(_tess2_inc "${MINE_ROOT}/third_party/_install/libtess2-v1.0.2/${_variant}/include")
  set(_tess2_lib "${MINE_ROOT}/third_party/_install/libtess2-v1.0.2/${_variant}/lib/tess2${CMAKE_STATIC_LIBRARY_SUFFIX}")
  if(NOT EXISTS "${_tess2_inc}/tesselator.h")
    message(FATAL_ERROR "缺少 tess2 头：${_tess2_inc}/tesselator.h\n")
  endif()
  if(NOT EXISTS "${_tess2_lib}")
    message(FATAL_ERROR "缺少 tess2 库：${_tess2_lib}\n")
  endif()
endif()

if(ANDROID)
  target_link_libraries(magicblocks PUBLIC vulkan PRIVATE ${_tess2_lib})
else()
  target_link_libraries(magicblocks PUBLIC Vulkan::Vulkan PRIVATE ${_tess2_lib})
endif()
target_include_directories(magicblocks PRIVATE ${_tess2_inc})

# 平台 surface:VK_USE_PLATFORM_* 决定实例层追加哪个 surface 扩展
if(ANDROID)
  # ANativeWindow 来自 NDK sysroot；surface 扩展在 backend/vulkan/vulkan_swapchain_android.cpp
  # MB_ANDROID_USE_NDK 是**编译宏**（决定走真实 NDK 路径还是 stub 声明），
  # 与同名 CMake 变量是两回事：只传 -D 变量不会让源码看到它。
  target_compile_definitions(magicblocks PRIVATE
    VK_USE_PLATFORM_ANDROID_KHR
    MB_ANDROID_USE_NDK)
elseif(WIN32)
  target_compile_definitions(magicblocks PRIVATE VK_USE_PLATFORM_WIN32_KHR)
elseif(UNIX AND NOT APPLE)
  target_compile_definitions(magicblocks PRIVATE VK_USE_PLATFORM_XCB_KHR)
else()
  message(FATAL_ERROR "MagicBlocks 本轮只支持 Windows / Linux / Android(iOS 只做设计考虑)")
endif()

# --- Android TU 编译校验(A7 / Swapchain.AndroidTuCompiles) ---
# vulkan_swapchain_android.cpp **始终**参与 magicblocks 的编译(见上面的源码列表),
# 因此在任何平台上 "编译过" == "Android 分支的 ABI 形状是对的":
#   - 有 NDK(-DMB_ANDROID_USE_NDK=ON 或 ANDROID 平台)→ 真实 <android/native_window.h>
#   - 无 NDK → src/backend/vulkan/stub/anativewindow.h 提供 ANativeWindow 前置声明
# 不需要额外的 object 目标:该 TU 已经在库里,编译失败会直接让整个 SDK 构建失败。
# 非 Android 平台若显式 -DMB_ANDROID_USE_NDK=ON，也切到真实 NDK 声明路径。
if(MB_ANDROID_USE_NDK AND NOT ANDROID)
  target_compile_definitions(magicblocks PRIVATE MB_ANDROID_USE_NDK)
endif()

option(MB_ANDROID_TU_COMPILE_CHECK "断言 vulkan_swapchain_android.cpp 参与编译校验" ON)
if(NOT MB_ANDROID_TU_COMPILE_CHECK)
  message(FATAL_ERROR "MB_ANDROID_TU_COMPILE_CHECK=OFF 会让 Android 分支失去编译校验(违反 A7),本轮不允许关闭")
endif()

# 下面 6 个都是**桌面端**可执行程序（CLI / demo / 验证器），它们依赖
# VK_USE_PLATFORM_WIN32_KHR / XCB_KHR 和屏幕环境。Android 上没有这些平台
# 宏（只能是 ANDROID_KHR），强行编译会因 vulkan.h 反向 include <xcb/xcb.h> 而失败，
# 所以整段在 Android 构建里跳过。
if(NOT ANDROID)

# --- CLI:无头离屏渲染(不依赖窗口/显示服务) ---
add_executable(magicblocks-l0-cli src/cli/main.cpp)
target_link_libraries(magicblocks-l0-cli PRIVATE magicblocks)
# src/ 给 CLI 与测试用(它们要 include core/image_io.h 这类后端内头)
target_include_directories(magicblocks-l0-cli PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
# CLI 走 VK_USE_PLATFORM_* 才能看到后端私有头里间接引用的平台枚举(仅编译期)
if(WIN32)
  target_compile_definitions(magicblocks-l0-cli PRIVATE VK_USE_PLATFORM_WIN32_KHR)
elseif(UNIX AND NOT APPLE)
  target_compile_definitions(magicblocks-l0-cli PRIVATE VK_USE_PLATFORM_XCB_KHR)
endif()

# --- CLI:UI 消费层离屏出图 / 统计(spec §5.5、§10 门 5 的基线产出工具) ---
add_executable(magicblocks-ui-cli
    src/ui_cli/main.cpp
    src/ui_cli/render_backend.cpp
)
target_link_libraries(magicblocks-ui-cli PRIVATE magicblocks)
# ${CMAKE_CURRENT_BINARY_DIR} 提供内嵌着色器头 magicblocks_shaders.h(UI 布局 v2 渲染缩略图要用)
target_include_directories(magicblocks-ui-cli PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src ${CMAKE_CURRENT_BINARY_DIR})
if(WIN32)
  target_compile_definitions(magicblocks-ui-cli PRIVATE VK_USE_PLATFORM_WIN32_KHR)
elseif(UNIX AND NOT APPLE)
  target_compile_definitions(magicblocks-ui-cli PRIVATE VK_USE_PLATFORM_XCB_KHR)
endif()

# --- CLI:L2 场景层录制/回放/复现(spec §5 命令模式)---
add_executable(magicblocks-l2-cli src/l2_cli/main.cpp)
target_link_libraries(magicblocks-l2-cli PRIVATE magicblocks)
# src/ 给 CLI 用(要 include scene/scene_internal.h 与 core/image_io.h)
target_include_directories(magicblocks-l2-cli PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src ${CMAKE_CURRENT_BINARY_DIR})
if(WIN32)
  target_compile_definitions(magicblocks-l2-cli PRIVATE VK_USE_PLATFORM_WIN32_KHR)
elseif(UNIX AND NOT APPLE)
  target_compile_definitions(magicblocks-l2-cli PRIVATE VK_USE_PLATFORM_XCB_KHR)
endif()
# --- L3 CLI: paint / blocks / gizmo 子命令（验证"能画"与 ECS+合批整条链路）---
add_executable(magicblocks-l3-cli src/l3_cli/main.cpp)
target_link_libraries(magicblocks-l3-cli PRIVATE magicblocks)
target_include_directories(magicblocks-l3-cli PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src ${CMAKE_CURRENT_BINARY_DIR})
if(WIN32)
  target_compile_definitions(magicblocks-l3-cli PRIVATE VK_USE_PLATFORM_WIN32_KHR)
elseif(UNIX AND NOT APPLE)
  target_compile_definitions(magicblocks-l3-cli PRIVATE VK_USE_PLATFORM_XCB_KHR)
endif()

# --- CLI:L3 方向背景(sky)离屏出图 —— 审阅/CI 的像素证据工具 ---
add_executable(magicblocks-sky-cli src/sky_cli/main.cpp)
target_link_libraries(magicblocks-sky-cli PRIVATE magicblocks)
target_include_directories(magicblocks-sky-cli PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src ${CMAKE_CURRENT_BINARY_DIR})
if(WIN32)
  target_compile_definitions(magicblocks-sky-cli PRIVATE VK_USE_PLATFORM_WIN32_KHR)
elseif(UNIX AND NOT APPLE)
  target_compile_definitions(magicblocks-sky-cli PRIVATE VK_USE_PLATFORM_XCB_KHR)
endif()

# --- CLI:L3 预设测试模型离屏出图(每个模型单独一张,给 png_inspect 断言)---
add_executable(magicblocks-model-cli src/model_cli/main.cpp)
target_link_libraries(magicblocks-model-cli PRIVATE magicblocks)
target_include_directories(magicblocks-model-cli PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src ${CMAKE_CURRENT_BINARY_DIR})
if(WIN32)
  target_compile_definitions(magicblocks-model-cli PRIVATE VK_USE_PLATFORM_WIN32_KHR)
elseif(UNIX AND NOT APPLE)
  target_compile_definitions(magicblocks-model-cli PRIVATE VK_USE_PLATFORM_XCB_KHR)
endif()

# --- Demo: 旋转立方体（证明 L0~L3 已能渲染透视 3D；不属于 SDK 的任何层）---
add_executable(magicblocks-cube-demo src/cube_demo/main.cpp)
target_link_libraries(magicblocks-cube-demo PRIVATE magicblocks)
# src/ 与 build/（要 core/image_io.h 与内嵌着色器 magicblocks_shaders.h）
target_include_directories(magicblocks-cube-demo PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/src ${CMAKE_CURRENT_BINARY_DIR})
if(WIN32)
  target_compile_definitions(magicblocks-cube-demo PRIVATE VK_USE_PLATFORM_WIN32_KHR)
elseif(UNIX AND NOT APPLE)
  target_compile_definitions(magicblocks-cube-demo PRIVATE VK_USE_PLATFORM_XCB_KHR)
endif()

# --- F-SK CLI：魔法涂鸦的离屏出图 / 录制回放(设计 §12) ---
# 独立可执行文件而不是塞进 l3-cli 的一个子命令，理由见 docs 里 SK 设计 §12：
#   - --camera ortho|perspective 是 A3 的判据，必须有自己的参数表；
#   - record/replay/reproduce 是 A7/A8 的判据，l3-cli 没有；
#   - 与 L3 的 paint/blocks/gizmo 共用参数表会让跨子命令参数被静默接受(S-8)。
add_executable(magicblocks-fsk-cli src/fsk_cli/main.cpp)
target_link_libraries(magicblocks-fsk-cli PRIVATE magicblocks)
target_include_directories(magicblocks-fsk-cli PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/src ${CMAKE_CURRENT_BINARY_DIR})
if(WIN32)
  target_compile_definitions(magicblocks-fsk-cli PRIVATE VK_USE_PLATFORM_WIN32_KHR)
elseif(UNIX AND NOT APPLE)
  target_compile_definitions(magicblocks-fsk-cli PRIVATE VK_USE_PLATFORM_XCB_KHR)
endif()

# --- 验证：Windows 上用真实 Vulkan 把一帧场景渲染到外部 surface ---
# 这是新 UI 接口（ISceneFrameSink）的可运行证据，不是单元测试里的 fake。
add_executable(magicblocks-sink-verify src/sink_verify/main.cpp)
target_link_libraries(magicblocks-sink-verify PRIVATE magicblocks)
target_include_directories(magicblocks-sink-verify PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/src ${CMAKE_CURRENT_BINARY_DIR})
if(WIN32)
  target_compile_definitions(magicblocks-sink-verify PRIVATE VK_USE_PLATFORM_WIN32_KHR)
elseif(UNIX AND NOT APPLE)
  target_compile_definitions(magicblocks-sink-verify PRIVATE VK_USE_PLATFORM_XCB_KHR)
endif()

endif()  # NOT ANDROID（桌面可执行程序）

# --- Android：JNI 层 .so（给 pad 上的 Compose/SurfaceView 用）---
if(ANDROID)
  add_library(magicblocks_jni SHARED
    # scene_renderer.cpp 由 magicblocks_android_scene 提供（见下方“Android 壳层
    # 平台无关部分”）：JNI .so 与宿主测试链接的是**同一份实现**，不会出现
    # “测试测的是另一份代码”。
    src/android/jni_bridge.cpp)
  target_include_directories(magicblocks_jni PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src
    ${CMAKE_CURRENT_BINARY_DIR})
  target_link_libraries(magicblocks_jni PRIVATE magicblocks magicblocks_android_scene android log)
  # MB_ANDROID_USE_NDK 必须给到 JNI target：jni_bridge.cpp 里
  # nativeWindowFromSurface 用 #if defined(MB_ANDROID_USE_NDK) 才调用真的
  # ANativeWindow_fromSurface；上层的同名编译定义只作用于 magicblocks target，
  # 不会传染到顶层可执行/库，所以这里必须重复一次。
  target_compile_definitions(magicblocks_jni PRIVATE
    VK_USE_PLATFORM_ANDROID_KHR
    MB_ANDROID_USE_NDK)
  set_target_properties(magicblocks_jni PROPERTIES OUTPUT_NAME "magicblocks")
endif()

# --- Android 壳层里“平台无关”的那部分（宿主机也编）---
#
# src/android/scene_renderer.cpp 里住着两种东西：
#   1. 纯值语义的管线描述（cube_pipeline_desc / model_pipeline_desc）——宿主机可测；
#   2. SceneRenderer 本体——依赖 Vulkan 设备、交换链、ANativeWindow，只能在 pad 上跑。
#
# 第 1 部分是“36 字节步长读 48 字节顶点 → 三角面片全炸”这条回归的唯一守门人，
# 而它编译期看不出来、运行期也不报错。所以把它单独编成一个目标，让 gtest 能断言：
# JNI .so 与 magicblocks_test 链接同一份源文件，测的就是上真机的那份代码。
add_library(magicblocks_android_scene
  src/android/scene_renderer.cpp
  src/android/sketch_session.cpp)
target_include_directories(magicblocks_android_scene PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_include_directories(magicblocks_android_scene PUBLIC
  ${CMAKE_CURRENT_SOURCE_DIR}/include
  ${CMAKE_BINARY_DIR})
target_link_libraries(magicblocks_android_scene PUBLIC magicblocks)
if(ANDROID)
  target_compile_definitions(magicblocks_android_scene PRIVATE
    VK_USE_PLATFORM_ANDROID_KHR
    MB_ANDROID_USE_NDK)
else()
  # 宿主机上没有 <android/log.h>。src/android/host/ 提供**仅用于测试编译**的替身；
  # 真实 NDK 路径（ANativeWindow + MB_ANDROID_USE_NDK）仍然只在 Android 构建里启用。
  target_include_directories(magicblocks_android_scene PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src/android/host)
  target_compile_definitions(magicblocks_android_scene PRIVATE
    MB_ANDROID_HOST_STUB=1)
endif()

if(MB_BUILD_TESTS)

# --- 测试 ---
enable_testing()
include(GoogleTest)

add_executable(magicblocks_test
  tests/magicblocks_test.cpp
  tests/magicblocks_l1_test.cpp
  # 2026-11-12：L1 命名槽位表(descriptorSlots)扩展 —— PBR/IBL 需要
  # "天空盒 cube + 辐照度 cube + 预滤波 cube + BRDF LUT"四张不同用途的采样槽,
  # x1 的单 binding 纹理数组表达不了。这份用例同时钉住"新行为正确"与
  # "x1 通路逐字节不变"。
  tests/magicblocks_l1_descriptor_test.cpp
  # 2026-11-14：L1 t15 —— 描述符集按 in-flight 槽位分份。
  # 钉住「份数 = 设备 in_flight_frames 且不等于 1」「N 个句柄互不相同」
  # 「越界槽位 fail-loud 且不夹到 0 号」「在飞槽位拒绝改写」四条,
  # 每条都带失败计数负向对照,杜绝恒真守卫。
  tests/magicblocks_l1_descriptor_ring_test.cpp
  # 2026-11-13：L1 shader 反射契约对账 —— 表 ↔ CPU 结构体(offsetof 逐字段)、
  # 表 ↔ L1 布局、以及校验器"真的会响"。钉住 48B/36B 顶点不能混用这一历史事故。
  tests/magicblocks_l1_shader_reflection_test.cpp
  # 2026-11-13：手写反射表 ↔ 生成反射头 的逐字段对账。
  # 这是"手写表暂时保留"这个决定成立的前提：两条通路一旦分岔，这里必须先红。
  tests/magicblocks_l1_reflection_reconcile_test.cpp
  # 2026-11-14：门控 —— 手写顶点布局必须与 shader 反射逐条对齐。
  # 同一起"手写 location 漂移"事故在 src/ 与 tests/ 各复发过一次，两次都没有
  # 自动化对账兜着；本文件把"布局 == 反射"变成可执行的红线。
  tests/magicblocks_l1_vertex_layout_gate_test.cpp
  # 2026-11-14：L1 t2 —— Shader 抽象(描述/校验/计划/查询)。
  # 钉住 R1(创建路径零 waitidle)、R2(环数 ∈ {2,3},绝不为 1)、
  # R3(attachments.has_depth 一律 Unsupported)与 I1(payload 不进管线键)。
  tests/magicblocks_l1_shader_program_test.cpp
  # 2026-11-14：契约数据块验收 —— 逐条枚举生成头里的全部 24 个入口块,
  # 用"独立真值"(offsetof/sizeof + SPIR-V location 与手算 stride)对账,
  # 并对校验器做反向用例(喂错表必须报错),防止"只有正向绿"的假绿。
  tests/magicblocks_l1_contract_datablock_test.cpp
  tests/ui_test.cpp
  tests/magicblocks_l2_test.cpp
  tests/magicblocks_l3_test.cpp
  tests/magicblocks_l3_pool_test.cpp
  tests/magicblocks_l3_batch_test.cpp
  tests/magicblocks_l3_world_test.cpp
  tests/magicblocks_l3_mesh_test.cpp
  tests/magicblocks_l3_painter_test.cpp
  tests/magicblocks_l3_renderer_test.cpp
  # 2026-11-11：L3 稳态零分配用例（R-SK-11 / A11）。
  # 钉住 draw_mesh_instanced 在暖机后连续 30 帧的 vma_alloc/vma_free 增量为 0。
  tests/magicblocks_l3_steady_state_test.cpp
  tests/magicblocks_l3_pixel_regression_test.cpp
  tests/magicblocks_l3_m3_test.cpp
  tests/magicblocks_l3_loader_test.cpp
  tests/magicblocks_l3_bvh_test.cpp
  tests/magicblocks_l3_world_grid_test.cpp
  tests/magicblocks_l3_outline_test.cpp
  tests/magicblocks_l3_pathstyle_test.cpp
  tests/magicblocks_l3_stroke_test.cpp
  # 2026-11-11：L3 方向背景(sky)通道 + L1 立方体贴图的像素级验收
  tests/magicblocks_l3_sky_test.cpp
  # 2026-11-11：L3 预设测试模型目录（扫描/加载/归一化/上传/失败语义）
  tests/magicblocks_l3_model_catalog_test.cpp
  # 2026-11-12：L3 基于图像的照明（IBL）CPU 预计算 —— 辐照度/预滤波/BRDF LUT
  tests/magicblocks_l3_ibl_test.cpp
  # 2026-12-01：L3 Radiance HDR(RGBE)解码 —— 平坦/新式 RLE/旧式 RLE + 非法输入拒绝
  tests/magicblocks_l3_hdr_test.cpp
  # 2026-12-02：L3 SkyBox —— HDR→显示六面+浮点 IBL 源，选源规则与失败语义
  tests/magicblocks_l3_sky_box_test.cpp
  # 2026-11-12：L3 材质预设集合 —— 命名 PBR 预设/校验/序列化/与材质表联动
  tests/magicblocks_l3_material_presets_test.cpp
  tests/magicblocks_l4_sketch_canvas_test.cpp
  tests/magicblocks_l4_stack_test.cpp
  tests/magicblocks_l4_stack_session_test.cpp
  tests/magicblocks_l4_stack_golden_test.cpp
  tests/magicblocks_l4_stack_lock_camera_test.cpp
  tests/magicblocks_l4_stack_command_test.cpp
  # 2026-11-12：魔法积木(F-BL)—— 文档三条不变量(I1 顺序/I2 id 不复用/I3 同格唯一)
  tests/magicblocks_l4_blocks_test.cpp
  # 2026-11-12：魔法积木(F-BL)—— 吸附/泛洪/落点(design §6.3 六条规则 + §6.4 泛洪)
  tests/magicblocks_l4_blocks_placement_test.cpp
  # 2026-11-12：魔法积木(F-BL)—— 外形网格/镜像差量/出图与 draw 预算(design §7 + §9.1)
  tests/magicblocks_l4_blocks_render_test.cpp
  # 2026-11-12：魔法积木(F-BL)—— 交互会话状态机(design §8 Q-BL-4/5/10,验收 A7)
  tests/magicblocks_l4_blocks_session_test.cpp
  tests/magicblocks_msaa_test.cpp
  # 2026-11-11：像素级 MSAA 回归（真实光栅 + 真实提交 + 真实读回）。
  # 与上面的能力自证测试分工不同：那份验"caps 报得对不对"，这份验"像素软不软"。
  tests/magicblocks_msaa_pixel_test.cpp
  # backend 内的 MSAA 能力自证测试:它必须直接调 vkGetPhysicalDeviceImageFormatProperties
  # 才能验到"caps 报的采样等级是不是真的能用"(8x 静默降级的守门人),
  # 而 Vk* 类型只允许出现在 src/backend/**(G3),所以它住在 src 下。
  src/backend/vulkan/msaa_render_pass_test.cpp
  # 2026-11-12：Android 场景渲染器的两条顶点布局契约。
  # “36 字节步长读 48 字节模型数据 → 三角面片全炸”编译期看不出来、运行期
  # 也不报错，只能靠断言钉住（详见测试文件头注释）。
  tests/magicblocks_android_scene_renderer_test.cpp
  # t52-D9「立方体渲染成一整块黄褐色实心方块」的数值取证（PbrFlatBlockD9.*）。
  #
  # 为什么需要单独一份：D9 的成因链跨了四处**互不相干**的数据 ——
  # 相机初值（Kotlin 四元数 → camera_view_proj）、中性 IBL 辐照度表、
  # 场景方向光、立方体顶点色。任何一处单独看都"正常"，只有把它们放在
  # 同一张桌子上量，"只有一个面 / 六个面同色"才暴露出来。
  #
  # 这份用例**不渲离屏 PNG**：试过，并且验证了边界 —— SceneRenderer 的离屏
  # 路径复用上屏录制/提交，而提交侧要求目标带 present 布局，普通 RGBA8 离屏图
  # 混进那条通道会直接 0xC0000005。要出离屏图得给后端加一条
  # from_swapchain=false 的独立提交通道，属渲染架构改动，不在 D9 范围。
  # 所以这里量的是与目标无关的那部分（取景/IBL/光照/顶点色/顶点流契约）。
  # 详见 docs/t52-P2-d9-flat-block.md。
  tests/magicblocks_android_scene_offscreen_test.cpp)
target_link_libraries(magicblocks_test PRIVATE magicblocks magicblocks_android_scene GTest::gtest GTest::gtest_main)
target_include_directories(magicblocks_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src ${CMAKE_BINARY_DIR})
if(WIN32)
  target_compile_definitions(magicblocks_test PRIVATE VK_USE_PLATFORM_WIN32_KHR)
elseif(UNIX AND NOT APPLE)
  target_compile_definitions(magicblocks_test PRIVATE VK_USE_PLATFORM_XCB_KHR)
endif()
target_compile_definitions(magicblocks_test PRIVATE
  MB_GOLDEN_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests/data"
  MB_TEST_DATA_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests/data"
  MB_CLI_PATH="$<TARGET_FILE:magicblocks-l0-cli>"
  MB_UI_CLI_PATH="$<TARGET_FILE:magicblocks-ui-cli>"
  MB_L3_CLI_PATH="$<TARGET_FILE:magicblocks-l3-cli>"
  # F-SK 自己的 CLI（render/replay/reproduce/dump）。B2 的 golden 比对、
  # A7/A8 的三态与回放像素一致都靠它，不能用 l3-cli 的 sketch 子命令替代。
  MB_FSK_CLI_PATH="$<TARGET_FILE:magicblocks-fsk-cli>"
  # 阶段 7 的 StackGates.* 用例要在 gtest 里直接跑门禁脚本，
  # 所以把解释器与仓根一并传进去（不靠 PATH 里的 python 名字）。
  MB_PYTHON_EXE="${Python3_EXECUTABLE}"
  MB_SOURCE_ROOT="${CMAKE_CURRENT_SOURCE_DIR}"
  MB_MINE_ROOT="${MINE_ROOT}")
gtest_discover_tests(magicblocks_test
  PROPERTIES RESOURCE_LOCK vulkan)
endif()

# --- 门控脚本(spec §7):G1/G3/G4 + 依赖回归 + 门控自测 ---
# 全部走解析后路径,不依赖 PATH 里的 python 名字。
set(MB_PY ${Python3_EXECUTABLE})
add_test(NAME magicblocks_gate_g1_no_geometry_shader
  COMMAND ${MB_PY} ${MINE_ROOT}/tools/check_no_geometry_shader.py --root ${CMAKE_CURRENT_SOURCE_DIR})
add_test(NAME magicblocks_gate_g3_layer_purity
  COMMAND ${MB_PY} ${MINE_ROOT}/tools/check_layer_purity.py --root ${CMAKE_CURRENT_SOURCE_DIR})
add_test(NAME magicblocks_gate_g4_no_raw_alloc
  COMMAND ${MB_PY} ${MINE_ROOT}/tools/check_no_raw_alloc.py --root ${CMAKE_CURRENT_SOURCE_DIR})
add_test(NAME magicblocks_gate_g7_l3_no_gameplay_names
  COMMAND ${MB_PY} ${MINE_ROOT}/tools/check_l3_no_gameplay_names.py --root ${CMAKE_CURRENT_SOURCE_DIR})
add_test(NAME magicblocks_gate_g8_l3_command_parity
  COMMAND ${MB_PY} ${MINE_ROOT}/tools/check_l3_command_parity.py --root ${CMAKE_CURRENT_SOURCE_DIR})
add_test(NAME magicblocks_gate_deps_tests
  COMMAND ${MB_PY} ${MINE_ROOT}/tools/check_deps_tests.py)
add_test(NAME magicblocks_gate_scripts_selftest
  COMMAND ${MB_PY} -m unittest discover -s ${MINE_ROOT}/tools/tests -p "test_check_scripts.py")

# --- 证据区防误删(2026-11-16 事故:t28 期间 .probe-tmp/ 下 492 个受控证据文件被整体删除) ---
# 事故当时 tools/ 下 13 个门禁没有一个管 .probe-tmp,所以删光了也没人报警。
# 判据是"HEAD 登记过的文件是否都还在磁盘",不是看 .gitignore ——
# 因为 .gitignore 第 20 行本来就忽略 .probe-tmp/,而那 492 个文件照样被删了。
add_test(NAME magicblocks_gate_evidence_area
  COMMAND ${MB_PY} ${MINE_ROOT}/tools/check_evidence_area.py --root ${CMAKE_CURRENT_SOURCE_DIR})
add_test(NAME magicblocks_gate_evidence_area_selftest
  COMMAND ${MB_PY} -m unittest discover -s ${MINE_ROOT}/tools/tests
          -p "test_evidence_area_gate.py")

# --- 测试登记防漂移(2026-11-17 事故:81ff884 一边改读回语义、一边删掉用例登记) ---
# 那次改动删掉了 `tests/magicblocks_l4_sketch_test.cpp` 在 magicblocks_test 里的登记,
# 于是 SketchGolden 三条用例自那天起**从未被编译过一次**,而
# `--gtest_filter=SketchGolden.*` 只会打印 `PASSED 0 tests` —— 一个完整的绿色。
# 红是可见的,消失是不可见的。上一行那个证据区门禁防的是「证据文件被删」,
# 这一道防的是「**用例登记**被删」:基线落盘在 tools/test_registry_baseline.json,
# 判据见 tools/check_test_registry.py 顶部注释。
add_test(NAME magicblocks_gate_test_registry
  COMMAND ${MB_PY} ${MINE_ROOT}/tools/check_test_registry.py --root ${CMAKE_CURRENT_SOURCE_DIR})
add_test(NAME magicblocks_gate_test_registry_selftest
  COMMAND ${MB_PY} -m unittest discover -s ${MINE_ROOT}/tools/tests
          -p "test_test_registry_gate.py")

# --- UI 消费层门控(spec §5.4 / §10) ---
add_test(NAME magicblocks_gate_uig1_no_readback
  COMMAND ${MB_PY} ${MINE_ROOT}/tools/check_ui_no_readback.py --root ${CMAKE_CURRENT_SOURCE_DIR})
add_test(NAME magicblocks_gate_uig2_single_submit
  COMMAND ${MB_PY} ${MINE_ROOT}/tools/check_ui_single_submit.py --root ${CMAKE_CURRENT_SOURCE_DIR})
add_test(NAME magicblocks_gate_ui_scripts_selftest
  COMMAND ${MB_PY} -m unittest discover -s ${MINE_ROOT}/tools/tests -p "test_ui_check_scripts.py")

# --- t52-D7:拖动必须实时进引擎 ---
# 报告 §六 D7 的原文是「拖动的时候没有实时变化」。根因是 MainActivity.kt 里
#   onMaterialParamChange(...) { if (!commit) return; surfaceView.applyMaterialParam(...) }
# 一句话：拖动中（commit=false）直接 return，整段拖动对引擎不可见，只有松手那一帧
# 画面才变。这类缺陷 gtest 抓不到（在 Kotlin 侧），而工程里既没有 Kotlin 单测
# 脚手架也没有 UI 自动化，所以把它固化成一道**静态形状**门控：
# 凡是形参里带 `commit` 的函数，引擎调用必须无条件发生。
# 判别力已在提交前实测：把 `if (!commit) return` 加回去，本门控立刻 exit 1。
add_test(NAME magicblocks_gate_d7_drag_realtime
  COMMAND ${MB_PY} ${MINE_ROOT}/tools/check_ui_drag_realtime.py --root ${CMAKE_CURRENT_SOURCE_DIR})

# --- VUID 假绿门禁(用户 2026-11-14 裁定) ---
# 规则:任何一次测试运行的 stderr 里 `[vk-ERROR]` 必须为 0 次,否则整体判失败。
# 只数 gtest 的 PASSED 不够 —— 实测 10 个 Recorder/SteadyState 用例
# gtest 全绿却各带 2~4 次 vk-ERROR(管线在真实驱动上创建失败)。
#
# 这里只放**门禁自身的自测**;因为 `magicblocks_gate_scripts_selftest` 已经跑
# 整个 test_check_scripts.py,这里只挑出新类,避免重复执行两份。
#
# 全量放行请用(不进 ctest,因为要占用 vulkan 资源锁且耗时长):
#   python tools/run_gated_tests.py --build-dir MagicBlocks/build-integrate
add_test(NAME magicblocks_gate_vk_error_selftest
  COMMAND ${MB_PY} -m unittest discover -s ${MINE_ROOT}/tools/tests
          -p "test_check_scripts.py" -k TestNoVkErrorGate)

# --- CLI 级 CTest:端到端(无窗口离屏) ---
set(MB_CLI_OUT "${CMAKE_CURRENT_BINARY_DIR}/cli_out")
file(MAKE_DIRECTORY ${MB_CLI_OUT})
add_test(NAME magicblocks_cli_device
  COMMAND magicblocks-l0-cli device)
add_test(NAME magicblocks_cli_render_png
  COMMAND magicblocks-l0-cli render --width 320 --height 240 --frame-index 0
          --output ${MB_CLI_OUT}/out.png)

# --- CLI 级 CTest:UI 消费层(spec §10 门 1~5 的端到端旁证) ---
#
# ⚠️ 这三条必须显式给 WORKING_DIRECTORY = 源码根目录。
# ui-cli 在没有 --asset-root 时按 "assets/res" 兜底扫模型目录(见
# src/ui_cli/main.cpp 的资源根推导)。ctest 默认把 CWD 设在 build 目录,
# 那里没有 assets/,于是报 "目录不存在: assets/res/models" 并失败 ——
# 而同一个 exe 手工在仓库根跑是好的。不设 WORKING_DIRECTORY 会让这三条
# 永远红着,且看上去像 UI 功能坏了。
add_test(NAME magicblocks_cli_ui_render_png
  COMMAND magicblocks-ui-cli render --width 320 --height 240
          --output ${MB_CLI_OUT}/ui.png)
add_test(NAME magicblocks_cli_ui_stats
  COMMAND magicblocks-ui-cli stats --width 320 --height 240 --frames 3)
add_test(NAME magicblocks_cli_ui_present
  COMMAND magicblocks-ui-cli present --width 320 --height 240 --frames 5)
set_tests_properties(magicblocks_cli_ui_render_png magicblocks_cli_ui_stats
                     magicblocks_cli_ui_present
  PROPERTIES WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR})
# CLI 旋钮必须真的起作用:未知参数 → 退出码 2(不静默忽略)
add_test(NAME magicblocks_cli_ui_bad_arg
  COMMAND magicblocks-ui-cli render --bogus 1)
set_tests_properties(magicblocks_cli_ui_bad_arg PROPERTIES WILL_FAIL TRUE)

# --- CLI 级 CTest:F-BL(魔法积木)的 blocks 入口(design §9.3) ---
#
# blocks 保留既有 L3 实例化演示身份,新增参数只改变出图内容。
# 这里只钉"入口能跑通 + 参数被接受",不含像素比对 ——
# 像素 golden 由 L3_FBL golden 用例与 blocks-sim 的脚本验收负责。
add_test(NAME magicblocks_cli_blocks
  COMMAND magicblocks-l3-cli blocks --width 320 --height 200 --blocks 12
          --output ${MB_CLI_OUT}/blocks.png)
add_test(NAME magicblocks_cli_blocks_shape
  COMMAND magicblocks-l3-cli blocks --width 320 --height 200 --blocks 8
          --shape cylinder --palette 0.9,0.3,0.2
          --cam-yaw 30 --cam-pitch 25
          --output ${MB_CLI_OUT}/blocks_shape.png)
# --shape 取非法名字必须退出码 2,而不是悄悄退回 cube(D8)
add_test(NAME magicblocks_cli_blocks_bad_shape
  COMMAND magicblocks-l3-cli blocks --width 64 --height 64 --blocks 2
          --shape pyramid --output ${MB_CLI_OUT}/blocks_bad.png)
set_tests_properties(magicblocks_cli_blocks_bad_shape PROPERTIES WILL_FAIL TRUE)
# --shape imported 缺 --obj 必须报错(外形数据只能来自文件)
add_test(NAME magicblocks_cli_blocks_imported_needs_obj
  COMMAND magicblocks-l3-cli blocks --width 64 --height 64 --blocks 2
          --shape imported --output ${MB_CLI_OUT}/blocks_noobj.png)
set_tests_properties(magicblocks_cli_blocks_imported_needs_obj PROPERTIES WILL_FAIL TRUE)
# --grid-cells 尚未实现,必须明确拒绝而不是静默忽略(D8)
add_test(NAME magicblocks_cli_blocks_grid_cells_unimplemented
  COMMAND magicblocks-l3-cli blocks --width 64 --height 64 --blocks 2
          --grid-cells 8 --output ${MB_CLI_OUT}/blocks_grid.png)
set_tests_properties(magicblocks_cli_blocks_grid_cells_unimplemented
  PROPERTIES WILL_FAIL TRUE)

# --- blocks-sim:F-BL 的**主验收**入口(design §9.2 复现 + §9.3 脚本回放) ---
#
# 这条用例与上面几条的区别:它跑的是**真正的交互状态机**(BlockSession),
# 脚本里的每条 `expect` 都是一次断言(块数/选中 id/doc_hash/状态)。
# 任意一条不符 → 退出码 1 且**不写 PNG**,所以"图出来了"本身就等于
# "所有交互断言都过了"。这是 F-BL 里唯一能证明"点一下真的多一块"的用例。
set(MB_SIM_GOLDEN "${CMAKE_CURRENT_SOURCE_DIR}/tests/data/golden_blocks_script.txt")
add_test(NAME magicblocks_blocks_sim_golden_script
  COMMAND magicblocks-l3-cli blocks-sim --width 640 --height 400
          --script ${MB_SIM_GOLDEN}
          --output ${MB_CLI_OUT}/blocks_sim_golden.png)
# 同一份脚本跑两次必须逐字节相同(§9.2 的"录制 vs 回放"判据)。
add_test(NAME magicblocks_blocks_sim_deterministic
  COMMAND ${CMAKE_COMMAND}
          -DCLI=$<TARGET_FILE:magicblocks-l3-cli>
          -DSCRIPT=${MB_SIM_GOLDEN}
          -DOUTA=${MB_CLI_OUT}/blocks_sim_a.png
          -DOUTB=${MB_CLI_OUT}/blocks_sim_b.png
          -DGOLDEN=${CMAKE_CURRENT_SOURCE_DIR}/tests/data/golden_blocks.png
          -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/verify_blocks_sim.cmake)
# 脚本语法错误必须报错退出,不能被当成空脚本"成功"跑完。
add_test(NAME magicblocks_blocks_sim_bad_script
  COMMAND magicblocks-l3-cli blocks-sim --width 64 --height 64
          --script ${CMAKE_CURRENT_SOURCE_DIR}/tests/data/bad_blocks_script.txt
          --output ${MB_CLI_OUT}/blocks_sim_bad.png)
set_tests_properties(magicblocks_blocks_sim_bad_script PROPERTIES WILL_FAIL TRUE)

# --- CLI 级 CTest:L2 场景层录制/回放/复现(spec §5 命令模式,plans-l2 §6.4) ---
# `record` 同时产出命令流(--record,二进制)与离屏 PNG(--output)。
# 后续三条用例都读这条流,因此用 FIXTURES 把它们排到 record 之后。
set(MB_L2_STREAM "${MB_CLI_OUT}/l2_scene.mbl2")
set(MB_L2_PNG "${MB_CLI_OUT}/l2_scene.png")

add_test(NAME magicblocks_l2_record
  COMMAND magicblocks-l2-cli record --scene demo --width 320 --height 240
          --frame-index 0 --record ${MB_L2_STREAM} --output ${MB_L2_PNG})
set_tests_properties(magicblocks_l2_record PROPERTIES FIXTURES_SETUP mb_l2_stream)

add_test(NAME magicblocks_l2_replay_verify
  COMMAND magicblocks-l2-cli replay --replay ${MB_L2_STREAM} --verify)
set_tests_properties(magicblocks_l2_replay_verify PROPERTIES
  FIXTURES_REQUIRED mb_l2_stream)

add_test(NAME magicblocks_l2_reproduce_verify
  COMMAND magicblocks-l2-cli reproduce --replay ${MB_L2_STREAM} --verify)
set_tests_properties(magicblocks_l2_reproduce_verify PROPERTIES
  FIXTURES_REQUIRED mb_l2_stream)

# dump 必须给出稳定的 JSON(含 format_version / backend / hash)
add_test(NAME magicblocks_l2_dump_json
  COMMAND magicblocks-l2-cli dump --replay ${MB_L2_STREAM} --json)
set_tests_properties(magicblocks_l2_dump_json PROPERTIES
  FIXTURES_REQUIRED mb_l2_stream)

# 读不存在的流 → 退出码 1(不是 0,也不是崩溃)
add_test(NAME magicblocks_l2_replay_missing_cap
  COMMAND magicblocks-l2-cli replay --replay ${MB_CLI_OUT}/does_not_exist.mbl2)
set_tests_properties(magicblocks_l2_replay_missing_cap PROPERTIES
  PASS_REGULAR_EXPRESSION "无法打开文件")

# 玩法预设属 L4:L2 的 --scene 只认 demo,其它必须显式拒绝(退出码 2)
add_test(NAME magicblocks_l2_scene_preset_rejected
  COMMAND magicblocks-l2-cli record --scene voxel --output ${MB_CLI_OUT}/l2_voxel.png)
set_tests_properties(magicblocks_l2_scene_preset_rejected PROPERTIES
  PASS_REGULAR_EXPRESSION "L4")

# 未知参数 → 退出码 2(不静默忽略)
add_test(NAME magicblocks_l2_cli_bad_arg
  COMMAND magicblocks-l2-cli record --bogus 1)
set_tests_properties(magicblocks_l2_cli_bad_arg PROPERTIES WILL_FAIL TRUE)


