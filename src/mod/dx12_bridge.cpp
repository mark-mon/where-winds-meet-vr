// DX12 version, stage 2: the bridge. The rest of the mod (OpenXR thread, settings panel, HUD, sharpening, recorder)
// is D3D11 code that works on "the game's device". In DX12 mode there is none, so the mod makes its own D3D11
// device on the same GPU (the "bridge device") and the D3D12 side hands it each frame:
//   Present hook: copy the back buffer into one of three SHARED D3D12 textures on the game's queue, Signal a shared
//   fence; the bridge context Waits for that fence value and then uses the same texture as an ID3D11Texture2D.
// Nothing blocks on the CPU: the wait is queued on the GPU side of the D3D11 context.
#include <windows.h>
#include <d3d12.h>
#include <d3d11_4.h>
#include <dxgi1_4.h>
#include <atomic>
#include <vector>
#include <thread>
#include <condition_variable>
#include <atomic>
#include <algorithm>
#include <smmintrin.h>
#include <mutex>
#include <shared_mutex>
#include <unordered_map>
#include "hook_util.h"
#include "log.h"
#include "dx12_mirror.h"
#include "mod_paths.h"
#include "config.h"
#include <string>
#include "fovdlss.h"

namespace so6vr {
extern int g_hudDepth;   // framecap.cpp. HudDepthStencil: 1 = the redirected UI keeps the game's depth-stencil, 0 = bound without (test)

bool D12Active();
void DumpEyeBmp(ID3D11DeviceContext* ctx, ID3D11Texture2D* tex, const wchar_t* path, bool alpha);
bool D12QueueAndDevice(ID3D12CommandQueue** q, ID3D12Device** dev);
void D12ExecuteRaw(ID3D12CommandQueue* q, ID3D12CommandList* cl);
void D12ExecuteCalls(ID3D12CommandQueue* q, const std::vector<std::vector<ID3D12CommandList*>>& calls);
struct D12Region { uint8_t* cpu; size_t bytes; uint8_t* data; };
const uint8_t* D12ViewSnapOf(const uint8_t* cpu, size_t bytes); void D12ViewSnapStats(double* ms, double* kb);
void D12ViewFrameRegions(std::vector<D12Region>& out);
bool D12ViewMainBlock(int index, const uint8_t** block, unsigned* w, unsigned* h);
struct HeadFrame;
bool StereoD12Begin(const uint8_t* block, size_t bytes, unsigned W, unsigned H, const HeadFrame& hf);
void StereoD12Patch(const uint8_t* data, size_t bytes, std::vector<uint8_t>& out, uint64_t& rows);
void StereoD12PatchInPlace(uint8_t* buf, size_t bytes, uint64_t& rows); bool StereoD12Parallel(); void StereoD12Describe(char* buf, size_t size); bool D12FrameView(float cam[3], float vp[16]); void StereoD12TakeSig(uint32_t out[16]);
void StereoD12End();

void D12DepthOnCreateDSV(ID3D12Resource* r, SIZE_T handle); void D12DepthCopy(ID3D12GraphicsCommandList* l);
extern int g_d12Test;
extern unsigned g_bbW, g_bbH; void D12RenderSize(unsigned* w, unsigned* h);
ID3D12Resource* D12FrameBackBuffer(IDXGISwapChain3* s3); void D12WrapBeforeFirstCopy(ID3D12CommandQueue* q); bool D12WrapActive();   // off-screen wrapper follow (below)
bool D12IsGameBackBuffer(ID3D12Resource* r, bool* wrap); void D12WrapNoteOpener(void* cl, ID3D12Resource* r); void D12WrapNoteCopy(ID3D12Resource* d, ID3D12Resource* s); extern std::atomic<uint64_t> s_realRtUse;
int g_d12Wait = 2;   // config D12Wait: when the render thread waits for the right-eye pass: 0 never (unsafe), 1 in Present, 2 at the game's next submit
int g_d12Snap = 1;   // config D12Snapshot: 1 = copy the constants when the game submits its lists (0 = read them at Present as before)
int g_patchThreads = -1;   // config D12PatchThreads: -1 = automatic, 1 = only the render thread
void GpuRetire(IUnknown* obj);   // gpu_safety.cpp (0.10.54): freed 5 s + 30 presents later
void GpuSafetyCheckDevice(ID3D12Device* d, const char* who);
namespace {

const int kRing = 6;   // two per frame in two-pass stereo
ID3D11Device* g_bDev = nullptr; ID3D11Device1* g_bDev1 = nullptr; ID3D11Device5* g_bDev5 = nullptr;
ID3D11DeviceContext* g_bCtx = nullptr; ID3D11DeviceContext4* g_bCtx4 = nullptr;
ID3D12Resource* g_tex12[kRing] = {}; ID3D11Texture2D* g_tex11[kRing] = {};
ID3D12Fence* g_fence12 = nullptr; ID3D11Fence* g_fence11 = nullptr; uint64_t g_fenceVal = 0;
ID3D12CommandAllocator* g_alloc[kRing] = {}; uint64_t g_allocVal[kRing] = {};
ID3D12GraphicsCommandList* g_list = nullptr;
HANDLE g_evt = nullptr;
uint64_t g_lastCopyVal = 0;
UINT g_w = 0, g_h = 0; DXGI_FORMAT g_fmt = DXGI_FORMAT_UNKNOWN; int g_next = 0; bool g_failed = false;
std::atomic<uint64_t> s_frames{0}, s_waits{0};

template <typename T> void Rel(T*& p) { if (p) { p->Release(); p = nullptr; } }

bool EnsureDevice(ID3D12Device* d12) {
    if (g_bDev) return true;
    LUID luid = d12->GetAdapterLuid();
    using PFN_CreateFactory1 = HRESULT(WINAPI*)(REFIID, void**);
    using PFN_CreateDev = HRESULT(WINAPI*)(IDXGIAdapter*, D3D_DRIVER_TYPE, HMODULE, UINT, const D3D_FEATURE_LEVEL*, UINT, UINT, ID3D11Device**, D3D_FEATURE_LEVEL*, ID3D11DeviceContext**);
    wchar_t sys[MAX_PATH]; GetSystemDirectoryW(sys, MAX_PATH);
    auto pFac = (PFN_CreateFactory1)GetProcAddress(LoadLibraryW((std::wstring(sys) + L"\\dxgi.dll").c_str()), "CreateDXGIFactory1");
    auto pDev = (PFN_CreateDev)GetProcAddress(LoadLibraryW(L"d3d11.dll"), "D3D11CreateDevice");
    if (!pFac || !pDev) { LOGE("d12 bridge: DXGI / D3D11 entry points not found"); return false; }
    IDXGIFactory1* f = nullptr; if (FAILED(pFac(__uuidof(IDXGIFactory1), (void**)&f)) || !f) { LOGE("d12 bridge: CreateDXGIFactory1 failed"); return false; }
    IDXGIAdapter1* ad = nullptr;
    for (UINT i = 0; f->EnumAdapters1(i, &ad) != DXGI_ERROR_NOT_FOUND; ++i) {
        DXGI_ADAPTER_DESC1 d{}; ad->GetDesc1(&d);
        if (memcmp(&d.AdapterLuid, &luid, sizeof(LUID)) == 0) break;
        ad->Release(); ad = nullptr;
    }
    f->Release();
    if (!ad) { LOGE("d12 bridge: the game's adapter was not found"); return false; }
    D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_1, got{};
    HRESULT hr = pDev(ad, D3D_DRIVER_TYPE_UNKNOWN, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT, &fl, 1, D3D11_SDK_VERSION, &g_bDev, &got, &g_bCtx);
    ad->Release();
    if (FAILED(hr) || !g_bDev) { LOGE("d12 bridge: D3D11CreateDevice failed (0x%08lx)", hr); return false; }
    g_bDev->QueryInterface(__uuidof(ID3D11Device1), (void**)&g_bDev1);
    g_bDev->QueryInterface(__uuidof(ID3D11Device5), (void**)&g_bDev5);
    g_bCtx->QueryInterface(__uuidof(ID3D11DeviceContext4), (void**)&g_bCtx4);
    if (!g_bDev1 || !g_bDev5 || !g_bCtx4) { LOGE("d12 bridge: this Windows / driver has no ID3D11Device5 (shared fences)"); return false; }
    LOGI("d12 bridge: own D3D11 device %p on the game's GPU (luid %08lx:%08lx)", (void*)g_bDev, luid.HighPart, luid.LowPart);
    return true;
}

ID3D11Device1* D12BridgeDev1Impl() { return g_bDev1; }
void ReleaseRing() {
    // 0.10.54: the copies into these textures may still be queued on the game's queue (every resize): the D3D12 side is
    // freed 5 s + 30 presents later (0x139 rule); the D3D11 side the D3D11 runtime defers itself.
    for (int i = 0; i < kRing; ++i) { Rel(g_tex11[i]); GpuRetire(g_tex12[i]); g_tex12[i] = nullptr; }
    g_w = g_h = 0;
}

bool EnsureRing(ID3D12Device* d12, UINT w, UINT h, DXGI_FORMAT fmt) {
    if (g_w == w && g_h == h && g_fmt == fmt && g_tex11[0]) return true;
    GpuSafetyCheckDevice(d12, "the bridge");   // 0.10.54
    if (g_bCtx) { g_bCtx->ClearState(); g_bCtx->Flush(); }
    ReleaseRing();
    HRESULT hr;
    if (!g_fence12) {
        hr = d12->CreateFence(0, D3D12_FENCE_FLAG_SHARED, __uuidof(ID3D12Fence), (void**)&g_fence12);
        HANDLE fh = nullptr;
        if (SUCCEEDED(hr)) hr = d12->CreateSharedHandle(g_fence12, nullptr, GENERIC_ALL, nullptr, &fh);
        if (SUCCEEDED(hr)) hr = g_bDev5->OpenSharedFence(fh, __uuidof(ID3D11Fence), (void**)&g_fence11);
        if (fh) CloseHandle(fh);
        if (FAILED(hr) || !g_fence11) { LOGE("d12 bridge: shared fence failed (0x%08lx)", hr); return false; }
        g_evt = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        for (int i = 0; i < kRing; ++i) {
            hr = d12->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, __uuidof(ID3D12CommandAllocator), (void**)&g_alloc[i]);
            if (FAILED(hr)) { LOGE("d12 bridge: CreateCommandAllocator failed (0x%08lx)", hr); return false; }
        }
        hr = d12->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, g_alloc[0], nullptr, __uuidof(ID3D12GraphicsCommandList), (void**)&g_list);
        if (FAILED(hr) || !g_list) { LOGE("d12 bridge: CreateCommandList failed (0x%08lx)", hr); return false; }
        g_list->Close();
    }
    D3D12_HEAP_PROPERTIES hp{}; hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC rd{}; rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D; rd.Width = w; rd.Height = h; rd.DepthOrArraySize = 1; rd.MipLevels = 1;
    rd.Format = fmt; rd.SampleDesc.Count = 1; rd.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS;
    for (int i = 0; i < kRing; ++i) {
        hr = d12->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_SHARED, &rd, D3D12_RESOURCE_STATE_COMMON, nullptr, __uuidof(ID3D12Resource), (void**)&g_tex12[i]);
        HANDLE th = nullptr;
        if (SUCCEEDED(hr)) hr = d12->CreateSharedHandle(g_tex12[i], nullptr, GENERIC_ALL, nullptr, &th);
        if (SUCCEEDED(hr)) hr = g_bDev1->OpenSharedResource1(th, __uuidof(ID3D11Texture2D), (void**)&g_tex11[i]);
        if (th) CloseHandle(th);
        if (FAILED(hr) || !g_tex11[i]) { LOGE("d12 bridge: shared texture %d (%ux%u format %d) failed (0x%08lx)", i, w, h, (int)fmt, hr); ReleaseRing(); return false; }
    }
    g_w = w; g_h = h; g_fmt = fmt;
    D3D11_TEXTURE2D_DESC td{}; g_tex11[0]->GetDesc(&td);
    LOGI("d12 bridge: %d shared frame textures %ux%u format %d (seen from D3D11: format %d, bind 0x%x, misc 0x%x)", kRing, w, h, (int)fmt, (int)td.Format, td.BindFlags, td.MiscFlags);
    return true;
}


