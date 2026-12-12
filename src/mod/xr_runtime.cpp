// OpenXR output, decoupled from the game's frame rate.
//
// Render thread (game's Present): copies the finished frame into one of three shared textures
// together with the head pose / FOV it was rendered with, then returns to the game.
// XR thread (ours): owns its own D3D11 device on the same GPU and the OpenXR session, and runs
// the OpenXR frame loop at the headset's refresh rate. Every refresh it submits the most recent
// game frame with that frame's pose, so the compositor can re-project it to the current head
// pose. Head motion is therefore smooth at the headset rate regardless of the game's frame rate.
//
// Cross-device synchronisation uses keyed mutexes (key 0, used as a plain GPU lock).
//
// The OpenXR loader is loaded at runtime, so a missing openxr_loader.dll, no SteamVR or a headset
// that is off never stops the game: we log it, retry, and the game keeps running on the monitor.
#ifndef XR_NO_PROTOTYPES
#define XR_NO_PROTOTYPES
#endif
#define XR_USE_PLATFORM_WIN32
#define XR_USE_GRAPHICS_API_D3D11
#include <windows.h>
#include <d3d11_4.h>
#include <d3dcompiler.h>
#include <dxgi1_2.h>
#include <openxr/openxr.h>
#include <openxr/openxr_platform.h>
#include <vector>
#include <cstdlib>
#include <cstring>
#include <cmath>
#include "vrkit_input.h"
#include <atomic>
#include <mutex>
#include "temporal.h"
#include "xr_runtime.h"
#include "image_quality.h"
#include "vrs.h"
#include "render_res.h"
#include "native_stereo.h"
#include "hud_layer.h"
#include "menu_options.h"
#include "config.h"
#include "log.h"
#include "head_tracking.h"
#include "ctx_stats.h"
#include "game_offsets.h"
#include "safe_mem.h"
#include "reproject.h"
#include "mod_paths.h"
#include "wwm_stereo.h"
#include "vrkit_record.h"
#include "vrkit_pose_replay.h"
#include <string>
namespace so6vr { extern std::atomic<bool> g_gpuExiting, g_xrStopped, g_xrAlive; }   // gpu_safety.cpp (0.10.54)
namespace so6vr { void D12HudTraceArm(); void StallCheck(); std::atomic<long long> g_minPeriod{0}; double XrNativePeriodMs() { return double(g_minPeriod.load()) / 1e6; } }   // stall.cpp
namespace so6vr {
std::atomic<uint64_t> s_d12Afr[2];
extern int g_afr; static bool g_aerDumpNow = false;
bool FastAerReconstruct(ID3D11Device* dev, ID3D11DeviceContext* c, ID3D11Texture2D* drawn, ID3D11Texture2D* otherLast, int E, const HeadFrame& hf, ID3D11Texture2D** out); void FastAerReset(); void FastAerReport();
void DumpEyeBmp(ID3D11DeviceContext* ctx, ID3D11Texture2D* tex, const wchar_t* path, bool alpha);
struct HeadFrame; bool D12StereoRight(IDXGISwapChain* sc, const HeadFrame& hf, ID3D11Texture2D** right); bool D12HudTake(ID3D11Texture2D** left, ID3D11Texture2D** right, ID3D11Texture2D** hud); void D12HudDiscard(); bool D12HudTakeAfr(ID3D11Texture2D** hud); extern std::atomic<uint64_t> g_xrAfrTick;
bool D12Active(); bool D12BridgeFrame(IDXGISwapChain* sc, ID3D11Device** dev, ID3D11DeviceContext** ctx, ID3D11Texture2D** frame);
 extern const char* g_modVersion; void CaptureHook(int phase, const wchar_t* folder, bool fromReplay); char g_headsetName[256] = "?"; }
namespace so6vr {
void HeadTrackRequestRecenter(); extern float g_fakePitchDeg, g_fakeMoveM; extern std::atomic<bool> g_dumpKey; extern std::wstring g_dumpDir; }   // config.cpp: DebugFakeHeadPitchDeg / DebugFakeHeadMoveM

