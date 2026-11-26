# QianSheng - real-time voice changer for Windows.
# Visual Studio 2019/2022:  cmake -S . -B build-msvc -A x64 && cmake --build build-msvc --config Release
# (or just run build.bat). MinGW-w64 also works. Cross-compiling from Linux: ./build_zig.sh
# Tests: ctest --test-dir build-msvc -C Release --output-on-failure
# On non-Windows hosts only the DSP/config libraries and the tests are built (CI, sanitizers).
cmake_minimum_required(VERSION 3.16)
# The ONLY place the version is defined; version.h, the .rc and the manifest are generated from it.
project(QianSheng VERSION 1.1.0 LANGUAGES C CXX)

option(QS_BUILD_TESTS "Build the automated tests (ctest)" ON)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE Release)
endif()
# Static C/C++ runtime: the exe needs no Visual C++ redistributable.
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
if(MSVC)
  add_compile_options(/guard:cf)  # Control Flow Guard for every target
endif()

set(QS_GEN_DIR ${CMAKE_BINARY_DIR}/generated)
configure_file(src/app/version.h.in ${QS_GEN_DIR}/version.h @ONLY)

# ---------------------------------------------------------------- third party
add_library(rnnoise STATIC
  third_party/rnnoise/src/denoise.c third_party/rnnoise/src/rnn.c third_party/rnnoise/src/rnn_data.c
  third_party/rnnoise/src/pitch.c third_party/rnnoise/src/kiss_fft.c third_party/rnnoise/src/celt_lpc.c)
target_include_directories(rnnoise PUBLIC third_party/rnnoise/include)
if(MSVC)
  target_compile_options(rnnoise PRIVATE /W0)
  target_compile_definitions(rnnoise PRIVATE _USE_MATH_DEFINES _CRT_SECURE_NO_WARNINGS)
endif()
if(NOT WIN32)
  target_link_libraries(rnnoise PUBLIC m)
endif()

# ---------------------------------------------------------------- QianSheng libraries
# Platform-independent DSP core (also used by the tests and future plugin hosts).
add_library(qs_dsp STATIC
  src/dsp/pitch_tracker.cpp src/dsp/voice_shifter.cpp src/dsp/effects.cpp src/dsp/denoise.cpp
  src/dsp/voice_engine.cpp src/dsp/presets.cpp)
target_include_directories(qs_dsp PUBLIC src)
target_link_libraries(qs_dsp PUBLIC rnnoise)

# Settings/presets + small OS helpers (platform.cpp has portable stubs off Windows).
add_library(qs_appcore STATIC src/app/config.cpp src/app/platform.cpp)
target_include_directories(qs_appcore PUBLIC src ${QS_GEN_DIR})
target_link_libraries(qs_appcore PUBLIC qs_dsp)
if(WIN32)
  target_link_libraries(qs_appcore PUBLIC shell32 comdlg32 advapi32 ole32 user32)
endif()

foreach(t qs_dsp qs_appcore)
  if(MSVC)
    target_compile_options(${t} PRIVATE /utf-8 /W3 /permissive-)
    target_compile_definitions(${t} PRIVATE _CRT_SECURE_NO_WARNINGS UNICODE _UNICODE)
  else()
    target_compile_options(${t} PRIVATE -Wall -Wextra -Wno-missing-field-initializers -Wno-unused-parameter)
  endif()
endforeach()