// ---- HUD layer (two-pass stereo) -------------------------------------------------------------------------------
// The game's last list draws the finished scene into the back buffer (its first draw there) and then the UI on top.
// While that list is recorded, just before its SECOND draw into the back buffer:
//   - the game's list gets a copy "back buffer -> left scene texture" (the picture without UI),
//   - the shadow list gets the same copy into the right scene texture and from there on draws into the mod's HUD
//     texture instead of the back buffer (UI over transparent black = premultiplied colour, as in the D3D11 mod).
// The monitor still shows the game's own picture with its UI. The HUD texture is cleared by the mod's own list
// before each right-eye pass.
struct HudSet { ID3D12Resource* snap12 = nullptr; ID3D11Texture2D* snap11 = nullptr; ID3D12Resource* scene[2] = {}; ID3D12Resource* hud = nullptr; ID3D11Texture2D* scene11[2] = {}; ID3D11Texture2D* hud11 = nullptr; ID3D11Texture2D* hudSnap = nullptr;
                ID3D12DescriptorHeap* heap = nullptr; D3D12_CPU_DESCRIPTOR_HANDLE rtv{}; UINT64 w = 0; UINT h = 0; DXGI_FORMAT fmt = DXGI_FORMAT_UNKNOWN, viewFmt = DXGI_FORMAT_UNKNOWN; };
std::mutex g_hudMu; HudSet* g_hudSet = nullptr; bool g_hudFailed = false;
// 0.10.54: sets replaced on a resize (four back-buffer-sized textures each). They were kept forever (VRAM leak on every
// resize: the user ran the card out of memory sizing the window up and down, then bugcheck 0x139). Now they wait 5 s and
// 30 presents (lists recorded earlier may still run), then every pointer to them is dropped and they go to the GPU guard.
struct OldSet { HudSet* set; ULONGLONG t; uint64_t present; };
std::vector<OldSet> g_oldSets; uint64_t g_bridgePresents = 0;
struct RtvInfo { ID3D12Resource* res; DXGI_FORMAT fmt; UINT64 w; UINT h; };
std::shared_mutex g_rtvMu; std::unordered_map<SIZE_T, RtvInfo> g_rtvMap;
std::shared_mutex g_bbMu; std::vector<ID3D12Resource*> g_bbs;
struct HudList { bool late = false; int marks = 0; bool vpMoved = false, copied = false, gaveAway = false; int nBb = 0; bool afr = false; bool opener = false; void* cl = nullptr; ID3D12Resource* bb = nullptr; DXGI_FORMAT viewFmt = DXGI_FORMAT_UNKNOWN; bool cur = false, hud = false; int draws = 0; HudSet* set = nullptr; bool hasDs = false; D3D12_CPU_DESCRIPTOR_HANDLE ds{}; };
thread_local HudList t_hl;
std::atomic<int> g_hudTrace{0};   // 1 = armed by a dump, 2 = this frame is being written, 0 = off
std::atomic<int> s_trLines{0}, s_trOpens{0};
struct ListHud { HudSet* set; bool afr; };
std::mutex g_hlMu; std::unordered_map<void*, ListHud> g_listSet; HudSet* g_frameSet = nullptr; bool g_frameAfr = false; HudSet* g_afrSnap = nullptr;
std::atomic<uint64_t> s_hudAfr{0};
std::atomic<uint64_t> s_hudBounds{0}, s_hudFrames{0}, s_hudRebinds{0}, s_bbBinds{0};

bool SharedTex(ID3D12Device* d12, UINT64 w, UINT h, DXGI_FORMAT fmt, ID3D12Resource** t12, ID3D11Texture2D** t11) {
    D3D12_HEAP_PROPERTIES hp{}; hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC rd{}; rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D; rd.Width = w; rd.Height = h; rd.DepthOrArraySize = 1; rd.MipLevels = 1;
    rd.Format = fmt; rd.SampleDesc.Count = 1; rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS;
    HRESULT hr = d12->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_SHARED, &rd, D3D12_RESOURCE_STATE_COMMON, nullptr, __uuidof(ID3D12Resource), (void**)t12);
    HANDLE th = nullptr;
    if (SUCCEEDED(hr)) hr = d12->CreateSharedHandle(*t12, nullptr, GENERIC_ALL, nullptr, &th);
    if (SUCCEEDED(hr)) hr = g_bDev1->OpenSharedResource1(th, __uuidof(ID3D11Texture2D), (void**)t11);
    if (th) CloseHandle(th);
    if (FAILED(hr) || !*t11) { LOGE("d12 hud: shared texture %llux%u format %d failed (0x%08lx)", (unsigned long long)w, h, (int)fmt, hr); return false; }
    return true;
}
DXGI_FORMAT Typeless(DXGI_FORMAT f) {
    switch (f) { case DXGI_FORMAT_R8G8B8A8_UNORM: case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: return DXGI_FORMAT_R8G8B8A8_TYPELESS;
                 case DXGI_FORMAT_B8G8R8A8_UNORM: case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB: return DXGI_FORMAT_B8G8R8A8_TYPELESS; default: return f; }
}
// Recording thread. The set for this back buffer's size and view format (old sets stay alive: recorded lists use them).
HudSet* EnsureHudSet(ID3D12Resource* bb, DXGI_FORMAT viewFmt) {
    std::lock_guard<std::mutex> l(g_hudMu);
    D3D12_RESOURCE_DESC bd = bb->GetDesc();
    if (viewFmt == DXGI_FORMAT_UNKNOWN) viewFmt = bd.Format;
    if (g_hudSet && g_hudSet->w == bd.Width && g_hudSet->h == bd.Height && g_hudSet->fmt == bd.Format && g_hudSet->viewFmt == viewFmt) return g_hudSet;
    if (g_hudFailed || !g_bDev1) return nullptr;
    ID3D12Device* d12 = nullptr; if (FAILED(bb->GetDevice(__uuidof(ID3D12Device), (void**)&d12)) || !d12) return nullptr;
    HudSet* n = new HudSet(); n->w = bd.Width; n->h = bd.Height; n->fmt = bd.Format; n->viewFmt = viewFmt;
    ++t_d12Mirror;
    bool ok = SharedTex(d12, bd.Width, bd.Height, bd.Format, &n->scene[0], &n->scene11[0]) && SharedTex(d12, bd.Width, bd.Height, bd.Format, &n->scene[1], &n->scene11[1]) &&
              SharedTex(d12, bd.Width, bd.Height, viewFmt != bd.Format ? Typeless(bd.Format) : bd.Format, &n->hud, &n->hud11) &&
              SharedTex(d12, bd.Width, bd.Height, bd.Format, &n->snap12, &n->snap11);
    if (ok) {
        D3D12_DESCRIPTOR_HEAP_DESC hd{}; hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV; hd.NumDescriptors = 1;
        ok = SUCCEEDED(d12->CreateDescriptorHeap(&hd, __uuidof(ID3D12DescriptorHeap), (void**)&n->heap)) && n->heap;
        if (ok) { n->rtv = n->heap->GetCPUDescriptorHandleForHeapStart(); D3D12_RENDER_TARGET_VIEW_DESC vd{}; vd.Format = viewFmt; vd.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D; d12->CreateRenderTargetView(n->hud, &vd, n->rtv); }
    }
    if (ok) {
        D3D11_TEXTURE2D_DESC td{}; td.Width = (UINT)bd.Width; td.Height = bd.Height; td.MipLevels = 1; td.ArraySize = 1; td.Format = bd.Format; td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT; td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
        ok = SUCCEEDED(g_bDev->CreateTexture2D(&td, nullptr, &n->hudSnap)) && n->hudSnap;
    }
    --t_d12Mirror;
    d12->Release();
    if (!ok) { g_hudFailed = true; LOGE("d12 hud: could not create the HUD layer textures - the UI stays in the eye pictures"); return nullptr; }
    LOGI("d12 hud: scene + UI textures %llux%u, back buffer format %d, UI drawn through view format %d", (unsigned long long)bd.Width, bd.Height, (int)bd.Format, (int)viewFmt);
    if (g_hudSet) g_oldSets.push_back({g_hudSet, GetTickCount64(), g_bridgePresents});   // 0.10.54: retired, see SweepHudSets
    g_hudSet = n;
    return n;
}
// Render thread, once per Present (D12BridgeFrame). Locks taken one after the other, never nested.
void SweepHudSets() {
    const uint64_t p = ++g_bridgePresents; const ULONGLONG now = GetTickCount64();
    std::vector<HudSet*> go;
    {   std::lock_guard<std::mutex> l(g_hudMu);
        for (size_t i = 0; i < g_oldSets.size();) {
            if (now - g_oldSets[i].t >= 5000 && p - g_oldSets[i].present >= 30) { go.push_back(g_oldSets[i].set); g_oldSets[i] = g_oldSets.back(); g_oldSets.pop_back(); }
            else ++i;
        }
    }
    if (go.empty()) return;
    {   std::lock_guard<std::mutex> l(g_hlMu);
        for (HudSet* s : go) {
            for (auto it = g_listSet.begin(); it != g_listSet.end();) { if (it->second.set == s) it = g_listSet.erase(it); else ++it; }
            if (g_frameSet == s) { g_frameSet = nullptr; g_frameAfr = false; }
            if (g_afrSnap == s) g_afrSnap = nullptr;
        }
    }
    for (HudSet* s : go) {
        LOGI("d12 hud: textures %llux%u of an earlier window size released (held 5 s / 30 frames)", (unsigned long long)s->w, s->h);
        Rel(s->snap11); Rel(s->scene11[0]); Rel(s->scene11[1]); Rel(s->hud11); Rel(s->hudSnap);   // D3D11: the runtime defers
        GpuRetire(s->snap12); GpuRetire(s->scene[0]); GpuRetire(s->scene[1]); GpuRetire(s->hud); GpuRetire(s->heap);
        delete s;
    }
}
void HudBarrier(ID3D12GraphicsCommandList* l, ID3D12Resource* r, D3D12_RESOURCE_STATES a, D3D12_RESOURCE_STATES b) {
    D3D12_RESOURCE_BARRIER x{}; x.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION; x.Transition.pResource = r; x.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    x.Transition.StateBefore = a; x.Transition.StateAfter = b; l->ResourceBarrier(1, &x);
}
typedef void(STDMETHODCALLTYPE* PFN_CreateRTV)(ID3D12Device*, ID3D12Resource*, const D3D12_RENDER_TARGET_VIEW_DESC*, D3D12_CPU_DESCRIPTOR_HANDLE);
PFN_CreateRTV o_CreateRTV = nullptr;
void STDMETHODCALLTYPE hk_CreateRTV(ID3D12Device* d, ID3D12Resource* r, const D3D12_RENDER_TARGET_VIEW_DESC* desc, D3D12_CPU_DESCRIPTOR_HANDLE h) {
    o_CreateRTV(d, r, desc, h);
    if (t_d12Mirror) return;
    std::unique_lock<std::shared_mutex> l(g_rtvMu);
    if (r) { D3D12_RESOURCE_DESC rd = r->GetDesc(); g_rtvMap[h.ptr] = RtvInfo{ r, desc ? desc->Format : DXGI_FORMAT_UNKNOWN, rd.Width, rd.Height }; } else g_rtvMap.erase(h.ptr);
}

