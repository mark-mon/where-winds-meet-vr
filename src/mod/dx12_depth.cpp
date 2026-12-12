// DX12, Fast AER: this frame's scene depth for the mod's D3D11 side.
//
// The stereo reconstruction (fast_aer.cpp) needs the depth of the frame that is being presented. The game never hands
// it out, so the mod finds it in the command lists:
//   - CreateDepthStencilView: which resource is behind each depth descriptor;
//   - OMSetRenderTargets + draws: per frame, how many draws went into each depth target. The scene depth is the one of
//     the scene's render size with the most draws;
//   - ResourceBarrier: the state each list leaves that depth in, applied in the order the lists are EXECUTED (the lists
//     are recorded on several threads at once) - so at Present the mod knows the state the depth is in;
//   - Present (the mod's own list, after every list of the frame): depth plane -> buffer -> a shared 8-bit texture that
//     holds the depth's bytes (the route of GOTGVR's recon.cpp: a buffer footprint copy is legal for every depth
//     format, and D3D11 opens shared RGBA8 textures on every driver). fast_aer.cpp puts the bytes back together.
// Nothing is added to the game's own lists.
#include <windows.h>
#include <d3d12.h>
#include <d3d11_4.h>
#include <atomic>
#include <mutex>
#include <shared_mutex>
#include <unordered_map>
#include <vector>
#include <cmath>
#include "log.h"
#include "dx12_mirror.h"

