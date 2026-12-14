# =============================================================================
# win_p2p 构建脚本（Windows / clang-cl 或 MSVC / libwebrtc m140）
#
# 依赖只有一份预编译好的 webrtc.lib（video_meeting 用的那份），无任何第三方库：
#   cmake -B build -G Ninja ^
#     -DCMAKE_CXX_COMPILER=D:/webrtc/src/third_party/llvm-build/Release+Asserts/bin/clang-cl.exe ^
#     -DLIBWEBRTC_BINARY_PATH=D:/webrtc/src/out/Default/obj ^
#     -DLIBWEBRTC_INCLUDE_PATH=D:/webrtc/src
#   cmake --build build
#
# 两个路径必须与编译 webrtc.lib 时的配置一致（ABI 匹配），否则链接期报符号错误。
# =============================================================================
cmake_minimum_required(VERSION 3.16)
project(win_p2p LANGUAGES C CXX)

set(LIBWEBRTC_BINARY_PATH "D:/webrtc/src/out/Default/obj"
    CACHE PATH "webrtc.lib 所在目录")
set(LIBWEBRTC_INCLUDE_PATH "D:/webrtc/src"
    CACHE PATH "webrtc 源码根目录（其下有 api/ rtc_base/ modules/ 等）")

if(NOT EXISTS "${LIBWEBRTC_BINARY_PATH}/webrtc.lib")
  message(FATAL_ERROR
    "找不到 webrtc.lib：${LIBWEBRTC_BINARY_PATH}/webrtc.lib\n"
    "  请用 -DLIBWEBRTC_BINARY_PATH=<webrtc.lib 所在目录> 指定\n"
    "  查找命令: dir /s /b D:\\webrtc\\src\\out\\*\\webrtc.lib")
endif()
if(NOT EXISTS "${LIBWEBRTC_INCLUDE_PATH}/api/peer_connection_interface.h")
  message(FATAL_ERROR
    "找不到 webrtc 头文件根目录：${LIBWEBRTC_INCLUDE_PATH}\n"
    "  请用 -DLIBWEBRTC_INCLUDE_PATH=<webrtc 源码根目录> 指定")
endif()

message(STATUS "webrtc.lib : ${LIBWEBRTC_BINARY_PATH}/webrtc.lib")
message(STATUS "webrtc 头文件根目录 : ${LIBWEBRTC_INCLUDE_PATH}")

# webrtc m140 公共头要求 C++20
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# 源码含中文注释，MSVC/clang-cl 必须 /utf-8
add_compile_options(/utf-8)

if(CMAKE_CXX_COMPILER_ID STREQUAL "Clang")
  add_compile_options(/EHsc)
endif()

# 运行时库与预编译 webrtc.lib 保持一致（Chromium 默认静态 CRT）
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

add_executable(win_p2p
  src/main.cpp
  src/media/p2p_media.cpp
  src/media/camera_capturer.cpp
  src/media/pattern_source.cpp
  src/media/audio_capture.cpp
  src/media/mf_video_codec.cpp
  src/media/video_codec_select.cpp
  src/net/signal_client.cpp
  src/p2p/p2p_session.cpp
  src/ui/video_window.cpp
)

set_target_properties(win_p2p PROPERTIES MSVC_RUNTIME_LIBRARY
  "MultiThreaded$<$<CONFIG:Debug>:Debug>")

target_include_directories(win_p2p PRIVATE
  src
  ${LIBWEBRTC_INCLUDE_PATH}
  ${LIBWEBRTC_INCLUDE_PATH}/third_party/abseil-cpp
  ${LIBWEBRTC_INCLUDE_PATH}/third_party/libyuv/include
)

target_compile_definitions(win_p2p PRIVATE
  WEBRTC_WIN
  NOMINMAX
  WIN32_LEAN_AND_MEAN
  # 与 webrtc.lib 构建时的宏保持一致（头文件里的 WGC 条件编译）
  RTC_ENABLE_WIN_WGC
)

# webrtc.lib 单文件静态库 + 系统库（全部系统自带，零第三方依赖）
target_link_libraries(win_p2p PRIVATE
  "${LIBWEBRTC_BINARY_PATH}/webrtc.lib"
  ws2_32 secur32 crypt32 winmm dwmapi iphlpapi winhttp
  dmoguids wmcodecdspuuid amstrmid msdmo
  user32 gdi32 shell32
  d3d11 dxgi
  mfplat mfuuid mfreadwrite ole32
  shcore
)