// Copy the back buffer into the next ring texture on the game's queue; the bridge context waits for it (GPU side).
int CopyBackBuffer(ID3D12CommandQueue* q, ID3D12Resource* bb, bool clearHud = false) {
    do {
        int k = g_next; g_next = (g_next + 1) % kRing;
        if (g_fence12->GetCompletedValue() < g_allocVal[k]) {   // this allocator's last list is still running
            s_waits++; g_fence12->SetEventOnCompletion(g_allocVal[k], g_evt); WaitForSingleObject(g_evt, 200);
        }
        struct NoMirror { NoMirror() { ++t_d12Mirror; } ~NoMirror() { --t_d12Mirror; } } noMirror;   // the mod's own list: hooks pass through
        if (FAILED(g_alloc[k]->Reset()) || FAILED(g_list->Reset(g_alloc[k], nullptr))) break;
        D3D12_RESOURCE_BARRIER b{}; b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION; b.Transition.pResource = bb;
        b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        b.Transition.StateBefore = D3D12_RESOURCE_STATE_PRESENT; b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
        g_list->ResourceBarrier(1, &b);
        if (clearHud) {
            static const FLOAT z[4] = {0, 0, 0, 0};
            HudSet* afrSet = nullptr;
            { std::lock_guard<std::mutex> fl(g_hlMu); if (g_frameAfr && g_frameSet) { afrSet = g_frameSet; g_frameSet = nullptr; g_frameAfr = false; } g_afrSnap = afrSet; }
            if (afrSet) {   // alternate-eye mode: the game's own list drew this frame's UI into the UI texture: keep a copy for the headset, then clear
                g_list->CopyResource(afrSet->snap12, afrSet->hud);
                HudBarrier(g_list, afrSet->hud, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
                g_list->ClearRenderTargetView(afrSet->rtv, z, 0, nullptr);
            } else { std::lock_guard<std::mutex> hl(g_hudMu); if (g_hudSet) g_list->ClearRenderTargetView(g_hudSet->rtv, z, 0, nullptr); }
        }
        g_list->CopyResource(g_tex12[k], bb);   // shared texture: COMMON -> COPY_DEST by promotion, decays after the list
        if (clearHud) D12DepthCopy(g_list);   // Fast AER: this frame's scene depth (dx12_depth.cpp)
        b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE; b.Transition.StateAfter = D3D12_RESOURCE_STATE_PRESENT;
        g_list->ResourceBarrier(1, &b);
        if (FAILED(g_list->Close())) break;
        D12ExecuteRaw(q, g_list);
        g_allocVal[k] = ++g_fenceVal; g_lastCopyVal = g_fenceVal;
        q->Signal(g_fence12, g_fenceVal);
        g_bCtx4->Wait(g_fence11, g_fenceVal);   // GPU-side: D3D11 work that follows runs after the copy
        return k;
    } while (false);
    return -1;
}

std::atomic<uint64_t> s_twinMissed{0};
std::atomic<uint64_t> s_replays{0}, s_replaySkipReset{0}, s_replayNoSetup{0}, s_patchRows{0}, s_patchBytes{0}, s_waitTimeouts{0};
double s_waitMs = 0, s_patchMs = 0, s_writeMs = 0, s_replayMs = 0;
double MsSince(const LARGE_INTEGER& a) { LARGE_INTEGER b, f; QueryPerformanceCounter(&b); QueryPerformanceFrequency(&f); return double(b.QuadPart - a.QuadPart) * 1000.0 / double(f.QuadPart); }

// ---- the right eye's constants, on several threads ----------------------------------------------------------------
// The game's constant buffers are upload memory (write-combined): reading it the normal way is very slow, and how
// slow depends on the CPU (test PC 1.7 MB in 9 ms, the user's PC 2.6 MB in 55 ms = 15 fps). So: each region is
// copied out ONCE with streaming loads (made for exactly this memory), patched in ordinary memory and written to
// its twin; the regions are spread over a few threads.
__attribute__((target("sse4.1"))) void StreamCopy(uint8_t* dst, const uint8_t* src, size_t n) {
    if ((reinterpret_cast<uintptr_t>(src) & 15) != 0) { memcpy(dst, src, n); return; }
    size_t i = 0;
    for (; i + 64 <= n; i += 64) {
        __m128i a = _mm_stream_load_si128((__m128i*)(src + i)), b = _mm_stream_load_si128((__m128i*)(src + i + 16));
        __m128i c = _mm_stream_load_si128((__m128i*)(src + i + 32)), d = _mm_stream_load_si128((__m128i*)(src + i + 48));
        _mm_storeu_si128((__m128i*)(dst + i), a); _mm_storeu_si128((__m128i*)(dst + i + 16), b); _mm_storeu_si128((__m128i*)(dst + i + 32), c); _mm_storeu_si128((__m128i*)(dst + i + 48), d);
    }
    for (; i + 16 <= n; i += 16) _mm_storeu_si128((__m128i*)(dst + i), _mm_stream_load_si128((__m128i*)(src + i)));
    if (i < n) memcpy(dst + i, src + i, n - i);
}
struct PatchPool {
    std::vector<std::thread> th; std::mutex mu; std::condition_variable cv, cvDone;
    uint64_t gen = 0; int running = 0; bool quit = false;
    const std::vector<D12Region>* regs = nullptr; std::vector<uint32_t> order; const uint8_t* block = nullptr; bool say = false;
    std::atomic<size_t> next{0}; std::atomic<uint64_t> rows{0}, missed{0}, copyUs{0}, patchUs{0};
    std::atomic<uint32_t> sig[16];
};
struct SigRow { double t; uint32_t bytesKb, regions, rows; uint32_t sig[16]; float cam[3]; };
std::vector<SigRow> g_sigRing; size_t g_sigNext = 0; const size_t kSigRing = 8192;
PatchPool* g_pp = nullptr;   // config D12PatchThreads: -1 = automatic, 1 = only the render thread
std::atomic<uint64_t> s_copyUs{0}, s_patchUs{0};
std::atomic<UINT64> g_pendingWait{0};
std::atomic<uint64_t> s_noSnap{0};
std::atomic<uint64_t> s_candOtherCam{0}, s_scanFound{0};
void PatchWork(PatchPool& p) {
    thread_local std::vector<uint8_t> buf;
    LARGE_INTEGER f; QueryPerformanceFrequency(&f);
    for (;;) {
        size_t k = p.next.fetch_add(1); if (k >= p.order.size()) break;
        const D12Region& r = (*p.regs)[p.order[k]];
        LARGE_INTEGER a, b, c; QueryPerformanceCounter(&a);
        uint8_t* data = r.data;                       // the copy taken when the game submitted the lists: patched in place
        if (!data) { if (buf.size() < r.bytes) buf.resize(r.bytes); StreamCopy(buf.data(), r.cpu, r.bytes); data = buf.data(); }
        QueryPerformanceCounter(&b);
        uint64_t rows = 0; StereoD12PatchInPlace(data, r.bytes & ~size_t(15), rows);
        if (g_d12Test == 5) memset(data, 0, r.bytes);
        if (!D12TwinWrite(r.cpu, data, r.bytes)) p.missed++;
        QueryPerformanceCounter(&c);
        { uint32_t sg[16]; StereoD12TakeSig(sg); for (int q2 = 0; q2 < 16; ++q2) if (sg[q2]) p.sig[q2] += sg[q2]; }
        p.rows += rows; p.copyUs += uint64_t((b.QuadPart - a.QuadPart) * 1000000 / f.QuadPart); p.patchUs += uint64_t((c.QuadPart - b.QuadPart) * 1000000 / f.QuadPart);
        if (p.say && p.block >= r.cpu && p.block + 64 <= r.cpu + r.bytes) {
            const float* b0 = (const float*)(data + (p.block - r.cpu)); const uint8_t* tw = D12TwinPeek(p.block); const float* t0f = (const float*)tw;
            LOGI("d12 stereo: main view row0 for the right eye %.5f %.5f %.5f %.5f | twin holds %.5f %.5f %.5f %.5f (%s) | region %zu bytes of %zu regions",
                 b0[0], b0[1], b0[2], b0[3], tw ? t0f[0] : 0.f, tw ? t0f[1] : 0.f, tw ? t0f[2] : 0.f, tw ? t0f[3] : 0.f, tw ? "twin found" : "NO twin", (size_t)r.bytes, p.regs->size());
        }
    }
}
void PatchRegions(const std::vector<D12Region>& regs, const uint8_t* block, bool say, uint64_t& rows, uint64_t& missed) {
    if (!g_pp) {
        g_pp = new PatchPool();
        int want = (int)std::thread::hardware_concurrency() / 2;
        want = want < 1 ? 1 : (want > 8 ? 8 : want);
        if (!StereoD12Parallel()) want = 1;
        for (int i = 1; i < want; ++i) g_pp->th.emplace_back([i] {
            PatchPool& p = *g_pp; uint64_t seen = 0;
            for (;;) {
                { std::unique_lock<std::mutex> l(p.mu); p.cv.wait(l, [&] { return p.quit || p.gen != seen; }); if (p.quit) return; seen = p.gen; }
                if (g_patchThreads <= 0 || i < g_patchThreads) PatchWork(p);   // (D12PatchThreads can be lowered live)
                { std::lock_guard<std::mutex> l(p.mu); if (--p.running == 0) p.cvDone.notify_one(); }
            }
        });
        LOGI("d12 stereo: right-eye constants on %d thread(s) (%u logical CPUs), streaming copy out of the game's upload memory", want, std::thread::hardware_concurrency());
    }
    PatchPool& p = *g_pp;
    p.order.resize(regs.size()); for (uint32_t i = 0; i < regs.size(); ++i) p.order[i] = i;
    std::sort(p.order.begin(), p.order.end(), [&](uint32_t a, uint32_t b) { return regs[a].bytes > regs[b].bytes; });   // big ones first
    p.regs = &regs; p.block = block; p.say = say; p.next = 0; p.rows = 0; p.missed = 0; p.copyUs = 0; p.patchUs = 0;
    for (auto& x : p.sig) x = 0;
    { std::lock_guard<std::mutex> l(p.mu); p.running = (int)p.th.size(); p.gen++; }
    p.cv.notify_all();
    PatchWork(p);
    { std::unique_lock<std::mutex> l(p.mu); p.cvDone.wait(l, [&] { return p.running == 0; }); }
    rows = p.rows; missed = p.missed; s_copyUs += p.copyUs; s_patchUs += p.patchUs;
    {   // the frame's signature into the ring (test hook d12sig.now writes it out)
        SigRow r{}; SYSTEMTIME st; GetLocalTime(&st); r.t = st.wHour * 3600.0 + st.wMinute * 60.0 + st.wSecond + st.wMilliseconds / 1000.0;
        uint64_t by = 0; for (auto& g : regs) by += g.bytes; r.bytesKb = uint32_t(by / 1024); r.regions = (uint32_t)regs.size(); r.rows = (uint32_t)rows;
        for (int i = 0; i < 16; ++i) r.sig[i] = p.sig[i].load();
        if (g_sigRing.size() < kSigRing) g_sigRing.push_back(r); else g_sigRing[g_sigNext % kSigRing] = r;
        g_sigNext++;
        static int chk = 0;
        if ((++chk % 30) == 0) { std::wstring f = ModDir() + L"\\d12sig.now"; if (GetFileAttributesW(f.c_str()) != INVALID_FILE_ATTRIBUTES) { DeleteFileW(f.c_str());
            FILE* fp = _wfopen((ModDir() + L"\\d12sig.csv").c_str(), L"w");
            if (fp) { fprintf(fp, "t,kb,regions,rows,relKept,wvp,wvpPrev,wvpUv,posInv,posView,posCam,posBlockKept,f1,f2,f3,f4,f1r,f2r,f3r,f4r\n");
                const size_t n = g_sigRing.size(), start = n < kSigRing ? 0 : g_sigNext % kSigRing;
                for (size_t k = 0; k < n; ++k) { const SigRow& x = g_sigRing[(start + k) % n]; fprintf(fp, "%.3f,%u,%u,%u", x.t, x.bytesKb, x.regions, x.rows); for (int i = 0; i < 16; ++i) fprintf(fp, ",%u", x.sig[i]); fprintf(fp, "\n"); }
                fclose(fp); LOGI("d12 sig: wrote %zu frames to d12sig.csv", n); } } }
    }
}
} // namespace

ID3D11Device1* D12BridgeDev1() { return D12BridgeDev1Impl(); }
// Render thread, in the Present hook before the game's Present. Returns this frame's picture as a texture of the
// bridge device (valid until the next call; do not keep references across resizes).
bool D12BridgeFrame(IDXGISwapChain* sc, ID3D11Device** dev, ID3D11DeviceContext** ctx, ID3D11Texture2D** frame) {
    if (g_failed || !D12Active() || !sc) return false;
    SweepHudSets();   // 0.10.54
    ID3D12CommandQueue* q = nullptr; ID3D12Device* d12 = nullptr;
    if (!D12QueueAndDevice(&q, &d12)) return false;
    bool ok = false;
    IDXGISwapChain3* s3 = nullptr; ID3D12Resource* bb = nullptr;
    do {
        if (!EnsureDevice(d12)) { g_failed = true; break; }
        if (FAILED(sc->QueryInterface(__uuidof(IDXGISwapChain3), (void**)&s3)) || !s3) break;
        if (!(bb = D12FrameBackBuffer(s3))) break;   // (the real back buffer, or the wrapper's off-screen one the game drew into)
        D3D12_RESOURCE_DESC bd = bb->GetDesc();
        if (bd.SampleDesc.Count != 1) break;
        if (!EnsureRing(d12, (UINT)bd.Width, bd.Height, bd.Format)) { g_failed = true; break; }
        D12WrapBeforeFirstCopy(q);   // wrapped: the game's queue waits (GPU side) until the wrapper's copy for the monitor is done
        int k = CopyBackBuffer(q, bb, true);
        if (k < 0) break;
        *dev = g_bDev; *ctx = g_bCtx; *frame = g_tex11[k];
        if ((s_frames.load() % 30) == 7) {   // test hook: "dump.now" in the mod folder = write this frame as seen by the D3D11 side
            std::wstring p = ModDir() + L"\\d12frame.now";
            if (GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES) { DeleteFileW(p.c_str()); DumpEyeBmp(g_bCtx, g_tex11[k], (ModDir() + L"\\d12_frame.bmp").c_str(), false); LOGI("d12 bridge: dump.now -> d12_frame.bmp"); }
        }
        if (s_frames++ == 0) LOGI("d12 bridge: first frame handed to the D3D11 side (%llux%u)", (unsigned long long)bd.Width, bd.Height);
        ok = true;
    } while (false);
    Rel(bb); Rel(s3); q->Release(); d12->Release();
    return ok;
}

