// D3D11/DXGI bootstrap hooks + frame statistics (stage-1 instrumentation, still used): observe how SO6 creates its D3D11 device and swapchain,
// hook Present/ResizeBuffers, and gather per-frame statistics. Nothing is changed
// on screen; this exists to prove we are in the render path before adding VR.
#include <windows.h>
#include <d3d11.h>
#include <dxgi1_4.h>
#include <atomic>
#include <mutex>
#include "MinHook.h"
#include "hook_util.h"
#include "ctx_stats.h"
#include "d3d_hooks.h"
#include "config.h"
#include "log.h"
#include "xr_runtime.h"
#include "hud_layer.h"
#include "temporal.h"
#include "reticle.h"
#include "native_stereo.h"
#include "rdoc.h"
#include "camera_probe.h"
#include "head_tracking.h"
#include "stack_trace.h"
#include "render_res.h"
#include "wwm_probe.h"
#include "wwm_camera.h"
#include "wwm_stereo.h"
#include "wwm_hud.h"
#include "wwm_history.h"
namespace so6vr { void StallNotePresent(); void FrameCapWait(); }   // stall.cpp
namespace so6vr { void GpuSafetyOnPresent(); extern std::atomic<bool> g_gpuExiting; }   // gpu_safety.cpp (0.10.54)
namespace so6vr {
bool D12Active(); void D12OnPresent(IDXGISwapChain* sc); void D12OnSwapChain(IUnknown* dev, IDXGISwapChain* sc); void D12HudForgetBackBuffers(); void D12BridgeWaitPending(); void D12HudBackBuffers(IDXGISwapChain* sc);
 extern std::atomic<bool> g_captureLog; uint64_t XrLatestSeq(); extern HWND g_gameWnd; void StereoAfterPresent(IDXGISwapChain* sc); extern std::atomic<bool> g_dumpKey; }