namespace so6vr {

void D12RenderSize(unsigned* w, unsigned* h);
extern unsigned g_bbW, g_bbH;
ID3D11Device1* D12BridgeDev1();
int g_aerWanted = 0;          // Fast AER is the running mode (set every Present by xr_runtime.cpp / dx12_probe.cpp)
int g_aerDepthTrace = 0;      // config FastAerDepthTrace = N: log the depth candidates of the next N frames

void GpuRetire(IUnknown* obj);   // gpu_safety.cpp (0.10.54): freed 5 s + 30 presents later
namespace {

template <typename T> void Rel(T*& p) { if (p) { p->Release(); p = nullptr; } }

struct DsvEnt { ID3D12Resource* res; UINT64 w; UINT h; DXGI_FORMAT fmt; UINT samples; };
std::shared_mutex g_dsvMu; std::unordered_map<SIZE_T, DsvEnt> g_dsv;
std::shared_mutex g_resMu; std::unordered_map<ID3D12Resource*, int> g_depthRes;   // every resource that has a depth view -> its state (-1 unknown)

struct Cand { ID3D12Resource* r; UINT64 w; UINT h; DXGI_FORMAT fmt; unsigned draws, colourDraws; };
std::mutex g_candMu; Cand g_cand[16] = {};

struct Cur { void* cl = nullptr; DsvEnt e{}; bool on = false, colour = false; unsigned draws = 0; };
thread_local Cur t_cur;

void FlushCur() {
    if (t_cur.on && t_cur.draws && t_cur.e.res) {
        std::lock_guard<std::mutex> l(g_candMu);
        Cand* free = nullptr; bool done = false;
        for (auto& c : g_cand) {
            if (c.r == t_cur.e.res) { c.draws += t_cur.draws; if (t_cur.colour) c.colourDraws += t_cur.draws; done = true; break; }
            if (!c.r && !free) free = &c;
        }
        if (!done && free) *free = Cand{ t_cur.e.res, t_cur.e.w, t_cur.e.h, t_cur.e.fmt, t_cur.draws, t_cur.colour ? t_cur.draws : 0 };
    }
    t_cur.draws = 0;
}

// per list: the state it leaves each depth resource in (subresource 0 / all)
struct ListStates { std::vector<std::pair<ID3D12Resource*, int>> v; };
thread_local void* t_lsCl = nullptr; thread_local ListStates t_ls;
std::mutex g_lsMu; std::unordered_map<void*, ListStates> g_closedStates;

int DepthFamily(DXGI_FORMAT f) {   // 0 float32, 1 unorm24, 2 unorm16, -1 not a depth format the mod knows
    switch (f) {
    case DXGI_FORMAT_D16_UNORM: case DXGI_FORMAT_R16_TYPELESS: case DXGI_FORMAT_R16_UNORM: return 2;
    case DXGI_FORMAT_D24_UNORM_S8_UINT: case DXGI_FORMAT_R24G8_TYPELESS: case DXGI_FORMAT_R24_UNORM_X8_TYPELESS: return 1;
    case DXGI_FORMAT_D32_FLOAT: case DXGI_FORMAT_R32_TYPELESS: case DXGI_FORMAT_R32_FLOAT: case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
    case DXGI_FORMAT_R32G8X24_TYPELESS: case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS: return 0;
    default: return -1;
    }
}

const int kSlots = 3;
struct Set {
    ID3D12Resource* buf = nullptr; D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
    ID3D12Resource* t12[kSlots] = {}; ID3D11Texture2D* t11[kSlots] = {};
    UINT64 w = 0; UINT h = 0; DXGI_FORMAT fmt = DXGI_FORMAT_UNKNOWN, share = DXGI_FORMAT_R8G8B8A8_UNORM; int decode = 0;
    ULONGLONG retiredAt = 0;
};
Set* g_set = nullptr; std::vector<Set*> g_retired; bool g_setFailed = false;
void FreeSet(Set* s) {   // 0.10.54: the D3D12 side through the GPU guard (copies may still be queued)
    if (!s) return; for (int i = 0; i < kSlots; ++i) { Rel(s->t11[i]); GpuRetire(s->t12[i]); s->t12[i] = nullptr; } GpuRetire(s->buf); s->buf = nullptr; delete s; }

ID3D12Resource* g_chosen = nullptr; D3D12_RESOURCE_DESC g_chosenDesc{}; unsigned g_chosenDraws = 0; int g_chosenMiss = 0;
uint64_t g_frame = 0;
struct Pub { ID3D11Texture2D* t = nullptr; unsigned w = 0, h = 0; int decode = 0; uint64_t frame = 0; };
Pub g_pub; uint64_t g_pubFrame = 0;
std::atomic<uint64_t> s_copies{0}, s_noState{0}, s_noDepth{0}, s_frames{0};

Set* MakeSet(ID3D12Device* d12, const D3D12_RESOURCE_DESC& dd) {
    ID3D11Device1* d11 = D12BridgeDev1(); if (!d11) return nullptr;
    Set* s = new Set(); s->decode = DepthFamily(dd.Format);
    if (s->decode < 0) { LOGW("fast aer: depth format %d is not handled", (int)dd.Format); delete s; return nullptr; }
    if (s->decode == 2) s->share = DXGI_FORMAT_R8G8_UNORM;
    UINT rows = 0; UINT64 rowSize = 0, total = 0;
    D3D12_RESOURCE_DESC one = dd; one.MipLevels = 1;
    d12->GetCopyableFootprints(&one, 0, 1, 0, &s->fp, &rows, &rowSize, &total);
    if (!total) { LOGE("fast aer: no copy footprint for the depth"); delete s; return nullptr; }
    D3D12_HEAP_PROPERTIES hp{}; hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC bd{}; bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; bd.Width = total; bd.Height = 1; bd.DepthOrArraySize = 1;
    bd.MipLevels = 1; bd.SampleDesc.Count = 1; bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    if (FAILED(d12->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COMMON, nullptr, __uuidof(ID3D12Resource), (void**)&s->buf))) {
        LOGE("fast aer: depth copy buffer (%llu bytes) failed", (unsigned long long)total); delete s; return nullptr; }
    s->w = dd.Width; s->h = dd.Height; s->fmt = dd.Format;
    D3D12_RESOURCE_DESC rd{}; rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D; rd.Width = dd.Width; rd.Height = dd.Height; rd.DepthOrArraySize = 1; rd.MipLevels = 1;
    rd.Format = s->share; rd.SampleDesc.Count = 1; rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    for (int i = 0; i < kSlots; ++i) {
        HRESULT hr = d12->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_SHARED, &rd, D3D12_RESOURCE_STATE_COMMON, nullptr, __uuidof(ID3D12Resource), (void**)&s->t12[i]);
        HANDLE th = nullptr;
        if (SUCCEEDED(hr)) hr = d12->CreateSharedHandle(s->t12[i], nullptr, GENERIC_ALL, nullptr, &th);
        if (SUCCEEDED(hr)) hr = d11->OpenSharedResource1(th, __uuidof(ID3D11Texture2D), (void**)&s->t11[i]);
        if (th) CloseHandle(th);
        if (FAILED(hr) || !s->t11[i]) { LOGE("fast aer: shared depth texture %llux%u failed (0x%08lx)", (unsigned long long)dd.Width, dd.Height, hr); FreeSet(s); return nullptr; }
    }
    LOGI("fast aer: depth copies %llux%u, game format %d (%s), footprint format %d row pitch %u", (unsigned long long)dd.Width, dd.Height, (int)dd.Format,
         s->decode == 0 ? "32-bit float" : s->decode == 1 ? "24-bit" : "16-bit", (int)s->fp.Footprint.Format, s->fp.Footprint.RowPitch);
    return s;
}

