#!/usr/bin/env bash
# Cross-compiles QianSheng.exe for Windows x64 from Linux/macOS using Zig
# (pip install ziglang). On Windows you can use CMake + Visual Studio instead.
set -euo pipefail
cd "$(dirname "$0")"
ZIG="${ZIG:-python3 -m ziglang}"
TARGET=x86_64-windows-gnu
OUT=build/win
mkdir -p "$OUT/obj"
CFLAGS="-target $TARGET -O2 -DNDEBUG -fno-sanitize=undefined"
CXXFLAGS="$CFLAGS -std=c++17 -Wall -Wextra -Wno-missing-field-initializers -Wno-unused-parameter -DUNICODE -D_UNICODE -DIMGUI_DISABLE_OBSOLETE_FUNCTIONS -Ithird_party/rnnoise/include -Ithird_party/imgui"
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
         src/dsp/*.cpp src/app/{app,audio_engine,config,diagnostics,hotkeys,main_win,platform,soundboard}.cpp; do
  o="$OUT/obj/$(basename "${f%.*}").o"; objs+=("$o")
  compile "$f" "$o" cpp
done
fail=0; for p in "${pids[@]}"; do wait "$p" || fail=1; done
[ $fail = 0 ] || { echo "compile failed"; exit 1; }
( cd res && $ZIG rc /fo ../$OUT/app.res app.rc )
$ZIG c++ -target $TARGET -O2 -municode -Wl,--subsystem,windows -o "$OUT/QianSheng.exe" "${objs[@]}" "$OUT/app.res" \
  -ld3d11 -ld3dcompiler_47 -ldxgi -lgdi32 -ldwmapi -limm32 -lshell32 -lcomdlg32 -ladvapi32 -lwinmm -luser32 -lole32
ls -la "$OUT/QianSheng.exe"