namespace so6vr {
namespace {

// ---- vtable indices (from the d3d11.h / dxgi.h interface declaration order) ----
constexpr int kFactory_CreateSwapChain         = 10; // IDXGIFactory
constexpr int kFactory2_CreateSwapChainForHwnd = 15; // IDXGIFactory2
constexpr int kSwapChain_Present               = 8;  // IDXGISwapChain
constexpr int kSwapChain_ResizeBuffers         = 13;
constexpr int kSwapChain1_Present1             = 22; // IDXGISwapChain1


std::mutex g_hookMutex;
thread_local int t_inCreate = 0; // suppress double-logging when D3D calls itself internally

// ---- original function pointers ----
using PFN_LoadLibraryExW = HMODULE (WINAPI*)(LPCWSTR, HANDLE, DWORD);
using PFN_CreateFactory1 = HRESULT (WINAPI*)(REFIID, void**);
using PFN_CreateFactory2 = HRESULT (WINAPI*)(UINT, REFIID, void**);
using PFN_CreateSwapChain = HRESULT (STDMETHODCALLTYPE*)(IDXGIFactory*, IUnknown*, DXGI_SWAP_CHAIN_DESC*, IDXGISwapChain**);
using PFN_CreateSwapChainForHwnd = HRESULT (STDMETHODCALLTYPE*)(IDXGIFactory2*, IUnknown*, HWND,
    const DXGI_SWAP_CHAIN_DESC1*, const DXGI_SWAP_CHAIN_FULLSCREEN_DESC*, IDXGIOutput*, IDXGISwapChain1**);
using PFN_Present  = HRESULT (STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT);
using PFN_Present1 = HRESULT (STDMETHODCALLTYPE*)(IDXGISwapChain1*, UINT, UINT, const DXGI_PRESENT_PARAMETERS*);
using PFN_ResizeBuffers = HRESULT (STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT, UINT, DXGI_FORMAT, UINT);

PFN_LoadLibraryExW         o_LoadLibraryExW = nullptr;
PFN_D3D11_CREATE_DEVICE    o_CreateDevice = nullptr;
PFN_D3D11_CREATE_DEVICE_AND_SWAP_CHAIN o_CreateDeviceAndSwapChain = nullptr;
PFN_CreateFactory1         o_CreateFactory1 = nullptr;
PFN_CreateFactory2         o_CreateFactory2 = nullptr;
PFN_CreateSwapChain        o_CreateSwapChain = nullptr;
PFN_CreateSwapChainForHwnd o_CreateSwapChainForHwnd = nullptr;
PFN_Present                o_Present = nullptr;
PFN_Present1               o_Present1 = nullptr;
PFN_ResizeBuffers          o_ResizeBuffers = nullptr;

bool g_d3d11Hooked = false, g_factoryVtHooked = false, g_factory2VtHooked = false;
bool g_swapVtHooked = false, g_swap1VtHooked = false;

// ---- per-frame statistics ----
uint64_t g_frame = 0;
LARGE_INTEGER g_qpf{}, g_lastPresent{}, g_statsStart{};
double g_frameMsMax = 0, g_frameMsSum = 0;
uint64_t g_statsFrames = 0;

const char* FormatName(DXGI_FORMAT f) {
    switch (f) {
    case DXGI_FORMAT_R8G8B8A8_UNORM: return "R8G8B8A8_UNORM";
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: return "R8G8B8A8_UNORM_SRGB";
    case DXGI_FORMAT_B8G8R8A8_UNORM: return "B8G8R8A8_UNORM";
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB: return "B8G8R8A8_UNORM_SRGB";
    case DXGI_FORMAT_R10G10B10A2_UNORM: return "R10G10B10A2_UNORM";
    case DXGI_FORMAT_R16G16B16A16_FLOAT: return "R16G16B16A16_FLOAT";
    default: return "other";
    }
}

const char* SwapEffectName(DXGI_SWAP_EFFECT e) {
    switch (e) {
    case DXGI_SWAP_EFFECT_DISCARD: return "DISCARD";
    case DXGI_SWAP_EFFECT_SEQUENTIAL: return "SEQUENTIAL";
    case DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL: return "FLIP_SEQUENTIAL";
    case DXGI_SWAP_EFFECT_FLIP_DISCARD: return "FLIP_DISCARD";
    default: return "?";
    }
}

// ---- "black box": the last frames' timing, and GPU memory, for the log when the device is lost ----
struct BoxFrame { uint64_t frame; float ms; DWORD tick; uint32_t w, h; };
BoxFrame g_box[256]; std::atomic<uint32_t> g_boxN{0};
IDXGIAdapter3* g_adapter3 = nullptr;
void NoteAdapter(IDXGISwapChain* sc) {
    static bool tried = false;
    if (tried || !sc) return;
    tried = true;
    ID3D11Device* dev = nullptr; IDXGIDevice* xd = nullptr; IDXGIAdapter* ad = nullptr;
    if (SUCCEEDED(sc->GetDevice(__uuidof(ID3D11Device), (void**)&dev)) && dev) {
        if (SUCCEEDED(dev->QueryInterface(__uuidof(IDXGIDevice), (void**)&xd)) && xd) {
            if (SUCCEEDED(xd->GetAdapter(&ad)) && ad) { ad->QueryInterface(__uuidof(IDXGIAdapter3), (void**)&g_adapter3); ad->Release(); }
            xd->Release();
        }
        dev->Release();
    }
}
void GpuMemoryReport(char* buf, size_t size) {
    DXGI_QUERY_VIDEO_MEMORY_INFO mi{};
    if (g_adapter3 && SUCCEEDED(g_adapter3->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &mi)))
        snprintf(buf, size, "gpu memory: this process uses %llu MB of a %llu MB budget", (unsigned long long)(mi.CurrentUsage >> 20), (unsigned long long)(mi.Budget >> 20));
    else snprintf(buf, size, "gpu memory: unknown");
}
void DumpBlackBoxImpl(const char* why) {
    char line[2048]; GpuMemoryReport(line, sizeof line);
    LOGW("black box (%s): %s", why, line);
    { char cr[4096]; StereoReport(cr, sizeof(cr)); LOGW("black box: since the last statistics: %s", cr); HeadTrackReport(cr, sizeof(cr)); LOGW("black box: %s", cr); WwmHudReport(cr, sizeof(cr)); LOGW("black box: %s", cr); }
    uint32_t n = g_boxN.load(), cnt = n < 240 ? n : 240; DWORD now = GetTickCount();
    LOGW("black box: the last %u presented frames as [seconds before now: frame time ms, size] (oldest first):", cnt);
    size_t used = 0; line[0] = 0;
    for (uint32_t i = n - cnt; i != n; ++i) {
        const BoxFrame& f = g_box[i & 255];
        used += snprintf(line + used, sizeof(line) - used, "[-%.2f: %.1f %ux%u] ", double(now - f.tick) / 1000.0, f.ms, f.w, f.h);
        if (used > 1500) { LOGW("black box: %s", line); used = 0; line[0] = 0; }
    }
    if (used) LOGW("black box: %s", line);
}

void LogWindow(HWND hwnd) {
    if (!hwnd) return;
    g_gameWnd = hwnd;
    wchar_t title[256] = {};
    InternalGetWindowText(hwnd, title, 255);   // never GetWindowTextW: it sends WM_GETTEXT to the window thread (deadlock while that thread waits for us)
    RECT rc{}; GetClientRect(hwnd, &rc);
    char t8[512]; WideCharToMultiByte(CP_UTF8, 0, title, -1, t8, sizeof(t8), nullptr, nullptr);
    LOGI("  window hwnd=%p title=\"%s\" client=%ldx%ld", hwnd, t8, rc.right - rc.left, rc.bottom - rc.top);
}

// ---- swapchain hooks ----
void PresentReport(char* buf, size_t size);
void OnPresent(IDXGISwapChain* sc, UINT sync, UINT flags) {
    if (D12Active()) { D12OnPresent(sc); return; }   // DX12 mode: probe only (dx12_probe.cpp)
    LARGE_INTEGER now; QueryPerformanceCounter(&now);
    RdocOnPresent(NativeGameplayFrames());
    if (g_frame == 0) {
        g_statsStart = now;
        DXGI_SWAP_CHAIN_DESC d{};
        if (SUCCEEDED(sc->GetDesc(&d)))
            LOGI("first Present: %ux%u %s buffers=%u sync=%u flags=0x%x",
                 d.BufferDesc.Width, d.BufferDesc.Height, FormatName(d.BufferDesc.Format), d.BufferCount, sync, flags);
        ID3D11Device* dev = nullptr;
        if (SUCCEEDED(sc->GetDevice(__uuidof(ID3D11Device), (void**)&dev)) && dev) {
            CtxStatsInstall(dev);
            dev->Release();
        }
    } else {
        double ms = double(now.QuadPart - g_lastPresent.QuadPart) * 1000.0 / double(g_qpf.QuadPart);
        g_frameMsSum += ms;
        { uint32_t bw = 0, bh = 0; RenderResCurrent(bw, bh); uint32_t k = g_boxN.fetch_add(1); g_box[k & 255] = BoxFrame{g_frame, (float)ms, GetTickCount(), bw, bh}; }
        if (g_captureLog.load()) LOGI("frame %llu: %.2f ms, published game frame %llu", (unsigned long long)g_frame, ms, (unsigned long long)XrLatestSeq());   // debug capture: one line per presented frame (the video's .csv has game_frame per headset frame)
        if (ms > g_frameMsMax) g_frameMsMax = ms;
        g_statsFrames++;
    }
    g_lastPresent = now;
    g_frame++;

    ProbeOnPresent();
    if (g_frame == 1) CameraInstallLate();
    CtxStatsEndFrame();
    CameraProbeOnPresent();
    if (g_frame > 600) LogStackOnce("Present", 2);
    CtxStatsArmFrameStart(); // next render-target bind = start of the next frame

    // Hotkeys (only while the game window is in front): F8 = flat screen / head tracking, F9 = recentre.
    {
        static bool f8Prev = false, f9Prev = false, f10Prev = false;
        DXGI_SWAP_CHAIN_DESC d{};
        bool focused = SUCCEEDED(sc->GetDesc(&d)) && GetForegroundWindow() == d.OutputWindow;
        bool f8 = focused && (GetAsyncKeyState(VK_F8) & 0x8000);
        bool f9 = focused && (GetAsyncKeyState(VK_F9) & 0x8000);
        if (f8 && !f8Prev) {
            g_config.activeMode = g_config.activeMode == Config::Flat
                ? (g_config.renderMode == Config::Flat ? Config::Mono : g_config.renderMode) : Config::Flat;
            LOGI("F8: mode -> %s", ModeName(g_config.activeMode));
        }
        if (f9 && !f9Prev) { HeadTrackRequestRecenter(); LOGI("F9: recentre requested"); }
        { static bool f11Prev = false; bool f11 = focused && (GetAsyncKeyState(VK_F11) & 0x8000) && !(GetAsyncKeyState(VK_CONTROL) & 0x8000);   // Ctrl+F11 = save replay
          if (f11 && !f11Prev) { g_dumpKey = true; } f11Prev = f11; }
        bool f10 = focused && (GetAsyncKeyState(VK_F10) & 0x8000);
        if (f10 && !f10Prev) XrToggleHud();
        f8Prev = f8; f9Prev = f9; f10Prev = f10;
    }

    if (g_config.statsIntervalSec > 0 && g_statsFrames > 0) {
        double elapsed = double(now.QuadPart - g_statsStart.QuadPart) / double(g_qpf.QuadPart);
        if (elapsed >= g_config.statsIntervalSec) {
            double n = double(g_statsFrames);
            char ctx[2048];
            CtxStatsReport(ctx, sizeof(ctx), n);
            LOGI("stats: frame %llu | %.1f fps | avg %.2f ms, worst %.2f ms",
                 (unsigned long long)g_frame, n / elapsed, g_frameMsSum / n, g_frameMsMax);
            LOGI("  per frame: %s", ctx);
            { char gm[160]; GpuMemoryReport(gm, sizeof(gm)); LOGI("  %s", gm); }
            char ht[2048], xr[512];
            HeadTrackReport(ht, sizeof(ht));
            XrReport(xr, sizeof(xr));
            LOGI("  %s | %s", ht, xr);
            char ns[640]; NativeReport(ns, sizeof(ns));
            LOGI("  %s", ns);
            { char cr[4096]; CameraReport(cr, sizeof(cr)); LOGI("  %s", cr); StereoReport(cr, sizeof(cr)); LOGI("  %s", cr); WwmHudReport(cr, sizeof(cr)); LOGI("  %s", cr); PresentReport(cr, sizeof(cr)); LOGI("  %s", cr); HistReport(cr, sizeof(cr)); LOGI("  %s", cr); }
            char hr[256]; HudReport(hr, sizeof(hr));
            LOGI("  %s", hr);
            if (g_config.activeMode == Config::Native) { char th[256]; TemporalReport(th, sizeof(th)); LOGI("  %s", th); ReticleReport(th, sizeof(th)); LOGI("  %s", th); }
            g_statsStart = now; g_statsFrames = 0; g_frameMsSum = 0; g_frameMsMax = 0;
        }
    }
}

thread_local int t_inPresent = 0; // DXGI may route Present through Present1 internally; count once

std::atomic<uint64_t> s_presTest{0}, s_presOk{0}, s_presOther{0}; std::atomic<long> s_presLastHr{0};
void NotePresentResult(IDXGISwapChain* sc, UINT flags, HRESULT hr) {
    if (flags & DXGI_PRESENT_TEST) s_presTest++;
    if (hr == S_OK) { s_presOk++; return; }
    s_presOther++;
    long prev = s_presLastHr.exchange(hr);
    if (prev != hr) {
        HRESULT reason = S_OK;
        ID3D11Device* dev = nullptr;
        if (SUCCEEDED(sc->GetDevice(__uuidof(ID3D11Device), (void**)&dev)) && dev) { reason = dev->GetDeviceRemovedReason(); dev->Release(); }
        LOGW("Present returned 0x%08lx (flags 0x%x, device removed reason 0x%08lx)", hr, flags, reason);
        if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET || hr == DXGI_ERROR_DEVICE_HUNG) DumpBlackBoxImpl("the graphics device was lost");
    }
}
void PresentReport(char* buf, size_t size) {
    snprintf(buf, size, "present: %llu ok, %llu other (last 0x%08lx), %llu test presents", (unsigned long long)s_presOk.exchange(0),
             (unsigned long long)s_presOther.exchange(0), (unsigned long)s_presLastHr.load(), (unsigned long long)s_presTest.exchange(0));
}
// Where a frame's time goes on the render thread: the game's part (from the end of one Present to the start of the
// next), the mod's work in the Present hook, and the system's own Present (which waits when the window is synced to the
// monitor or the present queue is full). Logged every 5 s.
struct PresentPhases {
    LARGE_INTEGER lastEnd{}; double game = 0, mod = 0, sys = 0, gameMax = 0, modMax = 0, sysMax = 0; int n = 0, slow = 0; ULONGLONG rep = 0; UINT sync = 0, flags = 0;
    static double Ms(const LARGE_INTEGER& a, const LARGE_INTEGER& b) { LARGE_INTEGER f; QueryPerformanceFrequency(&f); return double(b.QuadPart - a.QuadPart) * 1000.0 / double(f.QuadPart); }
    void Frame(const LARGE_INTEGER& t0, const LARGE_INTEGER& t1, const LARGE_INTEGER& t2, UINT sy, UINT fl) {
        if (lastEnd.QuadPart) {
            const double g = Ms(lastEnd, t0), m = Ms(t0, t1), y = Ms(t1, t2);
            if (g < 2000) { game += g; mod += m; sys += y; n++; if (g > gameMax) gameMax = g; if (m > modMax) modMax = m; if (y > sysMax) sysMax = y;
                            if (n > 8 && g + m + y > 1.6 * (game + mod + sys) / n) slow++; }
        }
        lastEnd = t2; sync = sy; flags = fl;
        const ULONGLONG now = GetTickCount64();
        if (now - rep > 5000 && n) { rep = now;
            LOGI("frame time on the render thread: %.1f ms = %.1f game (max %.1f) + %.1f mod's Present work (max %.1f) + %.1f system Present (max %.1f) | %d frames, %d much longer than the average | Present sync interval %u, flags 0x%x",
                 (game + mod + sys) / n, game / n, gameMax, mod / n, modMax, sys / n, sysMax, n, slow, sync, flags);
            game = mod = sys = gameMax = modMax = sysMax = 0; n = slow = 0; }
    }
};
static PresentPhases g_phases;
HRESULT STDMETHODCALLTYPE hk_Present(IDXGISwapChain* sc, UINT sync, UINT flags) {
    if (g_gpuExiting.load(std::memory_order_relaxed)) return o_Present(sc, sync, flags);   // 0.10.54: process exit - no more mod work
    bool outer = t_inPresent++ == 0 && !(flags & DXGI_PRESENT_TEST);
    if (outer) GpuSafetyOnPresent();   // 0.10.54: GPU guard clock (5 s + 30 presents)
    LARGE_INTEGER pt0, pt1, pt2; QueryPerformanceCounter(&pt0);
    if (outer) StallNotePresent();
    if (outer) { OnPresent(sc, sync, flags); StereoOnPresent(sc); XrOnPresent(sc); }
    if (outer) FrameCapWait();
    QueryPerformanceCounter(&pt1);
    HRESULT hr = o_Present(sc, sync, flags);
    QueryPerformanceCounter(&pt2); if (outer) g_phases.Frame(pt0, pt1, pt2, sync, flags);
    NoteAdapter(sc);
    NotePresentResult(sc, flags, hr);
    if (outer) StereoAfterPresent(sc);
    --t_inPresent;
    return hr;
}