# ---------------------------------------------------------------- the Windows application
if(WIN32)
  add_library(imgui STATIC
    third_party/imgui/imgui.cpp third_party/imgui/imgui_draw.cpp third_party/imgui/imgui_tables.cpp
    third_party/imgui/imgui_widgets.cpp third_party/imgui/imgui_impl_win32.cpp third_party/imgui/imgui_impl_dx11.cpp)
  target_include_directories(imgui PUBLIC third_party/imgui)
  target_compile_definitions(imgui PUBLIC IMGUI_DISABLE_OBSOLETE_FUNCTIONS UNICODE _UNICODE)

  # The resource script and manifest carry the version; the icon is copied next to them so the
  # resource compiler only sees relative, ASCII file names.
  configure_file(res/app.rc.in ${QS_GEN_DIR}/app.rc @ONLY)
  configure_file(res/app.manifest.in ${QS_GEN_DIR}/app.manifest @ONLY)
  configure_file(res/app.ico ${QS_GEN_DIR}/app.ico COPYONLY)

  add_executable(QianSheng WIN32
    src/app/miniaudio_impl.c src/app/audio_engine.cpp src/app/soundboard.cpp
    src/app/hotkeys.cpp src/app/app.cpp src/app/main_win.cpp src/app/diagnostics.cpp
    ${QS_GEN_DIR}/app.rc)
  target_link_libraries(QianSheng PRIVATE qs_appcore qs_dsp imgui
    d3d11 d3dcompiler dxgi dwmapi imm32 shell32 comdlg32 advapi32 winmm user32 ole32)
  if(MSVC)
    # UTF-8 source (Chinese UI strings); the manifest comes from the resource script.
    target_compile_options(QianSheng PRIVATE /utf-8 /W3 /permissive-)
    target_compile_options(imgui PRIVATE /utf-8)
    target_compile_definitions(QianSheng PRIVATE _CRT_SECURE_NO_WARNINGS)
    # 0x800 = LOAD_LIBRARY_SEARCH_SYSTEM32: statically imported DLLs that are not KnownDLLs
    # (d3d11, d3dcompiler_47, dwmapi, winmm) are never picked up from the exe's folder.
    target_link_options(QianSheng PRIVATE /MANIFEST:NO /DEPENDENTLOADFLAG:0x800 /guard:cf /CETCOMPAT)
  else()
    target_link_options(QianSheng PRIVATE -municode -static)
  endif()
endif()

# ---------------------------------------------------------------- tests
# Every tests/test_*.cpp is a standalone program (own main(), exit code 0 = pass).
if(QS_BUILD_TESTS)
  enable_testing()
  file(GLOB QS_TEST_SUPPORT_SOURCES CONFIGURE_DEPENDS ${CMAKE_SOURCE_DIR}/tests/support/*.cpp)
  add_library(qs_testsupport STATIC ${QS_TEST_SUPPORT_SOURCES})
  target_include_directories(qs_testsupport PUBLIC tests src ${QS_GEN_DIR})
  target_link_libraries(qs_testsupport PUBLIC qs_appcore qs_dsp)
  if(MSVC)
    target_compile_options(qs_testsupport PRIVATE /utf-8 /W3 /permissive-)
    target_compile_definitions(qs_testsupport PUBLIC _USE_MATH_DEFINES _CRT_SECURE_NO_WARNINGS)
  endif()

  file(GLOB QS_TEST_SOURCES CONFIGURE_DEPENDS ${CMAKE_SOURCE_DIR}/tests/test_*.cpp)
  foreach(src ${QS_TEST_SOURCES})
    get_filename_component(name ${src} NAME_WE)
    add_executable(${name} ${src})
    target_link_libraries(${name} PRIVATE qs_testsupport)
    set_target_properties(${name} PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/tests)
    if(MSVC)
      target_compile_options(${name} PRIVATE /utf-8 /W3 /permissive-)
    else()
      target_compile_options(${name} PRIVATE -Wall -Wextra -Wno-missing-field-initializers -Wno-unused-parameter)
    endif()
    add_test(NAME ${name} COMMAND ${name})
    set_tests_properties(${name} PROPERTIES TIMEOUT 600)
  endforeach()

  if(WIN32 AND TARGET test_dll_search_order)
    target_link_libraries(test_dll_search_order PRIVATE winmm)
  endif()
  if(MSVC AND TARGET test_dll_search_order)
    # A decoy winmm.dll next to the test exe: with the same link flags as the app it must be ignored.
    add_library(qs_decoy_winmm SHARED tests/support/decoy_winmm.c)
    # Its import library must not land in the build directory, where the linker would prefer it
    # over the SDK's winmm.lib for every other target.
    set_target_properties(qs_decoy_winmm PROPERTIES OUTPUT_NAME winmm
      RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/tests
      ARCHIVE_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/decoy
      LIBRARY_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/decoy)
    target_link_options(test_dll_search_order PRIVATE /DEPENDENTLOADFLAG:0x800)
    add_dependencies(test_dll_search_order qs_decoy_winmm)
  endif()
endif()
