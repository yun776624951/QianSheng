#!/usr/bin/env bash
# Cross-compiles QianSheng.exe for Windows x64 from Linux/macOS using Zig
# (pip install ziglang). On Windows you can use CMake + Visual Studio instead; the MSVC build
# is the reference release build (CI): it additionally links with /DEPENDENTLOADFLAG:0x800,
# /guard:cf and /CETCOMPAT, which this toolchain does not apply.
set -euo pipefail
cd "$(dirname "$0")"
ZIG="${ZIG:-python3 -m ziglang}"
TARGET=x86_64-windows-gnu
OUT=build/win
GEN="$OUT/generated"
mkdir -p "$OUT/obj" "$GEN"

# The version is defined once, in CMakeLists.txt; generate the same files CMake does.
VERSION=$(sed -n 's/^project(QianSheng VERSION \([0-9][0-9.]*\).*/\1/p' CMakeLists.txt)
IFS=. read -r VMAJ VMIN VPAT <<< "$VERSION"
subst() {
  sed -e "s/@PROJECT_VERSION@/$VERSION/g" -e "s/@PROJECT_VERSION_MAJOR@/$VMAJ/g" \
      -e "s/@PROJECT_VERSION_MINOR@/$VMIN/g" -e "s/@PROJECT_VERSION_PATCH@/$VPAT/g" "$1" > "$2"
}
subst src/app/version.h.in "$GEN/version.h"
subst res/app.rc.in "$GEN/app.rc"
subst res/app.manifest.in "$GEN/app.manifest"
cp res/app.ico "$GEN/app.ico"

CFLAGS="-target $TARGET -O2 -DNDEBUG -fno-sanitize=undefined"
CXXFLAGS="$CFLAGS -std=c++17 -Wall -Wextra -Wno-missing-field-initializers -Wno-unused-parameter -DUNICODE -D_UNICODE -D_WIN32_WINNT=0x0A00 -DIMGUI_DISABLE_OBSOLETE_FUNCTIONS -Ithird_party/rnnoise/include -Ithird_party/imgui -Isrc -I$GEN"
pids=()
compile() {  # src obj lang
  if [ "$3" = c ]; then $ZIG cc $CFLAGS -Ithird_party/rnnoise/include -c "$1" -o "$2" &
  else $ZIG c++ $CXXFLAGS -c "$1" -o "$2" & fi
  pids+=($!)
}
objs=()
for f in third_party/rnnoise/src/{denoise,rnn,rnn_data,pitch,kiss_fft,celt_lpc}.c src/app/miniaudio_impl.c; do
  o="$OUT/obj/c_$(basename "${f%.*}").o"; objs+=("$o")
  [ "$o" -nt "$f" ] || compile "$f" "$o" c
done
for f in third_party/imgui/{imgui,imgui_draw,imgui_tables,imgui_widgets,imgui_impl_win32,imgui_impl_dx11}.cpp \
         src/dsp/*.cpp src/app/{app,ai_page,ai_bridge,ai_runtime,child_process,audio_engine,config,diagnostics,hotkeys,main_win,platform,soundboard}.cpp; do
  o="$OUT/obj/$(basename "${f%.*}").o"; objs+=("$o")
  compile "$f" "$o" cpp
done
fail=0; for p in "${pids[@]}"; do wait "$p" || fail=1; done
[ $fail = 0 ] || { echo "compile failed"; exit 1; }
( cd "$GEN" && $ZIG rc /fo ../app.res app.rc )
$ZIG c++ -target $TARGET -O2 -municode -Wl,--subsystem,windows -o "$OUT/QianSheng.exe" "${objs[@]}" "$OUT/app.res" \
  -ld3d11 -ld3dcompiler_47 -ldxgi -lgdi32 -ldwmapi -limm32 -lshell32 -lcomdlg32 -ladvapi32 -lwinmm -luser32 -lole32 -luuid -lbcrypt
# the Python side of the AI voice ships next to the exe
rm -rf "$OUT/ai" && cp -r ai "$OUT/ai" && find "$OUT/ai" -name __pycache__ -type d -prune -exec rm -rf {} +
ls -la "$OUT/QianSheng.exe"
