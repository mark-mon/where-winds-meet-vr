// DX12 two-pass stereo: the game's frame-to-frame ("temporal") pictures per eye.
//
// The game keeps pictures from one frame to the next: the shadow / lighting denoiser's history, the previous depth,
// its own anti-aliasing history. Each lives in a PAIR of textures used in turn: frame N reads A and writes B,
// frame N+1 reads B and writes A. The right eye is the same frame drawn again - it read the same A and wrote the
// same B, so after a frame B held the RIGHT eye's result and the next frame's LEFT eye continued from it. Both
// eyes shared one history although their pictures differ by the parallax: next to anything close (characters) the
// accumulated shadows / lighting of one eye were the other eye's, slightly displaced. (Headset tests of 0.10.14-
// 0.10.19: "the back of his shirt is shadowed in one eye", "the shadow at the girl's feet". Not in alternate-eye
// mode: there the game's own re-projection takes the eye change as camera movement.)
//
// Found without knowing the passes: such a texture enters a writable state only every OTHER frame (the resource
// barriers show it). For each one the mod keeps two copies, L and R, and between the passes of a frame:
//   after the left pass (before the right one):  written this frame -> save it as L;  not written -> load R into it
//   after the right pass:                        written this frame -> save it as R, load L back
// so each eye reads what the same eye wrote a frame ago.
#include <windows.h>
#include <d3d12.h>
#include <atomic>
#include <mutex>
#include <shared_mutex>
#include <unordered_map>
#include <vector>
#include "log.h"
#include "dx12_mirror.h"

