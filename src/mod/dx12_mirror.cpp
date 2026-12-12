// DX12 two-pass stereo, plan B (re-executing the game's own lists is impossible: the engine resets them before the
// Present). Every call the game makes on a command list is made a second time on a "shadow" list of the mod. The
// shadows are separate objects from a pool; they are executed at Present as the right-eye pass, in the game's own
// submission order. Constant-buffer addresses in the shadow point into the mod's twins of the game's buffers,
// which get the patched (right-eye) data at Present - so the game's data is never touched and nothing waits for
// the GPU.
#include "dx12_mirror.h"
#include <atomic>
#include <mutex>
#include <shared_mutex>
#include <unordered_map>
#include <algorithm>
#include "hook_util.h"
#include "log.h"

namespace so6vr {

thread_local int t_d12Mirror = 0;
// Test switch (config D12Test): 1 = record the shadow lists but never execute them; 2 = execute them without the
// redirection to the twins (the right eye is then a plain second copy of the left); 0 = normal.
int g_d12Test = 0;
void D12DepthOnBarrier(void* cl, UINT n, const D3D12_RESOURCE_BARRIER* b); void D12HudOnBarrier(void* cl, UINT n, const D3D12_RESOURCE_BARRIER* b); void D12HistOnBarrier(void* cl, UINT n, const D3D12_RESOURCE_BARRIER* b);
void D12CopyNote(ID3D12Resource* d, ID3D12Resource* s); void D12CopyDump(const D3D12_TEXTURE_COPY_LOCATION* d, const D3D12_TEXTURE_COPY_LOCATION* s);
uint64_t D12ViewRangeGen(); bool D12ShadowSkipClear(D3D12_CPU_DESCRIPTOR_HANDLE h);
int D12HudNotePso(void* cl, void* p); int D12HudNoteRootSig(void* cl, void* p); int D12HudNoteScissor(void* cl, UINT n, const D3D12_RECT* r); int D12HudNoteStencil(void* cl, UINT r);
int D12HudNoteVb(void* cl, UINT slot, UINT n, const D3D12_VERTEX_BUFFER_VIEW* v); int D12HudNoteIb(void* cl, const D3D12_INDEX_BUFFER_VIEW* v); int D12HudNoteTable(void* cl, UINT i, D3D12_GPU_DESCRIPTOR_HANDLE hnd);   // dx12_bridge.cpp (UI draw trace)
std::atomic<uint64_t> s_twinStale{0};

void GpuRetire(IUnknown* obj);   // gpu_safety.cpp (0.10.54): freed 5 s + 30 presents later
namespace {

struct Shadow {
    ID3D12GraphicsCommandList* list = nullptr; ID3D12GraphicsCommandList5* list5 = nullptr; ID3D12CommandAllocator* alloc = nullptr;
    bool bad = false; bool closed = true; bool needsClose = false; UINT64 doneVal = 0;   // closed: not recording (a fresh or recycled list is closed)   // may be reused once the fence has passed doneVal
};
std::atomic<bool> g_on{false};
std::mutex g_mu;
std::unordered_map<void*, Shadow*> g_cur;       // game list -> the shadow being recorded / closed and not executed
std::vector<Shadow*> g_pool;                    // free
std::vector<Shadow*> g_busy;                    // executed, waiting for the GPU
std::unordered_map<void*, bool> g_everReset;    // game lists that have been reset at least once (not static)
struct Call { std::vector<ID3D12CommandList*> lists; std::vector<Shadow*> shadows; };
std::vector<Call> g_calls; bool g_callsBroken = false; ID3D12CommandQueue* g_callsQueue = nullptr;   // g_callsQueue: where the collected lists ran
 std::atomic<bool> g_newFrame{false};
std::vector<Shadow*> g_taken; std::vector<ID3D12CommandList*> g_takenStatic;
ID3D12Fence* g_fence = nullptr;
ID3D12Device* g_dev = nullptr;
std::atomic<uint64_t> s_created{0}, s_recorded{0}, s_noShadowLists{0}, s_staticLists{0}, s_brokenFrames{0}, s_discarded{0};
thread_local void* t_cl = nullptr; thread_local Shadow* t_sh = nullptr; thread_local uint64_t t_gen = 0;
std::atomic<uint64_t> g_gen{1};   // bumped whenever g_cur changes: per-thread caches are checked against it

// LOCK RULE (0.10.42): g_mu is never held across a call into D3D12. The driver takes its own lock inside such calls, and
// it also calls hooked command-list methods itself while holding that lock (stall report of 0.10.41, user's PC: the game
// -> GFSDK Aftermath -> driver -> ResourceBarrier -> this file's hook, waiting for g_mu; another thread held g_mu in
// D12MirrorOnClose and waited inside the driver's Close) = every recording thread stuck, picture frozen with the sound
// running on. Seen mid-play and (very likely the same) twice at 60 - 66 % of the world load.
// So: lists are closed / created / released outside the lock; a shadow that goes back to the pool still open is closed
// by the thread that takes it out again (needsClose), before its Reset.
UINT64 FenceDone() { ID3D12Fence* f = nullptr; { std::lock_guard<std::mutex> l(g_mu); f = g_fence; } return f ? f->GetCompletedValue() : ~0ull; }
Shadow* AcquirePooled(UINT64 done) {   // g_mu held; no D3D calls
    for (size_t i = 0; i < g_busy.size();) { if (g_busy[i]->doneVal <= done) { g_pool.push_back(g_busy[i]); g_busy.erase(g_busy.begin() + i); } else ++i; }
    if (!g_pool.empty()) { Shadow* s = g_pool.back(); g_pool.pop_back(); return s; }
    return nullptr;
}
Shadow* CreateShadow(ID3D12GraphicsCommandList* like) {   // g_mu NOT held
    ID3D12Device* dev = nullptr;
    { std::lock_guard<std::mutex> l(g_mu); dev = g_dev; }
    if (!dev) { like->GetDevice(__uuidof(ID3D12Device), (void**)&dev); if (!dev) return nullptr;
                std::lock_guard<std::mutex> l(g_mu); if (!g_dev) g_dev = dev; else { ID3D12Device* extra = dev; dev = g_dev; extra->Release(); } }
    Shadow* s = new Shadow();
    ++t_d12Mirror;
    HRESULT hr = dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, __uuidof(ID3D12CommandAllocator), (void**)&s->alloc);
    if (SUCCEEDED(hr)) hr = dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, s->alloc, nullptr, __uuidof(ID3D12GraphicsCommandList), (void**)&s->list);
    if (SUCCEEDED(hr) && s->list) { s->list->Close(); s->list->QueryInterface(__uuidof(ID3D12GraphicsCommandList5), (void**)&s->list5); }
    --t_d12Mirror;
    if (FAILED(hr) || !s->list || !s->list5) { LOGE("d12 mirror: could not create a shadow list (0x%08lx, list5 %p)", hr, (void*)s->list5); delete s; return nullptr; }
    s->closed = true; s_created++;
    return s;
}
void Recycle(Shadow* s, UINT64 doneVal) { if (!s->closed) s->needsClose = true; s->closed = true; s->doneVal = doneVal; if (doneVal) g_busy.push_back(s); else g_pool.push_back(s); }   // g_mu held; no D3D calls

