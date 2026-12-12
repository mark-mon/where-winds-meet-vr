// DX12 version, stage 3 (first part): find the frame's camera in the constants the game binds.
// In D3D11 the mod reads the per-view block (96 rows: c0-c3 view-projection, c18 camera position, c20 = render size
// marker W, H, 1/W, 1/H) from the constant "rings" at Map time. D3D12 has no such call: the game writes into
// persistently mapped upload buffers. So:
//   - D3D12CreateDevice is hooked; on the new device ID3D12Resource::Map is hooked: every buffer the game maps is
//     noted with its GPU address range and CPU pointer;
//   - SetGraphicsRootConstantBufferView on the command lists gives the GPU address of each bound constant block;
//     the address is looked up, and blocks that carry the size marker are per-view blocks.
// This part only observes and logs (which blocks, which camera positions, per frame).
#include <windows.h>
#include <d3d12.h>
#include <atomic>
#include <cmath>
#include <mutex>
#include <shared_mutex>
#include <vector>
#include <unordered_set>
#include <unordered_map>
#include <algorithm>
#include <thread>
#include <condition_variable>
#include "hook_util.h"
#include "log.h"
#include "safe_mem.h"
#include "dx12_mirror.h"

namespace so6vr {
extern int g_d12Test;

namespace {

struct Range { UINT64 va, size; uint8_t* cpu; void* res; };
std::shared_mutex g_rmu; std::vector<Range> g_ranges;   // sorted by va
std::unordered_set<void*> g_resSet;                       // the buffers in g_ranges (g_rmu)
std::atomic<uint64_t> g_rangeGen{1}, s_released{0};
std::atomic<uint64_t> s_maps{0}, s_bufMaps{0}, s_cbv{0}, s_cbvKnown{0}, s_viewHits{0}, s_readFail{0};
std::atomic<bool> g_devHooked{false}, g_mapHooked{false}, g_cbvHooked{false};

typedef HRESULT(WINAPI* PFN_D3D12CreateDevice)(IUnknown*, D3D_FEATURE_LEVEL, REFIID, void**);
PFN_D3D12CreateDevice o_CreateDevice = nullptr;
typedef HRESULT(STDMETHODCALLTYPE* PFN_Map)(ID3D12Resource*, UINT, const D3D12_RANGE*, void**);
PFN_Map o_Map = nullptr;
typedef void(STDMETHODCALLTYPE* PFN_SetCBV)(ID3D12GraphicsCommandList*, UINT, D3D12_GPU_VIRTUAL_ADDRESS);
PFN_SetCBV o_SetGfxCBV = nullptr;

void AddRange(UINT64 va, UINT64 size, uint8_t* cpu, void* res) {
    std::unique_lock<std::shared_mutex> l(g_rmu);
    auto it = std::lower_bound(g_ranges.begin(), g_ranges.end(), va, [](const Range& r, UINT64 v) { return r.va < v; });
    // drop older entries this one overlaps (their buffers are gone)
    while (it != g_ranges.end() && it->va < va + size) it = g_ranges.erase(it);
    if (it != g_ranges.begin()) { auto p = it - 1; if (p->va + p->size > va) { it = g_ranges.erase(p); } }
    g_ranges.insert(it, Range{ va, size, cpu, res });
    g_resSet.insert(res);
    g_rangeGen.fetch_add(1, std::memory_order_release);   // (per-thread lookup caches and the twins of replaced buffers are stale now)
}
bool Lookup(UINT64 va, Range& out) {
    thread_local Range last{}; thread_local uint64_t lastGen = 0;
    const uint64_t gen = g_rangeGen.load(std::memory_order_acquire);
    if (lastGen == gen && last.size && va >= last.va && va < last.va + last.size) { out = last; return true; }
    std::shared_lock<std::shared_mutex> l(g_rmu);
    auto it = std::upper_bound(g_ranges.begin(), g_ranges.end(), va, [](UINT64 v, const Range& r) { return v < r.va; });
    if (it == g_ranges.begin()) return false;
    --it;
    if (va >= it->va + it->size) return false;
    out = last = *it; lastGen = gen; return true;
}

// A buffer whose last reference goes away: its memory is unmapped, so its range must go BEFORE anything can read
// it again. (No guarded reads here: this game's crash handler closes the game on any first-chance access
// violation, and VirtualQuery per bind cost 13 ms a frame - test 196 ran at 42 fps instead of 97.)
typedef ULONG(STDMETHODCALLTYPE* PFN_Release)(IUnknown*);
PFN_Release o_Release = nullptr;
ULONG STDMETHODCALLTYPE hk_Release(IUnknown* u) {
    bool tracked = false;
    { std::shared_lock<std::shared_mutex> l(g_rmu); tracked = g_resSet.count(u) != 0; }
    if (!tracked) return o_Release(u);
    // Tracked buffer: take the range out first if this is the last reference (AddRef + Release reads the count).
    std::unique_lock<std::shared_mutex> l(g_rmu);
    u->AddRef(); ULONG c = o_Release(u);          // c = references now, including the one being released
    if (c == 1) {
        for (auto it = g_ranges.begin(); it != g_ranges.end(); ++it) if (it->res == u) { g_ranges.erase(it); break; }
        g_resSet.erase(u); g_rangeGen.fetch_add(1, std::memory_order_release); s_released++;
    }
    l.unlock();               // the final Release may release other objects (nested calls of this hook)
    return o_Release(u);
}

HRESULT STDMETHODCALLTYPE hk_Map(ID3D12Resource* r, UINT sub, const D3D12_RANGE* range, void** data) {
    HRESULT hr = o_Map(r, sub, range, data);
    if (t_d12Mirror) return hr;   // the mod's own buffers
    s_maps++;
    if (SUCCEEDED(hr) && data && *data && sub == 0) {
        D3D12_RESOURCE_DESC d = r->GetDesc();
        if (d.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
            UINT64 va = r->GetGPUVirtualAddress();
            if (va) { AddRange(va, d.Width, (uint8_t*)*data, r); uint64_t n = s_bufMaps++;
                if (n < 12 || (d.Width >= 60000 && n < 400)) LOGI("d12 view: buffer mapped: %p, %llu bytes, gpu %llx, cpu %p (thread %lu)", (void*)r, (unsigned long long)d.Width, (unsigned long long)va, *data, GetCurrentThreadId()); }
        }
    }
    return hr;
}

// ---- per-view blocks seen this frame -----------------------------------------------------------------------
struct ViewSeen { UINT64 va; float cam[3]; float w, h; float vp[16]; UINT root; uint32_t count; DWORD tid; const uint8_t* cpu; };
// Which parts of which buffers a command list bound as constants (lowest and highest bound offset per buffer).
struct BufUse { uint8_t* cpu; UINT64 va, size, lo, hi;
                // Copy of the bound part, taken when the game SUBMITS the lists (D12ViewSnapshot). At Present the game's
                // memory can already hold the next frame: its worker threads record ahead and reuse the pages of a
                // frame the GPU has finished (garbage "views" in the log, single-frame flashes in the right eye).
                std::vector<uint8_t> snap; UINT64 slo = 0, send = 0; bool dirty = true;
                UINT64 nlo = ~UINT64(0);   // 0.10.58: lowest offset bound by lists executed since the last copy (D12SnapIncremental)
              };
// The part of a buffer the right eye needs: from the lowest bound offset to the end of what the highest bind can
// read. A bind names only the start of its block; a block can be as long as 64 KB (skinning palettes, instance
// arrays). The game's constant pages are 64 KB: those are taken to their end. (Before 0.10.19: 8 KB behind the
// highest bind - the rest of a longer last block stayed in the twin as it was frames ago.)
static inline UINT64 UseEnd(const BufUse& b) { if (g_d12Test == 10) { UINT64 e = b.hi + 8192; return e > b.size ? b.size : e; } if (b.size <= 262144) return b.size; UINT64 e = b.hi + 65536; return e > b.size ? b.size : e; }
std::atomic<bool> g_snapWanted{false}; std::atomic<uint64_t> s_snapUs{0}, s_snapBytes{0}, s_resnap{0};
// What a command list bound, kept with the LIST (found by its address, never freed) from its Reset until its next
// Reset. Until 0.10.18 this was collected per recording thread and handed over when that thread closed the list or
// began another one: a list recorded in two parts with another list in between left its second part behind (only
// the first was taken when the list executed), and so did a list closed on another thread. What such a list had
// bound never reached the right eye's copy of the constants - those draws ran with whatever the copy held from
// an earlier frame: single frames with objects in old places, wrong shadows or no lighting in the right eye.
struct ListUses { std::mutex m; std::vector<BufUse> u; };
std::shared_mutex g_lumu; std::unordered_map<void*, ListUses*> g_listUses;
thread_local void* t_ucl = nullptr; thread_local ListUses* t_ul = nullptr;
ListUses* UsesOf(void* cl, bool create) {
    { std::shared_lock<std::shared_mutex> l(g_lumu); auto it = g_listUses.find(cl); if (it != g_listUses.end()) return it->second; }
    if (!create) return nullptr;
    std::unique_lock<std::shared_mutex> l(g_lumu); ListUses*& e = g_listUses[cl]; if (!e) e = new ListUses(); return e;
}
std::mutex g_umu;
std::vector<BufUse> g_frameUses, g_lastFrameUses;    // of the lists executed since the last Present / the frame before
const uint8_t* g_mainBlock = nullptr; struct Cand { const uint8_t* cpu; unsigned w, h; int votes; }; std::vector<Cand> g_cands; std::atomic<uint64_t> s_overlapBytes{0}, s_frameBytes{0};

void NoteUse(void* cl, const Range& rg, UINT64 off) {
    if (t_ucl != cl) { t_ul = UsesOf(cl, true); t_ucl = cl; }
    std::lock_guard<std::mutex> l(t_ul->m);
    BufUse* bu = nullptr; for (auto& x : t_ul->u) if (x.va == rg.va) { bu = &x; break; }
    if (!bu) { t_ul->u.push_back(BufUse{ rg.cpu, rg.va, rg.size, off, off }); } else { if (off < bu->lo) bu->lo = off; if (off > bu->hi) bu->hi = off; }
}

std::mutex g_vmu; std::vector<ViewSeen> g_seen;
// The same blocks by the command list they were bound on (while it records), then by frame once the list executes.
struct ListViews { void* cl; std::vector<ViewSeen> v; };
std::vector<ListViews> g_recViews;          // lists being recorded / closed, not executed yet (g_vmu)
std::vector<ViewSeen> g_frameViews;         // blocks of the lists executed since the last Present (g_vmu)
float g_mainCam[3] = {}, g_mainVp[16] = {}, g_mainW = 0, g_mainH = 0; bool g_mainOk = false; uint64_t s_mainFrames = 0, s_noMain = 0;

void STDMETHODCALLTYPE hk_SetGfxCBV(ID3D12GraphicsCommandList* cl, UINT root, D3D12_GPU_VIRTUAL_ADDRESS va) {
    o_SetGfxCBV(cl, root, va);
    if (t_d12Mirror) return;
    D12_MIRROR(cl, SetGraphicsRootConstantBufferView(root, D12Twin(va)));
    s_cbv++;
    Range rg;
    if (!va || !Lookup(va, rg)) return;
    s_cbvKnown++;
    UINT64 off = va - rg.va;
    NoteUse(cl, rg, off);
    if (off + 96 * 16 > rg.size) return;
    float m[4];
    memcpy(m, rg.cpu + off + 20 * 16, sizeof(m));   // live buffer (ranges are removed when their buffer is released)
    if (!(m[0] >= 200.f && m[0] <= 9000.f && m[1] >= 150.f && m[1] <= 9000.f) || m[0] != floorf(m[0]) || m[1] != floorf(m[1])) return;
    if (fabsf(m[2] * m[0] - 1.f) > 1e-3f || fabsf(m[3] * m[1] - 1.f) > 1e-3f) return;
    float rows[21 * 4];
    memcpy(rows, rg.cpu + off, sizeof(rows));
    s_viewHits++;
    ViewSeen v{}; v.va = va; v.w = m[0]; v.h = m[1]; v.root = root; v.count = 1; v.tid = GetCurrentThreadId(); v.cpu = rg.cpu + off;
    memcpy(v.cam, rows + 18 * 4, 12); memcpy(v.vp, rows, 64);
    std::lock_guard<std::mutex> l(g_vmu);
    {   ListViews* lv = nullptr;
        for (auto& x : g_recViews) if (x.cl == cl) { lv = &x; break; }
        if (!lv) { if (g_recViews.size() > 256) g_recViews.clear(); g_recViews.push_back(ListViews{ cl, {} }); lv = &g_recViews.back(); }
        bool dup = false; for (auto& x : lv->v) if (x.va == va) { dup = true; break; }
        if (!dup && lv->v.size() < 64) lv->v.push_back(v);
    }
    for (auto& x : g_seen) if (x.va == va) { x.count++; return; }
    if (g_seen.size() >= 64) return;
    g_seen.push_back(v);
}

HRESULT WINAPI hk_D3D12CreateDevice(IUnknown* adapter, D3D_FEATURE_LEVEL fl, REFIID riid, void** out) {
    HRESULT hr = o_CreateDevice(adapter, fl, riid, out);
    if (SUCCEEDED(hr) && out && *out && !g_mapHooked.load()) {
        ID3D12Device* dev = nullptr;
        if (SUCCEEDED(((IUnknown*)*out)->QueryInterface(__uuidof(ID3D12Device), (void**)&dev)) && dev) {
            D3D12_HEAP_PROPERTIES hp{}; hp.Type = D3D12_HEAP_TYPE_UPLOAD;
            D3D12_RESOURCE_DESC rd{}; rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; rd.Width = 256; rd.Height = 1; rd.DepthOrArraySize = 1; rd.MipLevels = 1;
            rd.SampleDesc.Count = 1; rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            ID3D12Resource* tmp = nullptr;
            HRESULT h2 = dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, __uuidof(ID3D12Resource), (void**)&tmp);
            if (SUCCEEDED(h2) && tmp && !g_mapHooked.exchange(true)) {
                Hook(VtableEntry(tmp, 2), (void*)hk_Release, (void**)&o_Release, "ID3D12Resource::Release");
                Hook(VtableEntry(tmp, 8), (void*)hk_Map, (void**)&o_Map, "ID3D12Resource::Map");
                LOGI("d12 view: D3D12 device %p created (feature level 0x%x) - buffer maps are tracked from here", (void*)dev, (int)fl);
            }
            if (tmp) tmp->Release();
            dev->Release();
        }
    }
    return hr;
}

} // namespace

