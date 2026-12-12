// Where Winds Meet: render resolution independent of the game window.
//
// The game renders at its window's client size (it follows WM_SIZE / GetClientRect and calls ResizeBuffers).
// To render each eye at the headset's size - usually larger than the monitor - the game is told a client size
// of our choosing: the window procedure is subclassed (WM_SIZE carries the wanted size, mouse positions are
// scaled) and user32!GetClientRect answers with it for the game's window. The real window keeps its size; DXGI
// stretches the larger back buffer into it for the monitor.
//
//   RenderResolution = Game   the window's own size (nothing here is active)
//                      Auto   the headset's recommended per-eye height x RenderScale
//                      WxH    that height x RenderScale
// The WIDTH always follows from the headset frustum's shape (see MatchWindowAspect: the engine's lighting needs
// picture aspect = frustum aspect).
#include "render_res.h"
#include "config.h"
#include "hook_util.h"
#include "log.h"

#include <windows.h>
#include <windowsx.h>
#include <dxgi.h>
#include <string>
#include <atomic>
#include <cmath>
#include <intrin.h>

namespace so6vr {

void StereoBackbufferSize(uint32_t& w, uint32_t& h);
extern HWND g_gameWnd;
extern int g_matchAspect;
extern int g_win3d; extern int g_winFill;   // wwm_head.cpp, below (0.10.52)

std::atomic<uint32_t> g_hmdW{0}, g_hmdH{0};      // recommended per-eye size from the OpenXR runtime
namespace {
std::atomic<int> g_fakeW{0}, g_fakeH{0};         // client size the game is told (0 = its real one)
using PFN_GetClientRect = BOOL (WINAPI*)(HWND, LPRECT);
PFN_GetClientRect o_GetClientRect = nullptr;
WNDPROC g_origProc = nullptr; HWND g_subWnd = nullptr; bool g_unicode = true;

BOOL WINAPI hk_GetClientRect(HWND w, LPRECT r) {
    BOOL ok = o_GetClientRect(w, r);
    int fw = g_fakeW.load(), fh = g_fakeH.load();
    if (ok && r && fw && w == g_subWnd) { r->left = 0; r->top = 0; r->right = fw; r->bottom = fh; }
    return ok;
}

LRESULT CALLBACK SubProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    int fw = g_fakeW.load(), fh = g_fakeH.load();
    if (fw) {
        if (m == WM_SIZE) { if (w != SIZE_MINIMIZED) l = MAKELPARAM(fw, fh); }
        else if (m >= WM_MOUSEFIRST && m <= WM_MOUSELAST && m != WM_MOUSEWHEEL && m != WM_MOUSEHWHEEL) {
            RECT rc{};                                    // client-relative positions: real -> what the game believes
            if (o_GetClientRect && o_GetClientRect(h, &rc) && rc.right > 0 && rc.bottom > 0) {
                int x = GET_X_LPARAM(l) * fw / rc.right, y = GET_Y_LPARAM(l) * fh / rc.bottom;
                l = MAKELPARAM(x, y);
            }
        }
    }
    return g_unicode ? CallWindowProcW(g_origProc, h, m, w, l) : CallWindowProcA(g_origProc, h, m, w, l);
}

bool EnsureHooks(HWND wnd) {
    static bool failed = false;
    if (failed) return false;
    if (!o_GetClientRect) {
        HMODULE u = GetModuleHandleW(L"user32.dll");
        void* p = u ? (void*)GetProcAddress(u, "GetClientRect") : nullptr;
        if (!p || !Hook(p, (void*)hk_GetClientRect, (void**)&o_GetClientRect, "user32!GetClientRect")) { failed = true; return false; }
    }
    if (g_subWnd != wnd) {
        g_unicode = IsWindowUnicode(wnd) != 0;
        LONG_PTR prev = g_unicode ? SetWindowLongPtrW(wnd, GWLP_WNDPROC, (LONG_PTR)SubProc) : SetWindowLongPtrA(wnd, GWLP_WNDPROC, (LONG_PTR)SubProc);
        if (!prev) { LOGE("render size: could not subclass the game window (%lu)", GetLastError()); failed = true; return false; }
        g_origProc = (WNDPROC)prev; g_subWnd = wnd;
        LOGI("render size: game window %p subclassed (%s)", wnd, g_unicode ? "unicode" : "ansi");
    }
    return true;
}

// The real client size (our own GetClientRect hook must not answer for us).
bool RealClient(HWND wnd, int& w, int& h) {
    RECT rc{};
    BOOL ok = o_GetClientRect ? o_GetClientRect(wnd, &rc) : GetClientRect(wnd, &rc);
    w = rc.right - rc.left; h = rc.bottom - rc.top;
    return ok && w > 0 && h > 0;
}

void Tell(HWND wnd, int w, int h) {   // make the game look at "its" client size again
    PostMessageW(wnd, WM_SIZE, SIZE_RESTORED, MAKELPARAM(w, h));
}

// The real window gets the frustum's shape too, so the monitor picture is not distorted (and, in Game mode,
// because the picture IS the window: the engine's lighting needs picture aspect = frustum aspect).
bool ShapeWindow(HWND wnd, float want, int gameW, int gameH, bool gameIsWindow) {   // true = it has the shape
    static DWORD last = 0; static int tries = 0; static bool said = false;
    int cw = 0, ch = 0;
    if (!RealClient(wnd, cw, ch) || cw < 200 || ch < 200) return false;
    float have = gameIsWindow ? (float)gameW / (float)gameH : (float)cw / (float)ch;
    if (fabsf(have / want - 1.0f) < 0.004f) { tries = 0; if (!said) { said = true; LOGI("camera: picture %dx%d has the headset frustum's shape (%.3f)", gameW, gameH, want); } return true; }
    DWORD now = GetTickCount();
    if (now - last < 2500 || tries >= 6) return false;
    last = now; tries++; said = false;
    if (IsIconic(wnd)) return false;
    if (IsZoomed(wnd)) { ShowWindowAsync(wnd, SW_RESTORE); LOGI("camera: game window is maximised - restoring it to change its shape"); return false; }
    RECT wr{};
    if (!GetWindowRect(wnd, &wr)) return false;
    int nw = cw, nh = ch;
    if (want < (float)cw / (float)ch) nw = ((int)lroundf(ch * want) + 1) & ~1; else nh = ((int)lroundf(cw / want) + 1) & ~1;
    const int bw = wr.right - wr.left - cw, bh = wr.bottom - wr.top - ch;   // frame + title bar
    // WINBIG (hags19, JJ: "the desktop window is still small"): the shape used to be made by SHRINKING one side only, so going
    // square -> wide (the 3D screen) left a 1388x794 window. Now: the largest window of that shape that fits the monitor's work
    // area (never larger than the monitor, VR_ESSENTIALS 4), moved back onto it if it would stick out.
    // 0.10.52: only with WindowFillScreen = 1 or while the big 3D screen is on (that is what it was made for); otherwise the
    // 0.10.51 behaviour (shrink one side, window stays where it is).
    bool move = false; int px = wr.left, py = wr.top;
    if (g_winFill || g_win3d) {   MONITORINFO mi{sizeof mi};
        if (GetMonitorInfoW(MonitorFromWindow(wnd, MONITOR_DEFAULTTOPRIMARY), &mi)) {
            const RECT& wa = mi.rcWork; const int aw = (wa.right - wa.left) - bw, ah = (wa.bottom - wa.top) - bh;
            if (aw > 400 && ah > 300) {
                nh = ah & ~1; nw = ((int)lroundf(nh * want)) & ~1;
                if (nw > aw) { nw = aw & ~1; nh = ((int)lroundf(nw / want)) & ~1; }
                if (px + nw + bw > wa.right || py + nh + bh > wa.bottom || px < wa.left || py < wa.top) {
                    move = true; px = wa.left + ((wa.right - wa.left) - (nw + bw)) / 2; py = wa.top + ((wa.bottom - wa.top) - (nh + bh)) / 2; }
            }
        }
    }
    int ow = nw + bw, oh = nh + bh;
    // asynchronous: the window thread may be waiting for this thread
    BOOL ok = SetWindowPos(wnd, nullptr, px, py, ow, oh, (move ? 0 : SWP_NOMOVE) | SWP_NOZORDER | SWP_NOACTIVATE | SWP_ASYNCWINDOWPOS);
    LOGI("camera: picture %dx%d (%.3f) does not have the headset frustum's shape (%.3f): game window client %dx%d -> %dx%d (%s, try %d)", gameW, gameH, have, want, cw, ch, nw, nh, ok ? "requested" : "refused", tries);
    return false;
}
} // namespace