D3D12_RESOURCE_BARRIER Tr(ID3D12Resource* r, UINT sub, D3D12_RESOURCE_STATES a, D3D12_RESOURCE_STATES b) {
    D3D12_RESOURCE_BARRIER x{}; x.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION; x.Transition.pResource = r; x.Transition.Subresource = sub;
    x.Transition.StateBefore = a; x.Transition.StateAfter = b; return x;
}

} // namespace

// ---- recording threads -----------------------------------------------------------------------------------------
void D12DepthOnCreateDSV(ID3D12Resource* r, SIZE_T handle) {
    if (!r) { std::unique_lock<std::shared_mutex> l(g_dsvMu); g_dsv.erase(handle); return; }
    D3D12_RESOURCE_DESC rd = r->GetDesc();
    { std::unique_lock<std::shared_mutex> l(g_dsvMu); g_dsv[handle] = DsvEnt{ r, rd.Width, rd.Height, rd.Format, rd.SampleDesc.Count }; }
    { std::unique_lock<std::shared_mutex> l(g_resMu); g_depthRes.emplace(r, -1); if (g_depthRes.size() > 4096) g_depthRes.clear(); }
}
void D12DepthOnSetRT(void* cl, UINT n, const D3D12_CPU_DESCRIPTOR_HANDLE* ds) {
    if (!g_aerWanted) { t_cur.on = false; return; }
    if (t_cur.on) FlushCur();
    t_cur.cl = cl; t_cur.on = false;
    if (!ds) return;
    std::shared_lock<std::shared_mutex> l(g_dsvMu);
    auto it = g_dsv.find(ds->ptr); if (it == g_dsv.end()) return;
    t_cur.e = it->second; t_cur.on = true; t_cur.colour = n > 0;
}
void D12DepthOnDraw(void* cl) { if (t_cur.on && t_cur.cl == cl) t_cur.draws++; }
void D12DepthOnBarrier(void* cl, UINT n, const D3D12_RESOURCE_BARRIER* b) {
    for (UINT i = 0; i < n; ++i) {
        if (b[i].Type != D3D12_RESOURCE_BARRIER_TYPE_TRANSITION) continue;
        const UINT sub = b[i].Transition.Subresource;
        if (sub != D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES && sub != 0) continue;
        ID3D12Resource* r = b[i].Transition.pResource;
        { std::shared_lock<std::shared_mutex> l(g_resMu); if (g_depthRes.find(r) == g_depthRes.end()) continue; }
        if (t_lsCl != cl) { t_lsCl = cl; t_ls.v.clear(); }
        bool done = false; for (auto& p : t_ls.v) if (p.first == r) { p.second = (int)b[i].Transition.StateAfter; done = true; break; }
        if (!done) t_ls.v.emplace_back(r, (int)b[i].Transition.StateAfter);
    }
}
void D12DepthOnReset(void* cl) { if (t_cur.cl == cl) { t_cur.on = false; t_cur.draws = 0; } if (t_lsCl == cl) { t_lsCl = nullptr; t_ls.v.clear(); } }
void D12DepthOnClose(void* cl) {
    if (t_cur.cl == cl) { if (t_cur.on) FlushCur(); t_cur.on = false; t_cur.cl = nullptr; }
    if (t_lsCl == cl) {
        if (!t_ls.v.empty()) { std::lock_guard<std::mutex> l(g_lsMu); g_closedStates[cl] = std::move(t_ls); if (g_closedStates.size() > 4096) g_closedStates.clear(); }
        t_ls.v.clear(); t_lsCl = nullptr;
    }
}
void D12DepthOnExecute(void* cl) {
    ListStates s;
    { std::lock_guard<std::mutex> l(g_lsMu); auto it = g_closedStates.find(cl); if (it == g_closedStates.end()) return; s = std::move(it->second); g_closedStates.erase(it); }
    std::unique_lock<std::shared_mutex> l(g_resMu);
    for (auto& p : s.v) { auto it = g_depthRes.find(p.first); if (it != g_depthRes.end()) it->second = p.second; }
}