// Called whenever the game asks for a DXGI factory (our exports) and at start: hook D3D12CreateDevice as soon as
// d3d12.dll is in the process, before the game creates its device.
void D12ViewTryHookDevice() {
    if (g_devHooked.load()) return;
    HMODULE m = GetModuleHandleW(L"d3d12.dll");
    if (!m) return;
    if (g_devHooked.exchange(true)) return;
    Hook((void*)GetProcAddress(m, "D3D12CreateDevice"), (void*)hk_D3D12CreateDevice, (void**)&o_CreateDevice, "D3D12CreateDevice");
}

// From the probe, when it hooks the command-list vtable.
void D12ViewHookList(ID3D12GraphicsCommandList* gl) {
    if (g_cbvHooked.exchange(true)) return;
    Hook(VtableEntry(gl, 38), (void*)hk_SetGfxCBV, (void**)&o_SetGfxCBV, "ID3D12GraphicsCommandList::SetGraphicsRootConstantBufferView");
}

// A constant block bound on the compute side (from the mirror's hook): its region must reach the twin too.
void D12ViewNoteBind(void* cl, UINT64 va) { Range r; if (va && Lookup(va, r)) NoteUse(cl, r, va - r.va); }
uint64_t D12ViewRangeGen() { return g_rangeGen.load(std::memory_order_acquire); }
bool D12ViewLookup(UINT64 va, UINT64* base, UINT64* size, uint8_t** cpu) { Range r; if (!Lookup(va, r)) return false; *base = r.va; *size = r.size; *cpu = r.cpu; return true; }

