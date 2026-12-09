# QianSheng - real-time voice changer for Windows.
# Visual Studio 2019/2022:  cmake -S . -B build-msvc -A x64 && cmake --build build-msvc --config Release
# (or just run build.bat). MinGW-w64 also works. Cross-compiling from Linux: ./build_zig.sh
# Tests: ctest --test-dir build-msvc -C Release --output-on-failure
# On non-Windows hosts only the DSP/config libraries and the tests are built (CI, sanitizers).
cmake_minimum_required(VERSION 3.16)
# The ONLY place the version is defined; version.h, the .rc and the manifest are generated from it.
project(QianSheng VERSION 1.5.0 LANGUAGES C CXX)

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
add_library(qs_appcore STATIC src/app/config.cpp src/app/platform.cpp src/app/link_monitor.cpp
  src/app/applog.cpp src/app/zipwriter.cpp src/app/diagbundle.cpp src/app/crashdump.cpp
  src/app/preview.cpp)
target_include_directories(qs_appcore PUBLIC src ${QS_GEN_DIR})
target_link_libraries(qs_appcore PUBLIC qs_dsp)
if(WIN32)
  target_link_libraries(qs_appcore PUBLIC shell32 comdlg32 advapi32 ole32 user32 uuid dbghelp)
endif()

# AI voice: worker client (shared memory), child processes (Job Objects), model library, tools.
# Windows-only at run time; the sources compile everywhere (stubs) so the tests link on CI.
add_library(qs_ai STATIC src/app/child_process.cpp src/app/ai_bridge.cpp src/app/ai_runtime.cpp)
target_link_libraries(qs_ai PUBLIC qs_appcore)
if(WIN32)
  target_link_libraries(qs_ai PUBLIC bcrypt)
endif()

