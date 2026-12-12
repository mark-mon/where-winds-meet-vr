// Where Winds Meet VR - entry point. Built as dxgi.dll and placed next to wwm.exe (a d3d11.dll proxy makes the game
// show its "Download Notification" resource-repair dialog; dxgi.dll does not).
// Every dxgi export is forwarded to System32\dxgi.dll (generated jmp thunks, gen/dxgi_thunks.cpp). The factory
// creators are our own so the swapchain hooks can be installed on the game's factories.
// The VR modules are the Star Ocean The Divine Force VR code base (namespace so6vr), adapted.
#include <windows.h>
#include <dxgi1_2.h>
#include <intrin.h>
#include <string>
#include "log.h"
#include "config.h"
#include "d3d_hooks.h"
#include "camera_probe.h"
#include "render_res.h"
#include "image_quality.h"
#include "rdoc.h"
#include "mod_paths.h"
#include "wwm_dump.h"

#define WWMVR_VERSION "0.10.55-dx12"
namespace so6vr { const char* g_modVersion = WWMVR_VERSION; }

extern "C" void* g_fwd[];
extern "C" const char* const g_fwdNames[];
extern "C" const int g_fwdCount;

namespace so6vr {
void InstallCrashLog();
static std::wstring g_modDir;
const std::wstring& ModDir() { return g_modDir; }
}

namespace {

constexpr DWORD kKnownExeSize = 60892152;   // wwm.exe 1.15.5.65319 (2026-11-14)
HMODULE g_real = nullptr;
bool g_active = false;   // VR modules running (we are in wwm.exe and Enabled=1)

HMODULE Real() {
    if (!g_real) {
        wchar_t sys[MAX_PATH];
        GetSystemDirectoryW(sys, MAX_PATH);
        g_real = LoadLibraryW((std::wstring(sys) + L"\\dxgi.dll").c_str());
    }
    return g_real;
}
FARPROC RealProc(const char* n) { HMODULE m = Real(); return m ? GetProcAddress(m, n) : nullptr; }

HRESULT WINAPI FailStub() { return E_NOTIMPL; }

bool IsTargetProcess() {
    wchar_t path[MAX_PATH]; GetModuleFileNameW(nullptr, path, MAX_PATH);
    const wchar_t* name = wcsrchr(path, L'\\');
    name = name ? name + 1 : path;
    return _wcsicmp(name, L"wwm.exe") == 0;
}

void LogExeInfo() {
    wchar_t path[MAX_PATH]; GetModuleFileNameW(nullptr, path, MAX_PATH);
    DWORD size = 0;
    HANDLE h = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (h != INVALID_HANDLE_VALUE) { size = GetFileSize(h, nullptr); CloseHandle(h); }
    char p8[MAX_PATH * 3]; WideCharToMultiByte(CP_UTF8, 0, path, -1, p8, sizeof(p8), nullptr, nullptr);
    LOGI("exe: %s base=%p size=%lu", p8, GetModuleHandleW(nullptr), size);
    if (size != kKnownExeSize) LOGI("wwm.exe is another build than the one this mod was developed on (%lu bytes): its camera functions are searched at run time, see the 'camera:' lines", kKnownExeSize);
    LOGI("cmd: %ls", GetCommandLineW());
}

void Startup() {
    wchar_t la[MAX_PATH] = L"";
    GetEnvironmentVariableW(L"LOCALAPPDATA", la, MAX_PATH);
    so6vr::g_modDir = std::wstring(la) + L"\\WWMVR";
    CreateDirectoryW(so6vr::g_modDir.c_str(), nullptr);

    // keep the logs of the two sessions before this one (a crash is usually reported after the game was restarted)
    MoveFileExW((so6vr::g_modDir + L"\\wwmvr_prev.log").c_str(), (so6vr::g_modDir + L"\\wwmvr_prev2.log").c_str(), MOVEFILE_REPLACE_EXISTING);
    MoveFileExW((so6vr::g_modDir + L"\\wwmvr.log").c_str(), (so6vr::g_modDir + L"\\wwmvr_prev.log").c_str(), MOVEFILE_REPLACE_EXISTING);
    so6vr::Log::Open((so6vr::g_modDir + L"\\wwmvr.log").c_str());
    LOGI("Where Winds Meet VR mod %s (dxgi.dll proxy, built " __DATE__ " " __TIME__ ")", WWMVR_VERSION);
    LogExeInfo();
    LOGI("real dxgi.dll at %p, %d forwarded exports", Real(), g_fwdCount);
    so6vr::LoadConfig(so6vr::g_modDir);
    if (!so6vr::g_config.enabled) { LOGI("Enabled=0 in config.txt; plain dxgi passthrough"); return; }
    so6vr::RdocInit(so6vr::g_modDir);
    so6vr::InstallCrashLog();
    if (so6vr::InstallD3DHooks()) LOGI("hooks ready");
    so6vr::RenderResInstall();
    so6vr::DumpInstall();
    g_active = true;
    // Game-specific stages (camera, render resolution, image options) are not ported to WWM yet.
}

} // namespace

