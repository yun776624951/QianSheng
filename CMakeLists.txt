# QianSheng - real-time voice changer for Windows.
# Visual Studio 2019/2022:  cmake -S . -B build-msvc -A x64 && cmake --build build-msvc --config Release
# (or just run build.bat). MinGW-w64 also works. Cross-compiling from Linux: ./build_zig.sh
cmake_minimum_required(VERSION 3.16)
project(QianSheng VERSION 1.0.0 LANGUAGES C CXX)

if(NOT WIN32)
  message(FATAL_ERROR "QianSheng is a Windows application (use build_zig.sh to cross-compile).")
endif()

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE Release)
endif()
# Static C/C++ runtime: the exe needs no Visual C++ redistributable.
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

add_library(rnnoise STATIC
  third_party/rnnoise/src/denoise.c third_party/rnnoise/src/rnn.c third_party/rnnoise/src/rnn_data.c
  third_party/rnnoise/src/pitch.c third_party/rnnoise/src/kiss_fft.c third_party/rnnoise/src/celt_lpc.c)
target_include_directories(rnnoise PUBLIC third_party/rnnoise/include)
if(MSVC)
  target_compile_options(rnnoise PRIVATE /W0)
  target_compile_definitions(rnnoise PRIVATE _USE_MATH_DEFINES _CRT_SECURE_NO_WARNINGS)
endif()

add_library(imgui STATIC
  third_party/imgui/imgui.cpp third_party/imgui/imgui_draw.cpp third_party/imgui/imgui_tables.cpp
  third_party/imgui/imgui_widgets.cpp third_party/imgui/imgui_impl_win32.cpp third_party/imgui/imgui_impl_dx11.cpp)
target_include_directories(imgui PUBLIC third_party/imgui)
target_compile_definitions(imgui PUBLIC IMGUI_DISABLE_OBSOLETE_FUNCTIONS UNICODE _UNICODE)

add_executable(QianSheng WIN32
  src/dsp/pitch_tracker.cpp src/dsp/voice_shifter.cpp src/dsp/effects.cpp src/dsp/denoise.cpp
  src/dsp/voice_engine.cpp src/dsp/presets.cpp
  src/app/miniaudio_impl.c src/app/audio_engine.cpp src/app/soundboard.cpp src/app/config.cpp
  src/app/hotkeys.cpp src/app/platform.cpp src/app/app.cpp src/app/main_win.cpp src/app/diagnostics.cpp
  res/app.rc)
target_link_libraries(QianSheng PRIVATE rnnoise imgui
  d3d11 d3dcompiler dxgi dwmapi imm32 shell32 comdlg32 advapi32 winmm user32 ole32)
if(MSVC)
  # UTF-8 source (Chinese UI strings); the manifest comes from res/app.rc.
  target_compile_options(QianSheng PRIVATE /utf-8 /W3 /permissive-)
  target_compile_options(imgui PRIVATE /utf-8)
  target_compile_definitions(QianSheng PRIVATE _CRT_SECURE_NO_WARNINGS)
  target_link_options(QianSheng PRIVATE /MANIFEST:NO)
else()
  target_link_options(QianSheng PRIVATE -municode -static)
endif()
