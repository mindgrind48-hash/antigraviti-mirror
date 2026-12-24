cmake_minimum_required(VERSION 3.20)
project(ScreenShareReceiver CXX)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

set(FFMPEG_DIR "" CACHE PATH "FFmpeg shared dev package (contains include/ and lib/)")
add_subdirectory(${CMAKE_CURRENT_SOURCE_DIR}/../../protocol protocol EXCLUDE_FROM_ALL)

add_executable(ScreenShareReceiver WIN32 main.cpp)
target_include_directories(ScreenShareReceiver PRIVATE ${CMAKE_CURRENT_SOURCE_DIR} ${FFMPEG_DIR}/include)
target_link_directories(ScreenShareReceiver PRIVATE ${FFMPEG_DIR}/lib)
target_link_libraries(ScreenShareReceiver PRIVATE
  ss_protocol
  avcodec avformat avutil swscale
  d3d11 dxgi d3dcompiler dwmapi
  ws2_32 dnsapi iphlpapi
  ole32 uuid avrt comctl32 comdlg32 shell32 shlwapi
  windowscodecs bcrypt)
target_compile_definitions(ScreenShareReceiver PRIVATE _CRT_SECURE_NO_WARNINGS UNICODE _UNICODE)
if(MSVC)
  target_compile_options(ScreenShareReceiver PRIVATE /W3 /permissive- /EHsc)
endif()