extern "C" void* ResolveFwd(int i) {
    void* p = (void*)RealProc(g_fwdNames[i]);
    if (!p) p = (void*)FailStub;
    g_fwd[i] = p;
    return p;
}

// ---- own exports: the factory creators ----
typedef HRESULT(WINAPI* PFN_CF)(REFIID, void**);
typedef HRESULT(WINAPI* PFN_CF2)(UINT, REFIID, void**);

static void AfterFactory(const char* fn, void* ret, HRESULT hr, void** out) {
    static int n = 0;
    if (++n <= 12) {
        HMODULE m = nullptr; wchar_t mn[MAX_PATH] = L"?";
        if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCWSTR)ret, &m))
            GetModuleFileNameW(m, mn, MAX_PATH);
        const wchar_t* b = wcsrchr(mn, L'\\');
        LOGI("%s #%d from %ls+0x%llx -> 0x%08lx", fn, n, b ? b + 1 : mn, (unsigned long long)((uintptr_t)ret - (uintptr_t)m), hr);
    }
    if (g_active && SUCCEEDED(hr) && out && *out) so6vr::HookFactory(*out);
}
extern "C" HRESULT WINAPI Own_CreateDXGIFactory(REFIID r, void** o) {
    static auto f = (PFN_CF)RealProc("CreateDXGIFactory");
    HRESULT hr = f ? f(r, o) : E_FAIL; AfterFactory("CreateDXGIFactory", _ReturnAddress(), hr, o); return hr;
}
extern "C" HRESULT WINAPI Own_CreateDXGIFactory1(REFIID r, void** o) {
    static auto f = (PFN_CF)RealProc("CreateDXGIFactory1");
    HRESULT hr = f ? f(r, o) : E_FAIL; AfterFactory("CreateDXGIFactory1", _ReturnAddress(), hr, o); return hr;
}
extern "C" HRESULT WINAPI Own_CreateDXGIFactory2(UINT fl, REFIID r, void** o) {
    static auto f = (PFN_CF2)RealProc("CreateDXGIFactory2");
    HRESULT hr = f ? f(fl, r, o) : E_FAIL; AfterFactory("CreateDXGIFactory2", _ReturnAddress(), hr, o); return hr;
}

BOOL WINAPI DllMain(HINSTANCE inst, DWORD reason, LPVOID reserved) {
    switch (reason) {
    case DLL_PROCESS_ATTACH:
        DisableThreadLibraryCalls(inst);
        if (IsTargetProcess()) Startup();   // other processes loading this file just get dxgi passthrough
        break;
    case DLL_PROCESS_DETACH:
        if (g_active && !reserved) so6vr::RemoveD3DHooks();
        LOGI("unloading (%s)", reserved ? "process exit" : "FreeLibrary");
        so6vr::Log::Close();
        break;
    }
    return TRUE;
}