HRESULT STDMETHODCALLTYPE hk_Present1(IDXGISwapChain1* sc, UINT sync, UINT flags, const DXGI_PRESENT_PARAMETERS* p) {
    if (g_gpuExiting.load(std::memory_order_relaxed)) return o_Present1(sc, sync, flags, p);   // 0.10.54: process exit - no more mod work
    bool outer = t_inPresent++ == 0 && !(flags & DXGI_PRESENT_TEST);
    if (outer) GpuSafetyOnPresent();   // 0.10.54: GPU guard clock (5 s + 30 presents)
    LARGE_INTEGER pt0, pt1, pt2; QueryPerformanceCounter(&pt0);
    if (outer) StallNotePresent();
    if (outer) { OnPresent(sc, sync, flags); StereoOnPresent(sc); XrOnPresent(sc); }
    if (outer) FrameCapWait();
    QueryPerformanceCounter(&pt1);
    HRESULT hr = o_Present1(sc, sync, flags, p);
    QueryPerformanceCounter(&pt2); if (outer) g_phases.Frame(pt0, pt1, pt2, sync, flags);
    NoteAdapter(sc);
    NotePresentResult(sc, flags, hr);
    if (outer) StereoAfterPresent(sc);
    --t_inPresent;
    return hr;
}

HRESULT STDMETHODCALLTYPE hk_ResizeBuffers(IDXGISwapChain* sc, UINT count, UINT w, UINT h, DXGI_FORMAT fmt, UINT flags) {
    StereoReleaseRefs();
    if (D12Active()) { D12BridgeWaitPending(); D12HudForgetBackBuffers(); }
    HRESULT hr = o_ResizeBuffers(sc, count, w, h, fmt, flags);
    if (D12Active()) D12HudBackBuffers(sc);
    XrOnResize();
    LOGI("ResizeBuffers count=%u %ux%u fmt=%s(%d) flags=0x%x -> 0x%08lx", count, w, h, FormatName(fmt), fmt, flags, hr);
    return hr;
}