// Two-pass stereo, right eye. Call after D12BridgeFrame (which copied the LEFT eye): waits until the GPU has
// finished the left eye, rewrites this frame's constants in place for the right eye (the same patch as in D3D11),
// executes the frame's command lists again and copies the back buffer as the right eye.
// In-place is only right while the game writes its constants afresh every frame (see the "also bound in the frame
// before" figure in the log).
bool D12StereoRight(IDXGISwapChain* sc, const HeadFrame& hf, ID3D11Texture2D** right) {
    if (g_failed || !g_fence12 || !sc) return false;
    std::vector<std::vector<ID3D12CommandList*>> calls;
    ID3D12CommandQueue* D12MirrorFrameQueue();
    ID3D12CommandQueue* collectedOn = D12MirrorFrameQueue();   // before the take (the take clears the frame)
    bool have = D12MirrorTakeFrame(calls);
    const uint8_t* block = nullptr; unsigned W = 0, H = 0;
    if (!have) { s_replaySkipReset++; D12MirrorFrameDone(nullptr, 0); return false; }
    bool setUp = false;
    int usedCi = -1;
    // The frame's per-view block. Its camera position must be the frame's camera (the majority view of all blocks
    // seen, any size): other blocks of the scene's render size carry the same view-projection but something else
    // where the camera position should be. When such a block came first the eye shift was applied to no position
    // at all: single frames with the ground missing / shadows displaced in the right eye (tests 233 / 234).
    float fc[3] = {}, fvp[16] = {}; const bool fo = D12FrameView(fc, fvp);
    auto camIs = [&](const float* f) { const float tol = 2e-3f + 2e-6f * (fabsf(fc[0]) + fabsf(fc[1]) + fabsf(fc[2])); return fabsf(f[72] - fc[0]) <= tol && fabsf(f[73] - fc[1]) <= tol && fabsf(f[74] - fc[2]) <= tol; };
    unsigned rw0 = 0, rh0 = 0; D12RenderSize(&rw0, &rh0);
    // ... and its VIEW must be the frame's too. The game also binds the PREVIOUS frame's per-view block (same layout,
    // same size marker; for motion vectors). While the camera stands still that block carries the same camera
    // position and passed the test above; when it came first, the right eye was set up from last frame's view, the
    // rows of this frame's view were not recognised (a head is never perfectly still) and stayed un-shifted: single
    // frames with the right eye half way to the left eye's picture, every few seconds - and never while the camera
    // moved, because then the position differs (headset tests of 0.10.18 / 0.10.19a).
    bool needDir = fo && g_d12Test != 8 && g_d12Test != 11;
    auto dirIs = [&](const float* f) { return !needDir || (fabsf(f[12] - fvp[12]) <= 2e-6f && fabsf(f[13] - fvp[13]) <= 2e-6f && fabsf(f[14] - fvp[14]) <= 2e-6f && fabsf(f[0] - fvp[0]) <= 2e-6f * (1.f + fabsf(fvp[0])) && fabsf(f[2] - fvp[2]) <= 2e-6f * (1.f + fabsf(fvp[2]))); };
    static std::atomic<uint64_t> s_otherDir{0}, s_noDir{0};
    auto tryCands = [&](bool renderSizeOnly) {
        for (int ci = 0; !setUp && D12ViewMainBlock(ci, &block, &W, &H); ++ci) {
            if (g_d12Test != 8 && renderSizeOnly != (W == rw0 && H == rh0)) continue;
            const uint8_t* sn = D12ViewSnapOf(block, 96 * 16); if (!sn) s_noSnap++;
            if (fo && g_d12Test != 8 && !camIs((const float*)(sn ? sn : block))) { s_candOtherCam++; continue; }
            if (!dirIs((const float*)(sn ? sn : block))) { s_otherDir++; continue; }
            setUp = StereoD12Begin(sn ? sn : block, 96 * 16, W, H, hf); if (setUp) usedCi = ci;
        }
    };
    tryCands(true);
    std::vector<D12Region> regs; D12ViewFrameRegions(regs);
    if (!setUp && fo && g_d12Test != 8) {
        // not among the blocks recognised when they were bound (the size marker may be written after the bind):
        // look for it in the frame's constants themselves - size marker at row 20, camera position at row 18
        unsigned rw = 0, rh = 0; D12RenderSize(&rw, &rh);
        for (size_t ri = 0; ri < regs.size() && !setUp; ++ri) {
            const D12Region& r = regs[ri]; if (!r.data) continue;
            const float* f = (const float*)r.data; const size_t n = r.bytes / 16;
            for (size_t k = 20; k + 76 <= n && !setUp; ++k) {
                const float* m = f + k * 4;
                if (m[0] != (float)rw || m[1] != (float)rh || fabsf(m[2] * rw - 1.0f) > 1e-3f || fabsf(m[3] * rh - 1.0f) > 1e-3f) continue;
                const float* b0 = f + (k - 20) * 4;
                if (!camIs(b0)) continue;
                if (!dirIs(b0)) { s_otherDir++; continue; }
                setUp = StereoD12Begin((const uint8_t*)b0, 96 * 16, rw, rh, hf);
                if (setUp) { block = r.cpu + (k - 20) * 16; W = rw; H = rh; usedCi = 100; s_scanFound++; }
            }
        }
    }
    if (!setUp && g_d12Test != 8) tryCands(false);   // last: blocks of other sizes with this camera
    if (!setUp && needDir) {   // no block with exactly the frame's view: as before 0.10.19 (any block with the frame's camera position)
        needDir = false; s_noDir++; tryCands(true); if (!setUp) tryCands(false);
    }
    { static DWORD t0 = 0; DWORD now = GetTickCount(); if (now - t0 >= 5000) { t0 = now; extern std::atomic<uint64_t> g_lightRelRows; LOGI("d12 stereo: view blocks of another frame passed over %llu, frames set up without an exact view block %llu, camera-relative light matrices moved %llu", (unsigned long long)s_otherDir.exchange(0), (unsigned long long)s_noDir.exchange(0), (unsigned long long)g_lightRelRows.exchange(0)); } }
    if (!setUp) { s_replayNoSetup++; D12MirrorFrameDone(nullptr, 0); return false; }
    ID3D12CommandQueue* q = nullptr; ID3D12Device* d12 = nullptr;
    if (!D12QueueAndDevice(&q, &d12)) { D12MirrorFrameDone(nullptr, 0); return false; }
    if (collectedOn && collectedOn != q) {   // never replay lists on another queue than the one they ran on (a queue switch crashed once)
        static std::atomic<uint64_t> s_otherQueue{0};
        if (s_otherQueue++ < 5) LOGW("d12 stereo: frame collected on queue %p, the game's queue is now %p - right eye skipped this frame", (void*)collectedOn, (void*)q);
        q->Release(); d12->Release(); D12MirrorFrameDone(nullptr, 0); return false;
    }
    LARGE_INTEGER t0; QueryPerformanceCounter(&t0);
    // 1. the right eye's constants into the twins of the game's buffers (the shadow lists bind those)
    uint64_t rows = 0, bytes = 0, missed = 0;
    static DWORD s_said = 0; const bool say = GetTickCount() - s_said >= 5000; if (say) s_said = GetTickCount();
    {   // right-eye motion vectors: this frame's matrices for the passes recorded on the shadow lists (dx12_fovdlss.cpp)
        bool StereoD12RightReproj(double M[16]); bool StereoD12LeftMats(double RL[16], double ML[16]);
        double M[16], RL[16], ML[16];
        const bool okM = StereoD12RightReproj(M);
        const bool okL = okM && ::fovdlss::g_camMv == 4 && StereoD12LeftMats(RL, ML);
        ::fovdlss::CamMvFrame(okM ? M : nullptr, okL ? RL : nullptr, okL ? ML : nullptr);
    }
    for (auto& r : regs) bytes += r.bytes;
    {   // test hook "d12const.now": this frame's constants as the game wrote them (before the right-eye patch) -> d12const_N.bin
        static uint64_t chk = 0; static int nDump = 0;
        if ((++chk % 20) == 11) { std::wstring tp = ModDir() + L"\\d12const.now";
            if (GetFileAttributesW(tp.c_str()) != INVALID_FILE_ATTRIBUTES) { DeleteFileW(tp.c_str());
                wchar_t nm[64]; swprintf(nm, 64, L"\\d12const_%d.bin", nDump++); FILE* fp = nullptr;
                if (_wfopen_s(&fp, (ModDir() + nm).c_str(), L"wb") == 0 && fp) {
                    void StereoD12EyeShift(float d[3]); float hd[32] = {}; memcpy(hd, fc, 12); memcpy(hd + 3, fvp, 64); StereoD12EyeShift(hd + 19); hd[22] = (float)W; hd[23] = (float)H; hd[24] = (float)regs.size();
                    fwrite("D12C", 1, 4, fp); fwrite(hd, 4, 32, fp); uint64_t mb = (uint64_t)(uintptr_t)block; fwrite(&mb, 8, 1, fp);
                    for (auto& r : regs) { uint64_t a = (uint64_t)(uintptr_t)r.cpu; uint32_t b = (uint32_t)r.bytes; fwrite(&a, 8, 1, fp); fwrite(&b, 4, 1, fp); if (r.data) fwrite(r.data, 1, r.bytes, fp); else { std::vector<uint8_t> z(r.bytes); fwrite(z.data(), 1, r.bytes, fp); } }
                    fclose(fp); LOGI("d12 stereo: constants of this frame written (%zu regions, %llu bytes) to d12const_%d.bin", regs.size(), (unsigned long long)bytes, nDump - 1);
                } } }
    }
    PatchRegions(regs, block, say, rows, missed);
    if (g_pp && bytes > (1u << 20) && g_pp->sig[6].load() < 50) {   // hardly any camera-position row found: the frames that flash in the right eye (test 233)
        static int said = 0;
        if (said++ < 40) {
            char d[400]; StereoD12Describe(d, sizeof(d)); float fc[3] = {}, fvp[16] = {}; bool fo = D12FrameView(fc, fvp);
            LOGW("d12 stereo: ODD FRAME (camera position rows %u, inverse views %u, rows %llu): candidate %d used (%ux%u) | %s | frame's majority view cam %s %.3f %.3f %.3f",
                 g_pp->sig[6].load(), g_pp->sig[4].load(), (unsigned long long)rows, usedCi, W, H, d, fo ? "ok" : "none", fc[0], fc[1], fc[2]);
            const uint8_t* b2 = nullptr; unsigned w2 = 0, h2 = 0;
            for (int ci = 0; ci < 8 && D12ViewMainBlock(ci, &b2, &w2, &h2); ++ci) { const uint8_t* sn = D12ViewSnapOf(b2, 96 * 16); const float* f = (const float*)(sn ? sn : b2);
                LOGW("d12 stereo:   candidate %d: %ux%u, cam %.3f %.3f %.3f, w row %.4f %.4f %.4f %.3f%s", ci, w2, h2, f[18 * 4], f[18 * 4 + 1], f[18 * 4 + 2], f[12], f[13], f[14], f[15], sn ? "" : " (no copy)"); }
        }
    }
    s_patchMs += MsSince(t0); s_patchRows += rows; s_patchBytes += bytes; s_twinMissed += missed;
    // 2. the frame again, from the shadow lists; 3. the back buffer as the right eye
    void D12HistSwap(ID3D12CommandQueue* q, ID3D12Device* dev, int phase);
    if (g_d12Test != 1) { D12HistSwap(q, d12, 0); D12ExecuteCalls(q, calls); D12HistSwap(q, d12, 1); }
    bool ok = false;
    IDXGISwapChain3* s3 = nullptr; ID3D12Resource* bb = nullptr;
    if (SUCCEEDED(sc->QueryInterface(__uuidof(IDXGISwapChain3), (void**)&s3)) && s3 && (bb = D12FrameBackBuffer(s3)) != nullptr) {
        int k = CopyBackBuffer(q, bb);
        if (k >= 0) { *right = g_tex11[k]; ok = true; s_replays++; }
    }
    if (!ok) { ++g_fenceVal; q->Signal(g_fence12, g_fenceVal); }
    D12MirrorFrameDone(g_fence12, g_fenceVal);
    // Wait until the GPU has finished the right-eye pass before the game goes on. The game regards its frame as done
    // when ITS lists are done and then reuses or frees what they used (ring memory, descriptors, temporary
    // targets); the right-eye pass runs after them and uses the same things. With the GPU a few frames behind
    // (large render sizes) that gave wrong pictures on the monitor and DEVICE_REMOVED (tests 215-217).
    if (g_d12Wait == 2) g_pendingWait.store(g_fenceVal, std::memory_order_release);   // waited for at the game's next submit (D12BridgeWaitPending)
    else if (g_d12Wait == 1 && g_d12Test != 7 && g_fence12->GetCompletedValue() < g_fenceVal) {
        LARGE_INTEGER tw; QueryPerformanceCounter(&tw);
        g_fence12->SetEventOnCompletion(g_fenceVal, g_evt);
        if (WaitForSingleObject(g_evt, 1000) != WAIT_OBJECT_0) s_waitTimeouts++;
        s_waitMs += MsSince(tw);
    }
    { HRESULT rr = d12->GetDeviceRemovedReason(); static bool said = false; if (rr != S_OK && !said) { said = true; LOGE("d12 stereo: the D3D12 device was REMOVED after a right-eye pass (reason 0x%08lx)", rr); } }
    StereoD12End();
    s_replayMs += MsSince(t0);
    Rel(bb); Rel(s3); q->Release(); d12->Release();
    return ok;
}

