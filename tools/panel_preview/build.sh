#!/usr/bin/env bash
# Builds and runs the offline panel preview (tools/panel_preview/preview.cpp) with the Visual Studio 2022 clang-cl,
# same compiler flags as scripts/build_mod_vs.sh, into tools/panel_preview/obj and tools/panel_preview/out (PNG).
# Also compiles the mod's own menu_options.cpp into obj/ (compile check only).  ./build.sh [skin 0|1]
set -euo pipefail
export MSYS2_ARG_CONV_EXCL="*" MSYS_NO_PATHCONV=1
HERE="$(cd "$(dirname "$0")/../.." && pwd)"; P="$HERE/tools/panel_preview"
DEPS="${WWMVR_DEPS:-$HERE/../wwmvr_hags_deps}"
VSDIR="${VSDIR:-/c/Program Files/Microsoft Visual Studio/2022/Community}"
MSVCVER="${MSVCVER:-$(ls "$VSDIR/VC/Tools/MSVC" | sort -V | tail -1)}"
KITS="/c/Program Files (x86)/Windows Kits/10"; SDKVER="${SDKVER:-$(ls "$KITS/Include" | sort -V | tail -1)}"
L="$VSDIR/VC/Tools/Llvm/x64/bin"; MS="$VSDIR/VC/Tools/MSVC/$MSVCVER"
w() { cygpath -m "$1"; }
CF=(--target=x86_64-pc-windows-msvc /nologo /MT
  /imsvc"$(w "$MS/include")" /imsvc"$(w "$KITS/Include/$SDKVER/ucrt")" /imsvc"$(w "$KITS/Include/$SDKVER/um")" /imsvc"$(w "$KITS/Include/$SDKVER/shared")"
  /I"$(w "$DEPS/minhook/include")" /I"$(w "$DEPS/openxr/include")"
  /O2 /W3 -Wno-unused-function -Wno-microsoft-cast -Wno-unused-variable -Wno-missing-field-initializers
  -DWIN32_LEAN_AND_MEAN -DNOMINMAX -D_CRT_SECURE_NO_WARNINGS -DXR_NO_PROTOTYPES
  /I"$(w "$HERE/third_party/renderdoc")" /I"$(w "$HERE/vrkit")" /I"$(w "$HERE/vrkit/third_party/imgui")" /I"$(w "$HERE/src/mod")")
OBJ="$P/obj"; OUT="$P/out"; mkdir -p "$OBJ" "$OUT"
for f in buffer.c hook.c trampoline.c hde/hde64.c; do
  o="$OBJ/mh_$(basename "$f" .c).obj"; [ -f "$o" ] || "$L/clang-cl" "${CF[@]}" /c /Fo"$(w "$o")" -- "$(w "$DEPS/minhook/src/$f")"
done
OBJS=()
for f in "$P/preview.cpp" "$HERE/src/mod/wwm_font_data.cpp" "$HERE/vrkit/vrkit_menu.cpp" "$HERE/vrkit/vrkit_menu_core.cpp" "$HERE/vrkit/vrkit_menu_skin.cpp" \
         "$HERE/vrkit/vrkit_options.cpp" "$HERE/vrkit/vrkit_input.cpp" "$HERE"/vrkit/third_party/imgui/imgui*.cpp; do
  o="$OBJ/$(basename "$f" .cpp).obj"; OBJS+=("$(w "$o")")
  if [ ! -f "$o" ] || [ "$f" -nt "$o" ] || [ -n "$(find "$HERE/vrkit" -maxdepth 1 -name '*.h' -newer "$o" | head -1)" ]; then
    "$L/clang-cl" "${CF[@]}" /std:c++20 /EHsc /c /Fo"$(w "$o")" -- "$(w "$f")"
  fi
done
for o in "$OBJ"/mh_*.obj; do OBJS+=("$(w "$o")"); done
"$L/lld-link" /nologo /libpath:"$(w "$MS/lib/x64")" /libpath:"$(w "$KITS/Lib/$SDKVER/um/x64")" /libpath:"$(w "$KITS/Lib/$SDKVER/ucrt/x64")" \
  /out:"$(w "$P/obj/preview.exe")" "${OBJS[@]}" kernel32.lib user32.lib d3d11.lib dxgi.lib d3dcompiler.lib
rm -f "$OUT"/*.bmp "$OUT"/*.png
"$P/obj/preview.exe" "$(w "$OUT")" "${1:-1}"
python -c "
import glob,os
from PIL import Image
for f in glob.glob(r'$(w "$OUT")/*.bmp'):
    Image.open(f).save(f[:-4]+'.png'); os.remove(f)
"
ls "$OUT"
