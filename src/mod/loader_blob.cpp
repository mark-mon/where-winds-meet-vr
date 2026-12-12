// openxr_loader.dll inside the mod's DLL: installing is "copy dxgi.dll next to wwm.exe" and nothing else.
// xr_runtime.cpp writes it into the mod folder when it is missing there or differs.
// (0.10.23 linked the loader statically instead: about 10 % slower in the headset on the user's PC, backed out.)
// WWMVR_XR_LOADER: path of openxr_loader.dll (scripts/build_mod_vs.sh sets it; the Linux build keeps the /opt path).
#ifndef WWMVR_XR_LOADER
#define WWMVR_XR_LOADER "/opt/so6deps/openxr_loader/x64/bin/openxr_loader.dll"
#endif
__asm__(".section .rdata,\"dr\"\n"
        ".globl g_xrLoaderBlob\n.globl g_xrLoaderBlobEnd\n"
        ".balign 16\n"
        "g_xrLoaderBlob:\n"
        ".incbin \"" WWMVR_XR_LOADER "\"\n"
        "g_xrLoaderBlobEnd:\n"
        ".byte 0\n");