foreach(t qs_dsp qs_appcore qs_ai)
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
    src/app/hotkeys.cpp src/app/app.cpp src/app/ai_page.cpp src/app/main_win.cpp src/app/diagnostics.cpp
    src/app/chain_bar.cpp src/app/preview_ui.cpp
    ${QS_GEN_DIR}/app.rc)
  target_link_libraries(QianSheng PRIVATE qs_ai qs_appcore qs_dsp imgui
    d3d11 d3dcompiler dxgi dwmapi imm32 shell32 comdlg32 advapi32 winmm user32 ole32 uuid)
  # The Python side of the AI voice (qs_ai, vendored RVC, setup script) ships next to the exe.
  # copy_directory packed every __pycache__ and rewrote the whole tree on every link, so the step
  # runs a generated script that copies only what ships and leaves up-to-date files alone.
  file(WRITE ${QS_GEN_DIR}/copy_ai.cmake [==[
# Generated by CMakeLists.txt; run as a POST_BUILD step of QianSheng:
#   cmake -DQS_AI_SRC=<source>/ai -DQS_AI_DEST=<exe dir>/ai -P copy_ai.cmake
if(NOT QS_AI_SRC OR NOT QS_AI_DEST)
  message(FATAL_ERROR "copy_ai.cmake needs -DQS_AI_SRC=<dir> and -DQS_AI_DEST=<dir>")
endif()
get_filename_component(QS_AI_SRC "${QS_AI_SRC}" ABSOLUTE)
get_filename_component(QS_AI_DEST "${QS_AI_DEST}" ABSOLUTE)
if(NOT IS_DIRECTORY "${QS_AI_SRC}")
  message(FATAL_ERROR "copy_ai.cmake: ${QS_AI_SRC} is not a directory")
endif()
# The pruning below must never run on the source tree itself.
if(EXISTS "${QS_AI_DEST}")
  get_filename_component(qs_src_real "${QS_AI_SRC}" REALPATH)
  get_filename_component(qs_dest_real "${QS_AI_DEST}" REALPATH)
  if(qs_src_real STREQUAL qs_dest_real)
    message(FATAL_ERROR "copy_ai.cmake: source and destination are the same directory")
  endif()
endif()
# What ships: the worker package, the vendored RVC subset, its tests and the environment files.
foreach(qs_entry qs_ai rvc tests requirements.txt setup_env.ps1)
  if(NOT EXISTS "${QS_AI_SRC}/${qs_entry}")
    message(FATAL_ERROR "copy_ai.cmake: ${QS_AI_SRC}/${qs_entry} is missing")
  endif()
endforeach()
# Bytecode caches left by an earlier build, or by a worker started from the output folder, must
# not ship either.
file(GLOB_RECURSE qs_stale LIST_DIRECTORIES true "${QS_AI_DEST}/__pycache__")
foreach(qs_dir IN LISTS qs_stale)
  file(REMOVE_RECURSE "${qs_dir}")
endforeach()
file(GLOB_RECURSE qs_stale LIST_DIRECTORIES false "${QS_AI_DEST}/*.pyc")
if(qs_stale)
  file(REMOVE ${qs_stale})
endif()
# file(COPY) keeps the source timestamps and skips files whose copy is already up to date, so an
# incremental build does not rewrite the tree.
file(COPY "${QS_AI_SRC}/qs_ai" "${QS_AI_SRC}/rvc" "${QS_AI_SRC}/tests"
     DESTINATION "${QS_AI_DEST}"
     PATTERN "__pycache__" EXCLUDE
     PATTERN "*.pyc" EXCLUDE)
file(COPY "${QS_AI_SRC}/requirements.txt" "${QS_AI_SRC}/setup_env.ps1" DESTINATION "${QS_AI_DEST}")
file(GLOB_RECURSE qs_files LIST_DIRECTORIES false "${QS_AI_DEST}/*")
list(LENGTH qs_files qs_count)
message(STATUS "ai/: ${qs_count} file(s) next to QianSheng.exe")
]==])
  add_custom_command(TARGET QianSheng POST_BUILD
    COMMAND ${CMAKE_COMMAND} -DQS_AI_SRC=${CMAKE_SOURCE_DIR}/ai
            -DQS_AI_DEST=$<TARGET_FILE_DIR:QianSheng>/ai -P ${QS_GEN_DIR}/copy_ai.cmake
    COMMENT "Copying ai/ next to QianSheng.exe")

  # Offscreen UI screenshots (no window, no audio devices): cmake --build <dir> --target qs_ui_shot
  if(MSVC)
    add_executable(qs_ui_shot EXCLUDE_FROM_ALL tools/ui_shot_win.cpp
      src/app/miniaudio_impl.c src/app/audio_engine.cpp src/app/soundboard.cpp
      src/app/hotkeys.cpp src/app/app.cpp src/app/ai_page.cpp src/app/diagnostics.cpp
      src/app/chain_bar.cpp src/app/preview_ui.cpp)
    target_compile_definitions(qs_ui_shot PRIVATE QS_UI_PREVIEW _CRT_SECURE_NO_WARNINGS)
    target_compile_options(qs_ui_shot PRIVATE /utf-8 /W3 /permissive-)
    target_link_libraries(qs_ui_shot PRIVATE qs_ai qs_appcore qs_dsp imgui
      d3d11 d3dcompiler dxgi windowscodecs dwmapi imm32 shell32 comdlg32 advapi32 winmm user32 ole32 uuid)
    target_link_options(qs_ui_shot PRIVATE /DEPENDENTLOADFLAG:0x800)
    # next to QianSheng.exe, so it finds the same ai\ folder
    set_target_properties(qs_ui_shot PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR})
  endif()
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
  target_link_libraries(qs_testsupport PUBLIC qs_ai qs_appcore qs_dsp)
  # where the source tree is (UTF-8 header: the path may contain non-ASCII characters)
  file(WRITE ${QS_GEN_DIR}/test_paths.h.tmp "#pragma once\n#define QS_SOURCE_DIR \"${CMAKE_SOURCE_DIR}\"\n")
  configure_file(${QS_GEN_DIR}/test_paths.h.tmp ${QS_GEN_DIR}/test_paths.h COPYONLY)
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
      # same DLL search hardening as the app (build/tests also holds the decoy winmm.dll)
      target_link_options(${name} PRIVATE /DEPENDENTLOADFLAG:0x800)
    else()
      target_compile_options(${name} PRIVATE -Wall -Wextra -Wno-missing-field-initializers -Wno-unused-parameter)
    endif()
    add_test(NAME ${name} COMMAND ${name})
    set_tests_properties(${name} PROPERTIES TIMEOUT 600)
  endforeach()

  if(TARGET test_input_robustness)
    # About 110 s in a Release build and several times that under ASan/UBSan, where the 600 s
    # default cut it off (CI: linux-sanitizers).
    set_tests_properties(test_input_robustness PROPERTIES TIMEOUT 1800)
  endif()

  if(WIN32 AND TARGET test_dll_search_order)
    target_link_libraries(test_dll_search_order PRIVATE winmm)
  endif()
  if(TARGET test_ai_real_worker)
    # needs QS_TEST_REAL_MODEL, QS_TEST_PYTHON and QS_TEST_AI_DIR; skipped (77) without them
    set_tests_properties(test_ai_real_worker PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 600)
    if(WIN32)
      target_link_libraries(test_ai_real_worker PRIVATE winmm)
    endif()
  endif()
  if(TARGET test_preview_device)
    # needs a playback device; off Windows the test returns 77 itself, and CTest needs to be told that is a skip
    set_tests_properties(test_preview_device PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 60)
    # the device layer is not part of qs_appcore: build it into this test only
    target_sources(test_preview_device PRIVATE src/app/miniaudio_impl.c src/app/audio_engine.cpp src/app/soundboard.cpp)
    if(WIN32)
      target_link_libraries(test_preview_device PRIVATE winmm)
    endif()
  endif()
  if(TARGET test_crashdump)
    # off Windows the test returns 77 itself (no minidumps there); CTest needs to be told that is a skip
    set_tests_properties(test_crashdump PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 120)
  endif()
  if(TARGET test_link_monitor)
    # needs a virtual cable whose capture endpoint is active (VB-CABLE); skipped (77) without one
    set_tests_properties(test_link_monitor PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 120)
  endif()
  if(TARGET test_ai_bridge)
    # needs a Python interpreter (QS_TEST_PYTHON) and ai/qs_ai; skipped (77) without them
    set_tests_properties(test_ai_bridge PROPERTIES SKIP_RETURN_CODE 77)
    if(WIN32)
      target_link_libraries(test_ai_bridge PRIVATE winmm)
    endif()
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
    add_dependencies(test_dll_search_order qs_decoy_winmm)
  endif()
endif()