// ---- twins of the game's constant buffers ---------------------------------------------------------------------
struct Twin { UINT64 va, size; const uint8_t* gameCpu; ID3D12Resource* res; uint8_t* cpu; UINT64 twinVa; };
std::shared_mutex g_tmu; std::vector<Twin> g_twins;   // sorted by va
std::atomic<uint64_t> g_twinGen{1}, s_twinBytes{0}, s_twinFail{0};

} // namespace

// From dx12_view.cpp: the game buffer an address lies in.
void D12ViewNoteBind(void* cl, UINT64 va);
bool D12ViewLookup(UINT64 va, UINT64* base, UINT64* size, uint8_t** cpu);

D3D12_GPU_VIRTUAL_ADDRESS D12Twin(D3D12_GPU_VIRTUAL_ADDRESS va) {
    if (!va || g_d12Test == 2) return va;
    thread_local Twin last{}; thread_local uint64_t lastGen = 0, lastRGen = 0;
    const uint64_t gen = g_twinGen.load(std::memory_order_acquire), rgen = D12ViewRangeGen();
    if (lastGen == gen && lastRGen == rgen && last.size && va >= last.va && va < last.va + last.size) return last.twinVa + (va - last.va);
    // The game's buffer at this address NOW. The game frees and re-creates its upload buffers (every resize, and
    // now and then): a twin made for an earlier buffer at the same address has the wrong size and the wrong CPU
    // pointer - binding it reads outside the twin or stale data (tests 215 / 216: white picture, crash).
    UINT64 base = 0, size = 0; uint8_t* cpu = nullptr;
    if (!D12ViewLookup(va, &base, &size, &cpu)) return va;
    {   std::shared_lock<std::shared_mutex> l(g_tmu);
        auto it = std::upper_bound(g_twins.begin(), g_twins.end(), va, [](UINT64 v, const Twin& t) { return v < t.va; });
        if (it != g_twins.begin()) { --it; if (it->va == base && it->size == size && it->gameCpu == cpu) { last = *it; lastGen = gen; lastRGen = rgen; return it->twinVa + (va - base); } }
    }
    if (!g_dev || size > (64u << 20)) return va;
    Twin t{}; t.va = base; t.size = size; t.gameCpu = cpu;
    D3D12_HEAP_PROPERTIES hp{}; hp.Type = D3D12_HEAP_TYPE_UPLOAD;
    D3D12_RESOURCE_DESC rd{}; rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; rd.Width = size; rd.Height = 1; rd.DepthOrArraySize = 1; rd.MipLevels = 1; rd.SampleDesc.Count = 1; rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    void* p = nullptr;
    ++t_d12Mirror;
    HRESULT hr = g_dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, __uuidof(ID3D12Resource), (void**)&t.res);
    if (SUCCEEDED(hr) && t.res) hr = t.res->Map(0, nullptr, &p);
    --t_d12Mirror;
    if (FAILED(hr) || !p) { s_twinFail++; if (t.res) t.res->Release(); return va; }
    t.cpu = (uint8_t*)p; t.twinVa = t.res->GetGPUVirtualAddress();
    memcpy(t.cpu, cpu, size);   // start as a copy: anything the patch does not rewrite is at least the game's data
    std::unique_lock<std::shared_mutex> l(g_tmu);
    auto it = std::lower_bound(g_twins.begin(), g_twins.end(), base, [](const Twin& a, UINT64 v) { return a.va < v; });
    if (it != g_twins.end() && it->va == base && it->size == size && it->gameCpu == cpu) { UINT64 r = it->twinVa + (va - base); l.unlock(); t.res->Release(); return r; }   // another thread was faster
    // stale twins of buffers that are gone (overlapping this one): out of the table. A list recorded earlier may still
    // run on the GPU, so they are not released at once: 0.10.54 hands them to the GPU guard (5 s + 30 presents). Before
    // 0.10.54 they were never freed - a leak on every resize, when the game re-creates its upload buffers.
    std::vector<ID3D12Resource*> stale;
    if (it != g_twins.begin()) { auto pv = it - 1; if (pv->va + pv->size > base) { s_twinStale++; stale.push_back(pv->res); s_twinBytes -= pv->size; it = g_twins.erase(pv); } }
    while (it != g_twins.end() && it->va < base + size) { s_twinStale++; stale.push_back(it->res); s_twinBytes -= it->size; it = g_twins.erase(it); }
    g_twins.insert(it, t); s_twinBytes += size; g_twinGen.fetch_add(1, std::memory_order_release);
    l.unlock();
    for (ID3D12Resource* r : stale) GpuRetire(r);   // outside the lock (lock rule above)
    return t.twinVa + (va - base);
}

