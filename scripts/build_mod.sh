#!/usr/bin/env bash
# Builds dist/mod/dxgi.dll (the full WWM VR mod) + openxr_loader.dll. Environment: scripts/setup_env.sh (once), scripts/env.sh.
set -euo pipefail
HERE="$(cd "$(dirname "$0")/.." && pwd)"
source "$HERE/scripts/env.sh"
OUT="$HERE/dist/mod"; OBJ="$HERE/build/mod"
mkdir -p "$OBJ" "$OUT"
CF="$CFLAGS_WIN /O2 /Zi /W3 -Wno-unused-function -Wno-microsoft-cast -Wno-unused-variable -Wno-missing-field-initializers -DWIN32_LEAN_AND_MEAN -DNOMINMAX -D_CRT_SECURE_NO_WARNINGS -DXR_NO_PROTOTYPES -I$HERE/third_party/renderdoc -I$HERE/vrkit -I$HERE/vrkit/third_party/imgui -I$HERE/src/mod"
for f in buffer.c hook.c trampoline.c hde/hde64.c; do
  o="$OBJ/mh_$(basename "$f" .c).obj"; [ -f "$o" ] || $L/clang-cl $CF /c /Fo"$o" -- "$DEPS/minhook/src/$f"
done
OBJS=()
pids=()
for f in "$HERE"/src/mod/*.cpp "$HERE"/gen/dxgi_thunks.cpp "$HERE"/vrkit/*.cpp "$HERE"/vrkit/third_party/imgui/imgui*.cpp; do
  case "$f" in *d3d9*|*dx9*|*d3d12*) continue;; esac
  o="$OBJ/$(basename "$f" .cpp).obj"
  OBJS+=("$o")
  if [ ! -f "$o" ] || [ "$f" -nt "$o" ] || [ -n "$(find "$HERE/src/mod" "$HERE/vrkit" -maxdepth 1 -name '*.h' -newer "$o" 2>/dev/null | head -1)" ]; then
    $L/clang-cl $CF /std:c++20 /EHsc /c /Fo"$o" -- "$f" &
    pids+=($!)
  fi
done
# vrkit GPU guard: its vtable slot numbers come from the SDK's C declarations, so this one file is compiled as C
o="$OBJ/vrkit_gpu_guard_vt.obj"; OBJS+=("$o")
if [ ! -f "$o" ] || [ "$HERE/vrkit/vrkit_gpu_guard_vt.c" -nt "$o" ]; then $L/clang-cl $CF /TC /c /Fo"$o" -- "$HERE/vrkit/vrkit_gpu_guard_vt.c" & pids+=($!); fi
fail=0; for p in "${pids[@]}"; do wait $p || fail=1; done; [ $fail = 0 ] || { echo BUILD FAILED; exit 1; }
$L/lld-link $LDFLAGS_WIN /dll /debug /out:"$OUT/dxgi.dll" /pdb:"$OUT/dxgi.pdb" \
  /def:"$HERE/gen/dxgi.def" "${OBJS[@]}" "$OBJ"/mh_*.obj \
  kernel32.lib user32.lib psapi.lib d3d11.lib d3dcompiler.lib advapi32.lib dxgi.lib mfplat.lib mfuuid.lib mfreadwrite.lib ole32.lib oleaut32.lib shell32.lib
cp "$DEPS/openxr_loader/x64/bin/openxr_loader.dll" "$OUT/"
ls -la "$OUT"
