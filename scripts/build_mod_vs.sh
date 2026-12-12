#!/usr/bin/env bash
# Windows build (Git Bash) with the clang-cl / lld-link that ship with Visual Studio 2022 ("C++ Clang tools for
# Windows" component), the MSVC STL and the installed Windows SDK. Same sources and flags as build_mod.sh; clang is
# needed because gen/dxgi_thunks.cpp and src/mod/loader_blob.cpp use GNU-style inline assembly.
#   WWMVR_DEPS = folder with minhook/ (src, include) and openxr/ (include/, x64/bin/openxr_loader.dll, x64/lib)
#                - the contents of openxr_loader_windows-1.1.65.zip from the OpenXR-SDK-Source release.
#   VSDIR, MSVCVER, SDKVER override the detected Visual Studio / MSVC / Windows SDK.
# Output: dist/mod/dxgi.dll (+ openxr_loader.dll).
set -euo pipefail
export MSYS2_ARG_CONV_EXCL="*" MSYS_NO_PATHCONV=1   # Git Bash must not turn /nologo, /c ... into paths
HERE="$(cd "$(dirname "$0")/.." && pwd)"
DEPS="${WWMVR_DEPS:-$HERE/../wwmvr_hags_deps}"
VSDIR="${VSDIR:-/c/Program Files/Microsoft Visual Studio/2022/Community}"
MSVCVER="${MSVCVER:-$(ls "$VSDIR/VC/Tools/MSVC" | sort -V | tail -1)}"
KITS="/c/Program Files (x86)/Windows Kits/10"
SDKVER="${SDKVER:-$(ls "$KITS/Include" | sort -V | tail -1)}"
L="$VSDIR/VC/Tools/Llvm/x64/bin"
MS="$VSDIR/VC/Tools/MSVC/$MSVCVER"
w() { cygpath -m "$1"; }
CFLAGS_WIN=(--target=x86_64-pc-windows-msvc /nologo /MT
  /imsvc"$(w "$MS/include")" /imsvc"$(w "$KITS/Include/$SDKVER/ucrt")" /imsvc"$(w "$KITS/Include/$SDKVER/um")" /imsvc"$(w "$KITS/Include/$SDKVER/shared")"
  /I"$(w "$DEPS/minhook/include")" /I"$(w "$DEPS/openxr/include")")
LDFLAGS_WIN=(/nologo /libpath:"$(w "$MS/lib/x64")" /libpath:"$(w "$KITS/Lib/$SDKVER/um/x64")" /libpath:"$(w "$KITS/Lib/$SDKVER/ucrt/x64")" /libpath:"$(w "$DEPS/openxr/x64/lib")")
OUT="$HERE/dist/mod"; OBJ="$HERE/build/mod_vs"
mkdir -p "$OBJ" "$OUT"
CF=("${CFLAGS_WIN[@]}" /O2 /Zi /W3 -Wno-unused-function -Wno-microsoft-cast -Wno-unused-variable -Wno-missing-field-initializers
  -DWIN32_LEAN_AND_MEAN -DNOMINMAX -D_CRT_SECURE_NO_WARNINGS -DXR_NO_PROTOTYPES "-DWWMVR_XR_LOADER=\"$(w "$DEPS/openxr/x64/bin/openxr_loader.dll")\""
  /I"$(w "$HERE/third_party/renderdoc")" /I"$(w "$HERE/vrkit")" /I"$(w "$HERE/vrkit/third_party/imgui")" /I"$(w "$HERE/src/mod")")
echo "VS $MSVCVER, SDK $SDKVER, $("$L/clang-cl" --version | head -1)"
for f in buffer.c hook.c trampoline.c hde/hde64.c; do
  o="$OBJ/mh_$(basename "$f" .c).obj"; [ -f "$o" ] || "$L/clang-cl" "${CF[@]}" /c /Fo"$(w "$o")" -- "$(w "$DEPS/minhook/src/$f")"
done
OBJS=(); pids=()
for f in "$HERE"/src/mod/*.cpp "$HERE"/gen/dxgi_thunks.cpp "$HERE"/vrkit/*.cpp "$HERE"/vrkit/third_party/imgui/imgui*.cpp; do
  case "$f" in *d3d9*|*dx9*|*d3d12*) continue;; esac
  o="$OBJ/$(basename "$f" .cpp).obj"; OBJS+=("$(w "$o")")
  if [ ! -f "$o" ] || [ "$f" -nt "$o" ] || [ -n "$(find "$HERE/src/mod" "$HERE/vrkit" -maxdepth 1 -name '*.h' -newer "$o" 2>/dev/null | head -1)" ]; then
    "$L/clang-cl" "${CF[@]}" /std:c++20 /EHsc /c /Fo"$(w "$o")" -- "$(w "$f")" &
    pids+=($!)
  fi
done
# vrkit GPU guard: vtable slot numbers from the SDK's C declarations - compiled as C
o="$OBJ/vrkit_gpu_guard_vt.obj"; OBJS+=("$(w "$o")")
if [ ! -f "$o" ] || [ "$HERE/vrkit/vrkit_gpu_guard_vt.c" -nt "$o" ]; then "$L/clang-cl" "${CF[@]}" /TC /c /Fo"$(w "$o")" -- "$(w "$HERE/vrkit/vrkit_gpu_guard_vt.c")" & pids+=($!); fi
fail=0; for p in "${pids[@]}"; do wait $p || fail=1; done; [ $fail = 0 ] || { echo BUILD FAILED; exit 1; }
MH=(); for o in "$OBJ"/mh_*.obj; do MH+=("$(w "$o")"); done
"$L/lld-link" "${LDFLAGS_WIN[@]}" /dll /debug /out:"$(w "$OUT/dxgi.dll")" /pdb:"$(w "$OUT/dxgi.pdb")" \
  /def:"$(w "$HERE/gen/dxgi.def")" "${OBJS[@]}" "${MH[@]}" \
  kernel32.lib user32.lib psapi.lib d3d11.lib d3dcompiler.lib advapi32.lib dxgi.lib mfplat.lib mfuuid.lib mfreadwrite.lib ole32.lib oleaut32.lib shell32.lib
cp "$DEPS/openxr/x64/bin/openxr_loader.dll" "$OUT/"
ls -la "$OUT"