bool D12TwinWrite(const uint8_t* gameCpu, const uint8_t* data, size_t bytes) {
    std::shared_lock<std::shared_mutex> l(g_tmu);
    for (auto& t : g_twins) if (gameCpu >= t.gameCpu && gameCpu + bytes <= t.gameCpu + t.size) { memcpy(t.cpu + (gameCpu - t.gameCpu), data, bytes); return true; }
    return false;
}

const uint8_t* D12TwinPeek(const uint8_t* gameCpu) {
    std::shared_lock<std::shared_mutex> l(g_tmu);
    for (auto& t : g_twins) if (gameCpu >= t.gameCpu && gameCpu < t.gameCpu + t.size) return t.cpu + (gameCpu - t.gameCpu);
    return nullptr;
}

void D12MirrorEnable(bool on) { if (g_on.exchange(on) != on) LOGI("d12 mirror: %s", on ? "recording shadow lists (two-pass stereo)" : "off"); }
bool D12MirrorEnabled() { return g_on.load(std::memory_order_relaxed); }

ID3D12GraphicsCommandList5* D12Shadow(ID3D12GraphicsCommandList* cl) {
    if (!g_on.load(std::memory_order_relaxed)) return nullptr;
    uint64_t gen = g_gen.load(std::memory_order_acquire);
    if (t_cl == cl && t_gen == gen) return t_sh ? t_sh->list5 : nullptr;
    std::lock_guard<std::mutex> l(g_mu);
    auto it = g_cur.find(cl);
    t_cl = cl; t_gen = gen; t_sh = (it != g_cur.end() && !it->second->closed) ? it->second : nullptr;
    return t_sh ? t_sh->list5 : nullptr;
}