void HookSwapChain(IDXGISwapChain* sc) {
    if (!sc) return;
    std::lock_guard<std::mutex> lk(g_hookMutex);
    if (!g_swapVtHooked) {
        g_swapVtHooked = true;
        Hook(VtableEntry(sc, kSwapChain_Present), (void*)hk_Present, (void**)&o_Present, "IDXGISwapChain::Present");
        Hook(VtableEntry(sc, kSwapChain_ResizeBuffers), (void*)hk_ResizeBuffers, (void**)&o_ResizeBuffers, "IDXGISwapChain::ResizeBuffers");
    }
    if (!g_swap1VtHooked) {
        IDXGISwapChain1* sc1 = nullptr;
        if (SUCCEEDED(sc->QueryInterface(__uuidof(IDXGISwapChain1), (void**)&sc1)) && sc1) {
            g_swap1VtHooked = true;
            Hook(VtableEntry(sc1, kSwapChain1_Present1), (void*)hk_Present1, (void**)&o_Present1, "IDXGISwapChain1::Present1");
            sc1->Release();
        }
    }
}

void LogSwapChainDesc(const char* via, const DXGI_SWAP_CHAIN_DESC* d) {
    if (!d) return;
    LOGI("swapchain via %s: %ux%u %s(%d) refresh=%u/%u buffers=%u effect=%s windowed=%d flags=0x%x msaa=%u",
         via, d->BufferDesc.Width, d->BufferDesc.Height, FormatName(d->BufferDesc.Format), d->BufferDesc.Format,
         d->BufferDesc.RefreshRate.Numerator, d->BufferDesc.RefreshRate.Denominator, d->BufferCount,
         SwapEffectName(d->SwapEffect), d->Windowed, d->Flags, d->SampleDesc.Count);
    LogWindow(d->OutputWindow);
}