namespace so6vr {
void D12ExecuteRaw(ID3D12CommandQueue* q, ID3D12CommandList* cl);
int g_d12History = 1;   // config D12History: 0 off, 1 find the textures and report only (default since 0.10.20), 2 per-eye copies

void GpuRetire(IUnknown* obj);   // gpu_safety.cpp (0.10.54): freed 5 s + 30 presents later
namespace {
struct Tr { ID3D12Resource* r; UINT before, after; bool sub; };
struct ListB { std::mutex m; std::vector<Tr> v; };
std::shared_mutex g_lm; std::unordered_map<void*, ListB*> g_lists;
ListB* Of(void* cl, bool create) {
    { std::shared_lock<std::shared_mutex> l(g_lm); auto it = g_lists.find(cl); if (it != g_lists.end()) return it->second; }
    if (!create) return nullptr;
    std::unique_lock<std::shared_mutex> l(g_lm); ListB*& e = g_lists[cl]; if (!e) e = new ListB(); return e;
}
struct Res { UINT state = 0; uint32_t wmask = 0; uint64_t lastWrite = 0, lastSeen = 0; bool cur = false, present = false, refused = false, held = false, haveR = false, said = false;
             ID3D12Resource* L = nullptr; ID3D12Resource* R = nullptr; D3D12_RESOURCE_DESC d{}; };
std::mutex g_rm; std::unordered_map<ID3D12Resource*, Res> g_res; uint64_t g_frame = 0;
struct Act { ID3D12Resource* x; ID3D12Resource* L; ID3D12Resource* R; UINT state; bool written, haveR; };
std::vector<Act> g_acts;
ID3D12CommandAllocator* g_al[2] = {}; ID3D12GraphicsCommandList* g_cl[2] = {};
std::atomic<uint64_t> s_swaps{0}, s_bytes{0};
const UINT kWrite = D3D12_RESOURCE_STATE_RENDER_TARGET | D3D12_RESOURCE_STATE_UNORDERED_ACCESS | D3D12_RESOURCE_STATE_DEPTH_WRITE;

bool SafeDesc(ID3D12Resource* r, D3D12_RESOURCE_DESC* d) { __try { r->AddRef(); *d = r->GetDesc(); return true; } __except (EXCEPTION_EXECUTE_HANDLER) { return false; } }
void Bar(ID3D12GraphicsCommandList* c, ID3D12Resource* r, UINT a, UINT b) {
    if (a == b) return; D3D12_RESOURCE_BARRIER x{}; x.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION; x.Transition.pResource = r; x.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    x.Transition.StateBefore = (D3D12_RESOURCE_STATES)a; x.Transition.StateAfter = (D3D12_RESOURCE_STATES)b; c->ResourceBarrier(1, &x);
}
uint64_t Bytes(const D3D12_RESOURCE_DESC& d) { return uint64_t(d.Width) * d.Height * d.DepthOrArraySize * 8; }   // (rough: for the report only)
}

void D12HistOnBarrier(void* cl, UINT n, const D3D12_RESOURCE_BARRIER* b) {
    if (!g_d12History) return;
    ListB* l = Of(cl, true); std::lock_guard<std::mutex> k(l->m);
    for (UINT i = 0; i < n; ++i) {
        if (b[i].Type != D3D12_RESOURCE_BARRIER_TYPE_TRANSITION || !b[i].Transition.pResource || (b[i].Flags & D3D12_RESOURCE_BARRIER_FLAG_BEGIN_ONLY)) continue;
        if (l->v.size() < 4096) l->v.push_back(Tr{ b[i].Transition.pResource, (UINT)b[i].Transition.StateBefore, (UINT)b[i].Transition.StateAfter, b[i].Transition.Subresource != D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES && b[i].Transition.Subresource != 0 });
    }
}
void D12HistOnReset(void* cl) { if (ListB* l = Of(cl, false)) { std::lock_guard<std::mutex> k(l->m); l->v.clear(); } }
void D12HistOnExecute(void* cl) {
    if (!g_d12History) return;
    ListB* l = Of(cl, false); if (!l) return;
    std::lock_guard<std::mutex> k(l->m); if (l->v.empty()) return;
    std::lock_guard<std::mutex> k2(g_rm);
    for (auto& t : l->v) { Res& r = g_res[t.r]; r.state = t.after; r.lastSeen = g_frame; if (t.after & kWrite) r.cur = true; if (t.before == 0 || t.after == 0 || t.sub) r.present = true; }   // (back buffers, and textures whose parts are in different states: not handled)
}

// Present, before the right eye: close the frame's book-keeping and decide what to copy for it.
void D12HistFrameEnd(ID3D12Device* dev, bool twoPass) {
    if (!g_d12History) return;
    std::lock_guard<std::mutex> k(g_rm);
    ++g_frame; g_acts.clear();
    int tracked = 0, pairs = 0; uint64_t mem = 0;
    for (auto it = g_res.begin(); it != g_res.end();) {
        Res& r = it->second; ID3D12Resource* x = it->first;
        const bool written = r.cur; r.cur = false; r.wmask = (r.wmask << 1) | (written ? 1u : 0u); if (written) r.lastWrite = g_frame;
        const uint32_t m = r.wmask & 0xFFFu; const bool alt = m == 0x555u || m == 0xAAAu;
        if (r.held && g_frame - r.lastWrite > 30) {   // no longer in use (resize, effect off): let go
            LOGI("d12 history: texture %p (%llux%u format %d) is no longer written: per-eye copies released", (void*)x, (unsigned long long)r.d.Width, r.d.Height, (int)r.d.Format);
            GpuRetire(r.L); GpuRetire(r.R); r.L = r.R = nullptr; x->Release(); r.held = false; r.haveR = false;   // 0.10.54: through the GPU guard
        }
        if (!r.held && g_frame - r.lastSeen > 300) { it = g_res.erase(it); continue; }
        if (alt && !r.held && !r.refused && !r.present && dev) {
            D3D12_RESOURCE_DESC d{};
            if (!SafeDesc(x, &d)) { r.refused = true; }
            else {
                const bool ok = (d.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D || d.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D) && d.SampleDesc.Count == 1 && d.MipLevels == 1 && d.Width >= 64 && d.Height >= 8 &&
                                !((d.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) && d.Width == d.Height);   // (square depth: a shadow map refreshed every other frame - the same for both eyes)
                r.d = d;
                if (ok && g_d12History >= 2) {
                    D3D12_HEAP_PROPERTIES hp{}; hp.Type = D3D12_HEAP_TYPE_DEFAULT;
                    HRESULT h1 = dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, __uuidof(ID3D12Resource), (void**)&r.L);
                    HRESULT h2 = dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, __uuidof(ID3D12Resource), (void**)&r.R);
                    if (FAILED(h1) || FAILED(h2)) { if (r.L) r.L->Release(); if (r.R) r.R->Release(); r.L = r.R = nullptr; }
                }
                if (r.L && r.R) { r.held = true; r.haveR = false; }
                else { x->Release(); if (!ok || g_d12History >= 2) r.refused = true; else { if (r.said) { ++it; tracked++; continue; } r.said = true; } }
                LOGI("d12 history: texture %p is written every other frame: %llux%u, %u mips, array %u, format %d, flags 0x%x, state now 0x%x -> %s", (void*)x, (unsigned long long)d.Width, d.Height, (unsigned)d.MipLevels, (unsigned)d.DepthOrArraySize, (int)d.Format, (unsigned)d.Flags, r.state,
                     r.held ? "kept per eye" : (ok ? (g_d12History >= 2 ? "copies could not be created" : "reported only (D12History = 1)") : "left alone (not a plain 2D picture, or a square depth map)"));
            }
        }
        if (r.held) { pairs++; mem += 2 * Bytes(r.d); if (twoPass && g_d12History >= 2) g_acts.push_back(Act{ x, r.L, r.R, r.state, written, r.haveR }); if (written && twoPass && g_d12History >= 2) r.haveR = true; }
        tracked++; ++it;
    }
    static DWORD t0 = 0; DWORD now = GetTickCount();
    if (now - t0 >= 5000) { t0 = now; LOGI("d12 history: %d textures seen in barriers, %d kept per eye (about %llu MB), %llu per-eye copies in the last interval", tracked, pairs, (unsigned long long)(mem >> 20), (unsigned long long)s_swaps.exchange(0)); }
}