void D12BridgeReport(char* buf, size_t size) {
    double snapMs = 0, snapKb = 0; D12ViewSnapStats(&snapMs, &snapKb); uint64_t D12ViewResnaps();
    {   uint64_t n = s_replays.exchange(0); double d = n ? double(n) : 1.0;
        if (n || s_replaySkipReset.load() || s_replayNoSetup.load())
            LOGI("d12 stereo: %llu right-eye passes (skipped: %llu frame not mirrored completely, %llu no view / origin) | per pass: %.2f ms on the render thread (constants %.2f; wait for the GPU %.2f; summed over the threads: %.2f copy out + %.2f patch and write; copies at submit %.2f ms / %.0f KB per frame, %.1f buffers copied again, %llu views read without a copy; %llu blocks with another camera passed over, view found by scanning %llu times), %.0f KB constants, %.0f rows changed, regions without twin %llu",
                 (unsigned long long)n, (unsigned long long)s_replaySkipReset.exchange(0), (unsigned long long)s_replayNoSetup.exchange(0), s_replayMs / d, s_patchMs / d, s_waitMs / d, s_copyUs.exchange(0) / 1000.0 / d, s_patchUs.exchange(0) / 1000.0 / d, snapMs / d, snapKb / d, D12ViewResnaps() / d, (unsigned long long)s_noSnap.exchange(0), (unsigned long long)s_candOtherCam.exchange(0), (unsigned long long)s_scanFound.exchange(0),
                 s_patchBytes.exchange(0) / d / 1024.0, s_patchRows.exchange(0) / d, (unsigned long long)s_twinMissed.exchange(0));
        {   double saved = 0; int inc = 0, thr = 0, on = 0; void D12ViewSnapExtra(double*, int*, int*, int*); D12ViewSnapExtra(&saved, &inc, &thr, &on);
            if (n) LOGI("d12 snapshot: D12Snapshot %d, D12SnapIncremental %d, D12SnapThreads %d | copies at submit %.2f ms / %.0f KB per frame, %.0f KB per frame not copied again (incremental)",
                        on, inc, thr, snapMs / d, snapKb / d, saved / d); }   // 0.10.58
        s_replayMs = s_patchMs = s_waitMs = s_writeMs = 0;
        char sr[700]; void StereoD12Report(char*, size_t); StereoD12Report(sr, sizeof(sr)); LOGI("%s", sr);
    }
    snprintf(buf, size, "d12 bridge: %llu frames handed over, %llu allocator waits", (unsigned long long)s_frames.load(), (unsigned long long)s_waits.exchange(0));
}

// The swapchain is about to be resized or replaced: let go of nothing here (the ring is ours), but the bridge
// context must not hold the old frame bound.
void D12BridgeOnResize() { if (g_bCtx) { g_bCtx->ClearState(); g_bCtx->Flush(); } }