// ---- probe (config ResProbe = 1): who asks Windows how big the screen is? The game renders at most as wide as
// the desktop (test 143: told 2312x1920, rendered 1920x1594); the limit has to come from one of these. ----
int g_resProbe = 0;
int g_lieW = 0, g_lieH = 0;   // (tests 146-148: telling the game's own code a larger desktop / monitor / display mode did NOT lift its render-width limit;
                              //  it only polluted LocalData\\win_config. No config key any more; the limit is the game's own Resolution setting.)
namespace {
bool FromGame(void* ret) {
    static uintptr_t lo = 0, hi = 0;
    if (!lo) {
        HMODULE m = GetModuleHandleW(nullptr);
        auto* dos = (IMAGE_DOS_HEADER*)m; auto* nt = (IMAGE_NT_HEADERS*)((uint8_t*)m + dos->e_lfanew);
        lo = (uintptr_t)m; hi = lo + nt->OptionalHeader.SizeOfImage;
    }
    return (uintptr_t)ret >= lo && (uintptr_t)ret < hi;
}
}
namespace {
struct ProbeStat { std::atomic<int> n{0}; };
ProbeStat g_ps[8];
void ProbeLog(int api, const char* name, void* ret, long a, long b, long c) {
    int n = ++g_ps[api].n;
    if (n > 12 && (n % 500) != 0) return;
    HMODULE m = nullptr; wchar_t mod[MAX_PATH] = L"?";
    if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCWSTR)ret, &m) && m) GetModuleFileNameW(m, mod, MAX_PATH);
    const wchar_t* base = wcsrchr(mod, L'\\'); base = base ? base + 1 : mod;
    LOGI("resprobe: %s #%d from %ls+0x%llx: %ld %ld %ld", name, n, base, (unsigned long long)((uintptr_t)ret - (uintptr_t)m), a, b, c);
}
using PFN_GSM = int (WINAPI*)(int);
using PFN_GMI = BOOL (WINAPI*)(HMONITOR, LPMONITORINFO);
using PFN_EDSW = BOOL (WINAPI*)(LPCWSTR, DWORD, DEVMODEW*);
using PFN_EDSA = BOOL (WINAPI*)(LPCSTR, DWORD, DEVMODEA*);
using PFN_EDSEXW = BOOL (WINAPI*)(LPCWSTR, DWORD, DEVMODEW*, DWORD);
using PFN_EDSEXA = BOOL (WINAPI*)(LPCSTR, DWORD, DEVMODEA*, DWORD);
PFN_GSM o_GSM = nullptr; PFN_GMI o_GMIW = nullptr, o_GMIA = nullptr; PFN_EDSW o_EDSW = nullptr; PFN_EDSA o_EDSA = nullptr; PFN_EDSEXW o_EDSEXW = nullptr; PFN_EDSEXA o_EDSEXA = nullptr;
int WINAPI hk_GSM(int i) { int r = o_GSM(i); if (g_lieW && (i == SM_CXSCREEN || i == SM_CYSCREEN) && FromGame(_ReturnAddress())) r = i == SM_CXSCREEN ? g_lieW : g_lieH; if (i == SM_CXSCREEN || i == SM_CYSCREEN || i == SM_CXVIRTUALSCREEN || i == SM_CYVIRTUALSCREEN || i == SM_CXFULLSCREEN || i == SM_CYFULLSCREEN || i == SM_CXMAXTRACK || i == SM_CYMAXTRACK || i == SM_CXMAXIMIZED || i == SM_CYMAXIMIZED) ProbeLog(0, "GetSystemMetrics", _ReturnAddress(), i, r, 0); return r; }
BOOL WINAPI hk_GMIW(HMONITOR m, LPMONITORINFO mi) { BOOL r = o_GMIW(m, mi); if (r && mi && g_lieW && (mi->dwFlags & MONITORINFOF_PRIMARY) && FromGame(_ReturnAddress())) { mi->rcMonitor.right = mi->rcMonitor.left + g_lieW; mi->rcMonitor.bottom = mi->rcMonitor.top + g_lieH; if (g_lieH < 0) {} } if (r && mi) ProbeLog(1, "GetMonitorInfoW", _ReturnAddress(), mi->rcMonitor.right - mi->rcMonitor.left, mi->rcMonitor.bottom - mi->rcMonitor.top, 0); return r; }
BOOL WINAPI hk_GMIA(HMONITOR m, LPMONITORINFO mi) { BOOL r = o_GMIA(m, mi); if (r && mi) ProbeLog(2, "GetMonitorInfoA", _ReturnAddress(), mi->rcMonitor.right - mi->rcMonitor.left, mi->rcMonitor.bottom - mi->rcMonitor.top, 0); return r; }
BOOL WINAPI hk_EDSW(LPCWSTR d, DWORD i, DEVMODEW* dm) { BOOL r = o_EDSW(d, i, dm); if (r && dm && g_lieW && i == ENUM_CURRENT_SETTINGS && FromGame(_ReturnAddress())) { dm->dmPelsWidth = g_lieW; dm->dmPelsHeight = g_lieH; } if (r && dm) ProbeLog(3, "EnumDisplaySettingsW", _ReturnAddress(), (long)i, dm->dmPelsWidth, dm->dmPelsHeight); return r; }
BOOL WINAPI hk_EDSA(LPCSTR d, DWORD i, DEVMODEA* dm) { BOOL r = o_EDSA(d, i, dm); if (r && dm) ProbeLog(4, "EnumDisplaySettingsA", _ReturnAddress(), (long)i, dm->dmPelsWidth, dm->dmPelsHeight); return r; }
BOOL WINAPI hk_EDSEXW(LPCWSTR d, DWORD i, DEVMODEW* dm, DWORD f) { BOOL r = o_EDSEXW(d, i, dm, f); if (r && dm) ProbeLog(5, "EnumDisplaySettingsExW", _ReturnAddress(), (long)i, dm->dmPelsWidth, dm->dmPelsHeight); return r; }
BOOL WINAPI hk_EDSEXA(LPCSTR d, DWORD i, DEVMODEA* dm, DWORD f) { BOOL r = o_EDSEXA(d, i, dm, f); if (r && dm) ProbeLog(6, "EnumDisplaySettingsExA", _ReturnAddress(), (long)i, dm->dmPelsWidth, dm->dmPelsHeight); return r; }
}