// ---- render thread, Present --------------------------------------------------------------------------------------
// Choose the frame's scene depth and make the copies for it. Before the back-buffer copy of this Present.
void D12DepthPick(ID3D12Device* d12) {
    g_frame++;
    for (size_t i = 0; i < g_retired.size();) { if (GetTickCount64() - g_retired[i]->retiredAt > 3000) { FreeSet(g_retired[i]); g_retired.erase(g_retired.begin() + i); } else i++; }
    Cand cands[16];
    { std::lock_guard<std::mutex> l(g_candMu); memcpy(cands, g_cand, sizeof(cands)); memset(g_cand, 0, sizeof(g_cand)); }
    if (!g_aerWanted || !d12) {
        if (g_chosen) { GpuRetire(g_chosen); g_chosen = nullptr; g_chosenDraws = 0; }   // 0.10.54: may be the last reference to the game's depth
        return;
    }
    s_frames++;
    unsigned rw = 0, rh = 0; D12RenderSize(&rw, &rh);
    const float a = g_bbH ? (float)g_bbW / g_bbH : 1.f;
    Cand best{}; bool chosenSeen = false; int bestRank = -1;
    for (auto& c : cands) {
        if (!c.r) continue;
        if (c.r == g_chosen) chosenSeen = true;
        if (DepthFamily(c.fmt) < 0) continue;
        const float ca = c.h ? (float)c.w / c.h : 0.f;
        const bool exact = rw && c.w == rw && c.h == rh;
        const bool shape = fabsf(ca - a) < 0.03f * a && c.w >= (UINT64)g_bbW * 3 / 10 && c.w <= (UINT64)g_bbW + 64;
        if (!exact && !shape) continue;
        const int rank = exact ? 1 : 0;
        if (rank > bestRank || (rank == bestRank && c.draws > best.draws)) { best = c; bestRank = rank; }
    }
    if (g_aerDepthTrace > 0) {
        g_aerDepthTrace--;
        for (auto& c : cands) if (c.r) {
            int st = -1; { std::shared_lock<std::shared_mutex> l(g_resMu); auto it = g_depthRes.find(c.r); if (it != g_depthRes.end()) st = it->second; }
            LOGI("fast aer: depth candidate %p %llux%u format %d: %u draws (%u with colour targets), state 0x%x%s | render size %ux%u, back buffer %ux%u",
                 (void*)c.r, (unsigned long long)c.w, c.h, (int)c.fmt, c.draws, c.colourDraws, st, c.r == best.r ? "  <- the scene depth" : "", rw, rh, g_bbW, g_bbH);
        }
    }
    if (best.r && best.r != g_chosen && (!g_chosen || !chosenSeen || best.draws > g_chosenDraws * 3 / 2)) {
        GpuRetire(g_chosen); g_chosen = nullptr;   // 0.10.54: a copy from it may still be queued
        g_chosen = best.r; g_chosen->AddRef(); g_chosenDesc = g_chosen->GetDesc(); g_chosenMiss = 0;
        LOGI("fast aer: scene depth %p %llux%u format %d, %u samples (%u draws a frame)", (void*)best.r, (unsigned long long)best.w, best.h, (int)best.fmt, g_chosenDesc.SampleDesc.Count, best.draws);
    }
    if (best.r && best.r == g_chosen) { g_chosenDraws = best.draws; g_chosenMiss = 0; }
    else if (g_chosen && ++g_chosenMiss > 120) { LOGI("fast aer: the scene depth is gone"); GpuRetire(g_chosen); g_chosen = nullptr; g_chosenDraws = 0; }
    if (!g_chosen || g_chosenDesc.SampleDesc.Count != 1) return;
    if (!g_set || g_set->w != g_chosenDesc.Width || g_set->h != g_chosenDesc.Height || g_set->fmt != g_chosenDesc.Format) {
        if (g_setFailed && g_set == nullptr && (g_frame % 600) != 0) return;
        Set* n = MakeSet(d12, g_chosenDesc);
        if (g_set) { g_set->retiredAt = GetTickCount64(); g_retired.push_back(g_set); }
        g_set = n; g_setFailed = n == nullptr;
    }
}
// On the mod's own list at Present (after every list of the frame, hooks passing through): this frame's depth.
void D12DepthCopy(ID3D12GraphicsCommandList* l) {
    g_pub.t = nullptr;
    if (!g_aerWanted || !g_chosen || !g_set || !l) { if (g_aerWanted) s_noDepth++; return; }
    if (g_chosenMiss > 0) { s_noDepth++; return; }   // not drawn into in this frame (a menu, a movie): no depth of this frame
    int st = -1; { std::shared_lock<std::shared_mutex> lk(g_resMu); auto it = g_depthRes.find(g_chosen); if (it != g_depthRes.end()) st = it->second; }
    if (st < 0) { s_noState++; return; }
    Set* s = g_set; const int k = int(g_frame % kSlots);
    const D3D12_RESOURCE_STATES cur = (D3D12_RESOURCE_STATES)st;
    const bool move = cur != D3D12_RESOURCE_STATE_COPY_SOURCE;
    D3D12_RESOURCE_BARRIER b[3]; int n = 0;
    if (move) b[n++] = Tr(g_chosen, 0, cur, D3D12_RESOURCE_STATE_COPY_SOURCE);
    b[n++] = Tr(s->buf, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
    l->ResourceBarrier(n, b);
    D3D12_TEXTURE_COPY_LOCATION src{}, dst{};
    src.pResource = g_chosen; src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; src.SubresourceIndex = 0;
    dst.pResource = s->buf; dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT; dst.PlacedFootprint = s->fp;
    l->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    n = 0;
    if (move) b[n++] = Tr(g_chosen, 0, D3D12_RESOURCE_STATE_COPY_SOURCE, cur);
    b[n++] = Tr(s->buf, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE);
    b[n++] = Tr(s->t12[k], D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
    l->ResourceBarrier(n, b);
    D3D12_TEXTURE_COPY_LOCATION bs{}, td{};
    bs.pResource = s->buf; bs.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT; bs.PlacedFootprint = s->fp; bs.PlacedFootprint.Footprint.Format = s->share;   // the same bytes, read as RGBA8 / RG8
    td.pResource = s->t12[k]; td.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; td.SubresourceIndex = 0;
    l->CopyTextureRegion(&td, 0, 0, 0, &bs, nullptr);
    b[0] = Tr(s->t12[k], D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON);
    b[1] = Tr(s->buf, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
    l->ResourceBarrier(2, b);
    g_pub.t = s->t11[k]; g_pub.w = (unsigned)s->w; g_pub.h = s->h; g_pub.decode = s->decode; g_pub.frame = g_frame;
    s_copies++;
}
// D3D11 side, after the bridge's wait for this Present's copies: the depth of the frame being presented (bytes).
bool D12DepthTake(ID3D11Texture2D** t, unsigned* w, unsigned* h, int* decode) {
    if (!g_pub.t || g_pub.frame != g_frame) return false;
    *t = g_pub.t; *w = g_pub.w; *h = g_pub.h; *decode = g_pub.decode; return true;
}
void D12DepthReport() {
    uint64_t f = s_frames.exchange(0); if (!f) return;
    LOGI("fast aer depth: %llu frames, %llu depth copies (%llu frames without a scene depth, %llu with its state unknown)",
         (unsigned long long)f, (unsigned long long)s_copies.exchange(0), (unsigned long long)s_noDepth.exchange(0), (unsigned long long)s_noState.exchange(0));
}

} // namespace so6vr