void D12MirrorOnReset(ID3D12GraphicsCommandList* cl, ID3D12PipelineState* pso) {
    Shadow* s = nullptr;
    const bool want = g_on.load() && cl->GetType() == D3D12_COMMAND_LIST_TYPE_DIRECT;
    const UINT64 done = want ? FenceDone() : 0;
    {   std::lock_guard<std::mutex> l(g_mu);
        g_everReset[cl] = true;
        auto it = g_cur.find(cl);
        if (it != g_cur.end()) { Recycle(it->second, 0); s_discarded++; g_cur.erase(it); }   // recorded but never executed
        if (want) { s = AcquirePooled(done); if (s) g_cur[cl] = s; }
        g_gen.fetch_add(1, std::memory_order_release);
    }
    if (want && !s) { s = CreateShadow(cl); if (s) { std::lock_guard<std::mutex> l(g_mu); g_cur[cl] = s; g_gen.fetch_add(1, std::memory_order_release); } }
    if (s) { ++t_d12Mirror; if (s->needsClose) { s->list->Close(); s->needsClose = false; }
        HRESULT h1 = s->alloc->Reset(); HRESULT h2 = s->list->Reset(s->alloc, pso); --t_d12Mirror; s->bad = FAILED(h1) || FAILED(h2); s->closed = false; s_recorded++;
        g_gen.fetch_add(1, std::memory_order_release);
        if (s->bad) { static std::atomic<int> n{0}; if (n++ < 20) LOGE("d12 mirror: Reset of a shadow list failed (allocator 0x%08lx, list 0x%08lx)", h1, h2); } }
}

void D12MirrorOnClose(ID3D12GraphicsCommandList* cl) {
    Shadow* s = nullptr;
    {   std::lock_guard<std::mutex> l(g_mu);
        auto it = g_cur.find(cl);
        if (it == g_cur.end() || it->second->closed) return;
        s = it->second; s->closed = true;   // from here on nothing is mirrored into it (D12Shadow); the Close itself runs outside the lock
        g_gen.fetch_add(1, std::memory_order_release);
    }
    ++t_d12Mirror; HRESULT hr = s->list->Close(); --t_d12Mirror;
    if (FAILED(hr)) { s->bad = true; static std::atomic<int> n{0}; if (n++ < 20) LOGE("d12 mirror: Close of a shadow list failed (0x%08lx) - its frame gets no right eye", hr); }
}
void D12MirrorNewFrame() { g_newFrame = true; }
// The game's frame queue changed (off-screen wrapper follow, dx12_bridge.cpp): the lists collected so far ran on the OLD
// queue - possibly the swap chain's, with copies into its buffers - and must not be replayed on the new one (session 3:
// replaying the wrapper's copy list on the game's queue removed the device). The right eye skips this one frame.
void D12MirrorDiscardFrame() { std::lock_guard<std::mutex> l(g_mu); g_callsBroken = true; }

void D12MirrorOnExecute(ID3D12CommandQueue* q, UINT n, ID3D12CommandList* const* lists, bool swapchainQueue) {
    std::vector<ID3D12CommandList*> drop; struct Dropper { std::vector<ID3D12CommandList*>& v; ~Dropper() { for (auto* x : v) x->Release(); } } dropper{drop};   // released after the lock (declared first)
    std::lock_guard<std::mutex> l(g_mu);
    if (swapchainQueue && g_newFrame.exchange(false)) {
        for (auto& c : g_calls) for (size_t k = 0; k < c.shadows.size(); ++k) { if (c.shadows[k]) Recycle(c.shadows[k], 0); else drop.push_back(c.lists[k]); }
        g_calls.clear(); g_callsBroken = false;
    }
    if (swapchainQueue) { if (g_calls.empty()) g_callsQueue = q; else if (g_callsQueue != q) g_callsBroken = true; }
    Call c;
    for (UINT i = 0; i < n; ++i) {
        auto it = g_cur.find(lists[i]);
        if (it != g_cur.end() && it->second->closed) {
            if (swapchainQueue) { if (it->second->bad) g_callsBroken = true; c.lists.push_back(it->second->list); c.shadows.push_back(it->second); }
            else Recycle(it->second, 0);
            g_cur.erase(it);
        } else if (swapchainQueue) {
            // A list recorded without a shadow. Never reset = a one-off list (uploads while loading): it must NOT be
            // executed again (test 204: the game crashed when the world loaded - such lists refer to resources the
            // game frees right after) and the right eye does not need it. Reset before = mirroring started in the
            // middle of its recording: this frame has no complete right eye.
            if (g_everReset.find(lists[i]) == g_everReset.end()) s_staticLists++;
            else { g_callsBroken = true; s_noShadowLists++; }
        }
    }
    if (swapchainQueue && !c.lists.empty() && g_calls.size() < 64) g_calls.push_back(std::move(c));
    g_gen.fetch_add(1, std::memory_order_release);
}