// ---- factory hooks ----
HRESULT STDMETHODCALLTYPE hk_CreateSwapChain(IDXGIFactory* f, IUnknown* dev, DXGI_SWAP_CHAIN_DESC* desc, IDXGISwapChain** out) {
    StereoReleaseRefs();
    HRESULT hr = o_CreateSwapChain(f, dev, desc, out);
    LogSwapChainDesc("IDXGIFactory::CreateSwapChain", desc);
    LOGI("  -> 0x%08lx swapchain=%p", hr, out ? (void*)*out : nullptr);
    if (SUCCEEDED(hr) && out) { HookSwapChain(*out); D12OnSwapChain(dev, *out); }
    return hr;
}

HRESULT STDMETHODCALLTYPE hk_CreateSwapChainForHwnd(IDXGIFactory2* f, IUnknown* dev, HWND hwnd, const DXGI_SWAP_CHAIN_DESC1* d,
                                                    const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* fs, IDXGIOutput* o, IDXGISwapChain1** out) {
    StereoReleaseRefs();
    HRESULT hr = o_CreateSwapChainForHwnd(f, dev, hwnd, d, fs, o, out);
    if (d) LOGI("swapchain via CreateSwapChainForHwnd: %ux%u %s(%d) buffers=%u effect=%s flags=0x%x windowed=%d",
                d->Width, d->Height, FormatName(d->Format), d->Format, d->BufferCount, SwapEffectName(d->SwapEffect),
                d->Flags, fs ? fs->Windowed : 1);
    LogWindow(hwnd);
    LOGI("  -> 0x%08lx swapchain=%p", hr, out ? (void*)*out : nullptr);
    if (SUCCEEDED(hr) && out) { HookSwapChain(*out); D12OnSwapChain(dev, *out); }
    return hr;
}