namespace {
using PFN_OutGetDesc = HRESULT (STDMETHODCALLTYPE*)(IDXGIOutput*, DXGI_OUTPUT_DESC*);
using PFN_OutModes = HRESULT (STDMETHODCALLTYPE*)(IDXGIOutput*, DXGI_FORMAT, UINT, UINT*, DXGI_MODE_DESC*);
PFN_OutGetDesc o_OutGetDesc = nullptr; PFN_OutModes o_OutModes = nullptr;
HRESULT STDMETHODCALLTYPE hk_OutGetDesc(IDXGIOutput* o, DXGI_OUTPUT_DESC* d) {
    HRESULT hr = o_OutGetDesc(o, d);
    if (SUCCEEDED(hr) && d) {
        ProbeLog(7, "IDXGIOutput::GetDesc", _ReturnAddress(), d->DesktopCoordinates.right - d->DesktopCoordinates.left, d->DesktopCoordinates.bottom - d->DesktopCoordinates.top, 0);
        if (g_lieW && d->DesktopCoordinates.left == 0 && d->DesktopCoordinates.top == 0 && FromGame(_ReturnAddress())) { d->DesktopCoordinates.right = g_lieW; d->DesktopCoordinates.bottom = g_lieH; }
    }
    return hr;
}
HRESULT STDMETHODCALLTYPE hk_OutModes(IDXGIOutput* o, DXGI_FORMAT f, UINT fl, UINT* n, DXGI_MODE_DESC* m) {
    HRESULT hr = o_OutModes(o, f, fl, n, m);
    if (SUCCEEDED(hr) && n) {
        UINT mw = 0, mh = 0; if (m) for (UINT i = 0; i < *n; ++i) if (m[i].Width > mw) { mw = m[i].Width; mh = m[i].Height; }
        ProbeLog(6, "IDXGIOutput::GetDisplayModeList", _ReturnAddress(), (long)*n, (long)mw, (long)mh);
        if (g_lieW && m && *n && FromGame(_ReturnAddress())) {   // the largest mode becomes the lie
            UINT best = 0; for (UINT i = 0; i < *n; ++i) if (m[i].Width >= m[best].Width && m[i].Height >= m[best].Height) best = i;
            for (UINT i = 0; i < *n; ++i) if (m[i].Width == m[best].Width && m[i].Height == m[best].Height && i != best) { m[i].Width = g_lieW; m[i].Height = g_lieH; }
            m[best].Width = g_lieW; m[best].Height = g_lieH;
        }
    }
    return hr;
}
void HookOutputs() {
    HMODULE dx = GetModuleHandleW(L"dxgi.dll");   // this proxy; the real factory comes from System32
    wchar_t sys[MAX_PATH]; GetSystemDirectoryW(sys, MAX_PATH);
    HMODULE real = LoadLibraryW((std::wstring(sys) + L"\\dxgi.dll").c_str());
    (void)dx;
    if (!real) return;
    using PFN_CF1 = HRESULT (WINAPI*)(REFIID, void**);
    auto cf = (PFN_CF1)GetProcAddress(real, "CreateDXGIFactory1");
    IDXGIFactory1* f = nullptr;
    if (!cf || FAILED(cf(__uuidof(IDXGIFactory1), (void**)&f)) || !f) return;
    IDXGIAdapter* a = nullptr; IDXGIOutput* o = nullptr;
    for (UINT i = 0; !o && f->EnumAdapters(i, &a) == S_OK; ++i) { a->EnumOutputs(0, &o); a->Release(); }
    if (o) {
        void** vt = *(void***)o;
        Hook(vt[7], (void*)hk_OutGetDesc, (void**)&o_OutGetDesc, "IDXGIOutput::GetDesc (probe)");
        Hook(vt[8], (void*)hk_OutModes, (void**)&o_OutModes, "IDXGIOutput::GetDisplayModeList (probe)");
        o->Release();
    }
    f->Release();
}
}

