cmake_minimum_required(VERSION 3.20)
project(ScreenShareReceiver CXX)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

set(FFMPEG_DIR "" CACHE PATH "FFmpeg shared dev package (contains include/ and lib/)")
set(SPOUT2_DIR "" CACHE PATH "Optional leadedge/Spout2 root directory")
add_subdirectory(${CMAKE_CURRENT_SOURCE_DIR}/../../protocol protocol EXCLUDE_FROM_ALL)
add_subdirectory(${CMAKE_CURRENT_SOURCE_DIR}/../vcam vcam EXCLUDE_FROM_ALL)

add_executable(ScreenShareReceiver WIN32 main.cpp)
target_include_directories(ScreenShareReceiver PRIVATE ${CMAKE_CURRENT_SOURCE_DIR} ${FFMPEG_DIR}/include)
target_link_directories(ScreenShareReceiver PRIVATE ${FFMPEG_DIR}/lib)
target_link_libraries(ScreenShareReceiver PRIVATE
  ss_protocol
  avcodec avformat avutil swscale
  d3d11 dxgi d3dcompiler dwmapi gdi32
  ws2_32 dnsapi iphlpapi
  ole32 oleaut32 uuid avrt comctl32 comdlg32 shell32 shlwapi
  windowscodecs bcrypt)
target_compile_definitions(ScreenShareReceiver PRIVATE _CRT_SECURE_NO_WARNINGS UNICODE _UNICODE)

if(SPOUT2_DIR AND EXISTS "${SPOUT2_DIR}/SPOUTSDK/SpoutDirectX/SpoutDX/SpoutDX.cpp")
  message(STATUS "Enabling built-in Spout2 (SpoutDX) zero-copy GPU sender from ${SPOUT2_DIR}")
  add_library(spoutdx_local STATIC
    "${SPOUT2_DIR}/SPOUTSDK/SpoutDirectX/SpoutDX/SpoutDX.cpp"
    "${SPOUT2_DIR}/SPOUTSDK/SpoutGL/SpoutCopy.cpp"
    "${SPOUT2_DIR}/SPOUTSDK/SpoutGL/SpoutDirectX.cpp"
    "${SPOUT2_DIR}/SPOUTSDK/SpoutGL/SpoutFrameCount.cpp"
    "${SPOUT2_DIR}/SPOUTSDK/SpoutGL/SpoutSenderNames.cpp"
    "${SPOUT2_DIR}/SPOUTSDK/SpoutGL/SpoutSharedMemory.cpp"
    "${SPOUT2_DIR}/SPOUTSDK/SpoutGL/SpoutUtils.cpp")
  target_include_directories(spoutdx_local PUBLIC
    "${SPOUT2_DIR}/SPOUTSDK/SpoutDirectX/SpoutDX"
    "${SPOUT2_DIR}/SPOUTSDK/SpoutGL")
  target_compile_definitions(spoutdx_local PUBLIC SPOUT_BUILD_STATIC _CRT_SECURE_NO_WARNINGS)
  target_link_libraries(spoutdx_local PUBLIC d3d11 dxgi)
  target_link_libraries(ScreenShareReceiver PRIVATE spoutdx_local)
  target_compile_definitions(ScreenShareReceiver PRIVATE HAVE_SPOUT2=1)
endif()

if(MSVC)
  target_compile_options(ScreenShareReceiver PRIVATE /W3 /permissive- /EHsc)
endif()