void HookFactoryImpl(void* factory) {
    if (!factory) return;
    std::lock_guard<std::mutex> lk(g_hookMutex);
    IUnknown* unk = static_cast<IUnknown*>(factory);
    if (!g_factoryVtHooked) {
        g_factoryVtHooked = true;
        Hook(VtableEntry(factory, kFactory_CreateSwapChain), (void*)hk_CreateSwapChain, (void**)&o_CreateSwapChain, "IDXGIFactory::CreateSwapChain");
    }
    if (!g_factory2VtHooked) {
        IDXGIFactory2* f2 = nullptr;
        if (SUCCEEDED(unk->QueryInterface(__uuidof(IDXGIFactory2), (void**)&f2)) && f2) {
            g_factory2VtHooked = true;
            Hook(VtableEntry(f2, kFactory2_CreateSwapChainForHwnd), (void*)hk_CreateSwapChainForHwnd, (void**)&o_CreateSwapChainForHwnd, "IDXGIFactory2::CreateSwapChainForHwnd");
            f2->Release();
        }
    }
}

HRESULT WINAPI hk_CreateDXGIFactory1(REFIID riid, void** out) {
    HRESULT hr = o_CreateFactory1(riid, out);
    LOGD("CreateDXGIFactory1 -> 0x%08lx", hr);
    if (SUCCEEDED(hr) && out) HookFactory(*out);
    return hr;
}