// The queue the collected frame ran on (the right-eye pass replays it on that queue only).
ID3D12CommandQueue* D12MirrorFrameQueue() { std::lock_guard<std::mutex> l(g_mu); return g_callsQueue; }
bool D12MirrorTakeFrame(std::vector<std::vector<ID3D12CommandList*>>& calls) {
    std::lock_guard<std::mutex> l(g_mu);
    calls.clear();
    bool ok = g_on.load() && !g_callsBroken && !g_calls.empty();
    for (auto& c : g_calls) { if (ok) calls.push_back(c.lists); for (size_t k = 0; k < c.shadows.size(); ++k) { if (c.shadows[k]) g_taken.push_back(c.shadows[k]); else g_takenStatic.push_back(c.lists[k]); } }
    if (!ok && (g_callsBroken || g_calls.empty())) s_brokenFrames++;
    g_calls.clear(); g_callsBroken = false;
    return ok;
}

void D12MirrorFrameDone(ID3D12Fence* fence, UINT64 value) {
    std::vector<ID3D12CommandList*> drop;
    {   std::lock_guard<std::mutex> l(g_mu);
        if (fence && !g_fence) { g_fence = fence; g_fence->AddRef(); }
        for (Shadow* s : g_taken) Recycle(s, fence ? value : 0);
        g_taken.clear();
        drop.swap(g_takenStatic);
    }
    for (auto* l2 : drop) l2->Release();   // outside the lock
}

void D12MirrorReport(char* buf, size_t size) {
    size_t pool, busy, cur, tw; { std::lock_guard<std::mutex> l(g_mu); pool = g_pool.size(); busy = g_busy.size(); cur = g_cur.size(); } { std::shared_lock<std::shared_mutex> l(g_tmu); tw = g_twins.size(); }
    snprintf(buf, size, "d12 mirror: %s | shadow lists created %llu (free %zu, on the GPU %zu, recording %zu), recordings %llu, discarded unexecuted %llu | executed lists without shadow %llu, one-off lists left out %llu, incomplete frames %llu | twins %zu (%llu MB, %llu failed)",
             g_on.load() ? "on" : "off", (unsigned long long)s_created.load(), pool, busy, cur, (unsigned long long)s_recorded.exchange(0), (unsigned long long)s_discarded.exchange(0),
             (unsigned long long)s_noShadowLists.exchange(0), (unsigned long long)s_staticLists.exchange(0), (unsigned long long)s_brokenFrames.exchange(0), tw, (unsigned long long)(s_twinBytes.load() >> 20), (unsigned long long)s_twinFail.load());
    { size_t n = strlen(buf); snprintf(buf + n, size - n, ", %llu replaced after the game re-created a buffer", (unsigned long long)s_twinStale.load()); }
}