bool RenderResInstall() {
    if (!g_resProbe && !g_lieW) return true;
    HookOutputs();
    HMODULE u = LoadLibraryW(L"user32.dll");
    if (!u) return false;
    Hook((void*)GetProcAddress(u, "GetSystemMetrics"), (void*)hk_GSM, (void**)&o_GSM, "user32!GetSystemMetrics (probe)");
    Hook((void*)GetProcAddress(u, "GetMonitorInfoW"), (void*)hk_GMIW, (void**)&o_GMIW, "user32!GetMonitorInfoW (probe)");
    Hook((void*)GetProcAddress(u, "GetMonitorInfoA"), (void*)hk_GMIA, (void**)&o_GMIA, "user32!GetMonitorInfoA (probe)");
    Hook((void*)GetProcAddress(u, "EnumDisplaySettingsW"), (void*)hk_EDSW, (void**)&o_EDSW, "user32!EnumDisplaySettingsW (probe)");
    Hook((void*)GetProcAddress(u, "EnumDisplaySettingsA"), (void*)hk_EDSA, (void**)&o_EDSA, "user32!EnumDisplaySettingsA (probe)");
    Hook((void*)GetProcAddress(u, "EnumDisplaySettingsExW"), (void*)hk_EDSEXW, (void**)&o_EDSEXW, "user32!EnumDisplaySettingsExW (probe)");
    Hook((void*)GetProcAddress(u, "EnumDisplaySettingsExA"), (void*)hk_EDSEXA, (void**)&o_EDSEXA, "user32!EnumDisplaySettingsExA (probe)");
    return true;
}