HRESULT WINAPI hk_CreateDXGIFactory2(UINT flags, REFIID riid, void** out) {
    HRESULT hr = o_CreateFactory2(flags, riid, out);
    LOGD("CreateDXGIFactory2 flags=0x%x -> 0x%08lx", flags, hr);
    if (SUCCEEDED(hr) && out) HookFactory(*out);
    return hr;
}

// ---- device creation ----
void LogDevice(ID3D11Device* dev, D3D_FEATURE_LEVEL fl, UINT flags) {
    if (!dev) return;
    LOGI("  device=%p feature level %x.%x createFlags=0x%x", dev, (fl >> 12) & 0xF, (fl >> 8) & 0xF, flags);
    IDXGIDevice* dxgiDev = nullptr;
    if (SUCCEEDED(dev->QueryInterface(__uuidof(IDXGIDevice), (void**)&dxgiDev)) && dxgiDev) {
        IDXGIAdapter* ad = nullptr;
        if (SUCCEEDED(dxgiDev->GetAdapter(&ad)) && ad) {
            DXGI_ADAPTER_DESC d{};
            ad->GetDesc(&d);
            char name[256]; WideCharToMultiByte(CP_UTF8, 0, d.Description, -1, name, sizeof(name), nullptr, nullptr);
            LOGI("  adapter \"%s\" vendor=0x%04x device=0x%04x vram=%llu MB luid=%08lx:%08lx",
                 name, d.VendorId, d.DeviceId, (unsigned long long)(d.DedicatedVideoMemory >> 20), d.AdapterLuid.HighPart, d.AdapterLuid.LowPart);
            IDXGIFactory* f = nullptr;
            if (SUCCEEDED(ad->GetParent(__uuidof(IDXGIFactory), (void**)&f)) && f) { HookFactory(f); f->Release(); }
            ad->Release();
        }
        dxgiDev->Release();
    }
}

HRESULT WINAPI hk_D3D11CreateDevice(IDXGIAdapter* ad, D3D_DRIVER_TYPE dt, HMODULE sw, UINT flags, const D3D_FEATURE_LEVEL* fls,
                                    UINT nfl, UINT sdk, ID3D11Device** dev, D3D_FEATURE_LEVEL* fl, ID3D11DeviceContext** ctx) {
    ++t_inCreate;
    HRESULT hr = o_CreateDevice(ad, dt, sw, flags, fls, nfl, sdk, dev, fl, ctx);
    --t_inCreate;
    if (t_inCreate == 0) {
        LOGI("D3D11CreateDevice driverType=%d flags=0x%x levels=%u -> 0x%08lx", dt, flags, nfl, hr);
        if (SUCCEEDED(hr) && dev && *dev) {
            LogDevice(*dev, fl ? *fl : (*dev)->GetFeatureLevel(), flags);
            // The game's real device is the hardware one; the later UNKNOWN/WARP/REFERENCE ones are probes.
            if (dt == D3D_DRIVER_TYPE_HARDWARE) CtxStatsInstall(*dev);
            else CtxStatsWatchDevice(*dev);
        }
    }
    return hr;
}