// ---- HUD layer: calls from the command-list hooks (dx12_probe.cpp) ------------------------------------------------
int g_d12Hud = 1;   // config D12HudLayer
void D12HudHookDevice(ID3D12Device* d) {
    static std::atomic<bool> done{false};
    if (!d || done.exchange(true)) return;
    Hook(VtableEntry(d, 20), (void*)hk_CreateRTV, (void**)&o_CreateRTV, "ID3D12Device::CreateRenderTargetView");
}
// Before the swapchain's buffers are released (ResizeBuffers): forget them and the views made of them, so that a
// new render target at a recycled address is never taken for the back buffer.
void D12WrapForget(); void D12WrapOnReset(void* cl);
void D12HudForgetBackBuffers() {
    D12WrapForget();
    std::vector<ID3D12Resource*> old;
    { std::unique_lock<std::shared_mutex> l(g_bbMu); old.swap(g_bbs); }
    std::unique_lock<std::shared_mutex> l(g_rtvMu);
    for (auto it = g_rtvMap.begin(); it != g_rtvMap.end();) { bool is = false; for (auto* b : old) if (b == it->second.res) { is = true; break; } if (is) it = g_rtvMap.erase(it); else ++it; }
}
void D12HudBackBuffers(IDXGISwapChain* sc) {
    IDXGISwapChain3* s3 = nullptr; if (!sc || FAILED(sc->QueryInterface(__uuidof(IDXGISwapChain3), (void**)&s3)) || !s3) return;
    DXGI_SWAP_CHAIN_DESC d{}; s3->GetDesc(&d);
    std::vector<ID3D12Resource*> v;
    for (UINT i = 0; i < d.BufferCount && i < 8; ++i) { ID3D12Resource* r = nullptr; if (SUCCEEDED(s3->GetBuffer(i, __uuidof(ID3D12Resource), (void**)&r)) && r) { v.push_back(r); r->Release(); } }
    s3->Release();
    std::unique_lock<std::shared_mutex> l(g_bbMu); g_bbs.swap(v);
}
// ---- Off-screen wrapper: follow the buffers the game really draws into (docs/HAGS.md) ----------------------------------
// Measured with HAGS on: NVIDIA's frame-generation plugin (sl.dlss_g, loaded whenever HAGS is on) owns the real swap
// chain; the game draws into the plugin's own textures, and the plugin COPIES the finished picture into the real back
// buffer just before Present, on its own queue. The real buffers are then never a render target.
// So: whatever is copied into a real back buffer (same size, 2D) is a back buffer of the game; it is used instead of
// the real ones while the real ones get no render-target use at all ("wrapped"). The game's queue is the queue that
// executes the list opening such a buffer. No module names, no calls into the wrapper: works for any wrapper that
// draws off-screen and copies; without one nothing is copied in and nothing changes.
int g_followWrap = 1;   // config FollowWrapperBuffers: 1 = automatic, 0 = off (behaviour of 0.10.34)
namespace {
std::shared_mutex g_wrapMu; std::vector<ID3D12Resource*> g_wrapBbs;   // copy sources, AddRef'd (at most 8)
std::atomic<bool> g_wrapped{false};
std::atomic<uint64_t> s_copyIn{0}, s_wrapOpeners{0}, s_wrapWaits{0};
std::mutex g_olMu; std::unordered_map<void*, ID3D12Resource*> g_openerLists;   // lists (being recorded / waiting) that open a followed buffer
std::atomic<ID3D12Resource*> g_lastOpened{nullptr};          // the followed buffer opened by the last EXECUTED opener list = this frame's
std::atomic<ID3D12CommandQueue*> g_openerQueue{nullptr};     // the queue that executed it = the game's queue
ID3D12Fence* g_wrapFence = nullptr; std::atomic<UINT64> g_wrapVal{0}; UINT64 g_wrapWaited = 0;
}
bool D12WrapActive() { return g_followWrap && g_wrapped.load(std::memory_order_relaxed); }
// Real back buffer, or (wrapped) a followed one. *wrap = which.
bool D12IsGameBackBuffer(ID3D12Resource* r, bool* wrap) {
    *wrap = false;
    { std::shared_lock<std::shared_mutex> l(g_bbMu); for (auto* x : g_bbs) if (x == r) return true; }
    if (!D12WrapActive()) return false;
    std::shared_lock<std::shared_mutex> l(g_wrapMu); for (auto* x : g_wrapBbs) if (x == r) { *wrap = true; return true; }
    return false;
}
// From the copy hooks (game and wrapper lists; the mod's own copies do not come here).
void D12WrapNoteCopy(ID3D12Resource* d, ID3D12Resource* s) {
    if (!g_followWrap || !d || !s || d == s) return;
    bool real = false; { std::shared_lock<std::shared_mutex> l(g_bbMu); for (auto* x : g_bbs) if (x == d) { real = true; break; } }
    if (!real) return;
    D3D12_RESOURCE_DESC dd = d->GetDesc(), sd = s->GetDesc();
    if (sd.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || sd.Width != dd.Width || sd.Height != dd.Height) return;
    s_copyIn++;
    { std::shared_lock<std::shared_mutex> l(g_wrapMu); for (auto* x : g_wrapBbs) if (x == s) return; }
    ID3D12Resource* gone = nullptr; size_t known = 0;
    {   std::unique_lock<std::shared_mutex> l(g_wrapMu);
        for (auto* x : g_wrapBbs) if (x == s) return;
        if (g_wrapBbs.size() >= 8) { gone = g_wrapBbs.front(); g_wrapBbs.erase(g_wrapBbs.begin()); }
        s->AddRef(); g_wrapBbs.push_back(s); known = g_wrapBbs.size();
    }
    if (gone) gone->Release();   // outside the lock (lock rule, dx12_mirror.cpp)
    LOGI("d12 wrapper: %p (%llux%u format %d) is copied into the real back buffer %p - a buffer the game draws into (%zu known)", (void*)s, (unsigned long long)sd.Width, sd.Height, (int)sd.Format, (void*)d, known);
}
void D12WrapNoteOpener(void* cl, ID3D12Resource* r) { std::lock_guard<std::mutex> l(g_olMu); if (g_openerLists.size() > 256) g_openerLists.clear(); g_openerLists[cl] = r; }
// From ExecuteCommandLists, for every list: an opener list tells this frame's buffer and the game's queue.
void D12WrapOnExecute(ID3D12CommandQueue* q, void* cl) {
    ID3D12Resource* r = nullptr;
    { std::lock_guard<std::mutex> l(g_olMu); auto it = g_openerLists.find(cl); if (it == g_openerLists.end()) return; r = it->second; g_openerLists.erase(it); }
    g_lastOpened = r; g_openerQueue = q; s_wrapOpeners++;
}
void D12WrapOnReset(void* cl) { std::lock_guard<std::mutex> l(g_olMu); g_openerLists.erase(cl); }
// After an ExecuteCommandLists on the swap chain's own queue while wrapped and the game is on another queue: mark it, so
// the game's queue can wait for the wrapper's copy before the mod writes the same texture (right-eye pass).
void D12WrapAfterPresentQueueExecute(ID3D12CommandQueue* q) {
    if (!D12WrapActive() || !q) return;
    if (!g_wrapFence) { ID3D12Device* d = nullptr; if (FAILED(q->GetDevice(__uuidof(ID3D12Device), (void**)&d)) || !d) return; d->CreateFence(0, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence), (void**)&g_wrapFence); d->Release(); if (!g_wrapFence) return; }
    UINT64 v = g_wrapVal.load() + 1; q->Signal(g_wrapFence, v); g_wrapVal = v;
}
void D12WrapBeforeFirstCopy(ID3D12CommandQueue* q) {
    if (!D12WrapActive() || !g_wrapFence || !q) return;
    UINT64 v = g_wrapVal.load(); if (!v || v == g_wrapWaited) return;
    q->Wait(g_wrapFence, v); g_wrapWaited = v; s_wrapWaits++;
}
// The game's picture of this frame: wrapped = the followed buffer its last opener list drew into; else the real one.
ID3D12Resource* D12FrameBackBuffer(IDXGISwapChain3* s3) {
    if (D12WrapActive()) { ID3D12Resource* r = g_lastOpened.load(); if (r) { std::shared_lock<std::shared_mutex> l(g_wrapMu); for (auto* x : g_wrapBbs) if (x == r) { r->AddRef(); return r; } } }
    ID3D12Resource* bb = nullptr; if (FAILED(s3->GetBuffer(s3->GetCurrentBackBufferIndex(), __uuidof(ID3D12Resource), (void**)&bb))) return nullptr; return bb;
}
// Render thread at Present, every 30 frames: wrapped = copies into the real buffers and no render-target use of them.
// Once wrapped it stays so until the real buffers are drawn into again (loading screens have no copies).
std::atomic<uint64_t> s_realRtUse{0};
void D12WrapUpdate() {
    static uint64_t n = 0; if ((++n % 30) != 0) return;
    const uint64_t c = s_copyIn.exchange(0), u = s_realRtUse.exchange(0);
    const bool was = g_wrapped.load(), now = g_followWrap && (was ? u == 0 : (c > 0 && u == 0));
    if (now != was) { size_t k = 0; { std::shared_lock<std::shared_mutex> l(g_wrapMu); k = g_wrapBbs.size(); }
        LOGI("d12 wrapper: %s (last 30 frames: %llu copies into the real back buffer, %llu render-target uses of it; %zu buffers followed; FollowWrapperBuffers %d)",
             now ? "the game draws OFF-SCREEN behind a wrapper - following its buffers" : "back to the swap chain's own buffers", (unsigned long long)c, (unsigned long long)u, k, g_followWrap); }
    g_wrapped = now;
}
// The queue the mod should treat as the game's: the opener queue while wrapped, else nullptr (= the swap chain's queue).
ID3D12CommandQueue* D12WrapGameQueue() { return D12WrapActive() ? g_openerQueue.load() : nullptr; }
void D12WrapForget() {
    std::vector<ID3D12Resource*> old; { std::unique_lock<std::shared_mutex> l(g_wrapMu); old.swap(g_wrapBbs); }
    g_lastOpened = nullptr; { std::lock_guard<std::mutex> l(g_olMu); g_openerLists.clear(); }
    for (auto* r : old) r->Release();
}
void D12WrapReport(char* buf, size_t size) {
    size_t k = 0; { std::shared_lock<std::shared_mutex> l(g_wrapMu); k = g_wrapBbs.size(); }
    snprintf(buf, size, "d12 wrapper: %s, %zu buffers followed, %llu opener lists executed, %llu GPU waits for the wrapper's copy, game queue %p (FollowWrapperBuffers %d)",
             D12WrapActive() ? "FOLLOWING" : "not wrapped", k, (unsigned long long)s_wrapOpeners.exchange(0), (unsigned long long)s_wrapWaits.exchange(0), (void*)g_openerQueue.load(), g_followWrap);
}
extern std::atomic<uint64_t> g_xrAfrTick; extern int g_afr;
std::atomic<uint64_t> g_openerTick{0}; std::atomic<uint64_t> s_hudLate{0};
static bool AfrHudWanted() { return g_afr && g_config.activeMode == Config::Native && g_d12Hud == 1 && GetTickCount64() - g_xrAfrTick.load(std::memory_order_relaxed) < 500; }
// A list that takes the back buffer out of the PRESENT state is the frame's first user of it: it draws the finished
// scene and then UI. Any other list that draws into the back buffer (game menu, pop-ups: recorded as lists of
// their own) draws only UI - its first draw too (headset test of 0.10.14: a copy of the menu fixed in the left
// eye, the portrait flickering: the second list's first draw was taken for "the scene" and the left scene copy
// was made again with the first list's UI in it).
extern int g_worldMarks;
static void MarkSceneCopies(ID3D12GraphicsCommandList* cl, ID3D12GraphicsCommandList5* sh, HudList& s, D3D12_RESOURCE_STATES clState, D3D12_RESOURCE_STATES shState);   // "world marks" below
void D12HudOnBarrier(void* cl, UINT n, const D3D12_RESOURCE_BARRIER* b) {
    for (UINT i = 0; i < n; ++i) {
        if (b[i].Type == D3D12_RESOURCE_BARRIER_TYPE_TRANSITION && (b[i].Transition.StateBefore & D3D12_RESOURCE_STATE_RENDER_TARGET) && b[i].Transition.StateAfter == D3D12_RESOURCE_STATE_PRESENT) {
            HudList& m = t_hl;   // the frame's first list gives the back buffer away: marks but no HUD draw in it -> the eye pictures now
            if (m.cl == cl && (m.opener || m.late) && m.bb == b[i].Transition.pResource && !m.hud && !m.copied && (m.marks || (g_worldMarks && m.opener && m.draws >= 1 && g_d12Hud == 1 && g_config.hudLayer))) {
                m.gaveAway = true;
                if (ID3D12GraphicsCommandList5* sh = D12Shadow((ID3D12GraphicsCommandList*)cl)) MarkSceneCopies((ID3D12GraphicsCommandList*)cl, sh, m, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_RENDER_TARGET);
            }
        }
        if (b[i].Type != D3D12_RESOURCE_BARRIER_TYPE_TRANSITION || b[i].Transition.StateBefore != D3D12_RESOURCE_STATE_PRESENT || !(b[i].Transition.StateAfter & D3D12_RESOURCE_STATE_RENDER_TARGET)) continue;
        bool wrap = false;
        if (!D12IsGameBackBuffer(b[i].Transition.pResource, &wrap)) continue;
        if (!wrap) s_realRtUse++; else D12WrapNoteOpener(cl, b[i].Transition.pResource);
        HudList& s = t_hl; if (s.cl != cl) { s = HudList{}; s.cl = cl; }
        s.opener = true; s.gaveAway = false; g_openerTick.store(GetTickCount64(), std::memory_order_relaxed);
        // (the trace runs from the arming over three frame starts: lists after the first are recorded on other threads, also before it)
        if (g_hudTrace.load() == 2) { const int k = ++s_trOpens; if (k >= 3) { g_hudTrace = 0; LOGI("ui trace: ends (%d lines)", s_trLines.load()); } else LOGI("ui trace: frame starts (list %p takes the back buffer %p)", cl, (void*)b[i].Transition.pResource); }
    }
}
// After the game's OMSetRenderTargets on a list being recorded: the handles the SHADOW list must bind instead.
const D3D12_CPU_DESCRIPTOR_HANDLE* D12HudOnSetRT(ID3D12GraphicsCommandList* cl, UINT n, const D3D12_CPU_DESCRIPTOR_HANDLE* rt, D3D12_CPU_DESCRIPTOR_HANDLE* sub, const D3D12_CPU_DESCRIPTOR_HANDLE* ds, bool* gameToo) {
    *gameToo = false;
    HudList& s = t_hl;
    if (s.cl != cl) { if (!n || !rt) return rt; s = HudList{}; s.cl = cl; }
    s.cur = false;
    if (n != 1 || !rt) return rt;
    RtvInfo inf{};
    { std::shared_lock<std::shared_mutex> l(g_rtvMu); auto it = g_rtvMap.find(rt[0].ptr); if (it == g_rtvMap.end()) return rt; inf = it->second; }
    { bool wrap = false; if (!D12IsGameBackBuffer(inf.res, &wrap)) return rt; if (!wrap) s_realRtUse++; }
    s_bbBinds++;
    if (s.bb != inf.res) { s.bb = inf.res; s.draws = 0; s.nBb = 0; s.marks = 0; s.late = false; s.vpMoved = s.copied = s.gaveAway = false; s.hud = false; s.set = nullptr; }
    s.viewFmt = inf.fmt; s.cur = true;
    s.hasDs = ds != nullptr; if (ds) s.ds = *ds;
    if (!s.hud && !s.opener && g_d12Hud == 1 && g_config.hudLayer && GetTickCount64() - g_openerTick.load(std::memory_order_relaxed) < 500) {
        ID3D12GraphicsCommandList5* sh = D12Shadow(cl); const bool afr = !sh && AfrHudWanted();
        // 0.10.50: with world marks the redirect waits for the list's first draw that is not an enemy mark (D12HudBeforeDraw):
        // while the game is busy it splits its UI over several lists, and the marks continue in the lists after the first.
        if (g_worldMarks && (sh || afr)) { if (!s.late) { s.late = true; s_hudLate++; } s.draws = 1; }
        else {
        HudSet* set = (sh || afr) ? EnsureHudSet(s.bb, s.viewFmt) : nullptr;
        if (set) { s.hud = true; s.afr = afr; s.set = set; s_hudLate++; std::lock_guard<std::mutex> l(g_hlMu); g_listSet[cl] = ListHud{ set, afr }; }
        }
    }
    if (s.hud && s.set) { *sub = s.set->rtv; s_hudRebinds++; *gameToo = s.afr; return sub; }
    return rt;
}
thread_local D3D12_VIEWPORT t_hudVp{};
void D12HudNoteViewport(const D3D12_VIEWPORT* v) { if (v) t_hudVp = *v; }
// What the list has set, as far as the trace needs it (noted by the pass-through hooks in dx12_mirror.cpp; vertex and index
// buffers on every list, the rest only on lists with a right-eye list, i.e. Native stereo).
struct HudNotes { void* cl = nullptr; void* pso = nullptr; void* rs = nullptr; D3D12_RECT sc{}; UINT stencil = 0; UINT64 vb = 0; UINT vbSize = 0, vbStride = 0; UINT64 ib = 0; UINT ibSize = 0; int ibFmt = 0; UINT64 tab[6] = {}; };
thread_local HudNotes t_hn;
static HudNotes& Notes(void* cl) { if (t_hn.cl != cl) { t_hn = HudNotes{}; t_hn.cl = cl; } return t_hn; }
int D12HudNotePso(void* cl, void* p) { Notes(cl).pso = p; return 0; }
int D12HudNoteRootSig(void* cl, void* p) { Notes(cl).rs = p; return 0; }
int D12HudNoteScissor(void* cl, UINT n, const D3D12_RECT* r) { if (n && r) Notes(cl).sc = r[0]; return 0; }
int D12HudNoteStencil(void* cl, UINT r) { Notes(cl).stencil = r; return 0; }
int D12HudNoteVb(void* cl, UINT slot, UINT n, const D3D12_VERTEX_BUFFER_VIEW* v) { if (slot == 0 && n && v) { HudNotes& h = Notes(cl); h.vb = v[0].BufferLocation; h.vbSize = v[0].SizeInBytes; h.vbStride = v[0].StrideInBytes; } return 0; }
int D12HudNoteIb(void* cl, const D3D12_INDEX_BUFFER_VIEW* v) { HudNotes& h = Notes(cl); if (v) { h.ib = v->BufferLocation; h.ibSize = v->SizeInBytes; h.ibFmt = (int)v->Format; } else h.ib = 0; return 0; }
int D12HudNoteTable(void* cl, UINT i, D3D12_GPU_DESCRIPTOR_HANDLE hnd) { if (i < 6) Notes(cl).tab[i] = hnd.ptr; return 0; }
const uint8_t* D12ViewCpuAt(UINT64 va, size_t bytes);   // dx12_view.cpp
// ---- world marks (0.10.49) ------------------------------------------------------------------------------------------
// Enemy level marks and health bars are placed by the game for the head-tracked view, pixel by pixel over the enemy. On
// the HUD panel (which does not turn with the head) they slid against the head. They belong into the eye pictures.
// How they are told apart (user's dump of 0.10.48, two frames): UI vertices are 32 bytes, x y in pixels from the bottom
// left, and the third float is 0 for every HUD element but -1985.0, -1984.0, -1982.4, -1906.4 ... for the marks - the
// enemy's distance minus the camera's far distance (2000). They are the first draws after the finished scene.
// So: in the frame's first list, draws after the scene whose first vertex has that value stay in the back buffer; the
// eye copies and the redirect to the HUD picture start with the first draw that has not. In the right-eye list each of
// them is drawn through a viewport moved left by what the enemy's distance means between the eyes (WorldMarks 2).
// Alternate-eye modes: the game's camera is the drawn eye, the marks are in its picture where they belong.
int g_worldMarks = 2;   // config WorldMarks: 0 = on the HUD panel (as before), 1 = in the eye pictures, 2 = and with their distance
extern std::atomic<float> g_d12EyeOffX, g_d12TanSum;   // wwm_stereo.cpp: eye-to-eye distance in game units, left + right tangent of an eye's view
std::atomic<uint64_t> s_markDraws{0}, s_markFrames{0}, s_markLate{0}, s_markLateDraws{0}, s_markRecopies{0}, s_sceneOnly{0}; std::atomic<float> s_markDist{0}, s_markShift{0};
static bool MarkZ(void* cl, int kind, unsigned s0, int s1, float* z) {
    const HudNotes& h = Notes(cl);
    if (kind == 2 || !h.vb || h.vbStride != 32) return false;
    long long vi = -1;
    if (kind == 0) vi = s0;
    else if (h.ib) { const unsigned isz = h.ibFmt == 57 /* R16_UINT */ ? 2 : 4; const uint8_t* ip = D12ViewCpuAt(h.ib + (UINT64)s0 * isz, isz); if (ip) { unsigned ix = 0; memcpy(&ix, ip, isz); vi = (long long)ix + s1; } }
    if (vi < 0) return false;
    const uint8_t* vp = D12ViewCpuAt(h.vb + (UINT64)vi * 32, 12);
    if (!vp) return false;
    float f[3]; memcpy(f, vp, 12);
    if (!(f[2] == f[2]) || fabsf(f[2]) < 1.0f || fabsf(f[2]) > 1.0e6f) return false;
    *z = f[2]; return true;
}
// The eye pictures of a frame whose first list holds no HUD draw after its marks (the HUD is in lists of its own): taken
// when the list gives the back buffer away or ends. clState / shState: the back buffer's state in the two lists.
static void MarkSceneCopies(ID3D12GraphicsCommandList* cl, ID3D12GraphicsCommandList5* sh, HudList& s, D3D12_RESOURCE_STATES clState, D3D12_RESOURCE_STATES shState) {
    HudSet* set = EnsureHudSet(s.bb, s.viewFmt);
    if (!set) return;
    ++t_d12Mirror;
    HudBarrier(cl, s.bb, clState, D3D12_RESOURCE_STATE_COPY_SOURCE); cl->CopyResource(set->scene[0], s.bb); HudBarrier(cl, s.bb, D3D12_RESOURCE_STATE_COPY_SOURCE, clState);
    HudBarrier(sh, s.bb, shState, D3D12_RESOURCE_STATE_COPY_SOURCE); sh->CopyResource(set->scene[1], s.bb); HudBarrier(sh, s.bb, D3D12_RESOURCE_STATE_COPY_SOURCE, shState);
    if (s.vpMoved && t_hudVp.Width > 0) { sh->RSSetViewports(1, &t_hudVp); s.vpMoved = false; }
    --t_d12Mirror;
    if (!s.marks) { s_sceneOnly++; return; }   // (the scene alone: only so that later lists' HUD meets this frame's pictures)
    s.copied = true;
    if (s.late) s_markRecopies++; else s_markLate++;
    std::lock_guard<std::mutex> l(g_hlMu); if (!g_listSet.count(cl)) g_listSet[cl] = ListHud{ set, false };
}
// Before a draw of the game on a list being recorded. kind, s0, s1: as in D12HudTraceDraw.
void D12HudBeforeDraw(ID3D12GraphicsCommandList* cl, int kind, unsigned s0, int s1) {
    HudList& s = t_hl;
    if (s.cl != cl || !s.cur || s.hud) return;
    if (s.draws == 0) { s.draws = 1; return; }          // the first draw into the back buffer: the finished scene
    if (!g_d12Hud || !g_config.hudLayer) return;
    ID3D12GraphicsCommandList5* sh = D12Shadow(cl);
    // Alternate-eye mode has no second pass: the UI is redirected in the game's own list (the back buffer then
    // holds the picture without UI = the eye picture; the monitor shows no UI in this mode).
    const bool afr = !sh && AfrHudWanted();   // (only while the headset really shows these frames)
    if (!sh && !afr) return;
    if (g_worldMarks && (s.opener || s.late) && !s.copied) {   // an enemy mark stays in the eye pictures (see "world marks" above)
        float z = 0;
        if (MarkZ(cl, kind, s0, s1, &z)) {
            if (!s.marks++ && s.opener) s_markFrames++;
            s_markDraws++; if (s.late) s_markLateDraws++;
            if (sh && g_worldMarks == 2 && t_hudVp.Width > 0) {
                float dist = z + 2000.0f; if (!(dist > 0.5f)) dist = 0.5f; if (dist > 2000.0f) dist = 2000.0f;
                const float eye = g_d12EyeOffX.load(std::memory_order_relaxed), tans = g_d12TanSum.load(std::memory_order_relaxed);
                float px = (tans > 0.1f) ? fabsf(eye) / dist / tans * t_hudVp.Width : 0.0f; if (px > t_hudVp.Width * 0.08f) px = t_hudVp.Width * 0.08f;
                D3D12_VIEWPORT v = t_hudVp; v.TopLeftX -= px;   // the right eye sees a near thing further left
                ++t_d12Mirror; sh->RSSetViewports(1, &v); --t_d12Mirror; s.vpMoved = true;
                s_markDist.store(dist, std::memory_order_relaxed); s_markShift.store(px, std::memory_order_relaxed);
            }
            return;
        }
    }
    if (s.copied) return;   // (this list's eye pictures are taken already: what it still draws stays as it is)
    if (sh && s.vpMoved && t_hudVp.Width > 0) { ++t_d12Mirror; sh->RSSetViewports(1, &t_hudVp); --t_d12Mirror; s.vpMoved = false; }
    HudSet* set = EnsureHudSet(s.bb, s.viewFmt);
    if (!set) return;
    if (afr) {
        ++t_d12Mirror; cl->OMSetRenderTargets(1, &set->rtv, FALSE, s.hasDs ? &s.ds : nullptr); --t_d12Mirror;
        s.hud = true; s.afr = true; s.set = set; s_hudBounds++; s_hudAfr++;
        std::lock_guard<std::mutex> l(g_hlMu); g_listSet[cl] = ListHud{ set, true };
        return;
    }
    ++t_d12Mirror;
    const int mode = g_d12Hud;   // 1 = all; test: 2 = only the scene copies, 3 = only the UI redirect
    // (a later list without marks takes no eye pictures: the game's back buffer holds HUD of the lists before it by then.
    //  One with marks does: marks come before all HUD, so the back buffer is still the scene with every mark so far.)
    if (mode != 3 && !(s.late && !s.marks)) {
        if (s.late) s_markRecopies++;
        HudBarrier(cl, s.bb, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
        cl->CopyResource(set->scene[0], s.bb);
        HudBarrier(cl, s.bb, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
        HudBarrier(sh, s.bb, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
        sh->CopyResource(set->scene[1], s.bb);
        HudBarrier(sh, s.bb, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
    }
    if (mode != 2) sh->OMSetRenderTargets(1, &set->rtv, FALSE, (s.hasDs && g_hudDepth) ? &s.ds : nullptr);   // (the UI may use the game's depth-stencil: masks)
    else { --t_d12Mirror; s.draws = 2; s.hud = false; s.cur = false; s_hudBounds++; return; }   // test mode 2: nothing else changes in this list
    --t_d12Mirror;
    s.hud = true; s.set = set; s_hudBounds++;
    { static std::atomic<int> said{0}; if (said++ < 4) LOGI("d12 hud: UI starts on list %p (thread %lu): back buffer %p, view format %d, depth-stencil %s", (void*)cl, GetCurrentThreadId(), (void*)s.bb, (int)s.viewFmt, s.hasDs ? "bound" : "none"); }
    std::lock_guard<std::mutex> l(g_hlMu); g_listSet[cl] = ListHud{ set, false };
}
// ---- UI draw trace (0.10.43) ---------------------------------------------------------------------------------------
// Why: enemy level marks and health bars show on the flat screen but neither in the eye pictures nor on the HUD panel
// (user, 2026-12-09). Fights cannot be staged on the test PC, so the build reports by itself:
//  - every 5 s: draws into the back buffer after the scene (= UI) on the game's lists, how many of them went into the
//    right-eye lists (= the HUD picture) and how many were left out there;
//  - after a picture dump (F11 / panel): every such draw of the next frame, one log line each.
// The dump also writes the back buffer as the game finished it (dumpNN_monitor.bmp).
std::atomic<uint64_t> s_uiGame{0}, s_uiMirrored{0}, s_uiSkipped{0}, s_uiNoShadow{0}, s_uiFirst{0};
void D12HudTraceArm() { s_trLines = 0; s_trOpens = 0; g_hudTrace = 2; }
// kind: 0 DrawInstanced, 1 DrawIndexedInstanced, 2 ExecuteIndirect. a, b: vertex or index count, instances. After D12HudBeforeDraw.
// kind: 0 DrawInstanced (a vertices, b instances, s0 first vertex), 1 DrawIndexedInstanced (a indices, b instances, s0 first index,
// s1 base vertex), 2 ExecuteIndirect. After D12HudBeforeDraw.
void D12HudTraceDraw(ID3D12GraphicsCommandList* cl, int kind, unsigned a, unsigned b, bool skippedInShadow, unsigned s0, int s1) {
    HudList& s = t_hl;
    if (s.cl != cl || !s.cur) return;
    const int n = ++s.nBb;
    const bool first = s.opener && n == 1;   // the finished scene
    ID3D12GraphicsCommandList5* sh = D12Shadow(cl);
    if (first) s_uiFirst++; else { s_uiGame++; if (!sh) s_uiNoShadow++; else if (skippedInShadow) s_uiSkipped++; else s_uiMirrored++; }
    if (g_hudTrace.load(std::memory_order_relaxed) != 2 || s_trLines.fetch_add(1) >= 900) return;
    // where the draw lands: the first two floats of its vertices (read from the game's mapped vertex buffer, if it is one)
    char geo[260] = "no vertex data";
    const HudNotes& h = Notes(cl);
    if (kind != 2 && h.vb && h.vbStride >= 8 && h.vbStride <= 256) {
        float mn[2] = { 1e30f, 1e30f }, mx[2] = { -1e30f, -1e30f }, f0[6] = {}; int got = 0;
        const unsigned cnt = a < 96 ? a : 96;
        for (unsigned k = 0; k < cnt; ++k) {
            long long vi = -1;
            if (kind == 0) vi = (long long)s0 + k;
            else if (h.ib) { const unsigned isz = h.ibFmt == 57 /* R16_UINT */ ? 2 : 4; const uint8_t* ip = D12ViewCpuAt(h.ib + (UINT64)(s0 + k) * isz, isz);
                             if (ip) { unsigned ix = 0; memcpy(&ix, ip, isz); vi = (long long)ix + s1; } }
            if (vi < 0) continue;
            const uint8_t* vp = D12ViewCpuAt(h.vb + (UINT64)vi * h.vbStride, h.vbStride >= 24 ? 24 : 8);
            if (!vp) continue;
            float xy[2]; memcpy(xy, vp, 8);
            if (!got && h.vbStride >= 24) memcpy(f0, vp, 24); else if (!got) memcpy(f0, vp, 8);
            for (int q = 0; q < 2; ++q) { if (xy[q] < mn[q]) mn[q] = xy[q]; if (xy[q] > mx[q]) mx[q] = xy[q]; }
            got++;
        }
        if (got) snprintf(geo, sizeof(geo), "x %.1f..%.1f y %.1f..%.1f (%d vertices read; first vertex %.3f %.3f %.3f %.3f %.3f %.3f)", mn[0], mx[0], mn[1], mx[1], got, f0[0], f0[1], f0[2], f0[3], f0[4], f0[5]);
    }
    LOGI("ui trace: list %p %s draw %d: %s %u x %u | %s | right-eye list: %s | ds %s | pso %p rs %p | scissor %ld,%ld-%ld,%ld | stencil %u | vb stride %u | tables %llx %llx %llx %llx | %s",
         (void*)cl, s.opener ? "(first)" : "(UI only)", n, kind == 0 ? "Draw" : kind == 1 ? "DrawIndexed" : "Indirect", a, b,
         first ? "THE SCENE" : s.hud ? "UI -> HUD picture" : "UI, not redirected", !sh ? "none" : skippedInShadow ? "LEFT OUT" : "mirrored", s.hasDs ? "bound" : "none",
         h.pso, h.rs, h.sc.left, h.sc.top, h.sc.right, h.sc.bottom, h.stencil, h.vbStride,
         (unsigned long long)h.tab[0], (unsigned long long)h.tab[1], (unsigned long long)h.tab[2], (unsigned long long)h.tab[3], geo);
}
void D12HudTraceReport(char* buf, size_t size) {
    snprintf(buf, size, "ui draws: %llu into the back buffer after the scene on the game's lists (scene draws %llu) | right-eye lists: %llu mirrored, %llu left out, %llu had no right-eye list | HudDepthStencil %d",
             (unsigned long long)s_uiGame.exchange(0), (unsigned long long)s_uiFirst.exchange(0), (unsigned long long)s_uiMirrored.exchange(0), (unsigned long long)s_uiSkipped.exchange(0), (unsigned long long)s_uiNoShadow.exchange(0), g_hudDepth);
    { size_t k = strlen(buf); snprintf(buf + k, size - k, " | world marks (WorldMarks %d): %llu draws kept in the eye pictures (%llu of them in later lists) in %llu frames; eye pictures taken late: %llu at the end of the first list, %llu in later lists, %llu of the scene alone; last distance %.1f, right eye moved %.1f px",
                                        g_worldMarks, (unsigned long long)s_markDraws.exchange(0), (unsigned long long)s_markLateDraws.exchange(0), (unsigned long long)s_markFrames.exchange(0), (unsigned long long)s_markLate.exchange(0), (unsigned long long)s_markRecopies.exchange(0), (unsigned long long)s_sceneOnly.exchange(0), s_markDist.load(), s_markShift.load()); }
}
void D12HudOnClose(void* cl) {
    HudList& m = t_hl;
    if (m.cl != cl) return;
    if ((m.opener || m.late) && !m.hud && !m.copied && !m.gaveAway && m.bb && (m.marks || (g_worldMarks && m.opener && m.draws >= 1 && g_d12Hud == 1 && g_config.hudLayer)))   // marks (or the scene alone), no HUD draw, the back buffer still a render target
        if (ID3D12GraphicsCommandList5* sh = D12Shadow((ID3D12GraphicsCommandList*)cl)) MarkSceneCopies((ID3D12GraphicsCommandList*)cl, sh, m, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET);
    t_hl = HudList{};
}
void D12HudOnReset(void* cl) { D12WrapOnReset(cl); if (t_hl.cl == cl) t_hl = HudList{}; std::lock_guard<std::mutex> l(g_hlMu); g_listSet.erase(cl); }
void D12HudOnExecute(void* cl) { std::lock_guard<std::mutex> l(g_hlMu); auto it = g_listSet.find(cl); if (it != g_listSet.end()) { g_frameSet = it->second.set; g_frameAfr = it->second.afr; } }
// Alternate-eye mode, after D12BridgeFrame: this frame's UI picture (bridge-device texture), if the frame had one.
bool D12HudTakeAfr(ID3D11Texture2D** hud) { std::lock_guard<std::mutex> l(g_hlMu); if (!g_afrSnap) return false; *hud = g_afrSnap->snap11; g_afrSnap = nullptr; return true; }
std::atomic<uint64_t> g_xrAfrTick{0};   // GetTickCount64 of the last alternate-eye frame handed to the headset (xr_runtime.cpp)
// Present, after the right-eye pass: this frame's pictures without UI and the UI picture (bridge-device textures).
bool D12HudTake(ID3D11Texture2D** left, ID3D11Texture2D** right, ID3D11Texture2D** hud) {
    HudSet* set = nullptr;
    { std::lock_guard<std::mutex> l(g_hlMu); set = g_frameAfr ? nullptr : g_frameSet; g_frameSet = nullptr; g_frameAfr = false; }
    if (!set || !g_bCtx || g_d12Hud != 1) return false;
    g_bCtx->CopyResource(set->hudSnap, set->hud11);
    *left = set->scene11[0]; *right = set->scene11[1]; *hud = set->hudSnap; s_hudFrames++;
    return true;
}
void D12HudDiscard() { std::lock_guard<std::mutex> l(g_hlMu); g_frameSet = nullptr; g_frameAfr = false; }
void D12HudReport(char* buf, size_t size) {
    snprintf(buf, size, "d12 hud: frames with a UI layer %llu, UI starts found while recording %llu (%llu in alternate-eye mode, %llu lists with UI only), later back-buffer binds redirected %llu, back-buffer binds %llu",
             (unsigned long long)s_hudFrames.exchange(0), (unsigned long long)s_hudBounds.exchange(0), (unsigned long long)s_hudAfr.exchange(0), (unsigned long long)s_hudLate.exchange(0), (unsigned long long)s_hudRebinds.exchange(0), (unsigned long long)s_bbBinds.exchange(0));
}

// The game's render thread, before it submits lists of the NEXT frame (and before a resize): the right-eye pass of
// the frame before must be finished on the GPU first - the game reuses and frees what that pass still reads.
// Waiting here instead of in Present lets the game record its next frame while the GPU draws the right eye.
void D12BridgeWaitPending() {
    UINT64 v = g_pendingWait.exchange(0, std::memory_order_acq_rel);
    if (!v || !g_fence12 || !g_evt || g_fence12->GetCompletedValue() >= v) return;
    LARGE_INTEGER tw; QueryPerformanceCounter(&tw);
    g_fence12->SetEventOnCompletion(v, g_evt);
    if (WaitForSingleObject(g_evt, 1000) != WAIT_OBJECT_0) s_waitTimeouts++;
    s_waitMs += MsSince(tw);
}

// ---- shadow maps only once ----------------------------------------------------------------------------------------
// Depth-only passes into targets that are not the scene's size are shadow maps (and similar view-independent
// depth): the game's own pass has just drawn them, and 6 cm of eye distance changes nothing in them. In the
// shadow lists their clears and draws are left out, everything else (states, transitions) stays.
int g_skipShadows = 1;   // config D12SkipShadows
namespace {
struct DsvInfo { UINT64 w; UINT h; };
std::shared_mutex g_dsvMu; std::unordered_map<SIZE_T, DsvInfo> g_dsvMap;
struct SkipList { void* cl = nullptr; bool skip = false; };
thread_local SkipList t_sk;
std::atomic<uint64_t> s_skipDraws{0}, s_skipClears{0};
typedef void(STDMETHODCALLTYPE* PFN_CreateDSV)(ID3D12Device*, ID3D12Resource*, const D3D12_DEPTH_STENCIL_VIEW_DESC*, D3D12_CPU_DESCRIPTOR_HANDLE);
PFN_CreateDSV o_CreateDSV = nullptr;
void STDMETHODCALLTYPE hk_CreateDSV(ID3D12Device* d, ID3D12Resource* r, const D3D12_DEPTH_STENCIL_VIEW_DESC* desc, D3D12_CPU_DESCRIPTOR_HANDLE h) {
    o_CreateDSV(d, r, desc, h);
    D12DepthOnCreateDSV(r, h.ptr);
    DsvInfo inf{}; if (r) { D3D12_RESOURCE_DESC rd = r->GetDesc(); inf.w = rd.Width; inf.h = rd.Height; }
    std::unique_lock<std::shared_mutex> l(g_dsvMu);
    if (r) g_dsvMap[h.ptr] = inf; else g_dsvMap.erase(h.ptr);
}
bool ShadowTarget(D3D12_CPU_DESCRIPTOR_HANDLE h) {
    DsvInfo inf{};
    { std::shared_lock<std::shared_mutex> l(g_dsvMu); auto it = g_dsvMap.find(h.ptr); if (it == g_dsvMap.end()) return false; inf = it->second; }
    unsigned rw = 0, rh = 0; D12RenderSize(&rw, &rh);
    if (!rw || inf.w < 512 || inf.h < 512) return false;
    if (inf.w == rw && inf.h == rh) return false;                                   // the scene's own depth
    if (inf.w == g_bbW && inf.h == g_bbH) return false;                             // output-size depth (UI masks, after the upscale)
    // A shadow map is square or has power-of-two sides (4096x4096 here). Anything else is a scene depth buffer of a
    // size the mod does not know as "the render size": in the character creator the game draws the scene at
    // 3840x3191 while its size constant says 5150x4280 - its depth pre-pass was left out of the right eye and
    // everything drawn with "depth equal" after it (skin) was missing there (headset test of 0.10.20).
    auto p2 = [](UINT64 v) { return v && !(v & (v - 1)); };
    if (inf.w != inf.h && !(p2(inf.w) && p2(inf.h))) return false;
    return true;
}
} // namespace
void D12ShadowHookDevice(ID3D12Device* d) {
    static std::atomic<bool> done{false};
    if (!d || done.exchange(true)) return;
    Hook(VtableEntry(d, 21), (void*)hk_CreateDSV, (void**)&o_CreateDSV, "ID3D12Device::CreateDepthStencilView");
}
void D12ShadowOnSetRT(void* cl, UINT n, const D3D12_CPU_DESCRIPTOR_HANDLE* ds) {
    t_sk.cl = cl; t_sk.skip = g_skipShadows && n == 0 && ds && ShadowTarget(*ds);
}
bool D12ShadowSkip(void* cl) { if (t_sk.cl != cl || !t_sk.skip) return false; s_skipDraws++; return true; }
bool D12ShadowSkipClear(D3D12_CPU_DESCRIPTOR_HANDLE h) { if (!g_skipShadows || !ShadowTarget(h)) return false; s_skipClears++; return true; }
void D12ShadowOnClose(void* cl) { if (t_sk.cl == cl) t_sk = SkipList{}; }
void D12ShadowReport(char* buf, size_t size) { snprintf(buf, size, "d12 shadows once: %llu draws and %llu clears left out of the right-eye lists", (unsigned long long)s_skipDraws.exchange(0), (unsigned long long)s_skipClears.exchange(0)); }

// Texture + format behind a render-target descriptor (grass map, dx12_probe.cpp).
bool D12RtvInfo(D3D12_CPU_DESCRIPTOR_HANDLE h, void** res, unsigned* fmt, UINT64* w, UINT* ht) {
    std::shared_lock<std::shared_mutex> l(g_rtvMu); auto it = g_rtvMap.find(h.ptr); if (it == g_rtvMap.end()) return false;
    *res = it->second.res; *fmt = (unsigned)it->second.fmt; *w = it->second.w; *ht = it->second.h; return true;
}
// Size of the texture behind a render-target descriptor (0 if unknown).
bool D12RtvSize(D3D12_CPU_DESCRIPTOR_HANDLE h, UINT64* w, UINT* ht) {
    std::shared_lock<std::shared_mutex> l(g_rtvMu); auto it = g_rtvMap.find(h.ptr); if (it == g_rtvMap.end()) return false; *w = it->second.w; *ht = it->second.h; return true;
}

void D12StreamCopy(uint8_t* dst, const uint8_t* src, size_t n) { StreamCopy(dst, src, n); }

// ---- survey: which textures does the game copy every frame (previous-frame / history textures)? -------------------
// Config D12CopyLog = N: watch N frames, then log every (destination <- source) texture copy with sizes and rate.
int g_copyLog = 0;
namespace {
struct CopyEnt { ID3D12Resource* d; ID3D12Resource* s; D3D12_RESOURCE_DESC dd, sd; uint64_t n; };
std::mutex g_copyMu; std::vector<CopyEnt> g_copies; int g_copyFrames = 0;
}
void D12CopyNote(ID3D12Resource* d, ID3D12Resource* s) {
    D12WrapNoteCopy(d, s);
    if (g_copyLog <= 0 || !d || !s) return;
    std::lock_guard<std::mutex> l(g_copyMu);
    for (auto& e : g_copies) if (e.d == d && e.s == s) { e.n++; return; }
    if (g_copies.size() >= 200) return;
    CopyEnt e{ d, s, d->GetDesc(), s->GetDesc(), 1 };
    if (e.dd.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D) return;
    g_copies.push_back(e);
}
void D12CopyLogFrame() {
    if (g_copyLog <= 0) return;
    g_copyFrames++;
    if (--g_copyLog > 0) return;
    std::lock_guard<std::mutex> l(g_copyMu);
    LOGI("d12 copies: %zu different texture copies in %d frames (destination <- source):", g_copies.size(), g_copyFrames);
    for (auto& e : g_copies)
        LOGI("d12 copies:   %p %llux%u fmt %d flags %x  <-  %p %llux%u fmt %d flags %x%s | %.2f per frame", (void*)e.d, (unsigned long long)e.dd.Width, e.dd.Height, (int)e.dd.Format, (unsigned)e.dd.Flags,
             (void*)e.s, (unsigned long long)e.sd.Width, e.sd.Height, (int)e.sd.Format, (unsigned)e.sd.Flags, e.sd.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER ? " (buffer)" : "", double(e.n) / (g_copyFrames ? g_copyFrames : 1));
    g_copies.clear(); g_copyFrames = 0;
}

// ---- test hook "d12texdump.now": write the data the game uploads into its float / byte data textures --------------
bool D12ViewLookup(UINT64 va, UINT64* base, UINT64* size, uint8_t** cpu);
namespace { std::atomic<int> g_texDump{0}; }
void D12TexDumpArm() { std::wstring p = ModDir() + L"\\d12texdump.now"; if (GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES) { DeleteFileW(p.c_str()); g_texDump.store(8); LOGI("d12 texdump: armed (next 8 uploads into textures)"); } }
void D12CopyDump(const D3D12_TEXTURE_COPY_LOCATION* d, const D3D12_TEXTURE_COPY_LOCATION* s) {
    if (g_texDump.load(std::memory_order_relaxed) <= 0 || !d || !s || !d->pResource || !s->pResource) return;
    if (d->Type != D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX || s->Type != D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT) return;
    int k = g_texDump.fetch_sub(1); if (k <= 0) return;
    const auto& fp = s->PlacedFootprint; const size_t bytes = size_t(fp.Footprint.RowPitch) * fp.Footprint.Height;
    UINT64 base = 0, size = 0; uint8_t* cpu = nullptr; const UINT64 va = s->pResource->GetGPUVirtualAddress() + fp.Offset;
    if (!D12ViewLookup(va, &base, &size, &cpu) || !cpu || va + bytes > base + size || bytes > (64u << 20)) { LOGI("d12 texdump: upload %ux%u fmt %d: source not readable", fp.Footprint.Width, fp.Footprint.Height, (int)fp.Footprint.Format); return; }
    wchar_t name[160]; swprintf(name, 160, L"\\texdump_%d_%ux%u_fmt%d_pitch%u.bin", 8 - k, fp.Footprint.Width, fp.Footprint.Height, (int)fp.Footprint.Format, fp.Footprint.RowPitch);
    std::vector<uint8_t> tmp(bytes); D12StreamCopy(tmp.data(), cpu + (va - base), bytes);
    HANDLE h = CreateFileW((ModDir() + name).c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
    if (h != INVALID_HANDLE_VALUE) { DWORD w = 0; WriteFile(h, tmp.data(), (DWORD)bytes, &w, nullptr); CloseHandle(h); }
    LOGI("d12 texdump: wrote %ux%u fmt %d (%zu bytes) into texture %p, source offset %llu in a %llu-byte buffer", fp.Footprint.Width, fp.Footprint.Height, (int)fp.Footprint.Format, bytes, (void*)d->pResource, (unsigned long long)(va - base), (unsigned long long)size);
}

} // namespace so6vr