// ---- the command-list methods the probe / view hooks do not cover: pass through + mirror ---------------------
namespace {
typedef ID3D12GraphicsCommandList CL;
#define HK(slot, name, ret, params, args, shadowCall) \
    typedef ret(STDMETHODCALLTYPE* PFN_##name) params; PFN_##name o_##name = nullptr; \
    ret STDMETHODCALLTYPE hk_##name params { o_##name args; if (!t_d12Mirror) D12_MIRROR(c, shadowCall); }

HK(11, ClearState, void, (CL* c, ID3D12PipelineState* p), (c, p), ClearState(p))
HK(15, CopyBufferRegion, void, (CL* c, ID3D12Resource* d, UINT64 dof, ID3D12Resource* s, UINT64 sof, UINT64 n), (c, d, dof, s, sof, n), CopyBufferRegion(d, dof, s, sof, n))
HK(16, CopyTextureRegion, void, (CL* c, const D3D12_TEXTURE_COPY_LOCATION* d, UINT x, UINT y, UINT z, const D3D12_TEXTURE_COPY_LOCATION* s, const D3D12_BOX* b), (c, d, x, y, z, s, b), CopyTextureRegion((D12CopyNote(d && d->Type == D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX ? d->pResource : nullptr, s ? s->pResource : nullptr), D12CopyDump(d, s), d), x, y, z, s, b))
HK(18, CopyTiles, void, (CL* c, ID3D12Resource* t, const D3D12_TILED_RESOURCE_COORDINATE* sc, const D3D12_TILE_REGION_SIZE* rs, ID3D12Resource* b, UINT64 off, D3D12_TILE_COPY_FLAGS f), (c, t, sc, rs, b, off, f), CopyTiles(t, sc, rs, b, off, f))
HK(19, ResolveSubresource, void, (CL* c, ID3D12Resource* d, UINT ds, ID3D12Resource* s, UINT ss, DXGI_FORMAT f), (c, d, ds, s, ss, f), ResolveSubresource(d, ds, s, ss, f))
HK(20, IASetPrimitiveTopology, void, (CL* c, D3D12_PRIMITIVE_TOPOLOGY t), (c, t), IASetPrimitiveTopology(t))
HK(22, RSSetScissorRects, void, (CL* c, UINT n, const D3D12_RECT* r), (c, n, r), RSSetScissorRects((D12HudNoteScissor(c, n, r), n), r))
HK(23, OMSetBlendFactor, void, (CL* c, const FLOAT* f), (c, f), OMSetBlendFactor(f))
HK(24, OMSetStencilRef, void, (CL* c, UINT r), (c, r), OMSetStencilRef((D12HudNoteStencil(c, r), r)))
HK(25, SetPipelineState, void, (CL* c, ID3D12PipelineState* p), (c, p), SetPipelineState((D12HudNotePso(c, p), p)))
typedef void(STDMETHODCALLTYPE* PFN_ResourceBarrier)(CL* c, UINT n, const D3D12_RESOURCE_BARRIER* b); PFN_ResourceBarrier o_ResourceBarrier = nullptr;
void STDMETHODCALLTYPE hk_ResourceBarrier(CL* c, UINT n, const D3D12_RESOURCE_BARRIER* b) {
    o_ResourceBarrier(c, n, b);
    if (t_d12Mirror) return;
    if (n && b) D12HudOnBarrier(c, n, b);   // (which list opens the back buffer: UI layer, dx12_bridge.cpp)
    if (n && b) D12HistOnBarrier(c, n, b);   // (per-eye temporal pictures, dx12_hist.cpp)
    if (n && b) D12DepthOnBarrier(c, n, b);   // (state of the scene depth, dx12_depth.cpp)
    D12_MIRROR(c, ResourceBarrier(n, b));
}
HK(27, ExecuteBundle, void, (CL* c, ID3D12GraphicsCommandList* b), (c, b), ExecuteBundle(b))
HK(28, SetDescriptorHeaps, void, (CL* c, UINT n, ID3D12DescriptorHeap* const* h), (c, n, h), SetDescriptorHeaps(n, h))
HK(29, SetComputeRootSignature, void, (CL* c, ID3D12RootSignature* r), (c, r), SetComputeRootSignature(r))
HK(30, SetGraphicsRootSignature, void, (CL* c, ID3D12RootSignature* r), (c, r), SetGraphicsRootSignature((D12HudNoteRootSig(c, r), r)))
HK(31, SetComputeRootDescriptorTable, void, (CL* c, UINT i, D3D12_GPU_DESCRIPTOR_HANDLE h), (c, i, h), SetComputeRootDescriptorTable(i, h))
HK(32, SetGraphicsRootDescriptorTable, void, (CL* c, UINT i, D3D12_GPU_DESCRIPTOR_HANDLE h), (c, i, h), SetGraphicsRootDescriptorTable((D12HudNoteTable(c, i, h), i), h))
HK(33, SetComputeRoot32BitConstant, void, (CL* c, UINT i, UINT d, UINT o), (c, i, d, o), SetComputeRoot32BitConstant(i, d, o))
HK(34, SetGraphicsRoot32BitConstant, void, (CL* c, UINT i, UINT d, UINT o), (c, i, d, o), SetGraphicsRoot32BitConstant(i, d, o))
HK(35, SetComputeRoot32BitConstants, void, (CL* c, UINT i, UINT n, const void* d, UINT o), (c, i, n, d, o), SetComputeRoot32BitConstants(i, n, d, o))
HK(36, SetGraphicsRoot32BitConstants, void, (CL* c, UINT i, UINT n, const void* d, UINT o), (c, i, n, d, o), SetGraphicsRoot32BitConstants(i, n, d, o))
HK(37, SetComputeRootConstantBufferView, void, (CL* c, UINT i, D3D12_GPU_VIRTUAL_ADDRESS a), (c, i, a), SetComputeRootConstantBufferView(i, (D12ViewNoteBind(c, a), D12Twin(a))))
HK(39, SetComputeRootShaderResourceView, void, (CL* c, UINT i, D3D12_GPU_VIRTUAL_ADDRESS a), (c, i, a), SetComputeRootShaderResourceView(i, a))
HK(40, SetGraphicsRootShaderResourceView, void, (CL* c, UINT i, D3D12_GPU_VIRTUAL_ADDRESS a), (c, i, a), SetGraphicsRootShaderResourceView(i, a))
HK(41, SetComputeRootUnorderedAccessView, void, (CL* c, UINT i, D3D12_GPU_VIRTUAL_ADDRESS a), (c, i, a), SetComputeRootUnorderedAccessView(i, a))
HK(42, SetGraphicsRootUnorderedAccessView, void, (CL* c, UINT i, D3D12_GPU_VIRTUAL_ADDRESS a), (c, i, a), SetGraphicsRootUnorderedAccessView(i, a))
typedef void(STDMETHODCALLTYPE* PFN_IASetIndexBuffer)(CL*, const D3D12_INDEX_BUFFER_VIEW*); PFN_IASetIndexBuffer o_IASetIndexBuffer = nullptr;
void STDMETHODCALLTYPE hk_IASetIndexBuffer(CL* c, const D3D12_INDEX_BUFFER_VIEW* v) { o_IASetIndexBuffer(c, v); if (!t_d12Mirror) { D12HudNoteIb(c, v); D12_MIRROR(c, IASetIndexBuffer(v)); } }   // (noted on every list: world marks, dx12_bridge.cpp)
typedef void(STDMETHODCALLTYPE* PFN_IASetVertexBuffers)(CL*, UINT, UINT, const D3D12_VERTEX_BUFFER_VIEW*); PFN_IASetVertexBuffers o_IASetVertexBuffers = nullptr;
void STDMETHODCALLTYPE hk_IASetVertexBuffers(CL* c, UINT s, UINT n, const D3D12_VERTEX_BUFFER_VIEW* v) { o_IASetVertexBuffers(c, s, n, v); if (!t_d12Mirror) { D12HudNoteVb(c, s, n, v); D12_MIRROR(c, IASetVertexBuffers(s, n, v)); } }
HK(45, SOSetTargets, void, (CL* c, UINT s, UINT n, const D3D12_STREAM_OUTPUT_BUFFER_VIEW* v), (c, s, n, v), SOSetTargets(s, n, v))
typedef void(STDMETHODCALLTYPE* PFN_ClearDepthStencilView)(CL* c, D3D12_CPU_DESCRIPTOR_HANDLE h, D3D12_CLEAR_FLAGS f, FLOAT d, UINT8 s, UINT n, const D3D12_RECT* r); PFN_ClearDepthStencilView o_ClearDepthStencilView = nullptr;
void STDMETHODCALLTYPE hk_ClearDepthStencilView(CL* c, D3D12_CPU_DESCRIPTOR_HANDLE h, D3D12_CLEAR_FLAGS f, FLOAT d, UINT8 s, UINT n, const D3D12_RECT* r) {
    o_ClearDepthStencilView(c, h, f, d, s, n, r);
    if (!t_d12Mirror && !D12ShadowSkipClear(h)) D12_MIRROR(c, ClearDepthStencilView(h, f, d, s, n, r));   // (shadow maps are drawn once: dx12_bridge.cpp)
}
HK(48, ClearRenderTargetView, void, (CL* c, D3D12_CPU_DESCRIPTOR_HANDLE h, const FLOAT* col, UINT n, const D3D12_RECT* r), (c, h, col, n, r), ClearRenderTargetView(h, col, n, r))
HK(49, ClearUnorderedAccessViewUint, void, (CL* c, D3D12_GPU_DESCRIPTOR_HANDLE g, D3D12_CPU_DESCRIPTOR_HANDLE h, ID3D12Resource* res, const UINT* v, UINT n, const D3D12_RECT* r), (c, g, h, res, v, n, r), ClearUnorderedAccessViewUint(g, h, res, v, n, r))
HK(50, ClearUnorderedAccessViewFloat, void, (CL* c, D3D12_GPU_DESCRIPTOR_HANDLE g, D3D12_CPU_DESCRIPTOR_HANDLE h, ID3D12Resource* res, const FLOAT* v, UINT n, const D3D12_RECT* r), (c, g, h, res, v, n, r), ClearUnorderedAccessViewFloat(g, h, res, v, n, r))
HK(51, DiscardResource, void, (CL* c, ID3D12Resource* res, const D3D12_DISCARD_REGION* r), (c, res, r), DiscardResource(res, r))
HK(52, BeginQuery, void, (CL* c, ID3D12QueryHeap* h, D3D12_QUERY_TYPE t, UINT i), (c, h, t, i), BeginQuery(h, t, i))
HK(53, EndQuery, void, (CL* c, ID3D12QueryHeap* h, D3D12_QUERY_TYPE t, UINT i), (c, h, t, i), EndQuery(h, t, i))
HK(54, ResolveQueryData, void, (CL* c, ID3D12QueryHeap* h, D3D12_QUERY_TYPE t, UINT s, UINT n, ID3D12Resource* d, UINT64 o), (c, h, t, s, n, d, o), ResolveQueryData(h, t, s, n, d, o))
HK(55, SetPredication, void, (CL* c, ID3D12Resource* b, UINT64 o, D3D12_PREDICATION_OP op), (c, b, o, op), SetPredication(b, o, op))
HK(56, SetMarker, void, (CL* c, UINT m, const void* d, UINT s), (c, m, d, s), SetMarker(m, d, s))
HK(57, BeginEvent, void, (CL* c, UINT m, const void* d, UINT s), (c, m, d, s), BeginEvent(m, d, s))
HK(58, EndEvent, void, (CL* c), (c), EndEvent())
HK(62, OMSetDepthBounds, void, (CL* c, FLOAT a, FLOAT b), (c, a, b), OMSetDepthBounds(a, b))
HK(64, ResolveSubresourceRegion, void, (CL* c, ID3D12Resource* d, UINT ds, UINT x, UINT y, ID3D12Resource* s, UINT ss, D3D12_RECT* r, DXGI_FORMAT f, D3D12_RESOLVE_MODE m), (c, d, ds, x, y, s, ss, r, f, m), ResolveSubresourceRegion(d, ds, x, y, s, ss, r, f, m))
HK(66, WriteBufferImmediate, void, (CL* c, UINT n, const D3D12_WRITEBUFFERIMMEDIATE_PARAMETER* p, const D3D12_WRITEBUFFERIMMEDIATE_MODE* m), (c, n, p, m), WriteBufferImmediate(n, p, m))
HK(68, BeginRenderPass, void, (CL* c, UINT n, const D3D12_RENDER_PASS_RENDER_TARGET_DESC* rt, const D3D12_RENDER_PASS_DEPTH_STENCIL_DESC* ds, D3D12_RENDER_PASS_FLAGS f), (c, n, rt, ds, f), BeginRenderPass(n, rt, ds, f))
HK(69, EndRenderPass, void, (CL* c), (c), EndRenderPass())
HK(77, RSSetShadingRate, void, (CL* c, D3D12_SHADING_RATE r, const D3D12_SHADING_RATE_COMBINER* cb), (c, r, cb), RSSetShadingRate(r, cb))
HK(78, RSSetShadingRateImage, void, (CL* c, ID3D12Resource* i), (c, i), RSSetShadingRateImage(i))
#undef HK
} // namespace

void D12MirrorHookRest(ID3D12GraphicsCommandList* gl) {
    void** vt = *reinterpret_cast<void***>(gl);
    ID3D12GraphicsCommandList5* l5 = nullptr; bool has5 = SUCCEEDED(gl->QueryInterface(__uuidof(ID3D12GraphicsCommandList5), (void**)&l5)) && l5;
    void** vt5 = has5 ? *reinterpret_cast<void***>(l5) : nullptr;
    int n = 0, fail = 0;
#define DO(slot, name) do { void** v = (slot >= 60) ? vt5 : vt; if (v) { if (HookEx(v[slot], (void*)hk_##name, (void**)&o_##name, #name) == HookResult::Failed) fail++; else n++; } } while (0)
    DO(11, ClearState); DO(15, CopyBufferRegion); DO(16, CopyTextureRegion); DO(18, CopyTiles); DO(19, ResolveSubresource); DO(20, IASetPrimitiveTopology);
    DO(22, RSSetScissorRects); DO(23, OMSetBlendFactor); DO(24, OMSetStencilRef); DO(25, SetPipelineState); DO(26, ResourceBarrier); DO(27, ExecuteBundle);
    DO(28, SetDescriptorHeaps); DO(29, SetComputeRootSignature); DO(30, SetGraphicsRootSignature); DO(31, SetComputeRootDescriptorTable); DO(32, SetGraphicsRootDescriptorTable);
    DO(33, SetComputeRoot32BitConstant); DO(34, SetGraphicsRoot32BitConstant); DO(35, SetComputeRoot32BitConstants); DO(36, SetGraphicsRoot32BitConstants);
    DO(37, SetComputeRootConstantBufferView); DO(39, SetComputeRootShaderResourceView); DO(40, SetGraphicsRootShaderResourceView);
    DO(41, SetComputeRootUnorderedAccessView); DO(42, SetGraphicsRootUnorderedAccessView); DO(43, IASetIndexBuffer); DO(44, IASetVertexBuffers); DO(45, SOSetTargets);
    DO(47, ClearDepthStencilView); DO(48, ClearRenderTargetView); DO(49, ClearUnorderedAccessViewUint); DO(50, ClearUnorderedAccessViewFloat); DO(51, DiscardResource);
    DO(52, BeginQuery); DO(53, EndQuery); DO(54, ResolveQueryData); DO(55, SetPredication); DO(56, SetMarker); DO(57, BeginEvent); DO(58, EndEvent);
    DO(62, OMSetDepthBounds); DO(64, ResolveSubresourceRegion); DO(66, WriteBufferImmediate); DO(68, BeginRenderPass); DO(69, EndRenderPass); DO(77, RSSetShadingRate); DO(78, RSSetShadingRateImage);
#undef DO
    if (l5) l5->Release();
    LOGI("d12 mirror: %d more command-list methods hooked (%d failed; list5 interface %s). NOT mirrored: ray tracing, meta commands, AtomicCopy, sample positions, view instancing.", n, fail, has5 ? "present" : "MISSING");
}

} // namespace so6vr