// phase 0: after the game's (left-eye) lists, before the right eye's. phase 1: after the right eye's lists.
void D12HistSwap(ID3D12CommandQueue* q, ID3D12Device* dev, int phase) {
    if (g_d12History < 2 || g_acts.empty() || !q || !dev) return;
    if (!g_al[phase]) {
        if (FAILED(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, __uuidof(ID3D12CommandAllocator), (void**)&g_al[phase]))) return;
        if (FAILED(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, g_al[phase], nullptr, __uuidof(ID3D12GraphicsCommandList), (void**)&g_cl[phase]))) { g_al[phase]->Release(); g_al[phase] = nullptr; return; }
        g_cl[phase]->Close();
    }
    struct NoMirror { NoMirror() { ++t_d12Mirror; } ~NoMirror() { --t_d12Mirror; } } noMirror;
    if (FAILED(g_al[phase]->Reset()) || FAILED(g_cl[phase]->Reset(g_al[phase], nullptr))) return;
    ID3D12GraphicsCommandList* c = g_cl[phase]; const UINT CS = D3D12_RESOURCE_STATE_COPY_SOURCE, CD = D3D12_RESOURCE_STATE_COPY_DEST; int n = 0;
    for (auto& a : g_acts) {
        if (phase == 0) {
            if (a.written) { Bar(c, a.x, a.state, CS); c->CopyResource(a.L, a.x); Bar(c, a.x, CS, a.state); n++; }
            else if (a.haveR) { Bar(c, a.R, CD, CS); Bar(c, a.x, a.state, CD); c->CopyResource(a.x, a.R); Bar(c, a.x, CD, a.state); Bar(c, a.R, CS, CD); n++; }
        } else if (a.written) {
            Bar(c, a.x, a.state, CS); c->CopyResource(a.R, a.x);
            Bar(c, a.L, CD, CS); Bar(c, a.x, CS, CD); c->CopyResource(a.x, a.L); Bar(c, a.x, CD, a.state); Bar(c, a.L, CS, CD); n += 2;
        }
    }
    if (FAILED(c->Close())) return;
    if (n) { D12ExecuteRaw(q, c); s_swaps += n; }
}
} // namespace so6vr