HRESULT WINAPI hk_D3D11CreateDeviceAndSwapChain(IDXGIAdapter* ad, D3D_DRIVER_TYPE dt, HMODULE sw, UINT flags, const D3D_FEATURE_LEVEL* fls,
                                                UINT nfl, UINT sdk, const DXGI_SWAP_CHAIN_DESC* scd, IDXGISwapChain** sc,
                                                ID3D11Device** dev, D3D_FEATURE_LEVEL* fl, ID3D11DeviceContext** ctx) {
    ++t_inCreate;
    HRESULT hr = o_CreateDeviceAndSwapChain(ad, dt, sw, flags, fls, nfl, sdk, scd, sc, dev, fl, ctx);
    --t_inCreate;
    if (t_inCreate != 0) return hr; // called internally by D3D11CreateDevice; the outer hook logs it
    LOGI("D3D11CreateDeviceAndSwapChain driverType=%d flags=0x%x levels=%u -> 0x%08lx", dt, flags, nfl, hr);
    if (SUCCEEDED(hr)) {
        if (dev && *dev) LogDevice(*dev, fl ? *fl : (*dev)->GetFeatureLevel(), flags);
        LogSwapChainDesc("D3D11CreateDeviceAndSwapChain", scd);
        if (sc && *sc) HookSwapChain(*sc);
    }
    return hr;
}

void TryHookD3D11() {
    std::lock_guard<std::mutex> lk(g_hookMutex);
    if (g_d3d11Hooked) return;
    HMODULE d3d = GetModuleHandleW(L"d3d11.dll");
    if (!d3d) return;
    g_d3d11Hooked = true;
    wchar_t path[MAX_PATH]; GetModuleFileNameW(d3d, path, MAX_PATH);
    char p8[MAX_PATH * 3]; WideCharToMultiByte(CP_UTF8, 0, path, -1, p8, sizeof(p8), nullptr, nullptr);
    LOGI("d3d11.dll loaded: %s", p8);
    Hook((void*)GetProcAddress(d3d, "D3D11CreateDevice"), (void*)hk_D3D11CreateDevice, (void**)&o_CreateDevice, "D3D11CreateDevice");
    Hook((void*)GetProcAddress(d3d, "D3D11CreateDeviceAndSwapChain"), (void*)hk_D3D11CreateDeviceAndSwapChain,
         (void**)&o_CreateDeviceAndSwapChain, "D3D11CreateDeviceAndSwapChain");
}

// The game loads d3d11.dll at runtime; every LoadLibrary variant ends up in KernelBase!LoadLibraryExW.
HMODULE WINAPI hk_LoadLibraryExW(LPCWSTR name, HANDLE file, DWORD flags) {
    HMODULE m = o_LoadLibraryExW(name, file, flags);
    if (m && !g_d3d11Hooked) TryHookD3D11();
    return m;
}

} // namespace

bool InstallD3DHooks() {
    QueryPerformanceFrequency(&g_qpf);
    MH_STATUS s = MH_Initialize();
    if (s != MH_OK && s != MH_ERROR_ALREADY_INITIALIZED) { LOGE("MH_Initialize failed (%s)", MH_StatusToString(s)); return false; }
    { void D12ViewTryHookDevice(); D12ViewTryHookDevice(); }   // DX12 mode: catch the device creation (dx12_view.cpp)
    // WWM: we ARE dxgi.dll. The game's CreateDXGIFactory* calls come through our exports (proxy_dxgi.cpp), which
    // call HookFactory; nothing in KernelBase or d3d11.dll is patched.
    return true;
}

void D12ViewTryHookDevice();
void HookFactory(void* factory) { D12ViewTryHookDevice(); HookFactoryImpl(factory); }

void RemoveD3DHooks() {
    MH_DisableHook(MH_ALL_HOOKS);
    MH_Uninitialize();
}

} // namespace so6vr

namespace so6vr { void DumpBlackBox(const char* why) { DumpBlackBoxImpl(why); } }