void RenderResSetHmdRecommended(uint32_t w, uint32_t h) {
    uint32_t ow = g_hmdW.exchange(w), oh = g_hmdH.exchange(h);
    if (ow != w || oh != h) LOGI("render size: headset recommends %ux%u per eye", w, h);
}

std::atomic<bool> g_clamped{false};
bool RenderResClamped() { return g_clamped.load(); }
std::atomic<bool> g_limited{false}; std::atomic<int> g_gameW{0}, g_gameH{0};
// Panel status: what the game really renders, and whether its own resolution setting is the limit.
bool RenderResLimited(int& askedW, int& askedH, int& gotW, int& gotH) { askedW = g_fakeW.load(); askedH = g_fakeH.load(); gotW = g_gameW.load(); gotH = g_gameH.load(); return g_limited.load(); }
void RenderResTick() {}
// FLAT169 (JJ 2026-12-12: "should flat screen ... be cropped to 16:9? What was it in the original?"): the original left the
// window in the 3D shape (near-square) and the game at the told size when Flat was chosen mid-game, so the flat screen
// showed a tall square picture; with LoadingBand 2 it would be cropped. Now Flat gives the game its own window size back
// and makes the window 16:9 again: the whole game picture, laid out for 16:9, nothing cut. Called on the flat path.
int g_winFill = 0;       // config / live WindowFillScreen (0.10.52, default 0): reshaped window fills the monitor's height (PR #3 WINBIG); always on with the 3D screen
int g_flatRestore = 0;   // config / live FlatWindowRestore (0.10.52, default 0): flat mode puts the window back to 16:9 and the game's own size (PR #3 FLAT169)
void RenderResFlatRestore() {
    if (!g_flatRestore) return;
    HWND wnd = g_gameWnd; if (!wnd) return;
    static DWORD last = 0; const DWORD now = GetTickCount(); if (now - last < 500) return; last = now;
    if (g_fakeW.load()) {
        g_fakeW = 0; g_fakeH = 0; int cw = 0, ch = 0;
        if (RealClient(wnd, cw, ch)) { LOGI("render size: flat screen - back to the game window's own size %dx%d", cw, ch); Tell(wnd, cw, ch); }
    }
    if (g_matchAspect) ShapeWindow(wnd, 16.0f / 9.0f, 0, 0, false);
}