// A list is being executed: its per-view blocks belong to the frame that the next Present shows.
void D12ViewOnClose(void*) {}
void D12StreamCopy(uint8_t* dst, const uint8_t* src, size_t n);   // dx12_bridge.cpp
void D12ViewWantSnapshots(bool on) { g_snapWanted.store(on, std::memory_order_relaxed); }
// ExecuteCommandLists hook, after D12ViewOnExecute for every list of the call and before the lists are submitted:
// copy what these lists bound (the buffers whose bound span is new or has grown).
// 0.10.58 test switches (Tests page, live; user 2026-12-12: 25 fps with GPU ~50 % and CPU ~25 % - the log showed 14-27 ms per
// frame of these copies on the render thread, ~20 MB per frame while the lists bind ~7.6 MB, buffers copied again and again):
//   D12SnapIncremental 1: when a later submit of the frame binds a buffer again, copy only from the lowest newly bound offset
//     to the end (the part before it was written before the earlier copy; the game fills its pages front to back).
//   D12SnapThreads N >= 2: the copies are cut into 256 KB pieces and done on N threads (the render thread + N-1 helpers).
//   D12Snapshot is read here too, so it can be switched live (0 = the right eye copies out at Present, as before 0.10.19).
int g_snapInc = 0, g_snapThreads = 0;
extern int g_d12Snap;   // dx12_bridge.cpp
std::atomic<uint64_t> s_snapSavedBytes{0}, s_snapJobs{0};
struct SnapJob { uint8_t* dst; const uint8_t* src; size_t n; };
struct SnapPool {
    std::vector<std::thread> th; std::mutex mu; std::condition_variable cv, done;
    uint64_t gen = 0; int busy = 0; const std::vector<SnapJob>* jobs = nullptr; std::atomic<size_t> next{0}; int use = 0;
};
SnapPool* g_sp = nullptr;
void SnapWork(SnapPool& p) {
    for (;;) { const size_t k = p.next.fetch_add(1); if (k >= p.jobs->size()) break; const SnapJob& j = (*p.jobs)[k]; D12StreamCopy(j.dst, j.src, j.n); }
}
void SnapRun(const std::vector<SnapJob>& jobs, int threads) {
    if (threads < 2 || jobs.size() < 2) { for (auto& j : jobs) D12StreamCopy(j.dst, j.src, j.n); return; }
    if (threads > 8) threads = 8;
    if (!g_sp) g_sp = new SnapPool();
    SnapPool& p = *g_sp;
    while ((int)p.th.size() < threads - 1) {   // helpers are made once and kept (lowering the number leaves the extra ones idle)
        const int idx = (int)p.th.size();
        uint64_t start; { std::lock_guard<std::mutex> l(p.mu); start = p.gen; }   // a new helper waits for the NEXT round only
        p.th.emplace_back([idx, start] {
            SetThreadDescription(GetCurrentThread(), L"wwmvr snapshot copy");
            SnapPool& q = *g_sp; uint64_t seen = start;
            for (;;) {
                int use;
                { std::unique_lock<std::mutex> l(q.mu); q.cv.wait(l, [&] { return q.gen != seen; }); seen = q.gen; use = q.use; }
                if (idx < use - 1) SnapWork(q);
                { std::lock_guard<std::mutex> l(q.mu); if (--q.busy == 0) q.done.notify_one(); }
            }
        });
        LOGI("d12 snapshot: copy helper thread %d started", idx + 1);
    }
    { std::lock_guard<std::mutex> l(p.mu); p.jobs = &jobs; p.next = 0; p.use = threads; p.busy = (int)p.th.size(); ++p.gen; }
    p.cv.notify_all();
    SnapWork(p);   // the render thread copies too
    std::unique_lock<std::mutex> l(p.mu); p.done.wait(l, [&] { return p.busy == 0; });
}
void D12ViewSnapshot() {
    if (!g_snapWanted.load(std::memory_order_relaxed) || !g_d12Snap) return;
    LARGE_INTEGER t0, t1, f; QueryPerformanceCounter(&t0);
    std::lock_guard<std::mutex> l(g_umu);
    uint64_t bytes = 0;
    thread_local std::vector<SnapJob> jobs; jobs.clear();
    const bool inc = g_snapInc != 0; const int threads = g_snapThreads;
    for (auto& b : g_frameUses) {
        const UINT64 end = UseEnd(b); const UINT64 lo = b.lo & ~UINT64(15);
        // Copy again whenever one of the lists submitted NOW bound something in this buffer: the game fills a page
        // list after list, and what a later list bound was written after the copy made for an earlier one. (Until
        // 0.10.18 the copy was kept while the span was the same - and the span stops growing once it reaches the
        // last 8 KB of a page: the constants of the draws at the end of a page shared by two submits were read
        // from the page's previous use. Single frames with objects, shadows and lighting of an old frame in the
        // right eye, every few seconds.)
        if (end <= lo) continue;
        if (g_d12Test == 10 ? (b.slo == lo && b.send == end && !b.snap.empty()) : (!b.dirty && b.slo == lo && b.send == end && !b.snap.empty())) continue;
        const bool again = !b.snap.empty();
        b.dirty = false; if (again) s_resnap++;
        UINT64 from = lo;
        if (inc && again && lo == b.slo && end >= b.send && b.nlo != ~UINT64(0)) {   // incremental: only the newly bound part onwards
            from = b.nlo & ~UINT64(15); if (from > b.send) from = b.send; if (from < lo) from = lo;
            s_snapSavedBytes += from - lo;
        }
        b.snap.resize(size_t(end - lo));   // (keeps what was copied before; resize may move it, so pointers are taken after)
        uint8_t* dst = b.snap.data() + (from - lo); const uint8_t* src = b.cpu + from; size_t n = size_t(end - from);
        if (threads >= 2) { const size_t piece = 256 * 1024; while (n > piece) { jobs.push_back({dst, src, piece}); dst += piece; src += piece; n -= piece; } }
        if (n) jobs.push_back({dst, src, n});
        b.slo = lo; b.send = end; b.nlo = ~UINT64(0); bytes += end - from;
    }
    s_snapJobs += jobs.size();
    SnapRun(jobs, threads);
    QueryPerformanceCounter(&t1); QueryPerformanceFrequency(&f);
    s_snapUs += uint64_t((t1.QuadPart - t0.QuadPart) * 1000000 / f.QuadPart); s_snapBytes += bytes;
}
void D12ViewSnapStats(double* ms, double* kb) { *ms = s_snapUs.exchange(0) / 1000.0; *kb = s_snapBytes.exchange(0) / 1024.0; }
// 0.10.58: for the stats line - KB not copied again thanks to D12SnapIncremental, and the switches' state.
void D12ViewSnapExtra(double* savedKb, int* inc, int* threads, int* on) { *savedKb = s_snapSavedBytes.exchange(0) / 1024.0; *inc = g_snapInc; *threads = g_snapThreads; *on = g_d12Snap; }
uint64_t D12ViewResnaps() { return s_resnap.exchange(0); }
// The snapshot of `bytes` bytes of the game's constant memory at `cpu` in the frame being presented (nullptr: none).
const uint8_t* D12ViewSnapOf(const uint8_t* cpu, size_t bytes) {
    std::lock_guard<std::mutex> l(g_umu);
    for (auto& b : g_lastFrameUses) { if (b.snap.empty()) continue; const uint8_t* s0 = b.cpu + b.slo; if (cpu >= s0 && cpu + bytes <= s0 + b.snap.size()) return b.snap.data() + (cpu - s0); }
    return nullptr;
}
void D12ViewOnExecute(void* cl) {
    if (ListUses* lu = UsesOf(cl, false)) {
        std::lock_guard<std::mutex> l0(lu->m); std::lock_guard<std::mutex> l(g_umu);
        for (auto& b : lu->u) { { Range rg; if (!Lookup(b.va, rg) || rg.va != b.va || rg.cpu != b.cpu || rg.size != b.size) continue; }   // the buffer is gone (a list executed again long after it was recorded)
            bool f = false; for (auto& x : g_frameUses) if (x.va == b.va) { if (b.lo < x.lo) x.lo = b.lo; if (b.hi > x.hi) x.hi = b.hi; if (b.lo < x.nlo) x.nlo = b.lo; x.dirty = true; f = true; break; } if (!f) { g_frameUses.push_back(b); g_frameUses.back().dirty = true; } }
    }
    std::lock_guard<std::mutex> l(g_vmu);
    for (size_t i = 0; i < g_recViews.size(); ++i) if (g_recViews[i].cl == cl) {
        for (auto& v : g_recViews[i].v) if (g_frameViews.size() < 256) g_frameViews.push_back(v);
        g_recViews.erase(g_recViews.begin() + i); return;
    }
}
// The scene view of the frame that is being RECORDED now (lists not executed yet): the perspective block of the
// scene's render size that most of those lists bound. For work that has to happen while the frame is recorded
// (per-eye motion vectors for the upscaler, dx12_fovdlss.cpp).
void D12RenderSize(unsigned* w, unsigned* h);
bool D12ViewRecording(float cam[3], float vp[16]) {
    unsigned rw = 0, rh = 0; D12RenderSize(&rw, &rh);
    std::lock_guard<std::mutex> l(g_vmu);
    const ViewSeen* best = nullptr; int bestN = 0;
    for (int pass = 0; pass < 2 && !best; ++pass)
    for (auto& lv : g_recViews) for (auto& v : lv.v) {
        if (pass == 0 && (!rw || (unsigned)v.w != rw || (unsigned)v.h != rh)) continue;
        const float* r3 = v.vp + 12; float len = sqrtf(r3[0] * r3[0] + r3[1] * r3[1] + r3[2] * r3[2]);
        if (fabsf(len - 1.f) > 0.02f) continue;
        float chk = r3[0] * v.cam[0] + r3[1] * v.cam[1] + r3[2] * v.cam[2] + r3[3];
        if (fabsf(chk) > 0.05f + 1e-4f * fabsf(r3[3])) continue;
        int n = 0; for (auto& lw : g_recViews) for (auto& o : lw.v) if (memcmp(o.cam, v.cam, 12) == 0 && memcmp(o.vp, v.vp, 64) == 0) n++;
        if (n > bestN) { bestN = n; best = &v; }
    }
    if (!best) return false;
    memcpy(cam, best->cam, 12); memcpy(vp, best->vp, 64); return true;
}
// A list is reset without having been executed (or reused): forget what it bound.
void D12ViewOnReset(void* cl) {
    if (ListUses* lu = UsesOf(cl, false)) { std::lock_guard<std::mutex> l0(lu->m); lu->u.clear(); }
    std::lock_guard<std::mutex> l(g_vmu);
    for (size_t i = 0; i < g_recViews.size(); ++i) if (g_recViews[i].cl == cl) { g_recViews.erase(g_recViews.begin() + i); return; }
}
// Present (before anything asks for the frame's camera): pick the main view of the executed lists - the camera
// position that most blocks with a real perspective matrix carry - and start the next frame's collection.
void D12RenderSize(unsigned* w, unsigned* h);
void D12ViewPickFrame() {
    {   // this frame's constant regions; how much of them was also bound in the frame before (persistent data?)
        std::lock_guard<std::mutex> l(g_umu);
        uint64_t tot = 0, ov = 0;
        for (auto& b : g_frameUses) { tot += b.hi - b.lo + 256; for (auto& p : g_lastFrameUses) if (p.va == b.va) { UINT64 lo = b.lo > p.lo ? b.lo : p.lo, hi = b.hi < p.hi ? b.hi : p.hi; if (hi >= lo) ov += hi - lo + 256; } }
        s_frameBytes += tot; s_overlapBytes += ov;
        g_lastFrameUses.swap(g_frameUses); g_frameUses.clear();
    }
    std::vector<ViewSeen> fv;
    { std::lock_guard<std::mutex> l(g_vmu); fv.swap(g_frameViews); }
    unsigned rw = 0, rh = 0; D12RenderSize(&rw, &rh);
    int best = -1, bestN = 0;
    for (int pass = 0; pass < 2 && best < 0; ++pass)   // 0: only blocks of the scene's render size (DLSS input size, or the back buffer); 1: any
    for (size_t i = 0; i < fv.size(); ++i) {
        if (pass == 0 && (!rw || (unsigned)fv[i].w != rw || (unsigned)fv[i].h != rh)) continue;
        const float* r3 = fv[i].vp + 12;   // w row: (forward, -forward.cam) for a perspective view-projection
        float len = sqrtf(r3[0] * r3[0] + r3[1] * r3[1] + r3[2] * r3[2]);
        if (fabsf(len - 1.f) > 0.02f) continue;
        float chk = r3[0] * fv[i].cam[0] + r3[1] * fv[i].cam[1] + r3[2] * fv[i].cam[2] + r3[3];
        if (fabsf(chk) > 0.05f + 1e-4f * fabsf(r3[3])) continue;   // the block's camera position must lie in the w = 0 plane
        int n = 0; for (auto& o : fv) if (memcmp(o.cam, fv[i].cam, 12) == 0 && memcmp(o.vp, fv[i].vp, 64) == 0) n++;
        if (n > bestN) { bestN = n; best = (int)i; }
    }
    // every distinct perspective block of this frame, render-size ones first, most frequent first: the stereo set-up
    // tries them in this order (several blocks share the camera position; only one has the frustum the mod set)
    std::vector<Cand> cands;
    for (size_t i = 0; i < fv.size(); ++i) {
        const float* r3 = fv[i].vp + 12; float len = sqrtf(r3[0] * r3[0] + r3[1] * r3[1] + r3[2] * r3[2]);
        if (fabsf(len - 1.f) > 0.02f) continue;
        bool dup = false; for (size_t k = 0; k < i && !dup; ++k) dup = memcmp(fv[k].cam, fv[i].cam, 12) == 0 && memcmp(fv[k].vp, fv[i].vp, 64) == 0;
        if (dup) continue;
        int n = 0; for (auto& o : fv) if (memcmp(o.cam, fv[i].cam, 12) == 0 && memcmp(o.vp, fv[i].vp, 64) == 0) n++;
        cands.push_back(Cand{ fv[i].cpu, (unsigned)fv[i].w, (unsigned)fv[i].h, n + (((unsigned)fv[i].w == rw && (unsigned)fv[i].h == rh) ? 100000 : 0) });
    }
    std::sort(cands.begin(), cands.end(), [](const Cand& a, const Cand& b) { return a.votes > b.votes; });
    std::lock_guard<std::mutex> l(g_vmu);
    g_cands.swap(cands);
    if (best >= 0) { memcpy(g_mainCam, fv[best].cam, 12); memcpy(g_mainVp, fv[best].vp, 64); g_mainW = fv[best].w; g_mainH = fv[best].h; g_mainBlock = fv[best].cpu; g_mainOk = true; s_mainFrames++; }
    else { g_mainOk = false; g_mainBlock = nullptr; s_noMain++; }
}
// The frame's main per-view block (96 rows, live memory) and the constant regions its lists bound. Render thread,
// between D12ViewPickFrame and the next frame's first ExecuteCommandLists.
bool D12ViewMainBlock(int index, const uint8_t** block, unsigned* w, unsigned* h) {
    std::lock_guard<std::mutex> l(g_vmu);
    if (index < 0 || index >= (int)g_cands.size() || index >= 24) return false;
    *block = g_cands[index].cpu; *w = g_cands[index].w; *h = g_cands[index].h; return true;
}
struct D12Region { uint8_t* cpu; size_t bytes; uint8_t* data; };   // cpu = the game's memory (names the twin), data = the mod's copy of it (nullptr: read the game's memory)
void D12ViewFrameRegions(std::vector<D12Region>& out) {
    std::lock_guard<std::mutex> l(g_umu);
    out.clear();
    for (auto& b : g_lastFrameUses) {
        if (!b.snap.empty()) { out.push_back(D12Region{ b.cpu + b.slo, b.snap.size(), b.snap.data() }); continue; }
        UINT64 end = UseEnd(b); UINT64 lo = b.lo & ~UINT64(15); if (end > lo) out.push_back(D12Region{ b.cpu + lo, size_t(end - lo), nullptr });
    }
}
// The camera of the frame being presented (render thread, after D12ViewPickFrame).
bool D12FrameView(float cam[3], float vp[16]) {
    std::lock_guard<std::mutex> l(g_vmu);
    if (!g_mainOk) return false;
    memcpy(cam, g_mainCam, 12); memcpy(vp, g_mainVp, 64); return true;
}