namespace so6vr {
int g_screenInEyes = 0;      // SCREENROOM (config ScreenInEyes; 0.10.52: default 0 = the 0.10.51 quad layer)
// VDFPS (JJ 2026-12-06: "fix the misreporting in the Virtual Desktop overlay"; config / live XrNewFramesOnly, panel Tests):
// 1 = a frame goes to the headset only when the game has a new picture, so VD's overlay shows the game's real rate and VD
// does any in-between frames itself (reprojection / SSW). 0 = every refresh (the last picture repeated; overlay ~90).
// Headset A/B hags9c: "both the same" -> default 1.
int g_xrNewOnly = 0;   // 0.10.52: default 0 (PR #3 had 1; tried on Virtual Desktop only)
HANDLE g_newFrameEvt = CreateEventW(nullptr, FALSE, FALSE, nullptr);   // VDFPS: set at every publish
int g_winInEyes = 1;         // WINDOWEYES (config / live.txt Window3DInEyes): 3D screen drawn into the eyes (1) or per-eye quad layers (0)
int g_loadStartFlat = 1;   // LOADSTART (config / live LoadingStartFlat), see LoadingFlatNow
// 0.10.56 (config / live LoadingDetectInPlay, default 0): the UI-cover detector may also START a loading screen during play.
// The user's log (0.10.53, 06:36-06:55) had 8 such starts and none was a load: the player's position stayed put and the
// world was drawn on (map / inventory / Esc menus, a banner after the first load, 'develop your character'); each one also
// re-made the 5150x4280 shared frame textures. The game-start load is covered without it: 3D starting puts the picture on
// the 16:9 screen until the detector sees gameplay (LoadingStartFlat). 1 = the PR #3 behaviour.
int g_loadDetectInPlay = 0;
// 0.10.57 (user: "clean on the initial load, then never turn that feature on again once the game started"): once the first
// load is over (gameplay seen and the window in the eye shape) the whole loading flow is off for the rest of the session -
// no UI-cover readings, no window hold, no 16:9 crop. Later loads look as in 0.10.51. LoadingDetectInPlay = 1 keeps it on.
std::atomic<bool> g_loadDone{false};
int g_loadAsScreen = 1; float g_loadCover = 0.85f;   // LOADSCREEN (config LoadingAsScreen / LoadingCover)
int g_loadBand = 2;          // LOADSCREEN (config LoadingBand): a near-square loading picture shows only its 16:9 band (1, default: JJ 2026-12-12 "contain the loading screen within a 16:9 window with black all around it") or whole (0)
// LOADHOLD: the window keeps its 16:9 shape while a loading screen is up (hags8, JJ: the switch to the square eye size
// came 2 s BEFORE the loading screen ended, and the game then laid its loading picture out for the square window =
// zoomed in). Until the first coverage reading arrives the window is held too (at most 8 s).
bool RenderResShapeReady();   // render_res.cpp
int g_loadHoldOn = 0;   // config LoadingHoldWindow (default 0 since hags9c: both hags9 runs hung, cause unknown)
std::atomic<bool> g_loadHold{false}, g_coverSeen{false};
// LOADKEEP (JJ 2026-12-12: "I don't want to trim a large square window. I want it maintained within that 16:9 before it
// even pops out to a larger window"): when 3D (re)starts, the game window keeps its 16:9 shape (no reshape, no new render
// size) until the loading screen is gone; then the flat screen stays until the window has the eye shape (max 5 s), then 3D.
// Unlike LOADHOLD it re-arms at every 3D start, and the first ~1.5 s (before the first reading) is held as well.
// render_res.cpp calls this every head-tracked frame. Config / live LoadingKeepWindow (default 1).
int g_loadKeep = 1;
std::atomic<unsigned long long> g_keepReleasedAt{0};   // QUICKEXIT: when LOADKEEP let the window go (render_res.cpp skips its wait)
bool LoadingJustReleased() { const unsigned long long t = g_keepReleasedAt.load(); return t && GetTickCount64() - t < 3000; }
int g_loadExitN = 4; float g_loadExitCover = 0.6f;   // QUICKEXIT: config / live LoadingExitReadings, LoadingExitCover (were 10 / 0.5)
std::atomic<uint64_t> g_coverReadings{0};   // LOADKEEP: UI cover readings taken (any)
bool g_loadState = false;   // LOADSCREEN: loading state (moved here from the anonymous namespace for LOADKEEP)
bool D12SceneOtherCamera();   // dx12_scene.cpp: a portrait camera draws the scene (character creator, wardrobe, develop
                              // your character) - CameraLockedFlat shows it whole on the flat screen
// 0.10.55: a portrait scene is not a loading screen. Its full-screen UI made the PR #3 detector take it for one (user's log
// 2026-12-12: "UI covers 100 %" 0.2 s before "another camera draws the scene" on every 'develop your character'): the
// picture was cropped to 16:9 in native stereo and black in AER / Stereo Rebuild until the menu closed.
bool PortraitSceneNow() {
    if (!D12Active() || !D12SceneOtherCamera()) return false;
    if (g_loadState) { g_loadState = false; g_loadHold = false; LOGI("loading screen: a portrait scene (another camera), not a loading screen -> shown whole, as CameraLockedFlat"); }
    return true;
}
bool LoadingHoldsWindow() {
    if (g_loadDone.load(std::memory_order_relaxed)) return false;   // 0.10.57: first load over
    if (g_loadAsScreen && g_loadKeep) {
        static ULONGLONG last = 0, from = 0; static bool said = false, seen = false; static uint64_t readsAt = 0;
        const ULONGLONG now = GetTickCount64();
        if (now - last > 750) { from = now; said = false; seen = false; readsAt = g_coverReadings.load(); LOGI("loading screen: 3D starts - game window kept 16:9 until gameplay (LoadingKeepWindow)"); }
        last = now;
        if (g_loadState || g_coverReadings.load() > readsAt + 10) seen = true;   // loading seen, or 10 readings that were not loading   // no loading reading at all (the 3D paths not running yet): give up after 10 s
        const bool keep = now - from < 1500 || (g_loadState && now - from < 60000) || (!seen && now - from < 10000);
        if (!keep && !said) { said = true; g_keepReleasedAt = now; LOGI("loading screen: window released to the eye shape %.1f s after 3D started", double(now - from) / 1000.0); }
        return keep;
    }
    if (!g_loadAsScreen || !g_loadHoldOn) return false;
    if (g_loadHold.load()) return true;
    if (g_coverSeen.load()) return false;
    static ULONGLONG first = 0; const ULONGLONG now = GetTickCount64();
    if (!first) first = now;
    return now - first < 8000;
}
float GameVFovDeg();   // wwm_camera.cpp: the game's own vertical field of view for the main camera

extern std::atomic<bool> g_aimHeld;   // wwm_head.cpp: LT + RT held
bool HeadAimHudDir(float d[3]);       // wwm_head.cpp: head aim's crosshair direction in the head's axes

namespace {

// ---- OpenXR function table (resolved through xrGetInstanceProcAddr) ----
#define SO6VR_XR_GLOBAL_FUNCS(X) \
    X(xrEnumerateInstanceExtensionProperties) \
    X(xrCreateInstance)

#define SO6VR_XR_INSTANCE_FUNCS(X) \
    X(xrDestroyInstance) X(xrGetInstanceProperties) X(xrResultToString) \
    X(xrGetSystem) X(xrGetSystemProperties) X(xrPollEvent) \
    X(xrCreateSession) X(xrDestroySession) X(xrBeginSession) X(xrEndSession) \
    X(xrCreateReferenceSpace) X(xrDestroySpace) \
    X(xrEnumerateSwapchainFormats) X(xrCreateSwapchain) X(xrDestroySwapchain) \
    X(xrEnumerateSwapchainImages) X(xrAcquireSwapchainImage) X(xrWaitSwapchainImage) X(xrReleaseSwapchainImage) \
    X(xrWaitFrame) X(xrBeginFrame) X(xrEndFrame) X(xrLocateViews) X(xrEnumerateViewConfigurationViews) \
    X(xrGetD3D11GraphicsRequirementsKHR) \
    X(xrStringToPath) X(xrCreateActionSet) X(xrDestroyActionSet) X(xrCreateAction) \
    X(xrSuggestInteractionProfileBindings) X(xrAttachSessionActionSets) X(xrCreateActionSpace) \
    X(xrSyncActions) X(xrLocateSpace)

PFN_xrGetInstanceProcAddr p_xrGetInstanceProcAddr = nullptr;
#define SO6VR_DECL(fn) PFN_##fn p_##fn = nullptr;
SO6VR_XR_GLOBAL_FUNCS(SO6VR_DECL)
SO6VR_XR_INSTANCE_FUNCS(SO6VR_DECL)
#undef SO6VR_DECL

// ---- XR state (owned by the XR thread; a few atomics are read elsewhere) ----
HMODULE     g_loader = nullptr;
XrInstance  g_instance = XR_NULL_HANDLE;
XrSystemId  g_system = XR_NULL_SYSTEM_ID;
XrSession   g_session = XR_NULL_HANDLE;
XrSpace     g_space = XR_NULL_HANDLE;
std::atomic<bool> g_running{false};          // session running (frame loop active)
std::atomic<XrTime> g_lastDisplayTime{0};    // published for main-thread pose prediction
std::atomic<XrDuration> g_displayPeriod{11111111};
std::mutex  g_sessionMutex;                  // session/space teardown vs. main-thread pose queries

ID3D11Device*        g_xrDevice = nullptr;   // our own device on the game's GPU
ID3D11Device1*       g_xrDevice1 = nullptr;
ID3D11DeviceContext* g_xrContext = nullptr;

XrSwapchain g_swapchain = XR_NULL_HANDLE;
std::vector<XrSwapchainImageD3D11KHR> g_images;
UINT        g_scWidth = 0, g_scHeight = 0;
DXGI_FORMAT g_scFormat = DXGI_FORMAT_UNKNOWN;     // source (game) format the swapchain was made for
DXGI_FORMAT g_scSwapFormat = DXGI_FORMAT_UNKNOWN; // actual swapchain format
bool        g_warnedFormat = false;
Reprojector g_reproj;

// ---- frame hand-off between the render thread and the XR thread ----
constexpr int kSlots = 3;
struct SlotMeta {
    bool      mono = false;   // rendered head-tracked (projection layer) vs flat screen (quad)
    bool      stereo = false; // native stereo: left eye in the left half, right eye in the right half
    bool      hud = false;    // this slot's HUD texture holds the frame's HUD (quad layer)
    HeadFrame hf{};
    uint64_t  seq = 0;
    float     v0 = 0.0f, v1 = 1.0f;   // SCREENROOM: rows of the picture shown on the screen (LOADSCREEN: the 16:9 band)
};
struct SharedSet {
    UINT width = 0, height = 0;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    // game-device side
    ID3D11Texture2D* gameTex[kSlots] = {};
    IDXGIKeyedMutex* gameMutex[kSlots] = {};
    HANDLE           handle[kSlots] = {};
    uint32_t         generation = 0;
    uint64_t         lastRealloc = 0;     // GetTickCount64 of the last size change
};
SharedSet g_shared;                       // created and written by the render thread
std::atomic<uint64_t> g_lastStereoTick{0};
std::atomic<uint64_t> s_flatHeld{0};
std::mutex g_metaMutex;
SlotMeta  g_meta[kSlots];
std::atomic<int> g_latestSlot{-1};
std::atomic<uint64_t> g_latestSeq{0};
std::atomic<int> g_readingSlot{-1};       // slot the XR thread is copying from
std::atomic<uint32_t> g_publishedGeneration{0};
std::mutex g_handleMutex;                 // protects handle/size/format for the XR thread

// XR-thread side of the shared textures
struct XrShared {
    uint32_t generation = 0;
    UINT width = 0, height = 0;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    ID3D11Texture2D* tex[kSlots] = {};
    IDXGIKeyedMutex* mutex[kSlots] = {};
} g_xs;

// HUD hand-off: same slot indices as the frames, separate textures (game side / XR side).
SharedSet g_hudShared;
std::atomic<uint32_t> g_hudPublishedGeneration{0};
XrShared g_xh;
XrSwapchain g_hudSwapchain = XR_NULL_HANDLE;
// SCREENROOM (config ScreenInEyes, live, default 1): the flat screen (title, movies, menus without 3D) drawn into a
// full-view stereo projection layer at its room position instead of a lone quad layer - Virtual Desktop warps and
// shears lone quads (VR_ESSENTIALS §6 "Menus/loading/logos"; SKVR SCREENPAD, Batman City SCREENROOM).
XrSwapchain g_scrSwapchain = XR_NULL_HANDLE; std::vector<XrSwapchainImageD3D11KHR> g_scrImages; UINT g_scrW = 0, g_scrH = 0; DXGI_FORMAT g_scrSrcFmt = DXGI_FORMAT_UNKNOWN, g_scrSwapFmt = DXGI_FORMAT_UNKNOWN;
UINT g_recEyeW = 0, g_recEyeH = 0;   // the runtime's recommended eye size
uint64_t s_scrFrames = 0, s_scrFail = 0;
std::vector<XrSwapchainImageD3D11KHR> g_hudImages;
UINT g_hudScW = 0, g_hudScH = 0;
DXGI_FORMAT g_hudScFormat = DXGI_FORMAT_UNKNOWN;
bool g_hudScHasImage = false;
XrSpace g_viewSpace = XR_NULL_HANDLE;
// Eye gaze (XR_EXT_eye_gaze_interaction), for gaze-following foveated rendering.
bool g_gazeExt = false, g_gazeSupported = false;
XrActionSet g_gazeSet = XR_NULL_HANDLE;
XrAction g_gazeAction = XR_NULL_HANDLE;
XrSpace g_gazeSpace = XR_NULL_HANDLE;
std::atomic<float> g_gazeTx{0.0f}, g_gazeTy{0.0f};
std::atomic<uint64_t> g_gazeTick{0};      // GetTickCount64 of the last valid sample
std::atomic<bool> g_hudVisible{true};
std::atomic<uint64_t> s_hudLayers{0}, s_hudCopies{0};
bool SyncXrHud();

// Settings menu overlay: one shared texture (keyed mutex), written by the render thread while the menu is
// open, copied by the XR thread into its own swapchain and shown as a head-locked quad on top.
struct MenuOverlay {
    // render-thread side
    UINT w = 0, h = 0;
    ID3D11Texture2D* gameTex = nullptr; IDXGIKeyedMutex* gameMutex = nullptr; HANDLE handle = nullptr;
    std::atomic<uint32_t> gen{0};
    std::atomic<uint64_t> seq{0};
    std::atomic<bool> visible{false};
    // XR-thread side
    uint32_t xgen = 0;
    ID3D11Texture2D* xtex = nullptr; IDXGIKeyedMutex* xmutex = nullptr;
    XrSwapchain sc = XR_NULL_HANDLE;
    std::vector<XrSwapchainImageD3D11KHR> images;
    UINT scw = 0, sch = 0;
    uint64_t xseq = 0;
    bool hasImage = false;
} g_menu;
std::mutex g_menuMutex;   // protects handle/size between the threads

// Game-side state
ID3D11Device*        g_gameDevice = nullptr;
ID3D11DeviceContext* g_gameContext = nullptr;
LUID                 g_gameLuid{};
std::atomic<bool>    g_threadStarted{false};
bool                 g_initFailed = false;

// Stats
std::atomic<bool> g_stereoPublished{false};
std::atomic<uint64_t> s_stereoFrames{0};
std::atomic<uint64_t> s_xrFrames{0}, s_xrProj{0}, s_xrQuad{0}, s_xrEmpty{0}, s_newFrames{0}, s_published{0}, s_copySkipped{0};

const char* XrStr(XrResult r) {
    static thread_local char buf[XR_MAX_RESULT_STRING_SIZE];
    if (p_xrResultToString && g_instance && XR_SUCCEEDED(p_xrResultToString(g_instance, r, buf))) return buf;
    snprintf(buf, sizeof(buf), "XrResult(%d)", (int)r);
    return buf;
}

#define XR_CHECK(call)                                                       \
    do { XrResult _r = (call);                                               \
         if (XR_FAILED(_r)) { LOGE("%s failed: %s", #call, XrStr(_r)); return false; } } while (0)

template <typename T> void SafeRelease(T*& p) { if (p) { p->Release(); p = nullptr; } }

// =====================================================================================
// OpenXR setup (XR thread)
// =====================================================================================
extern "C" { extern const unsigned char g_xrLoaderBlob[]; extern const unsigned char g_xrLoaderBlobEnd[]; }
bool LoadLoader() {
    if (g_loader) return true;
    std::wstring path = ModDir() + L"\\openxr_loader.dll";
    {   // The loader travels inside this DLL (loader_blob.cpp): write it out when the mod folder has none, or another one.
        const size_t n = size_t(g_xrLoaderBlobEnd - g_xrLoaderBlob);
        WIN32_FILE_ATTRIBUTE_DATA fa{}; const bool have = GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fa) != 0;
        bool same = have && fa.nFileSizeHigh == 0 && fa.nFileSizeLow == n;
        if (same) {   // same size: compare the bytes (an older loader of the same size is unlikely, a damaged copy is not)
            same = false; HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
            if (h != INVALID_HANDLE_VALUE) { std::vector<uint8_t> cur(n); DWORD got = 0; if (ReadFile(h, cur.data(), (DWORD)n, &got, nullptr) && got == n) same = memcmp(cur.data(), g_xrLoaderBlob, n) == 0; CloseHandle(h); }
        }
        if (!same && n > 4096) {
            CreateDirectoryW(ModDir().c_str(), nullptr);
            std::wstring tmp = path + L".new"; bool ok = false;
            HANDLE h = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (h != INVALID_HANDLE_VALUE) { DWORD put = 0; ok = WriteFile(h, g_xrLoaderBlob, (DWORD)n, &put, nullptr) && put == n; CloseHandle(h); }
            if (ok) ok = MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING) != 0;
            if (ok) LOGI("openxr_loader.dll written to the mod folder (%zu bytes, %s)", n, have ? "replaced another version" : "there was none");
            else { DeleteFileW(tmp.c_str()); LOGW("openxr_loader.dll could not be written to the mod folder (err %lu)%s", GetLastError(), have ? "; using the one that is there" : ""); }
        }
    }
    g_loader = LoadLibraryExW(path.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (!g_loader) { LOGE("openxr_loader.dll could not be loaded from the mod folder (err %lu); VR output disabled", GetLastError()); return false; }
    p_xrGetInstanceProcAddr = (PFN_xrGetInstanceProcAddr)GetProcAddress(g_loader, "xrGetInstanceProcAddr");
    if (!p_xrGetInstanceProcAddr) { LOGE("openxr_loader.dll has no xrGetInstanceProcAddr; VR output disabled"); return false; }
#define SO6VR_LOAD_GLOBAL(fn) p_xrGetInstanceProcAddr(XR_NULL_HANDLE, #fn, (PFN_xrVoidFunction*)&p_##fn);
    SO6VR_XR_GLOBAL_FUNCS(SO6VR_LOAD_GLOBAL)
#undef SO6VR_LOAD_GLOBAL
    return p_xrCreateInstance && p_xrEnumerateInstanceExtensionProperties;
}

bool CreateInstance() {
    uint32_t n = 0;
    XR_CHECK(p_xrEnumerateInstanceExtensionProperties(nullptr, 0, &n, nullptr));
    std::vector<XrExtensionProperties> exts(n, {XR_TYPE_EXTENSION_PROPERTIES});
    XR_CHECK(p_xrEnumerateInstanceExtensionProperties(nullptr, n, &n, exts.data()));
    bool hasD3D11 = false;
    for (auto& e : exts) if (strcmp(e.extensionName, XR_KHR_D3D11_ENABLE_EXTENSION_NAME) == 0) hasD3D11 = true;
    if (!hasD3D11) { LOGE("OpenXR runtime lacks %s", XR_KHR_D3D11_ENABLE_EXTENSION_NAME); return false; }

    const char* enabled[2] = {XR_KHR_D3D11_ENABLE_EXTENSION_NAME, nullptr};
    uint32_t enabledCount = 1;
    for (auto& e : exts) if (strcmp(e.extensionName, XR_EXT_EYE_GAZE_INTERACTION_EXTENSION_NAME) == 0) g_gazeExt = true;
    if (g_gazeExt) enabled[enabledCount++] = XR_EXT_EYE_GAZE_INTERACTION_EXTENSION_NAME;
    LOGI("OpenXR eye gaze extension: %s", g_gazeExt ? "available" : "not offered by the runtime");
    XrInstanceCreateInfo ci{XR_TYPE_INSTANCE_CREATE_INFO};
    strcpy_s(ci.applicationInfo.applicationName, "Where Winds Meet VR");
    ci.applicationInfo.applicationVersion = 1;
    strcpy_s(ci.applicationInfo.engineName, "wwmvr");
    ci.applicationInfo.engineVersion = 1;
    ci.applicationInfo.apiVersion = XR_API_VERSION_1_0;
    ci.enabledExtensionCount = enabledCount;
    ci.enabledExtensionNames = enabled;
    XR_CHECK(p_xrCreateInstance(&ci, &g_instance));

#define SO6VR_LOAD_INST(fn) \
    if (XR_FAILED(p_xrGetInstanceProcAddr(g_instance, #fn, (PFN_xrVoidFunction*)&p_##fn)) || !p_##fn) { LOGE("missing OpenXR function " #fn); return false; }
    SO6VR_XR_INSTANCE_FUNCS(SO6VR_LOAD_INST)
#undef SO6VR_LOAD_INST

    XrInstanceProperties ip{XR_TYPE_INSTANCE_PROPERTIES};
    if (XR_SUCCEEDED(p_xrGetInstanceProperties(g_instance, &ip)))
        LOGI("OpenXR runtime: %s %u.%u.%u", ip.runtimeName, XR_VERSION_MAJOR(ip.runtimeVersion),
             XR_VERSION_MINOR(ip.runtimeVersion), XR_VERSION_PATCH(ip.runtimeVersion));
    return true;
}

// 1 = got a system, 0 = headset not available yet, -1 = hard failure
int TryGetSystem() {
    XrSystemGetInfo gi{XR_TYPE_SYSTEM_GET_INFO};
    gi.formFactor = XR_FORM_FACTOR_HEAD_MOUNTED_DISPLAY;
    XrResult r = p_xrGetSystem(g_instance, &gi, &g_system);
    if (r == XR_ERROR_FORM_FACTOR_UNAVAILABLE) return 0;
    if (XR_FAILED(r)) { LOGE("xrGetSystem failed: %s", XrStr(r)); return -1; }
    XrSystemProperties sp{XR_TYPE_SYSTEM_PROPERTIES};
    XrSystemEyeGazeInteractionPropertiesEXT gp{XR_TYPE_SYSTEM_EYE_GAZE_INTERACTION_PROPERTIES_EXT};
    if (g_gazeExt) sp.next = &gp;
    if (XR_SUCCEEDED(p_xrGetSystemProperties(g_instance, g_system, &sp))) {
        g_gazeSupported = g_gazeExt && gp.supportsEyeGazeInteraction;
        LOGI("eye tracking: %s", g_gazeSupported ? "supported" : "not available");
    }
    if (true)
        { snprintf(g_headsetName, sizeof g_headsetName, "%s", sp.systemName); }
        LOGI("headset: %s (max swapchain %ux%u, max layers %u)", sp.systemName,
             sp.graphicsProperties.maxSwapchainImageWidth, sp.graphicsProperties.maxSwapchainImageHeight,
             sp.graphicsProperties.maxLayerCount);
    uint32_t nv = 0;
    if (XR_SUCCEEDED(p_xrEnumerateViewConfigurationViews(g_instance, g_system, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, 0, &nv, nullptr)) && nv >= 1) {
        std::vector<XrViewConfigurationView> v(nv, {XR_TYPE_VIEW_CONFIGURATION_VIEW});
        if (XR_SUCCEEDED(p_xrEnumerateViewConfigurationViews(g_instance, g_system, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, nv, &nv, v.data())))
            { RenderResSetHmdRecommended(v[0].recommendedImageRectWidth, v[0].recommendedImageRectHeight); g_recEyeW = v[0].recommendedImageRectWidth; g_recEyeH = v[0].recommendedImageRectHeight; }
    }
    return 1;
}

// Our own D3D11 device on the adapter the runtime asks for (normally the game's GPU).
bool CreateXrDevice(const LUID& luidIn, D3D_FEATURE_LEVEL minLevel) {
    if (g_xrDevice) return true;
    // Some runtimes (e.g. SteamVR's null headset) report an all-zero LUID: use the game's GPU then.
    LUID luid = luidIn;
    if (luid.LowPart == 0 && luid.HighPart == 0) {
        luid = g_gameLuid;
        LOGI("runtime reported no specific GPU; using the game's GPU (luid %08lx:%08lx)", luid.HighPart, luid.LowPart);
    }
    // Resolved at runtime so the mod DLL does not import d3d11/dxgi (keeps the game's load order).
    using PFN_CreateFactory1 = HRESULT (WINAPI*)(REFIID, void**);
    auto pCreateFactory1 = (PFN_CreateFactory1)GetProcAddress(LoadLibraryW(L"dxgi.dll"), "CreateDXGIFactory1");
    auto pCreateDevice = (PFN_D3D11_CREATE_DEVICE)GetProcAddress(LoadLibraryW(L"d3d11.dll"), "D3D11CreateDevice");
    if (!pCreateFactory1 || !pCreateDevice) { LOGE("could not resolve DXGI/D3D11 entry points"); return false; }
    IDXGIFactory1* factory = nullptr;
    if (FAILED(pCreateFactory1(__uuidof(IDXGIFactory1), (void**)&factory))) { LOGE("CreateDXGIFactory1 failed"); return false; }
    IDXGIAdapter1* adapter = nullptr;
    for (UINT i = 0; factory->EnumAdapters1(i, &adapter) != DXGI_ERROR_NOT_FOUND; ++i) {
        DXGI_ADAPTER_DESC1 d{};
        adapter->GetDesc1(&d);
        if (memcmp(&d.AdapterLuid, &luid, sizeof(LUID)) == 0) break;
        adapter->Release();
        adapter = nullptr;
    }
    factory->Release();
    if (!adapter) { LOGE("headset GPU (luid %08lx:%08lx) not found", luid.HighPart, luid.LowPart); return false; }
    if (memcmp(&luid, &g_gameLuid, sizeof(LUID)) != 0)
        LOGW("the headset uses a different GPU than the game; frame sharing will fail");

    D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
    D3D_FEATURE_LEVEL got{};
    HRESULT hr = pCreateDevice(adapter, D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0, levels, 2, D3D11_SDK_VERSION,
                                   &g_xrDevice, &got, &g_xrContext);
    adapter->Release();
    if (FAILED(hr)) { LOGE("could not create the XR D3D11 device (0x%08lx)", hr); return false; }
    if (got < minLevel) LOGW("XR device feature level %x below runtime minimum %x", got, minLevel);
    g_xrDevice->QueryInterface(__uuidof(ID3D11Device1), (void**)&g_xrDevice1);
    LOGI("XR thread D3D11 device created (feature level %x)", got);
    {   // the headset thread's GPU work ahead of the game's where the scheduler allows it (it is small and must not wait)
        IDXGIDevice* xd = nullptr;
        if (SUCCEEDED(g_xrDevice->QueryInterface(__uuidof(IDXGIDevice), (void**)&xd)) && xd) { HRESULT ph = xd->SetGPUThreadPriority(7); LOGI("XR thread device: GPU thread priority 7 -> 0x%08lx", ph); xd->Release(); }
    }
    g_reproj.Init(g_xrDevice);
    return g_xrDevice1 != nullptr;
}

void CreateGaze() {
    if (!g_gazeSupported) return;
    XrActionSetCreateInfo asi{XR_TYPE_ACTION_SET_CREATE_INFO};
    strcpy_s(asi.actionSetName, "so6vr_gaze"); strcpy_s(asi.localizedActionSetName, "Eye gaze");
    if (XR_FAILED(p_xrCreateActionSet(g_instance, &asi, &g_gazeSet))) { LOGW("eye gaze: action set failed"); return; }
    XrActionCreateInfo ai{XR_TYPE_ACTION_CREATE_INFO};
    ai.actionType = XR_ACTION_TYPE_POSE_INPUT;
    strcpy_s(ai.actionName, "gaze_pose"); strcpy_s(ai.localizedActionName, "Gaze pose");
    XrPath profile = 0, gazePath = 0;
    bool ok = XR_SUCCEEDED(p_xrCreateAction(g_gazeSet, &ai, &g_gazeAction)) &&
              XR_SUCCEEDED(p_xrStringToPath(g_instance, "/interaction_profiles/ext/eye_gaze_interaction", &profile)) &&
              XR_SUCCEEDED(p_xrStringToPath(g_instance, "/user/eyes_ext/input/gaze_ext/pose", &gazePath));
    if (ok) {
        XrActionSuggestedBinding b{g_gazeAction, gazePath};
        XrInteractionProfileSuggestedBinding sb{XR_TYPE_INTERACTION_PROFILE_SUGGESTED_BINDING};
        sb.interactionProfile = profile; sb.countSuggestedBindings = 1; sb.suggestedBindings = &b;
        ok = XR_SUCCEEDED(p_xrSuggestInteractionProfileBindings(g_instance, &sb));
    }
    if (ok) {
        XrSessionActionSetsAttachInfo at{XR_TYPE_SESSION_ACTION_SETS_ATTACH_INFO};
        at.countActionSets = 1; at.actionSets = &g_gazeSet;
        ok = XR_SUCCEEDED(p_xrAttachSessionActionSets(g_session, &at));
    }
    if (ok) {
        XrActionSpaceCreateInfo sci{XR_TYPE_ACTION_SPACE_CREATE_INFO};
        sci.action = g_gazeAction; sci.poseInActionSpace.orientation.w = 1.0f;
        ok = XR_SUCCEEDED(p_xrCreateActionSpace(g_session, &sci, &g_gazeSpace));
    }
    LOGI("eye gaze: %s", ok ? "ready" : "setup failed");
    if (!ok) { if (g_gazeSet) p_xrDestroyActionSet(g_gazeSet); g_gazeSet = XR_NULL_HANDLE; g_gazeAction = XR_NULL_HANDLE; g_gazeSpace = XR_NULL_HANDLE; }
}

// XR thread, once per headset frame: gaze direction relative to the head as tangents (x right, y up).
void UpdateGaze(XrTime t) {
    if (g_config.debugFakeGaze) {   // test without a tracker: a slow circle
        double a = double(GetTickCount64() % 6000) / 6000.0 * 6.2831853;
        g_gazeTx.store(float(0.35 * std::cos(a))); g_gazeTy.store(float(0.25 * std::sin(a))); g_gazeTick.store(GetTickCount64());
        return;
    }
    if (!g_gazeSpace || !g_viewSpace) return;
    XrActiveActionSet aas{g_gazeSet, XR_NULL_PATH};
    XrActionsSyncInfo si{XR_TYPE_ACTIONS_SYNC_INFO};
    si.countActiveActionSets = 1; si.activeActionSets = &aas;
    if (XR_FAILED(p_xrSyncActions(g_session, &si))) return;
    XrSpaceLocation loc{XR_TYPE_SPACE_LOCATION};
    if (XR_FAILED(p_xrLocateSpace(g_gazeSpace, g_viewSpace, t, &loc))) return;
    if (!(loc.locationFlags & XR_SPACE_LOCATION_ORIENTATION_VALID_BIT)) return;
    const XrQuaternionf& q = loc.pose.orientation;
    // forward = q * (0, 0, -1)
    float fx = -2.0f * (q.x * q.z + q.w * q.y);
    float fy = -2.0f * (q.y * q.z - q.w * q.x);
    float fz = -(1.0f - 2.0f * (q.x * q.x + q.y * q.y));
    if (fz > -0.2f) return;   // not looking forward (or garbage)
    float tx = fx / -fz, ty = fy / -fz;
    float k = 0.5f;           // light smoothing
    g_gazeTx.store(g_gazeTx.load() + (tx - g_gazeTx.load()) * k);
    g_gazeTy.store(g_gazeTy.load() + (ty - g_gazeTy.load()) * k);
    g_gazeTick.store(GetTickCount64());
    static int logged = 0;
    if (logged < 3 && GetTickCount64() % 1000 < 20) { ++logged; LOGI("eye gaze: tan (%.3f, %.3f)", tx, ty); }
}

bool CreateSession() {
    XrGraphicsRequirementsD3D11KHR req{XR_TYPE_GRAPHICS_REQUIREMENTS_D3D11_KHR};
    XR_CHECK(p_xrGetD3D11GraphicsRequirementsKHR(g_instance, g_system, &req));
    if (!CreateXrDevice(req.adapterLuid, req.minFeatureLevel)) return false;

    XrGraphicsBindingD3D11KHR binding{XR_TYPE_GRAPHICS_BINDING_D3D11_KHR};
    binding.device = g_xrDevice;
    XrSessionCreateInfo sci{XR_TYPE_SESSION_CREATE_INFO};
    sci.next = &binding;
    sci.systemId = g_system;
    XR_CHECK(p_xrCreateSession(g_instance, &sci, &g_session));

    // LOCAL = seated space centred where the headset was when the session started.
    XrReferenceSpaceCreateInfo rs{XR_TYPE_REFERENCE_SPACE_CREATE_INFO};
    rs.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_LOCAL;
    rs.poseInReferenceSpace.orientation.w = 1.0f;
    XR_CHECK(p_xrCreateReferenceSpace(g_session, &rs, &g_space));
    XrReferenceSpaceCreateInfo vs{XR_TYPE_REFERENCE_SPACE_CREATE_INFO};
    vs.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_VIEW;
    vs.poseInReferenceSpace.orientation.w = 1.0f;
    if (XR_FAILED(p_xrCreateReferenceSpace(g_session, &vs, &g_viewSpace))) g_viewSpace = XR_NULL_HANDLE;
    CreateGaze();
    LOGI("OpenXR session created (decoupled XR thread)");
    return true;
}

void DestroySwapchain() {
    if (g_swapchain) p_xrDestroySwapchain(g_swapchain);
    g_swapchain = XR_NULL_HANDLE;
    g_images.clear();
    g_scWidth = g_scHeight = 0;
}

// The game's back buffer is R8G8B8A8_UNORM holding gamma-encoded colour. Copying those bytes into an
// *_SRGB swapchain tells the compositor they are sRGB-encoded, so colours look as on the monitor.
DXGI_FORMAT PickSwapchainFormat(DXGI_FORMAT src) {
    uint32_t n = 0;
    p_xrEnumerateSwapchainFormats(g_session, 0, &n, nullptr);
    std::vector<int64_t> fmts(n);
    p_xrEnumerateSwapchainFormats(g_session, n, &n, fmts.data());
    auto has = [&](DXGI_FORMAT f) { for (auto x : fmts) if (x == f) return true; return false; };
    DXGI_FORMAT preferred = src;
    if (src == DXGI_FORMAT_R8G8B8A8_UNORM) preferred = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
    if (src == DXGI_FORMAT_B8G8R8A8_UNORM) preferred = DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
    if (has(preferred)) return preferred;
    if (has(src)) {
        if (!g_warnedFormat) { LOGW("runtime has no sRGB variant of format %d; colours may look washed out", src); g_warnedFormat = true; }
        return src;
    }
    LOGE("runtime supports neither format %d nor %d", preferred, src);
    return DXGI_FORMAT_UNKNOWN;
}

bool CreateSwapchain(UINT w, UINT h, DXGI_FORMAT srcFormat) {
    DestroySwapchain();
    DXGI_FORMAT fmt = PickSwapchainFormat(srcFormat);
    if (fmt == DXGI_FORMAT_UNKNOWN) return false;
    XrSwapchainCreateInfo ci{XR_TYPE_SWAPCHAIN_CREATE_INFO};
    ci.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT | XR_SWAPCHAIN_USAGE_SAMPLED_BIT;   // sampled: the recorder reads it
    ci.format = fmt;
    ci.sampleCount = 1;
    ci.width = w;
    ci.height = h;
    ci.faceCount = 1;
    ci.arraySize = 1;
    ci.mipCount = 1;
    XR_CHECK(p_xrCreateSwapchain(g_session, &ci, &g_swapchain));
    uint32_t n = 0;
    XR_CHECK(p_xrEnumerateSwapchainImages(g_swapchain, 0, &n, nullptr));
    g_images.assign(n, {XR_TYPE_SWAPCHAIN_IMAGE_D3D11_KHR});
    XR_CHECK(p_xrEnumerateSwapchainImages(g_swapchain, n, &n, (XrSwapchainImageBaseHeader*)g_images.data()));
    g_scWidth = w; g_scHeight = h; g_scFormat = srcFormat; g_scSwapFormat = fmt;
    g_reproj.ReleaseViews();
    LOGI("XR swapchain %ux%u format %d (%u images)", w, h, fmt, n);
    return true;
}

void DestroyHudSwapchain() {
    if (g_hudSwapchain) p_xrDestroySwapchain(g_hudSwapchain);
    g_hudSwapchain = XR_NULL_HANDLE;
    g_hudImages.clear();
    g_hudScW = g_hudScH = 0;
    g_hudScHasImage = false;
}

bool CreateHudSwapchain(UINT w, UINT h, DXGI_FORMAT srcFormat) {
    DestroyHudSwapchain();
    DXGI_FORMAT fmt = PickSwapchainFormat(srcFormat);
    if (fmt == DXGI_FORMAT_UNKNOWN) return false;
    XrSwapchainCreateInfo ci{XR_TYPE_SWAPCHAIN_CREATE_INFO};
    ci.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT | XR_SWAPCHAIN_USAGE_SAMPLED_BIT;   // sampled: the recorder reads it
    ci.format = fmt; ci.sampleCount = 1; ci.width = w; ci.height = h; ci.faceCount = 1; ci.arraySize = 1; ci.mipCount = 1;
    XR_CHECK(p_xrCreateSwapchain(g_session, &ci, &g_hudSwapchain));
    uint32_t n = 0;
    XR_CHECK(p_xrEnumerateSwapchainImages(g_hudSwapchain, 0, &n, nullptr));
    g_hudImages.assign(n, {XR_TYPE_SWAPCHAIN_IMAGE_D3D11_KHR});
    XR_CHECK(p_xrEnumerateSwapchainImages(g_hudSwapchain, n, &n, (XrSwapchainImageBaseHeader*)g_hudImages.data()));
    g_hudScW = w; g_hudScH = h; g_hudScFormat = srcFormat;
    LOGI("XR HUD swapchain %ux%u format %d (%u images)", w, h, fmt, n);
    return true;
}

void DestroyScreenSwapchain() {
    if (g_scrSwapchain) p_xrDestroySwapchain(g_scrSwapchain);
    g_scrSwapchain = XR_NULL_HANDLE; g_scrImages.clear(); g_scrW = g_scrH = 0;
}

// LOADSCREEN (config LoadingAsScreen, live): a frame whose UI layer covers (almost) the whole picture - the loading
// screen - goes to the flat room screen, cropped to its 16:9 band, instead of into the eyes (where the eye picture is
// near-square and the world loads in around the edges). Coverage is measured on the GPU from the UI picture (alpha >
// 0.9 on a 64 x 64 grid), read back two frames late. Enter at >= LoadingCover for 3 frames, leave below 0.5 for 10.
ULONGLONG s_shapeWaitFrom = 0;   // LOADHOLD: when the loading screen ended (the window may still be changing shape)
float g_uiCover = -1.0f; uint64_t s_loadFrames = 0, s_loadEnter = 0, s_coverOk = 0; float s_coverMax = 0.0f;
namespace cover {
ID3D11ComputeShader* cs = nullptr; ID3D11Buffer* buf = nullptr; ID3D11UnorderedAccessView* uav = nullptr; ID3D11Buffer* stage[3] = {};
ID3D11Device* dev = nullptr; int frame = 0; bool failed = false;
const char* kCs = R"(
Texture2D<float4> ui : register(t0); RWByteAddressBuffer n : register(u0);
[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID) {
    uint w, h; ui.GetDimensions(w, h);
    uint2 p = uint2((id.x * 2 + 1) * w / 128, (id.y * 2 + 1) * h / 128);
    if (ui.Load(int3(p, 0)).a > 0.9) n.InterlockedAdd(0, 1);
}
)";
bool Init(ID3D11Device* d) {
    if (cs || failed) return cs != nullptr;
    HMODULE comp = LoadLibraryW(L"d3dcompiler_47.dll"); auto compile = comp ? (pD3DCompile)GetProcAddress(comp, "D3DCompile") : nullptr;
    ID3DBlob *b = nullptr, *err = nullptr;
    if (!compile || FAILED(compile(kCs, strlen(kCs), "uicover", nullptr, nullptr, "main", "cs_5_0", 0, 0, &b, &err))) { LOGE("UI cover: compile failed %s", err ? (const char*)err->GetBufferPointer() : ""); if (err) err->Release(); failed = true; return false; }
    bool ok = SUCCEEDED(d->CreateComputeShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, &cs)); b->Release();
    D3D11_BUFFER_DESC bd{}; bd.ByteWidth = 16; bd.BindFlags = D3D11_BIND_UNORDERED_ACCESS; bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS;
    ok = ok && SUCCEEDED(d->CreateBuffer(&bd, nullptr, &buf));
    D3D11_UNORDERED_ACCESS_VIEW_DESC ud{}; ud.Format = DXGI_FORMAT_R32_TYPELESS; ud.ViewDimension = D3D11_UAV_DIMENSION_BUFFER; ud.Buffer.NumElements = 4; ud.Buffer.Flags = D3D11_BUFFER_UAV_FLAG_RAW;
    ok = ok && SUCCEEDED(d->CreateUnorderedAccessView(buf, &ud, &uav));
    D3D11_BUFFER_DESC sd{}; sd.ByteWidth = 16; sd.Usage = D3D11_USAGE_STAGING; sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    for (auto& s : stage) ok = ok && SUCCEEDED(d->CreateBuffer(&sd, nullptr, &s));
    if (!ok) { LOGE("UI cover: resource creation failed"); failed = true; return false; }
    dev = d; return true;
}
// This frame's UI picture in; the coverage of the one two frames ago out (-1 = none yet).
float Measure(ID3D11DeviceContext* ctx, ID3D11Texture2D* ui) {
    ID3D11Device* d = nullptr; ctx->GetDevice(&d); bool ok = d && Init(d); if (d) d->Release(); if (!ok || !ui) return -1.0f;
    ID3D11ShaderResourceView* srv = nullptr;
    D3D11_TEXTURE2D_DESC td{}; ui->GetDesc(&td);
    if (!(td.BindFlags & D3D11_BIND_SHADER_RESOURCE) || FAILED(dev->CreateShaderResourceView(ui, nullptr, &srv))) return -1.0f;
    const UINT zero[4] = {0, 0, 0, 0}; ctx->ClearUnorderedAccessViewUint(uav, zero);
    ctx->CSSetShader(cs, nullptr, 0); ctx->CSSetShaderResources(0, 1, &srv); ctx->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
    ctx->Dispatch(8, 8, 1);
    ID3D11ShaderResourceView* ns = nullptr; ID3D11UnorderedAccessView* nu = nullptr;
    ctx->CSSetShaderResources(0, 1, &ns); ctx->CSSetUnorderedAccessViews(0, 1, &nu, nullptr); ctx->CSSetShader(nullptr, nullptr, 0);
    srv->Release();
    ctx->CopyResource(stage[frame % 3], buf);
    float out = -1.0f;
    if (frame >= 2) { D3D11_MAPPED_SUBRESOURCE m{}; if (SUCCEEDED(ctx->Map(stage[(frame - 2) % 3], 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &m))) { out = float(*(const uint32_t*)m.pData) / 4096.0f; ctx->Unmap(stage[(frame - 2) % 3], 0); } }
    frame++;
    return out;
}
} // namespace cover
// Hysteresis on the measured coverage: true = show this frame as the loading screen.

bool LoadingScreenNow(float c) {
    static int above = 0, below = 0;
    if (g_loadState && c >= 0) { static float said = -1; if (fabsf(c - said) > 0.05f) { said = c; LOGI("loading screen: cover %.0f %%", c * 100.0f); } }
    if (c >= 0) { s_coverOk++; g_coverReadings++; if (c > s_coverMax) s_coverMax = c; g_uiCover = c; if (!g_coverSeen.exchange(true) && c < g_loadCover) s_shapeWaitFrom = GetTickCount64(); }
    if (c >= g_loadCover) { above++; below = 0; } else if (c >= 0 && c < g_loadExitCover) { below++; above = 0; }
    if (!g_loadState && above >= 3 && g_loadDetectInPlay) { g_loadState = true; g_loadHold = true; s_loadEnter++; LOGI("loading screen: UI covers %.0f %% of the picture -> flat 16:9 screen (window shape held)", c * 100.0f); }
    else if (g_loadState && below >= (g_loadExitN < 1 ? 1 : g_loadExitN)) { g_loadState = false; g_loadHold = false; s_shapeWaitFrom = GetTickCount64(); LOGI("loading screen: UI cover %.0f %% -> back to 3D once the window has the eye shape", c * 100.0f); }
    return g_loadState;
}
bool g_forceFlatFrame = false;   // this Present: show d12Frame (game picture with UI) on the flat screen
// One place for both 3D paths (native stereo and the alternate-eye modes): true = this frame goes to the flat 16:9 room
// screen (a loading screen; or, with LoadingHoldWindow on, the wait until the window has the eye shape again).
// LOADSTART (JJ 2026-12-12: "it was still popped into a square at some point during the game load"; hags7 log: 3D began
// at 39.97 mid-load, the cover reading entered the loading state only at 41.2 = ~1.2 s of square 3D loading picture):
// whenever 3D (re)starts after a pause of the 3D paths, start IN the loading state - the flat 16:9 screen - and leave it only
// when the readings show gameplay (UI below 50 % for 10 readings), or after 3 s without any reading (no UI layer at all).
// No window hold (both hags9 hangs had it), and no flat / 3D alternation: one switch to 3D, once.
// (g_loadStartFlat: defined with the other LOADSCREEN globals)
bool LoadingFlatNow(ID3D11DeviceContext* ctx, ID3D11Texture2D* ui) {
    if (g_loadDone.load(std::memory_order_relaxed)) return false;   // 0.10.57: first load over - nothing measured, nothing held
    static bool s_firstLoadOver = false;   // 0.10.57: the 3D start's flat screen has ended once
    const float c = ui ? cover::Measure(ctx, ui) : -1.0f;   // no UI layer this frame = no reading (hags9: a 0 here released the window hold too early)
    {   static ULONGLONG lastCall = 0, armedAt = 0; static bool readSinceArm = false;
        const ULONGLONG now = GetTickCount64();
        if (g_loadAsScreen && g_loadStartFlat && now - lastCall > 750 && !g_loadState) {
            armedAt = now; readSinceArm = false; g_loadState = true;
            LOGI("loading screen: 3D starts - flat 16:9 screen until the picture shows gameplay (LoadingStartFlat)");
        }
        lastCall = now;
        if (c >= 0) readSinceArm = true;
        if (armedAt && g_loadState && !readSinceArm && now - armedAt > 3000) {
            g_loadState = false; armedAt = 0; s_firstLoadOver = true; LOGI("loading screen: no UI readings for 3 s after 3D started -> 3D");
        }
        if (armedAt && !g_loadState) { LOGI("loading screen: gameplay %.1f s after 3D started -> 3D", double(now - armedAt) / 1000.0); armedAt = 0; s_firstLoadOver = true; }
    }
    if (PortraitSceneNow()) return false;   // 0.10.55: not a loading screen
    if (LoadingScreenNow(c) && g_loadAsScreen) { s_loadFrames++; return true; }
    // LOADHOLD (LoadingHoldWindow, default off: both hags9 runs with it hung): after a load the flat screen stays until the
    // window and the game's picture have the eye shape (max 5 s)
    // LOADKEEP: flat until the released window has the eye shape (max 5 s), so 3D never shows a 16:9 picture
    if (g_loadAsScreen && g_loadKeep && s_shapeWaitFrom && !RenderResShapeReady() && GetTickCount64() - s_shapeWaitFrom < 5000) {
        static uint64_t waits = 0; if (!(waits++ % 30)) LOGI("loading screen: flat screen kept while the window takes the eye shape (%llu frames)", (unsigned long long)waits);
        return true;
    }
    if (g_loadAsScreen && g_loadHoldOn && (!g_coverSeen.load() || (s_shapeWaitFrom && !RenderResShapeReady() && GetTickCount64() - s_shapeWaitFrom < 5000))) {
        static uint64_t waits = 0; if (!(waits++ % 30)) LOGI("loading screen: flat screen kept while the window changes shape (%llu frames)", (unsigned long long)waits);
        return true;
    }
    if (s_shapeWaitFrom) { LOGI("loading screen: window has the eye shape (%s) -> 3D", RenderResShapeReady() ? "ready" : "5 s timeout"); s_shapeWaitFrom = 0; }
    if (s_firstLoadOver && !g_loadState && !g_loadDetectInPlay && !g_loadDone.exchange(true))
        LOGI("loading screen: first load over - the loading flow is off for the rest of this session (LoadingDetectInPlay 0)");
    return false;
}

void ApplyFakeHead(XrTime t, XrView* v, int n);
// SCREENROOM: draw the slot's flat picture as a screen fixed in the room into both eyes of a projection layer.
static bool EnsureScrSwapchain(UINT& ew, UINT& eh) {
    ew = g_recEyeW ? g_recEyeW : 2048; eh = g_recEyeH ? g_recEyeH : 2048;
    if (!g_scrSwapchain || g_scrW != 2 * ew || g_scrH != eh || g_scrSrcFmt != g_xs.format) {
        DestroyScreenSwapchain();
        DXGI_FORMAT fmt = PickSwapchainFormat(g_xs.format); if (fmt == DXGI_FORMAT_UNKNOWN) return false;
        XrSwapchainCreateInfo ci{XR_TYPE_SWAPCHAIN_CREATE_INFO};
        ci.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_SAMPLED_BIT;
        ci.format = fmt; ci.sampleCount = 1; ci.width = 2 * ew; ci.height = eh; ci.faceCount = 1; ci.arraySize = 1; ci.mipCount = 1;
        if (XR_FAILED(p_xrCreateSwapchain(g_session, &ci, &g_scrSwapchain))) { g_scrSwapchain = XR_NULL_HANDLE; return false; }
        uint32_t n = 0; p_xrEnumerateSwapchainImages(g_scrSwapchain, 0, &n, nullptr);
        g_scrImages.assign(n, {XR_TYPE_SWAPCHAIN_IMAGE_D3D11_KHR});
        p_xrEnumerateSwapchainImages(g_scrSwapchain, n, &n, (XrSwapchainImageBaseHeader*)g_scrImages.data());
        g_scrW = 2 * ew; g_scrH = eh; g_scrSrcFmt = g_xs.format; g_scrSwapFmt = fmt;
        LOGI("XR screen-in-eyes swapchain %ux%u format %d (%u images)", g_scrW, g_scrH, fmt, n);
    }
    return true;
}
bool DrawScreenLayer(int slot, XrTime t, XrCompositionLayerProjection& proj, XrCompositionLayerProjectionView pv[2], float v0, float v1) {
    if (!g_reproj.Ready() || !g_xs.tex[slot] || !g_xs.mutex[slot]) return false;
    UINT ew = 0, eh = 0; if (!EnsureScrSwapchain(ew, eh)) return false;
    XrViewLocateInfo li{XR_TYPE_VIEW_LOCATE_INFO};
    li.viewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO; li.displayTime = t; li.space = g_space;
    XrViewState vs{XR_TYPE_VIEW_STATE}; XrView v[2] = {{XR_TYPE_VIEW}, {XR_TYPE_VIEW}}; uint32_t nv = 0;
    if (XR_FAILED(p_xrLocateViews(g_session, &li, &vs, 2, &nv, v)) || nv != 2 || !(vs.viewStateFlags & XR_VIEW_STATE_ORIENTATION_VALID_BIT)) return false;
    ApplyFakeHead(t, v, 2);
    uint32_t idx = 0;
    XrSwapchainImageAcquireInfo ai{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO}; XrSwapchainImageWaitInfo wi{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO}; wi.timeout = 100000000;
    if (XR_FAILED(p_xrAcquireSwapchainImage(g_scrSwapchain, &ai, &idx))) return false;
    bool ok = false;
    if (XR_SUCCEEDED(p_xrWaitSwapchainImage(g_scrSwapchain, &wi)) && g_xs.mutex[slot]->AcquireSync(0, 20) == S_OK) {
        const bool srgbDst = g_scrSwapFmt == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB || g_scrSwapFmt == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
        const float centre[3] = {0.0f, g_config.screenHeight, -g_config.screenDistance};
        const float hw = 0.5f * g_config.screenWidth, hh = hw * (v1 - v0) * float(g_xs.height) / float(g_xs.width ? g_xs.width : 1);
        ok = true;
        for (int e = 0; e < 2 && ok; ++e)
            ok = g_reproj.DrawScreen(g_xrContext, g_xs.tex[slot], g_scrImages[idx].texture, g_scrSwapFmt, e * ew, ew, eh, v[e].fov, v[e].pose, centre, hw, hh, srgbDst, v0, v1);
        g_xs.mutex[slot]->ReleaseSync(0);
    }
    XrSwapchainImageReleaseInfo ri{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
    p_xrReleaseSwapchainImage(g_scrSwapchain, &ri);
    if (!ok) return false;
    for (int e = 0; e < 2; ++e) {
        pv[e] = {XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW};
        pv[e].pose = v[e].pose; pv[e].fov = v[e].fov;
        pv[e].subImage.swapchain = g_scrSwapchain; pv[e].subImage.imageRect = {{(int32_t)(e * ew), 0}, {(int32_t)ew, (int32_t)eh}};
    }
    proj.space = g_space; proj.viewCount = 2; proj.views = pv;
    return true;
}

// WINDOWEYES (hags13, JJ: the 3D screen "still moving around with head movements"; the AC mods' window_compose_eye): the
// big 3D screen drawn INTO each eye of a full-view projection layer, from that eye's pose located at this refresh's display
// time - a black room with the screen fixed in it. Before, each eye's picture went out as its own quad layer (eyeVisibility
// LEFT / RIGHT): Virtual Desktop sheared / swam such per-eye quads with the head (Batman City SCREENROOM, OriVR, SKVR2).
// The screen shows each eye's cropped picture (winTan inside eyeFov) - the same crop the quads used.

uint64_t s_winEyeFrames = 0, s_winEyeFail = 0;
bool DrawWindowLayer(int slot, XrTime t, const HeadFrame& hf, XrCompositionLayerProjection& proj, XrCompositionLayerProjectionView pv[2]) {
    if (!g_reproj.Ready() || !g_xs.tex[slot] || !g_xs.mutex[slot] || !g_scWidth || !g_scHeight) return false;
    UINT ew = 0, eh = 0; if (!EnsureScrSwapchain(ew, eh)) return false;
    XrViewLocateInfo li{XR_TYPE_VIEW_LOCATE_INFO};
    li.viewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO; li.displayTime = t; li.space = g_space;
    XrViewState vs{XR_TYPE_VIEW_STATE}; XrView v[2] = {{XR_TYPE_VIEW}, {XR_TYPE_VIEW}}; uint32_t nv = 0;
    if (XR_FAILED(p_xrLocateViews(g_session, &li, &vs, 2, &nv, v)) || nv != 2 || !(vs.viewStateFlags & XR_VIEW_STATE_ORIENTATION_VALID_BIT)) return false;
    ApplyFakeHead(t, v, 2);
    // each eye's screen part in the side-by-side picture (u over the whole width, v over the height)
    float rect[2][4];
    for (int e = 0; e < 2; ++e) {
        const XrFovf& f = hf.eyeFov[e];
        const float fl = tanf(f.angleLeft), fr = tanf(f.angleRight), fu = tanf(f.angleUp), fd = tanf(f.angleDown);
        const float* tn = hf.winTan[e];
        auto cl = [](float x) { return x < 0 ? 0.f : (x > 1 ? 1.f : x); };
        rect[e][0] = (e + cl((tn[0] - fl) / (fr - fl))) * 0.5f; rect[e][1] = (e + cl((tn[1] - fl) / (fr - fl))) * 0.5f;
        rect[e][2] = cl((fu - tn[2]) / (fu - fd));               rect[e][3] = cl((fu - tn[3]) / (fu - fd));
    }
    uint32_t idx = 0;
    XrSwapchainImageAcquireInfo ai{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO}; XrSwapchainImageWaitInfo wi{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO}; wi.timeout = 100000000;
    if (XR_FAILED(p_xrAcquireSwapchainImage(g_scrSwapchain, &ai, &idx))) return false;
    bool ok = false;
    if (XR_SUCCEEDED(p_xrWaitSwapchainImage(g_scrSwapchain, &wi)) && g_xs.mutex[slot]->AcquireSync(0, 20) == S_OK) {
        const bool srgbDst = g_scrSwapFmt == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB || g_scrSwapFmt == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
        ok = true;
        for (int e = 0; e < 2 && ok; ++e)
            ok = g_reproj.DrawWindow(g_xrContext, g_xs.tex[slot], g_scrImages[idx].texture, g_scrSwapFmt, e * ew, ew, eh, v[e].fov, v[e].pose,
                                     hf.winPose, 0.5f * hf.winSize[0], 0.5f * hf.winSize[1], rect[e], srgbDst);
        g_xs.mutex[slot]->ReleaseSync(0);
    }
    XrSwapchainImageReleaseInfo ri{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
    p_xrReleaseSwapchainImage(g_scrSwapchain, &ri);
    if (!ok) return false;
    for (int e = 0; e < 2; ++e) {
        pv[e] = {XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW};
        pv[e].pose = v[e].pose; pv[e].fov = v[e].fov;
        pv[e].subImage.swapchain = g_scrSwapchain; pv[e].subImage.imageRect = {{(int32_t)(e * ew), 0}, {(int32_t)ew, (int32_t)eh}};
    }
    proj.space = g_space; proj.viewCount = 2; proj.views = pv;
    if (s_winEyeFrames++ == 0) LOGI("window: 3D screen drawn into the eyes (%ux%u per eye, left part u %.3f..%.3f v %.3f..%.3f)", ew, eh, rect[0][0], rect[0][1], rect[0][2], rect[0][3]);
    return true;
}

// XR thread: copy the slot's HUD into the HUD swapchain (new frames only).
bool UpdateHudImage(int slot) {
    if (!SyncXrHud()) return false;
    if (!g_hudSwapchain || g_hudScW != g_xh.width || g_hudScH != g_xh.height || g_hudScFormat != g_xh.format)
        if (!CreateHudSwapchain(g_xh.width, g_xh.height, g_xh.format)) return false;
    uint32_t idx = 0;
    XrSwapchainImageAcquireInfo ai{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
    XrSwapchainImageWaitInfo wi{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
    wi.timeout = 100000000;
    if (XR_FAILED(p_xrAcquireSwapchainImage(g_hudSwapchain, &ai, &idx))) return false;
    bool ok = false;
    if (XR_SUCCEEDED(p_xrWaitSwapchainImage(g_hudSwapchain, &wi))) {
        if (g_xh.mutex[slot] && g_xh.mutex[slot]->AcquireSync(0, 20) == S_OK) {
            g_xrContext->CopyResource(g_hudImages[idx].texture, g_xh.tex[slot]);
            g_xh.mutex[slot]->ReleaseSync(0);
            ok = true;
        }
    }
    XrSwapchainImageReleaseInfo ri{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
    p_xrReleaseSwapchainImage(g_hudSwapchain, &ri);
    if (ok) { g_hudScHasImage = true; s_hudCopies++; }
    return ok;
}

// HUD panel while aiming. The crosshair is part of the HUD: at the panel's normal 1.5 m it doubles in front of a
// target 20 m away. While LT + RT are held (the game's bow aim) the panel moves out to AimHudDistance and is scaled
// by the same factor (width and height offset too), so it covers the same angle and only its depth changes.
// XR thread; the pad state is the one the game last read (vrkit::input::LastPad).
float HudAimScale() {
    static float k = 1.0f; static ULONGLONG last = 0, since = 0, lastDown = 0; static bool aim = false, was = false;
    const ULONGLONG t = GetTickCount64(); if (t == last) return k; const float dt = last ? float(t - last) * 0.001f : 0.0f; last = t;
    unsigned short b = 0; unsigned char lt = 0, rt = 0;
    vrkit::input::LastPad(&b, &lt, &rt); (void)since; (void)lastDown; (void)was;
    aim = g_config.aimHud && g_aimHeld.load(std::memory_order_relaxed);   // the combo itself: menu_options.cpp, once per frame
    const float want = aim ? (g_config.aimHudDistance / (g_config.hudDistance > 0.05f ? g_config.hudDistance : 0.05f)) : 1.0f;
    const float a = dt <= 0.0f ? 0.0f : 1.0f - expf(-dt / 0.06f);   // settles in about 0.2 s
    k += (want - k) * a; if (fabsf(want - k) < 0.002f * want) k = want;
    // The game's own field of view goes into the log with every aim: if it narrows while aiming, aiming can be found
    // without the buttons ("auto detect").
    static bool said = false; static float fovAtStart = 0, fovMin = 0, fovMax = 0; const float gf = GameVFovDeg();
    if (aim) { if (gf < fovMin) fovMin = gf; if (gf > fovMax) fovMax = gf; }
    if (aim != said) {
        said = aim;
        if (aim) { fovAtStart = fovMin = fovMax = gf; LOGI("hud: aiming (LT %d RT %d) -> panel at %.1f m | game's vertical field of view now %.2f deg", (int)lt, (int)rt, g_config.aimHudDistance, gf); }
        else LOGI("hud: aim released -> panel at %.2f m | game's vertical field of view: %.2f deg when the triggers went down, %.2f - %.2f while held, %.2f now", g_config.hudDistance, fovAtStart, fovMin, fovMax, gf);
    }
    return k;
}

bool HudQuadPose(XrSpace& space, XrPosef& pose) {
    pose.orientation = {0, 0, 0, 1};
    {   // While aiming the panel is centred on eye level whatever the height offset says: the crosshair has to be on
        // the view's centre line. The offset fades out as the panel moves out (k: 1 = normal, aim/normal = aiming).
        const float k = HudAimScale(); const float kMax = g_config.aimHudDistance / (g_config.hudDistance > 0.05f ? g_config.hudDistance : 0.05f);
        float keep = 1.0f; if (fabsf(kMax - 1.0f) > 1e-3f) { keep = 1.0f - (k - 1.0f) / (kMax - 1.0f); if (keep < 0.0f) keep = 0.0f; if (keep > 1.0f) keep = 1.0f; }
        pose.position = {0.0f, g_config.hudOffsetY * keep, -g_config.hudDistance * k}; }
    {   // head aim: the panel (crosshair) sits where the game camera really points, relative to the head
        float d[3];
        if (g_viewSpace && HeadAimHudDir(d)) {
            const float l = sqrtf(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
            if (l > 0.5f) {
                const float dist = -pose.position.z, x = d[0] / l, y = d[1] / l, z = d[2] / l;
                const float yaw = atan2f(-x, -z), pitch = asinf(y < -1 ? -1 : y > 1 ? 1 : y);
                const float cy = cosf(yaw * 0.5f), sy = sinf(yaw * 0.5f), cp = cosf(pitch * 0.5f), sp = sinf(pitch * 0.5f);
                pose.orientation = {cy * sp, sy * cp, -sy * sp, cy * cp};   // yaw about y, then pitch about the turned x
                pose.position = {x * dist, y * dist, z * dist};
                space = g_viewSpace; return true;
            }
        }
    }
    if (g_config.hudAnchor == 1 && g_viewSpace) { space = g_viewSpace; return true; }
    space = g_space;
    float yaw = 0; XrVector3f ref{0, 0, 0};
    if (HeadTrackRecenterRef(yaw, ref)) {
        float c = std::cos(yaw), sn = std::sin(yaw);
        float x = pose.position.x, z = pose.position.z;
        pose.position = {ref.x + c * x + sn * z, ref.y + pose.position.y, ref.z - sn * x + c * z};
        pose.orientation = {0, std::sin(yaw * 0.5f), 0, std::cos(yaw * 0.5f)};
    }
    return true;
}

void DestroyMenuSwapchain() {
    if (g_menu.sc) p_xrDestroySwapchain(g_menu.sc);
    g_menu.sc = XR_NULL_HANDLE; g_menu.images.clear(); g_menu.scw = g_menu.sch = 0; g_menu.hasImage = false;
}

// XR thread: bring the menu swapchain up to date. True when there is an image to show.
bool UpdateMenuImage() {
    if (!g_menu.visible.load()) return false;
    uint32_t gen = g_menu.gen.load();
    if (!gen) return false;
    if (gen != g_menu.xgen) {
        std::lock_guard<std::mutex> lk(g_menuMutex);
        SafeRelease(g_menu.xmutex); SafeRelease(g_menu.xtex);
        if (FAILED(g_xrDevice1->OpenSharedResource1(g_menu.handle, __uuidof(ID3D11Texture2D), (void**)&g_menu.xtex))) return false;
        g_menu.xtex->QueryInterface(__uuidof(IDXGIKeyedMutex), (void**)&g_menu.xmutex);
        g_menu.xgen = gen;
        g_menu.xseq = 0;
        if (g_menu.scw != g_menu.w || g_menu.sch != g_menu.h) {
            DestroyMenuSwapchain();
            DXGI_FORMAT fmt = PickSwapchainFormat(DXGI_FORMAT_R8G8B8A8_UNORM);
            XrSwapchainCreateInfo ci{XR_TYPE_SWAPCHAIN_CREATE_INFO};
            ci.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT | XR_SWAPCHAIN_USAGE_SAMPLED_BIT;   // sampled: the recorder reads it
            ci.format = fmt; ci.sampleCount = 1; ci.width = g_menu.w; ci.height = g_menu.h; ci.faceCount = 1; ci.arraySize = 1; ci.mipCount = 1;
            if (fmt == DXGI_FORMAT_UNKNOWN || XR_FAILED(p_xrCreateSwapchain(g_session, &ci, &g_menu.sc))) { g_menu.sc = XR_NULL_HANDLE; return false; }
            uint32_t n = 0;
            p_xrEnumerateSwapchainImages(g_menu.sc, 0, &n, nullptr);
            g_menu.images.assign(n, {XR_TYPE_SWAPCHAIN_IMAGE_D3D11_KHR});
            p_xrEnumerateSwapchainImages(g_menu.sc, n, &n, (XrSwapchainImageBaseHeader*)g_menu.images.data());
            g_menu.scw = g_menu.w; g_menu.sch = g_menu.h;
            LOGI("XR menu swapchain %ux%u format %d", g_menu.w, g_menu.h, fmt);
        }
    }
    if (!g_menu.sc || !g_menu.xtex) return false;
    uint64_t sq = g_menu.seq.load();
    if (sq != g_menu.xseq) {
        uint32_t idx = 0;
        XrSwapchainImageAcquireInfo ai{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
        XrSwapchainImageWaitInfo wi{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
        wi.timeout = 100000000;
        if (XR_SUCCEEDED(p_xrAcquireSwapchainImage(g_menu.sc, &ai, &idx))) {
            if (XR_SUCCEEDED(p_xrWaitSwapchainImage(g_menu.sc, &wi)) && g_menu.xmutex && g_menu.xmutex->AcquireSync(0, 10) == S_OK) {
                g_xrContext->CopyResource(g_menu.images[idx].texture, g_menu.xtex);
                g_menu.xmutex->ReleaseSync(0);
                g_menu.hasImage = true;
                g_menu.xseq = sq;
            }
            XrSwapchainImageReleaseInfo ri{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
            p_xrReleaseSwapchainImage(g_menu.sc, &ri);
        }
    }
    return g_menu.hasImage;
}

void TearDownSession() {
    DestroySwapchain();
    DestroyHudSwapchain();
    DestroyScreenSwapchain();
    DestroyMenuSwapchain();
    g_menu.xgen = 0;
    if (g_viewSpace) { p_xrDestroySpace(g_viewSpace); g_viewSpace = XR_NULL_HANDLE; }
    if (g_gazeSpace) { p_xrDestroySpace(g_gazeSpace); g_gazeSpace = XR_NULL_HANDLE; }
    if (g_gazeSet) { p_xrDestroyActionSet(g_gazeSet); g_gazeSet = XR_NULL_HANDLE; g_gazeAction = XR_NULL_HANDLE; }
    std::lock_guard<std::mutex> lk(g_sessionMutex);
    g_running = false;
    if (g_space) p_xrDestroySpace(g_space);
    if (g_session) p_xrDestroySession(g_session);
    g_space = XR_NULL_HANDLE;
    g_session = XR_NULL_HANDLE;
}

// Returns false if the session was lost and must be recreated.
bool HandleEvents() {
    XrEventDataBuffer ev{XR_TYPE_EVENT_DATA_BUFFER};
    while (p_xrPollEvent(g_instance, &ev) == XR_SUCCESS) {
        if (ev.type == XR_TYPE_EVENT_DATA_SESSION_STATE_CHANGED) {
            auto* e = reinterpret_cast<XrEventDataSessionStateChanged*>(&ev);
            LOGI("XR session state -> %d", (int)e->state);
            if (e->state == XR_SESSION_STATE_FOCUSED) { HeadTrackRequestRecenter(); LOGI("headset in use -> recentre"); }
            if (e->state == XR_SESSION_STATE_READY) {
                XrSessionBeginInfo bi{XR_TYPE_SESSION_BEGIN_INFO};
                bi.primaryViewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
                XrResult r = p_xrBeginSession(g_session, &bi);
                g_running = XR_SUCCEEDED(r);
                LOGI("xrBeginSession: %s", XrStr(r));
            } else if (e->state == XR_SESSION_STATE_STOPPING) {
                g_running = false;
                p_xrEndSession(g_session);
                LOGI("XR session ended (headset/runtime stopped it)");
            } else if (e->state == XR_SESSION_STATE_EXITING || e->state == XR_SESSION_STATE_LOSS_PENDING) {
                LOGW("XR session lost; will retry");
                return false;
            }
        } else if (ev.type == XR_TYPE_EVENT_DATA_INSTANCE_LOSS_PENDING) {
            LOGE("OpenXR instance loss pending");
            return false;
        }
        ev = {XR_TYPE_EVENT_DATA_BUFFER};
    }
    return true;
}

// =====================================================================================
// Shared textures
// =====================================================================================

// Render thread: (re)create the shared ring to match the back buffer.
bool EnsureSetImpl(SharedSet& g_shared, std::atomic<uint32_t>& g_publishedGeneration, const char* what, UINT w, UINT h, DXGI_FORMAT fmt) {
    if (fmt == DXGI_FORMAT_R8G8B8A8_TYPELESS) fmt = DXGI_FORMAT_R8G8B8A8_UNORM;
    if (fmt == DXGI_FORMAT_B8G8R8A8_TYPELESS) fmt = DXGI_FORMAT_B8G8R8A8_UNORM;
    if (g_shared.width == w && g_shared.height == h && g_shared.format == fmt && g_shared.gameTex[0]) return true;
    // Never reallocate in quick succession: frames alternating between two sizes (stereo / flat) once
    // recreated ~470 MB of shared textures every frame until video memory ran out and the game exited.
    if (g_shared.gameTex[0] && GetTickCount64() - g_shared.lastRealloc < 500) {
        static uint64_t refused = 0;
        if ((++refused & (refused - 1)) == 0) LOGW("shared %s textures: size change to %ux%u refused (too soon after the last one; %llu refusals)", what, w, h, refused);
        return false;
    }
    g_shared.lastRealloc = GetTickCount64();
    // Wait until the XR thread is not reading, then drop the old set.
    for (int i = 0; i < 200 && g_readingSlot.load() >= 0; ++i) Sleep(1);
    std::lock_guard<std::mutex> lk(g_handleMutex);
    if (&g_shared == &::so6vr::g_shared) g_latestSlot = -1;
    for (int i = 0; i < kSlots; ++i) {
        SafeRelease(g_shared.gameMutex[i]);
        SafeRelease(g_shared.gameTex[i]);
        if (g_shared.handle[i]) { CloseHandle(g_shared.handle[i]); g_shared.handle[i] = nullptr; }
    }
    D3D11_TEXTURE2D_DESC td{};
    td.Width = w; td.Height = h; td.MipLevels = 1; td.ArraySize = 1; td.Format = fmt;
    td.SampleDesc.Count = 1; td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
    td.MiscFlags = D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX | D3D11_RESOURCE_MISC_SHARED_NTHANDLE;
    for (int i = 0; i < kSlots; ++i) {
        HRESULT hr = g_gameDevice->CreateTexture2D(&td, nullptr, &g_shared.gameTex[i]);
        if (SUCCEEDED(hr)) TemporalMarkModTexture(g_shared.gameTex[i]);
        if (FAILED(hr)) { LOGE("shared texture creation failed (0x%08lx)", hr); return false; }
        g_shared.gameTex[i]->QueryInterface(__uuidof(IDXGIKeyedMutex), (void**)&g_shared.gameMutex[i]);
        IDXGIResource1* res = nullptr;
        if (SUCCEEDED(g_shared.gameTex[i]->QueryInterface(__uuidof(IDXGIResource1), (void**)&res))) {
            hr = res->CreateSharedHandle(nullptr, DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE, nullptr, &g_shared.handle[i]);
            res->Release();
        }
        if (FAILED(hr) || !g_shared.handle[i] || !g_shared.gameMutex[i]) { LOGE("shared handle creation failed (0x%08lx)", hr); return false; }
    }
    g_shared.width = w; g_shared.height = h; g_shared.format = fmt;
    g_shared.generation++;
    g_publishedGeneration = g_shared.generation;
    LOGI("shared %s textures %ux%u format %d (generation %u)", what, w, h, fmt, g_shared.generation);
    return true;
}
bool EnsureSharedSet(UINT w, UINT h, DXGI_FORMAT fmt) { return EnsureSetImpl(g_shared, g_publishedGeneration, "frame", w, h, fmt); }
bool EnsureHudSet(UINT w, UINT h, DXGI_FORMAT fmt) { return EnsureSetImpl(g_hudShared, g_hudPublishedGeneration, "HUD", w, h, fmt); }

// XR thread: open the current shared set on our device if it changed.
bool SyncImpl(XrShared& g_xs, SharedSet& g_shared, std::atomic<uint32_t>& g_publishedGeneration) {
    uint32_t gen = g_publishedGeneration.load();
    if (gen == 0) return false;
    if (gen == g_xs.generation && g_xs.tex[0]) return true;
    std::lock_guard<std::mutex> lk(g_handleMutex);
    for (int i = 0; i < kSlots; ++i) { SafeRelease(g_xs.mutex[i]); SafeRelease(g_xs.tex[i]); }
    for (int i = 0; i < kSlots; ++i) {
        HRESULT hr = g_xrDevice1->OpenSharedResource1(g_shared.handle[i], __uuidof(ID3D11Texture2D), (void**)&g_xs.tex[i]);
        if (FAILED(hr)) { LOGE("OpenSharedResource1 failed (0x%08lx)", hr); g_xs.generation = 0; return false; }
        g_xs.tex[i]->QueryInterface(__uuidof(IDXGIKeyedMutex), (void**)&g_xs.mutex[i]);
    }
    g_xs.generation = g_shared.generation;
    g_xs.width = g_shared.width; g_xs.height = g_shared.height; g_xs.format = g_shared.format;
    LOGI("XR thread opened shared textures %ux%u (generation %u)", g_xs.width, g_xs.height, g_xs.generation);
    return true;
}
bool SyncXrShared() { return SyncImpl(g_xs, g_shared, g_publishedGeneration); }
bool SyncXrHud() { return SyncImpl(g_xh, g_hudShared, g_hudPublishedGeneration); }

// =====================================================================================
// XR thread
// =====================================================================================
// Diagnostic fake head motion (for testing with SteamVR's stationary null headset): yaw oscillation
// as a function of display time, applied identically wherever head poses are read.
static vrkit::record::Pose ToRec(const XrPosef& p) { return {p.position.x, p.position.y, p.position.z, p.orientation.x, p.orientation.y, p.orientation.z, p.orientation.w}; }
static vrkit::record::Fov ToRec(const XrFovf& f) { vrkit::record::Fov o; o.left = f.angleLeft; o.right = f.angleRight; o.up = f.angleUp; o.down = f.angleDown; return o; }
static XrPosef ToXr(const vrkit::record::Pose& p) { XrPosef o; o.position = {p.px, p.py, p.pz}; o.orientation = {p.qx, p.qy, p.qz, p.qw}; return o; }
static XrPosef MulPose(const XrPosef& a, const XrPosef& b) {   // a o b: b given in a's frame
    const XrQuaternionf q = a.orientation; const XrVector3f v = b.position;
    float tx = 2 * (q.y * v.z - q.z * v.y), ty = 2 * (q.z * v.x - q.x * v.z), tz = 2 * (q.x * v.y - q.y * v.x);
    XrPosef o;
    o.position = {a.position.x + v.x + q.w * tx + (q.y * tz - q.z * ty), a.position.y + v.y + q.w * ty + (q.z * tx - q.x * tz),
                  a.position.z + v.z + q.w * tz + (q.x * ty - q.y * tx)};
    const XrQuaternionf r = b.orientation;
    o.orientation = {q.w * r.x + q.x * r.w + q.y * r.z - q.z * r.y, q.w * r.y - q.x * r.z + q.y * r.w + q.z * r.x,
                     q.w * r.z + q.x * r.y - q.y * r.x + q.z * r.w, q.w * r.w - q.x * r.x - q.y * r.y - q.z * r.z};
    return o;
}

// DebugPoseReplay = <csv of a recording>: the head motion comes from the user's recording (re-anchored on this
// PC's start pose), everywhere head poses are read. One PoseReplay, one clock: render pose and shown pose agree.
static void ApplyPoseReplay(XrTime t, XrView* v, int n) {
    static vrkit::PoseReplay pr; static bool tried = false; static std::mutex m;
    if (g_poseReplayPath.empty() || n != 2) return;
    std::lock_guard<std::mutex> lk(m);
    if (!tried) {
        tried = true;
        if (pr.Load(g_poseReplayPath)) LOGI("pose replay: %zu rows, %.1f s from %ls", pr.Rows(), pr.DurationMs() / 1000.0, g_poseReplayPath.c_str());
        else LOGE("pose replay: could not read %ls", g_poseReplayPath.c_str());
    }
    if (!pr.Loaded()) return;
    vrkit::PoseReplay::Sample s;
    vrkit::record::Pose live = ToRec(v[0].pose);
    live.px = (v[0].pose.position.x + v[1].pose.position.x) * 0.5f; live.py = (v[0].pose.position.y + v[1].pose.position.y) * 0.5f;
    live.pz = (v[0].pose.position.z + v[1].pose.position.z) * 0.5f;
    if (pr.At(t, s, &live)) for (int e = 0; e < 2; ++e) v[e].pose = ToXr(s.eye[e]);
}

void ApplyFakeHead(XrTime t, XrView* v, int n) {
    ApplyPoseReplay(t, v, n);
    if (g_config.debugFakeHeadYawDeg == 0.0f && g_fakePitchDeg == 0.0f && g_fakeMoveM == 0.0f) return;
    double sec = double(t) * 1e-9;
    { static LARGE_INTEGER f0{}, t0{}; LARGE_INTEGER n; if (!f0.QuadPart) { QueryPerformanceFrequency(&f0); QueryPerformanceCounter(&t0); } QueryPerformanceCounter(&n); sec = double(n.QuadPart - t0.QuadPart) / double(f0.QuadPart); }   // wall clock: SteamVR's null driver can stop advancing its display time (test 237)
    {
        float ph = g_config.debugFakeHeadHz < 0.0f ? 1.0f : float(std::sin(sec * 6.283185307 * g_config.debugFakeHeadHz));   // Hz < 0: hold the full deflection
        float hp = g_fakePitchDeg * ph * 0.0087266463f, sx = std::sin(hp), cx2 = std::cos(hp);
        for (int i = 0; i < n; ++i) {
            const XrQuaternionf q = v[i].pose.orientation;   // local pitch: q * rotX
            v[i].pose.orientation = {q.w * sx + q.x * cx2, q.y * cx2 + q.z * sx, q.z * cx2 - q.y * sx, q.w * cx2 - q.x * sx};
            v[i].pose.position.x += g_fakeMoveM * ph;
        }
    }
    float yaw = g_config.debugFakeHeadYawDeg * (g_config.debugFakeHeadHz < 0.0f ? 1.0f : float(std::sin(sec * 6.283185307 * g_config.debugFakeHeadHz)));
    float h = yaw * 0.0087266463f, s = std::sin(h), c = std::cos(h);
    float cx = 0, cz = 0;
    for (int i = 0; i < n; ++i) { cx += v[i].pose.position.x / n; cz += v[i].pose.position.z / n; }
    float cy2 = std::cos(yaw * 0.017453293f), sy2 = std::sin(yaw * 0.017453293f);
    for (int i = 0; i < n; ++i) {
        const XrQuaternionf q = v[i].pose.orientation;
        v[i].pose.orientation = {c * q.x + s * q.z, c * q.y + s * q.w, c * q.z - s * q.x, c * q.w - s * q.y};
        float dx = v[i].pose.position.x - cx, dz = v[i].pose.position.z - cz;
        v[i].pose.position.x = cx + cy2 * dx + sy2 * dz;
        v[i].pose.position.z = cz - sy2 * dx + cy2 * dz;
    }
}

// Head pose (centre between the eyes, left-eye orientation, as used for rendering) at time t.
bool LocateHead(XrTime t, XrPosef& out) {
    XrViewLocateInfo li{XR_TYPE_VIEW_LOCATE_INFO};
    li.viewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
    li.displayTime = t;
    li.space = g_space;
    XrViewState vs{XR_TYPE_VIEW_STATE};
    XrView v[2] = {{XR_TYPE_VIEW}, {XR_TYPE_VIEW}};
    uint32_t n = 0;
    if (XR_FAILED(p_xrLocateViews(g_session, &li, &vs, 2, &n, v)) || n != 2) return false;
    if (!(vs.viewStateFlags & XR_VIEW_STATE_ORIENTATION_VALID_BIT)) return false;
    ApplyFakeHead(t, v, 2);
    out.orientation = v[0].pose.orientation;
    out.position = {(v[0].pose.position.x + v[1].pose.position.x) * 0.5f, (v[0].pose.position.y + v[1].pose.position.y) * 0.5f,
                    (v[0].pose.position.z + v[1].pose.position.z) * 0.5f};
    return true;
}

// Rotates a pose's orientation by `deg` around the space's +Y axis (diagnostic).
void YawPose(XrPosef& p, float deg) {
    if (deg == 0.0f) return;
    float h = deg * 0.0087266463f; // half angle in radians
    float s = std::sin(h), c = std::cos(h);
    const XrQuaternionf q = p.orientation;
    p.orientation = {c * q.x + s * q.z, c * q.y + s * q.w, c * q.z - s * q.x, c * q.w - s * q.y};
}

std::atomic<uint64_t> s_reprojected{0};

void SubmitOneFrame() {
    StallCheck();   // stall.cpp: the game stopped presenting? -> call stacks into the log
    if (g_xrNewOnly && g_newFrameEvt) {   // VDFPS: wait for the game's next picture (at most 100 ms: menus, pauses, loads)
        static uint64_t seen = 0, waited = 0, timeouts = 0; static ULONGLONG said = 0;
        if (g_latestSeq.load() == seen) { waited++; if (WaitForSingleObject(g_newFrameEvt, 100) != WAIT_OBJECT_0) timeouts++; }
        seen = g_latestSeq.load();
        const ULONGLONG now = GetTickCount64();
        if (now - said >= 5000) { said = now; LOGI("xr thread: new game frames only (XrNewFramesOnly 1): waited for the game %llu times, %llu waits ran out (100 ms)", (unsigned long long)waited, (unsigned long long)timeouts); waited = timeouts = 0; }
    }
    XrFrameWaitInfo wi{XR_TYPE_FRAME_WAIT_INFO};
    XrFrameState fs{XR_TYPE_FRAME_STATE};
    if (XR_FAILED(p_xrWaitFrame(g_session, &wi, &fs))) { Sleep(5); return; }
    g_lastDisplayTime.store(fs.predictedDisplayTime);
    UpdateGaze(fs.predictedDisplayTime);
    if (fs.predictedDisplayPeriod > 0) {
        XrDuration prev = g_displayPeriod.exchange(fs.predictedDisplayPeriod);
        { XrDuration m = g_minPeriod.load(); if (!m || fs.predictedDisplayPeriod < m) g_minPeriod.store(fs.predictedDisplayPeriod); }   // the headset's own rate (the runtime reports half of it while it throttles)
        static bool logged = false;
        if (!logged || std::llabs(prev - fs.predictedDisplayPeriod) > 200000) {
            LOGI("headset refresh: %.1f Hz (display period %.3f ms)", 1e9 / double(fs.predictedDisplayPeriod),
                 fs.predictedDisplayPeriod / 1e6);
            logged = true;
        }
    }
    XrFrameBeginInfo bi{XR_TYPE_FRAME_BEGIN_INFO};
    if (XR_FAILED(p_xrBeginFrame(g_session, &bi))) return;
    s_xrFrames++;

    XrCompositionLayerQuad quad{XR_TYPE_COMPOSITION_LAYER_QUAD};
    XrCompositionLayerProjection proj{XR_TYPE_COMPOSITION_LAYER_PROJECTION};
    XrCompositionLayerProjectionView pv[2] = {{XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW}, {XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW}};
    const XrCompositionLayerBaseHeader* layers[5] = {};
    XrCompositionLayerQuad winQuad[2] = {{XR_TYPE_COMPOSITION_LAYER_QUAD}, {XR_TYPE_COMPOSITION_LAYER_QUAD}};
    XrCompositionLayerQuad menuQuad{XR_TYPE_COMPOSITION_LAYER_QUAD};
    XrCompositionLayerQuad hudQuad{XR_TYPE_COMPOSITION_LAYER_QUAD};
    uint32_t layerCount = 0;

    static uint64_t lastSeq = 0;
    int slot = g_latestSlot.load();
    if (fs.shouldRender && slot >= 0 && SyncXrShared()) {
        g_readingSlot = slot;
        if (g_latestSlot.load() != slot) slot = g_readingSlot = g_latestSlot.load(); // render thread moved on
        SlotMeta meta;
        { std::lock_guard<std::mutex> lk(g_metaMutex); meta = g_meta[slot]; }
        if (slot >= 0 && (!g_swapchain || g_scWidth != g_xs.width || g_scHeight != g_xs.height || g_scFormat != g_xs.format))
            CreateSwapchain(g_xs.width, g_xs.height, g_xs.format);
        if (slot >= 0 && g_swapchain) {
            uint32_t idx = 0;
            XrSwapchainImageAcquireInfo ai{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
            XrSwapchainImageWaitInfo swi{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
            swi.timeout = 100000000;
            if (XR_SUCCEEDED(p_xrAcquireSwapchainImage(g_swapchain, &ai, &idx)) &&
                XR_SUCCEEDED(p_xrWaitSwapchainImage(g_swapchain, &swi))) {
                bool copied = false;
                // Mod reprojection: warp the frame to the head orientation at this refresh's display
                // time and submit it with that pose, so the runtime has nothing left to correct.
                XrPosef curPose{};
                bool useMod = meta.mono && !meta.stereo && g_config.reprojection == 1 && g_reproj.Ready() &&
                              LocateHead(fs.predictedDisplayTime, curPose);
                if (g_xs.mutex[slot] && g_xs.mutex[slot]->AcquireSync(0, 20) == S_OK) {
                    bool srgbDst = g_scSwapFormat == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB || g_scSwapFormat == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
                    if (useMod && g_reproj.Draw(g_xrContext, g_xs.tex[slot], g_images[idx].texture, g_scSwapFormat,
                                                g_scWidth, g_scHeight, meta.hf.fov, meta.hf.pose.orientation,
                                                meta.hf.fov, curPose.orientation, srgbDst)) {
                        s_reprojected++;
                    } else {
                        useMod = false;
                        g_xrContext->CopyResource(g_images[idx].texture, g_xs.tex[slot]);
                    }
                    g_xs.mutex[slot]->ReleaseSync(0);
                    copied = true;
                }
                if (copied && vrkit::record::Wanted()) {
                    // Headset recorder: this refresh's final image with the poses it is submitted with.
                    vrkit::record::FrameInfo fi;
                    fi.displayTimeNs = fs.predictedDisplayTime;
                    fi.gameFrame = meta.seq; fi.newGameFrame = meta.seq != lastSeq; fi.reprojected = useMod;
                    XrPosef nowHead{};
                    bool haveNow = useMod ? (nowHead = curPose, true) : LocateHead(fs.predictedDisplayTime, nowHead);
                    fi.rendered = ToRec(meta.hf.pose);
                    fi.head = haveNow ? ToRec(nowHead) : fi.rendered;
                    const int w = (int)g_scWidth, h = (int)g_scHeight, ew = w / 2;
                    vrkit::record::EyeD3D11 L, R;
                    L.tex = R.tex = g_images[idx].texture;
                    if (meta.stereo) {
                        L.rect = {0, 0, ew, h}; R.rect = {ew, 0, ew, h};
                        for (int e = 0; e < 2; ++e) { fi.eye[e] = ToRec(meta.hf.eyePose[e]); fi.fov[e] = ToRec(meta.hf.eyeFov[e]); }
                        fi.tag = "stereo";
                    } else {
                        L.rect = R.rect = {0, 0, w, h};
                        for (int e = 0; e < 2; ++e) { fi.eye[e] = ToRec(useMod ? curPose : meta.hf.pose); fi.fov[e] = ToRec(meta.hf.fov); }
                        fi.tag = meta.mono ? (useMod ? "mono-reprojected" : "mono") : "flat";
                    }
                    // HUD panel as the compositor would show it (RecordHud = 1): the shared HUD image of this slot.
                    vrkit::record::OverlayD3D11 ov; int nov = 0; bool hudLocked = false;
                    XrSpace hs = XR_NULL_HANDLE; XrPosef hp{};
                    if (vrkit::record::Config().hud && meta.hud && (meta.mono || meta.stereo) && g_hudVisible.load() && SyncXrHud() &&
                        g_xh.tex[slot] && g_xh.width && HudQuadPose(hs, hp)) {
                        if (hs == g_viewSpace) hp = MulPose(haveNow ? nowHead : meta.hf.pose, hp);
                        const float qw = g_config.hudWidth * HudAimScale(), qh = qw * float(g_xh.height) / float(g_xh.width);
                        for (int e = 0; e < 2; ++e)
                            ov.where.eye[e] = vrkit::record::QuadToEyeRect(ToRec(hp), qw, qh, fi.eye[e], fi.fov[e], ov.where.r[e]);
                        if ((ov.where.eye[0] || ov.where.eye[1]) && g_xh.mutex[slot] && g_xh.mutex[slot]->AcquireSync(0, 5) == S_OK) {
                            hudLocked = true; ov.tex = g_xh.tex[slot]; nov = 1;
                        }
                    }
                    LARGE_INTEGER q0, q1, qf; QueryPerformanceCounter(&q0);
                    vrkit::record::SubmitEyesD3D11(g_xrContext, L, R, fi, nov ? &ov : nullptr, nov);
                    if (hudLocked) g_xh.mutex[slot]->ReleaseSync(0);
                    QueryPerformanceCounter(&q1); QueryPerformanceFrequency(&qf);
                    static double sum = 0, mx = 0; static int cnt = 0;
                    double ms = double(q1.QuadPart - q0.QuadPart) * 1000.0 / double(qf.QuadPart);
                    sum += ms; if (ms > mx) mx = ms;
                    if (++cnt >= 900) {
                        auto st = vrkit::record::GetStatus();
                        LOGI("record: submit %.2f ms avg, %.2f max over %d headset frames | %dx%d %s | encoded %llu, skipped %llu | %s", sum / cnt, mx, cnt,
                             st.width, st.height, st.codec.c_str(), (unsigned long long)st.framesEncoded, (unsigned long long)st.framesSkipped, vrkit::record::StatusText().c_str());
                        sum = mx = 0; cnt = 0;
                    }
                }
                XrSwapchainImageReleaseInfo ri{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
                p_xrReleaseSwapchainImage(g_swapchain, &ri);
                if (copied) {
                    if (meta.seq != lastSeq) { s_newFrames++; lastSeq = meta.seq; }
                    const XrRect2Di rect{{0, 0}, {(int32_t)g_scWidth, (int32_t)g_scHeight}};
                    bool winEyes = false;
                    if (meta.stereo && meta.hf.window && g_winInEyes) {
                        winEyes = DrawWindowLayer(slot, fs.predictedDisplayTime, meta.hf, proj, pv);
                        if (winEyes) { layers[0] = reinterpret_cast<const XrCompositionLayerBaseHeader*>(&proj); s_xrProj++; s_stereoFrames++; }
                        else if (s_winEyeFail++ % 900 == 0) LOGW("window: drawing the 3D screen into the eyes failed (%llu) - per-eye quads this frame", (unsigned long long)s_winEyeFail);
                    }
                    if (winEyes) {
                    } else if (meta.stereo && meta.hf.window) {
                        // big 3D screen: each eye's picture, cropped to the screen's edges, on one quad per eye at the screen
                        // (the compositor draws it from each real eye: exact window parallax, nothing head-locked)
                        const int32_t ew = (int32_t)g_scWidth / 2, eh = (int32_t)g_scHeight;
                        for (int e = 0; e < 2; ++e) {
                            const XrFovf& f = meta.hf.eyeFov[e];
                            const float fl = tanf(f.angleLeft), fr = tanf(f.angleRight), fu = tanf(f.angleUp), fd = tanf(f.angleDown);
                            const float* t = meta.hf.winTan[e];
                            auto cl = [](float v) { return v < 0 ? 0.f : (v > 1 ? 1.f : v); };
                            const float u0 = cl((t[0] - fl) / (fr - fl)), u1 = cl((t[1] - fl) / (fr - fl));
                            const float v0 = cl((fu - t[2]) / (fu - fd)), v1 = cl((fu - t[3]) / (fu - fd));
                            int32_t x0 = (int32_t)lroundf(u0 * ew), x1 = (int32_t)lroundf(u1 * ew), y0 = (int32_t)lroundf(v0 * eh), y1 = (int32_t)lroundf(v1 * eh);
                            if (x1 <= x0) x1 = x0 + 1; if (y1 <= y0) y1 = y0 + 1;
                            winQuad[e].space = g_space;
                            winQuad[e].eyeVisibility = e ? XR_EYE_VISIBILITY_RIGHT : XR_EYE_VISIBILITY_LEFT;
                            winQuad[e].subImage.swapchain = g_swapchain;
                            winQuad[e].subImage.imageRect = {{e * ew + x0, y0}, {x1 - x0, y1 - y0}};
                            winQuad[e].pose = meta.hf.winPose;
                            winQuad[e].size = {meta.hf.winSize[0], meta.hf.winSize[1]};
                            layers[e] = reinterpret_cast<const XrCompositionLayerBaseHeader*>(&winQuad[e]);
                        }
                        static uint64_t s_winLog = 0; if (++s_winLog == 1 || s_winLog % 5400 == 0)
                            LOGI("window: 3D screen frame %llu - left crop %d,%d %dx%d of %dx%d", (unsigned long long)s_winLog, winQuad[0].subImage.imageRect.offset.x, winQuad[0].subImage.imageRect.offset.y,
                                 winQuad[0].subImage.imageRect.extent.width, winQuad[0].subImage.imageRect.extent.height, ew, eh);
                        s_stereoFrames++;
                    } else if (meta.stereo) {
                        const int32_t ew = (int32_t)g_scWidth / 2;
                        for (int e = 0; e < 2; ++e) {
                            pv[e].pose = meta.hf.eyePose[e];
                            pv[e].fov = meta.hf.eyeFov[e];
                            pv[e].subImage.swapchain = g_swapchain;
                            pv[e].subImage.imageRect = {{e * ew, 0}, {ew, (int32_t)g_scHeight}};
                        }
                        proj.space = g_space;
                        proj.viewCount = 2;
                        proj.views = pv;
                        layers[0] = reinterpret_cast<const XrCompositionLayerBaseHeader*>(&proj);
                        s_xrProj++;
                        s_stereoFrames++;
                    } else if (meta.mono) {
                        XrPosef layerPose = useMod ? curPose : meta.hf.pose;
                        YawPose(layerPose, g_config.debugLayerYawDeg);
                        for (int e = 0; e < 2; ++e) {
                            pv[e].pose = layerPose;
                            pv[e].fov = meta.hf.fov;
                            pv[e].subImage.swapchain = g_swapchain;
                            pv[e].subImage.imageRect = rect;
                        }
                        proj.space = g_space;
                        proj.viewCount = 2;
                        proj.views = pv;
                        layers[0] = reinterpret_cast<const XrCompositionLayerBaseHeader*>(&proj);
                        s_xrProj++;
                    } else if (g_screenInEyes && DrawScreenLayer(slot, fs.predictedDisplayTime, proj, pv, meta.v0, meta.v1)) {   // SCREENROOM
                        layers[0] = reinterpret_cast<const XrCompositionLayerBaseHeader*>(&proj);
                        s_xrProj++; s_scrFrames++;
                    } else {
                        if (g_screenInEyes) s_scrFail++;
                        quad.space = g_space;
                        quad.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
                        quad.subImage.swapchain = g_swapchain;
                        // 0.10.52: the quad shows only rows v0..v1 (LOADSCREEN's 16:9 band of a square loading picture); 0..1 = whole, as 0.10.51
                        const int32_t qy0 = (int32_t)lroundf(meta.v0 * (float)g_scHeight), qy1 = (int32_t)lroundf(meta.v1 * (float)g_scHeight);
                        const bool band = qy0 > 0 && qy1 > qy0 + 16 && qy1 <= (int32_t)g_scHeight;
                        quad.subImage.imageRect = band ? XrRect2Di{{0, qy0}, {(int32_t)g_scWidth, qy1 - qy0}} : rect;
                        quad.pose.orientation = {0, 0, 0, 1};
                        quad.pose.position = {0.0f, g_config.screenHeight, -g_config.screenDistance};
                        quad.size = {g_config.screenWidth, g_config.screenWidth * float(band ? qy1 - qy0 : (int32_t)g_scHeight) / float(g_scWidth)};
                        layers[0] = reinterpret_cast<const XrCompositionLayerBaseHeader*>(&quad);
                        s_xrQuad++;
                    }
                    layerCount = (meta.stereo && meta.hf.window && !winEyes) ? 2 : 1;
                    // HUD panel over the 3D view (head-tracked frames only).
                    if (meta.hud && (meta.mono || meta.stereo) && g_hudVisible.load()) {
                        static uint64_t lastHudSeq = 0;
                        if (meta.seq != lastHudSeq) { if (UpdateHudImage(slot)) lastHudSeq = meta.seq; }
                        if (g_hudScHasImage && HudQuadPose(hudQuad.space, hudQuad.pose)) {
                            hudQuad.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
                            hudQuad.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
                            hudQuad.subImage.swapchain = g_hudSwapchain;
                            hudQuad.subImage.imageRect = {{0, 0}, {(int32_t)g_hudScW, (int32_t)g_hudScH}};
                            { const float hw = g_config.hudWidth * HudAimScale(); hudQuad.size = {hw, hw * float(g_hudScH) / float(g_hudScW)}; }
                            if (meta.hf.window) {   // big 3D screen: the HUD lies on the screen, 2 cm in front of it, the screen's width
                                const XrQuaternionf& q = meta.hf.winPose.orientation;   // pure yaw: back axis = (2(xz+wy), 0, 1-2(x^2+y^2))
                                const float bx = 2 * (q.x * q.z + q.w * q.y), bz = 1 - 2 * (q.x * q.x + q.y * q.y);
                                hudQuad.space = g_space; hudQuad.pose = meta.hf.winPose;
                                hudQuad.pose.position.x += bx * 0.02f; hudQuad.pose.position.z += bz * 0.02f;
                                const float hw = meta.hf.winSize[0]; hudQuad.size = {hw, hw * float(g_hudScH) / float(g_hudScW)};
                            }
                            layers[layerCount++] = reinterpret_cast<const XrCompositionLayerBaseHeader*>(&hudQuad);
                            s_hudLayers++;
                        }
                    }
                }
            }
        }
        g_readingSlot = -1;
    }
    if (layerCount == 0) s_xrEmpty++;
    // Settings menu, on top of everything. World anchor (default): placed in front of where you were
    // looking when it opened and then fixed in space, so you can turn your head to read the edges.
    // Head anchor: follows the headset.
    {
        static vrkit::menu::QuadPlacer placer;
        bool shown = fs.shouldRender && UpdateMenuImage();
        XrPosef head{};
        bool headOk = shown && LocateHead(fs.predictedDisplayTime, head);
        placer.Update(shown, headOk, head);
        if (shown) {
            menuQuad.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
            menuQuad.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
            menuQuad.subImage.swapchain = g_menu.sc;
            menuQuad.subImage.imageRect = {{0, 0}, {(int32_t)g_menu.scw, (int32_t)g_menu.sch}};
            placer.Apply(g_config.menu, g_space, g_viewSpace, g_menu.scw, g_menu.sch, menuQuad);
            layers[layerCount++] = reinterpret_cast<const XrCompositionLayerBaseHeader*>(&menuQuad);
        }
    }

    XrFrameEndInfo ei{XR_TYPE_FRAME_END_INFO};
    ei.displayTime = fs.predictedDisplayTime;
    ei.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
    ei.layerCount = layerCount;
    ei.layers = layers;
    XrResult r = p_xrEndFrame(g_session, &ei);
    if (XR_FAILED(r)) {
        static int failures = 0;
        if (failures++ < 5) LOGE("xrEndFrame failed: %s", XrStr(r));
    }
}

DWORD WINAPI XrThreadMain(LPVOID) {
    struct Alive { Alive() { g_xrAlive = true; } ~Alive() { g_xrAlive = false; g_xrStopped = true; } } alive;   // 0.10.54: the exit wait knows whether to wait
    SetThreadDescription(GetCurrentThread(), L"so6vr XR");
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
    if (!LoadLoader() || !CreateInstance()) { LOGE("VR output disabled for this run"); return 0; }
    {   // headset recorder (vrkit): files and trigger files in the mod folder, never the game folder
        vrkit::record::Settings rs = g_recordSettings;
        rs.modName = "Where Winds Meet VR"; rs.modVersion = g_modVersion;
        rs.configPath = ModDir() + L"\\config.txt";
        if (rs.folder.empty()) rs.folder = ModDir() + L"\\recordings";
        rs.triggerFolder = ModDir();
        rs.codec = "h264"; rs.bitrateMbps = 40; rs.eyeHeight = 1600;   // fixed: a reproduction for the developer, not a video product (old config lines are ignored)
        rs.log = [](const char* m) { LOGI("record: %s", m); };
        rs.onCapture = &CaptureHook;                       // menu_options.cpp: logging up / extra files / panel reopens
        if (!vrkit::record::Init(rs)) LOGW("record: recorder not available");
    }
    bool loggedWaiting = false;
    for (;;) {
        if (g_gpuExiting.load()) {   // 0.10.54: process exit - end the session so the compositor lets go of the shared textures
            if (g_session) TearDownSession();
            LOGI("XR: session ended for the game's exit");
            return 0;
        }
        // Find a headset.
        if (g_system == XR_NULL_SYSTEM_ID) {
            int r = TryGetSystem();
            if (r < 0) { LOGE("VR output disabled for this run"); return 0; }
            if (r == 0) {
                if (!loggedWaiting) { LOGI("no headset available yet; retrying every 2 s"); loggedWaiting = true; }
                Sleep(2000);
                continue;
            }
        }
        if (!g_session && !CreateSession()) { LOGE("VR session creation failed; retrying in 5 s"); Sleep(5000); continue; }
        // Frame loop.
        if (!HandleEvents()) { TearDownSession(); g_system = XR_NULL_SYSTEM_ID; Sleep(2000); continue; }
        if (!g_running) { Sleep(10); continue; }
        SubmitOneFrame();
    }
}

// =====================================================================================
// Render thread helpers
// =====================================================================================

// View matrix of the ViewInfo snapshot the renderer is drawing (read slot), or null.
const float* RenderedView() { return nullptr; }   // WWM: frames are matched through the per-view block (wwm_head.cpp)

// F11 / "Write pictures" / the debug capture in DX12 mode: both eye pictures and the UI picture as numbered files
// (half size) in the mod folder or the capture folder. (Until 0.10.18 only the D3D11 path answered the key.)
static void D12KeyDump(ID3D11Texture2D* l, ID3D11Texture2D* r, ID3D11Texture2D* hud, ID3D11Texture2D* monitor = nullptr) {
    if (!g_dumpKey.exchange(false)) return;
    D12HudTraceArm();   // the next frame's UI draws go into the log (dx12_bridge.cpp)
    static int n = 0; ++n; wchar_t b[64];
    std::wstring dir = g_dumpDir.empty() ? ModDir() + L"\\" : g_dumpDir;
    auto name = [&](const wchar_t* what) { swprintf(b, 64, L"dump%02d_%ls.bmp", n, what); return dir + b; };
    if (l) DumpEyeBmp(g_gameContext, l, name(L"eye_left").c_str(), false);
    if (r) DumpEyeBmp(g_gameContext, r, name(L"eye_right").c_str(), false);
    if (hud) { DumpEyeBmp(g_gameContext, hud, name(L"hud_color").c_str(), false); DumpEyeBmp(g_gameContext, hud, name(L"hud_alpha").c_str(), true); }
    if (monitor && monitor != l) DumpEyeBmp(g_gameContext, monitor, name(L"monitor").c_str(), false);   // the back buffer as the game finished it (with its UI)
    LOGI("F11: dump %d written (%s%s%s, half size; mode %d, the next frame's UI draws follow as 'ui trace' lines) in %ls", n, l ? "eye_left/right" : "no eye pictures", hud ? ", hud_color/alpha" : "", (monitor && monitor != l) ? ", monitor" : "", (int)g_config.activeMode, dir.c_str());
}

const float* ViewForThisFrame() {
    static float v[16];
    if (HeadTrackTakeRenderView(v)) return v;   // exact: captured when the renderer advanced
    return RenderedView();
}

bool StartXr(IDXGISwapChain* sc, ID3D11Device* bridgeDev) {
    if (bridgeDev) { g_gameDevice = bridgeDev; g_gameDevice->AddRef(); LOGI("XR: using the mod's own D3D11 device as the frame source (DX12 mode)"); }
    else if (!sc || FAILED(sc->GetDevice(__uuidof(ID3D11Device), (void**)&g_gameDevice)) || !g_gameDevice) {
        LOGE("could not get the game's D3D11 device from the swapchain");
        return false;
    }
    g_gameDevice->GetImmediateContext(&g_gameContext);
    IDXGIDevice* dxgiDev = nullptr;
    if (SUCCEEDED(g_gameDevice->QueryInterface(__uuidof(IDXGIDevice), (void**)&dxgiDev))) {
        IDXGIAdapter* ad = nullptr;
        if (SUCCEEDED(dxgiDev->GetAdapter(&ad))) { DXGI_ADAPTER_DESC d{}; ad->GetDesc(&d); g_gameLuid = d.AdapterLuid; ad->Release(); }
        dxgiDev->Release();
    }
    if (g_config.d3dMultithreadProtect) {
        ID3D11Multithread* mt = nullptr;
        if (SUCCEEDED(g_gameContext->QueryInterface(__uuidof(ID3D11Multithread), (void**)&mt)) && mt) {
            mt->SetMultithreadProtected(TRUE);
            mt->Release();
            LOGI("D3D11 multithread protection enabled on the game device");
        }
    }
    HANDLE t = CreateThread(nullptr, 0, XrThreadMain, nullptr, 0, nullptr);
    if (!t) { LOGE("could not start the XR thread"); return false; }
    CloseHandle(t);
    LOGI("XR thread started");
    return true;
}

} // namespace

void XrOnResize() { /* the shared ring follows the back buffer size automatically */ }

// Render thread: copy this frame's HUD into the slot's HUD texture.
bool PublishHud(int slot, ID3D11Texture2D* hud) {
    if (!hud) return false;
    D3D11_TEXTURE2D_DESC d{}; hud->GetDesc(&d);
    if (!EnsureHudSet(d.Width, d.Height, d.Format)) return false;
    if (g_hudShared.gameMutex[slot]->AcquireSync(0, 20) != S_OK) return false;
    g_gameContext->CopyResource(g_hudShared.gameTex[slot], hud);
    g_hudShared.gameMutex[slot]->ReleaseSync(0);
    return true;
}

void XrOnPresent(IDXGISwapChain* sc) {
    if (!g_config.vrOutput || g_initFailed) return;
    // DX12 mode: this frame comes from the bridge (a texture of the mod's own D3D11 device), not from the swapchain.
    ID3D11Texture2D* d12Frame = nullptr; ID3D11Device* d12Dev = nullptr;
    static double s_tLeft = 0, s_tRight = 0, s_tHud = 0, s_tPub = 0; static int s_tN = 0; static DWORD s_tSaid = 0;
    auto Ms = [](const LARGE_INTEGER& a) { LARGE_INTEGER b, f; QueryPerformanceCounter(&b); QueryPerformanceFrequency(&f); return double(b.QuadPart - a.QuadPart) * 1000.0 / double(f.QuadPart); };
    if (D12Active()) {
        LARGE_INTEGER t0; QueryPerformanceCounter(&t0);
        ID3D11DeviceContext* c = nullptr; if (!D12BridgeFrame(sc, &d12Dev, &c, &d12Frame)) return;
        s_tLeft += Ms(t0); s_tN++;
        if (GetTickCount() - s_tSaid >= 5000) { s_tSaid = GetTickCount(); int n = s_tN ? s_tN : 1;
            LOGI("d12 present: per frame %.2f ms left-eye copy, %.2f ms right-eye pass, %.2f ms UI take, %.2f ms publish (%d frames)", s_tLeft / n, s_tRight / n, s_tHud / n, s_tPub / n, s_tN);
            s_tLeft = s_tRight = s_tHud = s_tPub = 0; s_tN = 0; }
    }
    if (!g_threadStarted.exchange(true)) {
        if (!StartXr(sc, d12Dev)) { g_initFailed = true; return; }
    }

    VrsEndOfFrame(g_gameContext);
    MenuOnPresent(g_gameDevice, g_gameContext);
    HeadTrackNotePresent();
    // Identify this frame's head pose (also keeps the frame history moving when not in VR).
    HeadFrame hf;
    bool mono = HeadTrackedMode() && HeadTrackTakeFrame(ViewForThisFrame(), hf);
    // DX12 stereo = alternate-eye: this frame is one eye (the head record says which). It goes into that eye's
    // texture on the bridge device; the other eye keeps its picture and its own pose.
    if (d12Frame && mono && hf.afrEye1 && g_config.activeMode == Config::Native && g_running.load()) {
        static ID3D11Texture2D* eye[2] = {}; static HeadFrame lastEye[2]; static bool have[2] = { false, false }; static uint64_t lastTick = 0;
        D3D11_TEXTURE2D_DESC fd{}; d12Frame->GetDesc(&fd);
        D3D11_TEXTURE2D_DESC ed{}; if (eye[0]) eye[0]->GetDesc(&ed);
        if (!eye[0] || ed.Width != fd.Width || ed.Height != fd.Height || ed.Format != fd.Format) {
            for (auto& e : eye) SafeRelease(e);
            D3D11_TEXTURE2D_DESC td = fd; td.Usage = D3D11_USAGE_DEFAULT; td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE; td.MiscFlags = 0; td.CPUAccessFlags = 0; td.MipLevels = 1; td.ArraySize = 1;
            if (FAILED(g_gameDevice->CreateTexture2D(&td, nullptr, &eye[0])) || FAILED(g_gameDevice->CreateTexture2D(&td, nullptr, &eye[1]))) { for (auto& e : eye) SafeRelease(e); return; }
            have[0] = have[1] = false;
            LOGI("d12 stereo: alternate-eye textures %ux%u format %d", fd.Width, fd.Height, (int)fd.Format);
        }
        const int E = hf.afrEye1 - 1; const uint64_t now = GetTickCount64();
        if (now - lastTick > 500) { have[0] = have[1] = false; FastAerReset(); }
        lastTick = now;
        g_gameContext->CopyResource(eye[E], d12Frame); lastEye[E] = hf; have[E] = true;
        if (!have[1 - E]) { g_gameContext->CopyResource(eye[1 - E], d12Frame); lastEye[1 - E] = hf; lastEye[1 - E].eyePose[1 - E] = hf.eyePose[E]; lastEye[1 - E].eyeFov[1 - E] = hf.eyeFov[E]; have[1 - E] = true; }
        HeadFrame pub = hf; pub.eyePose[1 - E] = lastEye[1 - E].eyePose[1 - E]; pub.eyeFov[1 - E] = lastEye[1 - E].eyeFov[1 - E];
        s_d12Afr[E]++; g_xrAfrTick.store(now, std::memory_order_relaxed);
        ID3D11Texture2D* afrHud = nullptr; D12HudTakeAfr(&afrHud);   // the UI of this frame on its own layer (dx12_bridge.cpp)
        { static uint64_t n = 0; if ((++n % 20) == 9) { std::wstring p = ModDir() + L"\\dump.now"; if (GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES) { DeleteFileW(p.c_str());
            g_aerDumpNow = true;
            if (afrHud) { DumpEyeBmp(g_gameContext, afrHud, (ModDir() + L"\\eye_hud.bmp").c_str(), false); DumpEyeBmp(g_gameContext, afrHud, (ModDir() + L"\\eye_hud_alpha.bmp").c_str(), true); } } } }
        {   // frame spacing per drawn eye (are the two eyes' frames equally long?)
            static LARGE_INTEGER last{}; static double sum[2] = {}, mx[2] = {}; static int n[2] = {}; static ULONGLONG rep = 0;
            LARGE_INTEGER t, f; QueryPerformanceCounter(&t); QueryPerformanceFrequency(&f);
            if (last.QuadPart) { const double ms = double(t.QuadPart - last.QuadPart) * 1000.0 / double(f.QuadPart); if (ms < 1000) { sum[E] += ms; n[E]++; if (ms > mx[E]) mx[E] = ms; } }
            last = t;
            if (now - rep > 5000) { rep = now;
                if (n[0] + n[1]) LOGI("d12 stereo: alternate-eye frame spacing - a left-eye frame comes %.1f ms after the frame before (max %.1f, %d frames), a right-eye frame %.1f ms (max %.1f, %d frames)",
                                      n[0] ? sum[0] / n[0] : 0.0, mx[0], n[0], n[1] ? sum[1] / n[1] : 0.0, mx[1], n[1]);
                sum[0] = sum[1] = mx[0] = mx[1] = 0; n[0] = n[1] = 0; }
        }
        // Fast AER: the eye that was not drawn is rebuilt from this frame's picture and depth (fast_aer.cpp); both eyes
        // then show this frame's moment and go out with this frame's poses. Without it (no depth, no view): plain AFR.
        ID3D11Texture2D* pubEye[2] = { eye[0], eye[1] };
        if (g_afr == 2) {
            ID3D11Texture2D* rebuilt = nullptr;
            if (FastAerReconstruct(g_gameDevice, g_gameContext, eye[E], eye[1 - E], E, hf, &rebuilt) && rebuilt) { pubEye[1 - E] = rebuilt; pub = hf; }
        }
        if (g_aerDumpNow) { g_aerDumpNow = false; static int seq = 0;   // two frames in a row (one of each eye drawn): dump.now, then a second pair *_2
            DumpEyeBmp(g_gameContext, pubEye[0], (ModDir() + (seq ? L"\\eye_left_2.bmp" : L"\\eye_left.bmp")).c_str(), false); DumpEyeBmp(g_gameContext, pubEye[1], (ModDir() + (seq ? L"\\eye_right_2.bmp" : L"\\eye_right.bmp")).c_str(), false);
            LOGI("d12 stereo: dump.now -> eye pictures%s (eye %d drawn, the other %s)", seq ? " _2" : "", E, pubEye[1 - E] != eye[1 - E] ? "rebuilt" : "its last frame");
            if (g_afr == 2 && !seq) { seq = 1; g_aerDumpNow = true; } else seq = 0; }
        if (LoadingFlatNow(g_gameContext, afrHud)) { g_forceFlatFrame = true; goto flatScreen; }   // LOADSCREEN
        D12KeyDump(pubEye[0], pubEye[1], afrHud);
        XrPublishStereo(pubEye[0], pubEye[1], pub, afrHud);
        g_stereoPublished = false;   // (the flag is for the D3D11 order of calls)
        return;
    }
    // DX12 two-pass stereo: the frame from the bridge is the left eye; the right eye is the frame's lists executed
    // again with patched constants (dx12_bridge.cpp D12StereoRight).
    if (d12Frame && mono && !hf.afrEye1 && g_config.activeMode == Config::Native && g_running.load()) {
        ID3D11Texture2D* rightEye = nullptr;
        LARGE_INTEGER tR; QueryPerformanceCounter(&tR); const bool gotRight = D12StereoRight(sc, hf, &rightEye) && rightEye; s_tRight += Ms(tR);
        if (gotRight) {
            LARGE_INTEGER tH; QueryPerformanceCounter(&tH);
            // with the HUD layer: the eye pictures are the copies taken before the UI was drawn, the UI is its own picture
            ID3D11Texture2D* eyeL = d12Frame; ID3D11Texture2D* eyeR = rightEye; ID3D11Texture2D* hudTex = nullptr;
            { ID3D11Texture2D* l = nullptr; ID3D11Texture2D* r = nullptr; ID3D11Texture2D* h = nullptr; if (D12HudTake(&l, &r, &h)) { eyeL = l; eyeR = r; hudTex = h; } }
            s_tHud += Ms(tH);
            static uint64_t n = 0;
            if ((++n % 20) == 9) {   // test hook: "dump.now" = write both eye pictures (same names as in DX11 mode) and the UI picture
                std::wstring p = ModDir() + L"\\dump.now";
                if (GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES) {
                    DeleteFileW(p.c_str());
                    DumpEyeBmp(g_gameContext, eyeL, (ModDir() + L"\\eye_left.bmp").c_str(), false); DumpEyeBmp(g_gameContext, eyeR, (ModDir() + L"\\eye_right.bmp").c_str(), false);
                    if (hudTex) { DumpEyeBmp(g_gameContext, hudTex, (ModDir() + L"\\eye_hud.bmp").c_str(), false); DumpEyeBmp(g_gameContext, hudTex, (ModDir() + L"\\eye_hud_alpha.bmp").c_str(), true); }
                    LOGI("d12 stereo: dump.now -> eye_left.bmp / eye_right.bmp%s", hudTex ? " / eye_hud.bmp" : " (no UI layer in this frame)");
                }
            }
            D12KeyDump(eyeL, eyeR, hudTex, d12Frame);
            if (LoadingFlatNow(g_gameContext, hudTex)) { g_forceFlatFrame = true; goto flatScreen; }   // LOADSCREEN
            { LARGE_INTEGER tP; QueryPerformanceCounter(&tP); XrPublishStereo(eyeL, eyeR, hf, hudTex); s_tPub += Ms(tP); } g_stereoPublished = false; return;
        }
    }
    if (D12Active()) D12HudDiscard();
    if (d12Frame && g_config.activeMode == Config::Flat) D12KeyDump(nullptr, nullptr, nullptr, d12Frame);   // flat screen: the dump writes the game's picture (dumpNN_monitor.bmp) and the UI draw trace
flatScreen:
    if (g_stereoPublished.exchange(false) && !g_forceFlatFrame) return; // native stereo already handed over this frame's eyes
    // Native stereo: a frame without stereo eyes right after stereo ones (a skipped stereo frame, a loading or
    // transition frame) is not shown; the headset keeps the last stereo frame. Only when stereo has stopped
    // for a moment (title, menus, flat mode) does the flat image take over. Switching every frame would
    // reallocate the shared textures back and forth between the two sizes.
    const bool d12Stereo = D12Active() && (g_config.activeMode == Config::Native || g_config.activeMode == Config::AER);
    const bool portrait = PortraitSceneNow();   // 0.10.55: portrait scene = shown whole (CameraLockedFlat), never as a loading screen
    const bool forced = g_forceFlatFrame && !portrait; g_forceFlatFrame = false;
    if (!forced && (g_config.activeMode == Config::Native || d12Stereo) && GetTickCount64() - g_lastStereoTick.load() < 750) { s_flatHeld++; return; }
    // DX12 native / alternate-eye mode and no 3D picture for this frame (a movie, a screen the game shows from a
    // cached picture): show it on the flat screen, like the title. Until 0.10.20 it went out as one picture for
    // both eyes filling the whole view - "a very large flat screen" (headset test, intro movie / character creator).
    if (d12Stereo) mono = false;
    if (!g_running.load()) return; // nobody to hand frames to
    { void RenderResFlatRestore(); if (g_config.activeMode == Config::Flat) RenderResFlatRestore(); }   // FLAT169

    ID3D11Texture2D* back = nullptr;
    ID3D11Texture2D* monoFrame = NativeTakeMonoFrame();
    if (!monoFrame && mono) monoFrame = StereoComposite();   // WWM: the current frame's composite
    if (mono && monoFrame) { back = monoFrame; back->AddRef(); }
    else if (d12Frame) { back = d12Frame; back->AddRef(); }
    else if (FAILED(sc->GetBuffer(0, __uuidof(ID3D11Texture2D), (void**)&back)) || !back) return;
    D3D11_TEXTURE2D_DESC bd{};
    back->GetDesc(&bd);
    if (bd.SampleDesc.Count != 1 || !EnsureSharedSet(bd.Width, bd.Height, bd.Format)) { back->Release(); return; }

    // Pick a slot that is neither the newest (may be in use next) nor being read right now.
    int latest = g_latestSlot.load(), reading = g_readingSlot.load();
    int slot = -1;
    for (int i = 1; i <= kSlots; ++i) {
        int c = ((latest < 0 ? 0 : latest) + i) % kSlots;
        if (c != reading && c != latest) { slot = c; break; }
    }
    if (slot < 0) { s_copySkipped++; back->Release(); return; }

    if (g_shared.gameMutex[slot]->AcquireSync(0, 20) == S_OK) {
        // Sharpen only our own mono copy (never hold references on the swapchain's buffers).
        ID3D11Texture2D* img = (mono && back == monoFrame) ? SharpenForHeadset(g_gameContext, back, 0) : back;
        g_gameContext->CopyResource(g_shared.gameTex[slot], img);
        g_shared.gameMutex[slot]->ReleaseSync(0);
        bool hasHud = mono && PublishHud(slot, HudTakeFrame());
        {
            std::lock_guard<std::mutex> lk(g_metaMutex);
            g_meta[slot].mono = mono;
            g_meta[slot].stereo = false;
            {   // LOADSCREEN: the loading screen's 16:9 band of the near-square picture (LoadingBand 1)
                float v0 = 0.0f, v1 = 1.0f;
                // LOADBAND2 (JJ 2026-12-12: "fine at the start, then pops out to a larger square window, then crops in to 16:9"): the
                // frames between the title and the first 3D frame (window already square) went out whole. 2 = every flat
                // picture taller than 16:9 (only a reshaped 3D window makes one), 1 = forced loading frames only, 0 = off.
                if (!portrait && !g_loadDone.load(std::memory_order_relaxed) && (forced ? g_loadBand >= 1 : (g_loadBand >= 2 && !mono && g_config.activeMode != Config::Flat)) && bd.Height > bd.Width * 9 / 16) { const float band = float(bd.Width) * 9.0f / 16.0f / float(bd.Height); v0 = 0.5f - 0.5f * band; v1 = 0.5f + 0.5f * band; }
                g_meta[slot].v0 = v0; g_meta[slot].v1 = v1;
            }
            g_meta[slot].hud = hasHud;
            if (mono) g_meta[slot].hf = hf;
            g_meta[slot].seq = g_latestSeq.fetch_add(1) + 1;
        }
        g_latestSlot = slot;
        if (g_newFrameEvt) SetEvent(g_newFrameEvt);
        s_published++;
    } else {
        s_copySkipped++;
    }
    back->Release();
}

void XrPublishStereo(ID3D11Texture2D* left, ID3D11Texture2D* right, const HeadFrame& hf, ID3D11Texture2D* hud) {
    VrsEndOfFrame(g_gameContext);
    if (!g_config.vrOutput || g_initFailed || !g_gameContext || !g_running.load() || !left || !right) return;
    D3D11_TEXTURE2D_DESC d{};
    left->GetDesc(&d);
    if (!EnsureSharedSet(d.Width * 2, d.Height, d.Format)) return;
    int latest = g_latestSlot.load(), reading = g_readingSlot.load();
    int slot = -1;
    for (int i = 1; i <= kSlots; ++i) {
        int c = ((latest < 0 ? 0 : latest) + i) % kSlots;
        if (c != reading && c != latest) { slot = c; break; }
    }
    if (slot < 0) { s_copySkipped++; return; }
    if (g_shared.gameMutex[slot]->AcquireSync(0, 20) != S_OK) { s_copySkipped++; return; }
    left = SharpenForHeadset(g_gameContext, left, 0);
    right = SharpenForHeadset(g_gameContext, right, 1);
    g_gameContext->CopySubresourceRegion(g_shared.gameTex[slot], 0, 0, 0, 0, left, 0, nullptr);
    g_gameContext->CopySubresourceRegion(g_shared.gameTex[slot], 0, d.Width, 0, 0, right, 0, nullptr);
    g_shared.gameMutex[slot]->ReleaseSync(0);
    bool hasHud = PublishHud(slot, hud);
    {
        std::lock_guard<std::mutex> lk(g_metaMutex);
        g_meta[slot].mono = true;
        g_meta[slot].stereo = true;
        g_meta[slot].hud = hasHud;
        g_meta[slot].hf = hf;
        g_meta[slot].seq = g_latestSeq.fetch_add(1) + 1;
    }
    g_latestSlot = slot;
    if (g_newFrameEvt) SetEvent(g_newFrameEvt);
    s_published++;
    g_stereoPublished = true;
    g_lastStereoTick.store(GetTickCount64());
}

void XrPublishMenu(ID3D11Texture2D* tex) {
    if (!tex || !g_gameDevice || !g_gameContext) { g_menu.visible = false; return; }
    D3D11_TEXTURE2D_DESC d{}; tex->GetDesc(&d);
    if (!g_menu.gameTex || g_menu.w != d.Width || g_menu.h != d.Height) {
        std::lock_guard<std::mutex> lk(g_menuMutex);
        g_menu.visible = false;
        SafeRelease(g_menu.gameMutex); SafeRelease(g_menu.gameTex);
        if (g_menu.handle) { CloseHandle(g_menu.handle); g_menu.handle = nullptr; }
        D3D11_TEXTURE2D_DESC td{};
        td.Width = d.Width; td.Height = d.Height; td.MipLevels = 1; td.ArraySize = 1; td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        td.SampleDesc.Count = 1; td.Usage = D3D11_USAGE_DEFAULT; td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
        td.MiscFlags = D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX | D3D11_RESOURCE_MISC_SHARED_NTHANDLE;
        if (FAILED(g_gameDevice->CreateTexture2D(&td, nullptr, &g_menu.gameTex))) { LOGE("menu: shared texture creation failed"); return; }
        TemporalMarkModTexture(g_menu.gameTex);
        TemporalMarkModTexture(tex);   // the menu's own (vrkit) texture
        g_menu.gameTex->QueryInterface(__uuidof(IDXGIKeyedMutex), (void**)&g_menu.gameMutex);
        IDXGIResource1* res = nullptr;
        if (SUCCEEDED(g_menu.gameTex->QueryInterface(__uuidof(IDXGIResource1), (void**)&res))) {
            res->CreateSharedHandle(nullptr, DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE, nullptr, &g_menu.handle);
            res->Release();
        }
        if (!g_menu.handle || !g_menu.gameMutex) { LOGE("menu: shared handle creation failed"); SafeRelease(g_menu.gameMutex); SafeRelease(g_menu.gameTex); return; }
        g_menu.w = d.Width; g_menu.h = d.Height;
        g_menu.gen.fetch_add(1);
    }
    if (g_menu.gameMutex->AcquireSync(0, 5) == S_OK) {
        g_gameContext->CopyResource(g_menu.gameTex, tex);
        g_menu.gameMutex->ReleaseSync(0);
        g_menu.seq.fetch_add(1);
    }
    g_menu.visible = true;
}

void XrToggleHud() { bool v = !g_hudVisible.load(); g_hudVisible = v; LOGI("F10: HUD panel %s", v ? "shown" : "hidden"); }

bool XrLocateEyesForGameFrame(XrView views[2]) {
    if (!g_running.load()) return false;
    std::lock_guard<std::mutex> lk(g_sessionMutex);
    if (!g_running.load() || !g_session || !g_space || !p_xrLocateViews) return false;
    XrTime last = g_lastDisplayTime.load();
    if (last == 0) return false;
    // The game prepares a frame about one game frame before it is drawn and published.
    XrTime t = last + XrTime(double(g_displayPeriod.load()) * g_config.predictionFrames);
    XrViewLocateInfo li{XR_TYPE_VIEW_LOCATE_INFO};
    li.viewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
    li.displayTime = t;
    li.space = g_space;
    XrViewState vs{XR_TYPE_VIEW_STATE};
    views[0] = {XR_TYPE_VIEW}; views[1] = {XR_TYPE_VIEW};
    uint32_t n = 0;
    if (XR_FAILED(p_xrLocateViews(g_session, &li, &vs, 2, &n, views)) || n != 2) return false;
    const XrViewStateFlags need = XR_VIEW_STATE_ORIENTATION_VALID_BIT | XR_VIEW_STATE_POSITION_VALID_BIT;
    ApplyFakeHead(t, views, 2);
    if (g_config.debugPimaxEyes) {
        // Diagnostic: Pimax Dream Air eye views (72 mm IPD, off-centre per-eye FOV) on any headset.
        const float d2r = 0.01745329f;
        views[0].fov = {-47.8f * d2r, 42.2f * d2r, 42.5f * d2r, -42.5f * d2r};
        views[1].fov = {-42.2f * d2r, 47.8f * d2r, 42.5f * d2r, -42.5f * d2r};
        const XrQuaternionf q = views[0].pose.orientation;
        float rx = 1 - 2 * (q.y * q.y + q.z * q.z), ry = 2 * (q.x * q.y + q.w * q.z), rz = 2 * (q.x * q.z - q.w * q.y);   // local +X
        XrVector3f c{(views[0].pose.position.x + views[1].pose.position.x) * 0.5f, (views[0].pose.position.y + views[1].pose.position.y) * 0.5f,
                     (views[0].pose.position.z + views[1].pose.position.z) * 0.5f};
        views[1].pose.orientation = q;
        views[0].pose.position = {c.x - rx * 0.036f, c.y - ry * 0.036f, c.z - rz * 0.036f};
        views[1].pose.position = {c.x + rx * 0.036f, c.y + ry * 0.036f, c.z + rz * 0.036f};
    }
    static bool loggedEyes = false;
    if (!loggedEyes) {
        loggedEyes = true;
        const XrQuaternionf& a = views[0].pose.orientation; const XrQuaternionf& b = views[1].pose.orientation;
        float dot = std::fabs(a.x * b.x + a.y * b.y + a.z * b.z + a.w * b.w);
        float angle = 2.0f * std::acos(dot > 1.0f ? 1.0f : dot) * 57.29578f;
        LOGI("eye views: IPD %.1f mm, angle between eyes %.2f deg (canting), FOV L(%.1f %.1f %.1f %.1f) R(%.1f %.1f %.1f %.1f) deg",
             1000.0f * std::sqrt(std::pow(views[0].pose.position.x - views[1].pose.position.x, 2.0f) +
                                 std::pow(views[0].pose.position.y - views[1].pose.position.y, 2.0f) +
                                 std::pow(views[0].pose.position.z - views[1].pose.position.z, 2.0f)),
             angle,
             views[0].fov.angleLeft * 57.29578f, views[0].fov.angleRight * 57.29578f, views[0].fov.angleUp * 57.29578f, views[0].fov.angleDown * 57.29578f,
             views[1].fov.angleLeft * 57.29578f, views[1].fov.angleRight * 57.29578f, views[1].fov.angleUp * 57.29578f, views[1].fov.angleDown * 57.29578f);
    }
    return (vs.viewStateFlags & need) == need;
}

bool XrGazeTangents(float& tx, float& ty) {
    uint64_t t = g_gazeTick.load();
    if (!t || GetTickCount64() - t > 250) return false;
    tx = g_gazeTx.load(); ty = g_gazeTy.load();
    return true;
}

uint64_t XrLatestSeq() { return g_latestSeq.load(); }
// One line about the headset for a debug capture's log.
void XrDescribe(char* buf, size_t size) {
    snprintf(buf, size, "headset \"%s\", refresh %.1f Hz, eye swapchain %ux%u (both eyes)", g_headsetName,
             g_displayPeriod.load() > 0 ? 1e9 / double(g_displayPeriod.load()) : 0.0, g_scWidth, g_scHeight);
}
void XrReport(char* buf, size_t size) {
    { static uint64_t l0 = 0; LOGI("loading screen: UI cover now %.2f, max %.2f (%llu readings), state %s, entered %llu, frames shown flat %llu (LoadingAsScreen %d, LoadingCover %.2f)", g_uiCover, s_coverMax, (unsigned long long)s_coverOk, g_loadState ? "LOADING" : "3D", (unsigned long long)s_loadEnter, (unsigned long long)(s_loadFrames - l0), g_loadAsScreen, g_loadCover); l0 = s_loadFrames; s_coverMax = 0; s_coverOk = 0; }
    { static uint64_t a0 = 0, b0 = 0; if (s_scrFrames != a0 || s_scrFail != b0) { LOGI("xr thread: screen in the eyes %llu frames, %llu fell back to the quad (ScreenInEyes %d)", (unsigned long long)(s_scrFrames - a0), (unsigned long long)(s_scrFail - b0), g_screenInEyes); a0 = s_scrFrames; b0 = s_scrFail; } }
    snprintf(buf, size, "xr thread: %llu headset frames (%llu head-tracked [%llu stereo], %llu flat, %llu empty, %llu mod-reprojected), %llu new game frames shown, HUD panel %llu (updates %llu) | game frames published %llu, skipped %llu, flat held back %llu",
             (unsigned long long)s_xrFrames.exchange(0), (unsigned long long)s_xrProj.exchange(0), (unsigned long long)s_stereoFrames.exchange(0),
             (unsigned long long)s_xrQuad.exchange(0), (unsigned long long)s_xrEmpty.exchange(0),
             (unsigned long long)s_reprojected.exchange(0),
             (unsigned long long)s_newFrames.exchange(0), (unsigned long long)s_hudLayers.exchange(0), (unsigned long long)s_hudCopies.exchange(0), (unsigned long long)s_published.exchange(0),
             (unsigned long long)s_copySkipped.exchange(0), (unsigned long long)s_flatHeld.exchange(0));
}

} // namespace so6vr
