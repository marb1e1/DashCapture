cmake_minimum_required(VERSION 3.25)
project(DashCapture VERSION 1.0.0 LANGUAGES CXX)

if(NOT WIN32 OR NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
    message(FATAL_ERROR "Dash Capture requires Windows x64")
endif()

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
add_subdirectory("$ENV{GEODE_SDK}" "${CMAKE_CURRENT_BINARY_DIR}/geode")

add_library(DashCapture SHARED
    src/mod.cpp src/recorder.cpp src/audio.cpp src/setup.cpp src/gpu_writer.cpp
    src/overlay.cpp src/overlay_renderer.cpp src/preset.cpp)
target_compile_definitions(DashCapture PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
target_compile_options(DashCapture PRIVATE /utf-8)
target_link_libraries(DashCapture d3d11 d3dcompiler dxgi dwmapi windowsapp mmdevapi ole32 oleaut32 shell32 winhttp bcrypt
    gdi32 mf mfplat mfreadwrite mfuuid delayimp)
target_link_options(DashCapture PRIVATE /DELAYLOAD:mf.dll /DELAYLOAD:mfplat.dll /DELAYLOAD:mfreadwrite.dll)
setup_geode_mod(DashCapture DONT_INSTALL)