void RenderResCurrent(uint32_t& w, uint32_t& h) {
    // The scene is drawn straight into the swapchain back buffer, so that is the render size.
    StereoBackbufferSize(w, h);
}


// LOADHOLD (xr_runtime.cpp): the window and the game's picture have the eye shape (or shaping is off).
std::atomic<bool> g_shapeOk{false};
bool RenderResShapeReady() { return !g_matchAspect || g_shapeOk.load(); }
bool LoadingHoldsWindow();
bool LoadingJustReleased();   // QUICKEXIT

bool RenderResOverride(int& w, int& h) { w = g_fakeW.load(); h = g_fakeH.load(); return w != 0; }

// Called from the projection camera's BuildProjection hook (every frame, head-tracked modes only):
// gameW x gameH = the size the game renders at right now, ang = the headset frustum (l, r, d, u; radians).
void RenderResOnProjection(int gameW, int gameH, const float ang[4]) {
    HWND wnd = g_gameWnd;
    if (!wnd || gameW < 200 || gameH < 200) return;
    float aspect = (tanf(ang[0]) + tanf(ang[1])) / (tanf(ang[2]) + tanf(ang[3]));
    if (!(aspect > 0.5f && aspect < 3.0f)) return;

    // ---- wanted render size ----
    int wantW = 0, wantH = 0;
    if (g_config.renderResMode != Config::ResGame) {
        float baseH = g_config.renderResMode == Config::ResExplicit ? (float)g_config.renderResH : (float)g_hmdH.load();
        if (baseH >= 240.0f) {
            float s = g_config.renderScale;
            float hF = baseH * (s > 0.1f ? s : 1.0f);
            {   // WINSIZE: the big 3D screen needs only its own angle's pixels (wwm_head.cpp); Window3DResolution 0 = full size (old)
                extern std::atomic<float> g_winPixScale; extern float g_winRes;
                const float k = g_winPixScale.load(std::memory_order_relaxed);
                if (k > 0.05f && g_winRes > 0.05f) hF *= k * g_winRes;
            }
            if (hF < 480.0f) hF = 480.0f;
            // The ceiling: both eyes go to the headset side by side in one texture, and a D3D texture is at most
            // 16384 wide = 8192 per eye (and 16384 high).
            bool clamp = false;
            if (hF > 16384.0f) { hF = 16384.0f; clamp = true; }
            if (hF * aspect > 8192.0f) { hF = 8192.0f / aspect; clamp = true; }
            g_clamped = clamp;
            wantH = ((int)lroundf(hF) + 1) & ~1;
            wantW = ((int)lroundf(wantH * aspect) + 1) & ~1;
        }
    }
    static DWORD lastChange = 0; static int pendW = -1, pendH = -1; static DWORD pendSince = 0;
    DWORD now = GetTickCount();
    { static DWORD said = 0; if (now - said >= 5000) { said = now; LOGI("render size: state: mode %d scale %.2f, wanted %dx%d, told %dx%d, game renders %dx%d, frustum shape %.3f, headset %ux%u, match window %d", (int)g_config.renderResMode, g_config.renderScale, wantW, wantH, g_fakeW.load(), g_fakeH.load(), gameW, gameH, aspect, g_hmdW.load(), g_hmdH.load(), g_matchAspect); } }
    // LOADHOLD: no change of window shape or render size while a loading screen is up (the game would lay the
    // loading picture out for the square window)
    if (LoadingHoldsWindow()) {
        g_shapeOk = false;
        static DWORD saidHold = 0; if (now - saidHold >= 2000) { saidHold = now; LOGI("render size: window shape held while the loading screen is up (game renders %dx%d)", gameW, gameH); }
        return;
    }
    int curW = g_fakeW.load(), curH = g_fakeH.load();
    if (wantW != curW || wantH != curH) {
        // a slider being dragged changes the size many times: act when it has been still for a moment
        if (wantW != pendW || wantH != pendH) { pendW = wantW; pendH = wantH; pendSince = now; }
        else if ((now - pendSince >= 700 && now - lastChange >= 1500) || LoadingJustReleased()) {   // QUICKEXIT: no wait right after a load
            if (wantW) {
                if (EnsureHooks(wnd)) {
                    g_fakeW = wantW; g_fakeH = wantH; lastChange = now;
                    LOGI("render size: the game is told %dx%d per eye (mode %d, scale %.2f, headset %ux%u, frustum shape %.3f; was %dx%d)",
                         wantW, wantH, g_config.renderResMode, g_config.renderScale, g_hmdW.load(), g_hmdH.load(), aspect, gameW, gameH);
                    Tell(wnd, wantW, wantH);
                }
            } else {
                g_fakeW = 0; g_fakeH = 0; lastChange = now;
                int cw = 0, ch = 0;
                if (RealClient(wnd, cw, ch)) { LOGI("render size: back to the game window's own size %dx%d", cw, ch); Tell(wnd, cw, ch); }
            }
        }
    }
    // limited = the game renders less than it was told for more than 5 s (its own resolution setting caps the width)
    // An upscaler (DLSS / FSR) renders a smaller picture of the same shape and scales it to the size the game was told:
    // that is not the game's resolution limit.
    const bool upscaled = curW && gameW < curW && fabs(double(gameW) * curH - double(gameH) * curW) < 0.02 * double(curW) * curH && gameW * 4 >= curW;
    g_limited = curW && !upscaled && (gameW < curW - 8 || gameH < curH - 8) && now - lastChange > 5000;
    g_gameW = gameW; g_gameH = gameH;
    // The game did not follow (a size it refuses?): say so once per size.
    if (upscaled && now - lastChange > 5000) { static int uW = 0, uH = 0; if (uW != gameW || uH != gameH) { uW = gameW; uH = gameH; LOGI("render size: the game's upscaler renders %dx%d and scales it to %dx%d", gameW, gameH, curW, curH); } }
    if (curW && !upscaled && (gameW != curW || gameH != curH) && now - lastChange > 5000) {
        static int saidW = 0, saidH = 0;
        if (saidW != curW || saidH != curH) { saidW = curW; saidH = curH; LOGW("render size: asked for %dx%d but the game renders %dx%d", curW, curH, gameW, gameH); }
    }
    const bool shaped = g_matchAspect ? ShapeWindow(wnd, aspect, gameW, gameH, curW == 0) : true;
    const bool sized = wantW == 0 || (curW == wantW && curH == wantH && fabs(double(gameW) * curH - double(gameH) * curW) < 0.02 * double(curW) * curH);
    g_shapeOk = shaped && sized;
}

} // namespace so6vr