// Present: report what was seen in this frame, then forget it. `trace` = list every block.
void D12ViewEndFrame(bool trace, double framesInInterval, bool interval) {
    std::vector<ViewSeen> seen;
    { std::lock_guard<std::mutex> l(g_vmu); seen.swap(g_seen); }
    if (trace) {
        LOGI("d12 view: this frame: %zu per-view blocks (blocks with the size marker in row 20)", seen.size());
        for (auto& v : seen)
            LOGI("d12 view:   block gpu %llx root %u, bound %u times (first on thread %lu): size %.0fx%.0f, camera (%.3f %.3f %.3f), row0 (%.4f %.4f %.4f %.4f) row1 (%.4f %.4f %.4f %.4f) row3 (%.4f %.4f %.4f %.4f)",
                 (unsigned long long)v.va, v.root, v.count, v.tid, v.w, v.h, v.cam[0], v.cam[1], v.cam[2],
                 v.vp[0], v.vp[1], v.vp[2], v.vp[3], v.vp[4], v.vp[5], v.vp[6], v.vp[7], v.vp[12], v.vp[13], v.vp[14], v.vp[15]);
    }
    if (interval) {
        double f = framesInInterval < 1 ? 1 : framesInInterval;
        size_t nr; { std::shared_lock<std::shared_mutex> l(g_rmu); nr = g_ranges.size(); }
        { std::lock_guard<std::mutex> l2(g_vmu); LOGI("d12 view: main view found in %llu frames, not in %llu | now %s: %.0fx%.0f camera (%.3f %.3f %.3f)", (unsigned long long)s_mainFrames, (unsigned long long)s_noMain, g_mainOk ? "ok" : "none", g_mainW, g_mainH, g_mainCam[0], g_mainCam[1], g_mainCam[2]); s_mainFrames = s_noMain = 0; }
        { size_t nb; { std::lock_guard<std::mutex> l3(g_umu); nb = g_lastFrameUses.size(); } LOGI("d12 view: constants bound per frame: %.0f KB in %zu buffers (span from lowest to highest bind), %.0f KB of it also bound in the frame before", s_frameBytes.exchange(0) / f / 1024.0, nb, s_overlapBytes.exchange(0) / f / 1024.0); }
        LOGI("d12 view: device hook %d, Map hook %d (%llu maps, %llu buffer maps, %zu buffers known) | per frame: %.0f constant-buffer binds, %.0f in known buffers, %.1f with the per-view marker | buffers released %llu | last frame: %zu distinct per-view blocks",
             g_devHooked.load() ? 1 : 0, g_mapHooked.load() ? 1 : 0, (unsigned long long)s_maps.load(), (unsigned long long)s_bufMaps.load(), nr,
             s_cbv.exchange(0) / f, s_cbvKnown.exchange(0) / f, s_viewHits.exchange(0) / f, (unsigned long long)s_released.load(), seen.size());
    }
}

// The CPU address of GPU address va if it lies in a mapped buffer the mod knows, with `bytes` readable from it (UI draw trace).
const uint8_t* D12ViewCpuAt(UINT64 va, size_t bytes) {
    Range r{}; if (!va || !Lookup(va, r) || !r.cpu) return nullptr;
    if (va + bytes > r.va + r.size) return nullptr;
    return r.cpu + (va - r.va);
}
} // namespace so6vr
