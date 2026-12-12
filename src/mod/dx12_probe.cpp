// DX12 version, stage 1: PROBE ONLY. When the game creates its swapchain on a D3D12 command queue (launcher
// setting.ini DX12=true - the mode that has DLSS), the D3D11 mod stays off and this file records how the engine
// drives D3D12: ExecuteCommandLists calls / lists / draws per frame, which threads record, viewport sizes, and
// every NGX (DLSS) feature creation and evaluation with its sizes and resources. Nothing is changed in the frame.
// Trace of one frame in full: put a file "d12trace.now" into the mod folder.
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <atomic>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>
#include "hook_util.h"
#include "log.h"
#include "mod_paths.h"
#include "dx12_mirror.h"
#include "fovdlss.h"
#include "config.h"
#include <algorithm>

struct ID3D11Resource;

namespace so6vr {

static std::atomic<bool> g_d12{false};
bool D12Active() { return g_d12.load(std::memory_order_relaxed); }

bool LoadConfigPath(const std::wstring& path, bool first);
void D12ViewHookList(ID3D12GraphicsCommandList* gl); void D12ViewEndFrame(bool trace, double frames, bool interval);
const D3D12_CPU_DESCRIPTOR_HANDLE* D12HudOnSetRT(ID3D12GraphicsCommandList* cl, UINT n, const D3D12_CPU_DESCRIPTOR_HANDLE* rt, D3D12_CPU_DESCRIPTOR_HANDLE* sub, const D3D12_CPU_DESCRIPTOR_HANDLE* ds, bool* gameToo);
void D12HistOnReset(void* cl); void D12HistOnExecute(void* cl); void D12HistFrameEnd(ID3D12Device* dev, bool twoPass); extern int g_hudDepth; void D12HudBeforeDraw(ID3D12GraphicsCommandList* cl, int kind, unsigned s0, int s1); void D12HudTraceDraw(ID3D12GraphicsCommandList* cl, int kind, unsigned a, unsigned b, bool skippedInShadow, unsigned s0, int s1); void D12HudNoteViewport(const D3D12_VIEWPORT* v); void D12HudTraceReport(char* buf, size_t size); void D12HudOnClose(void* cl); void D12HudOnReset(void* cl); void D12HudOnExecute(void* cl);
void D12HudHookDevice(ID3D12Device* d); void D12HudBackBuffers(IDXGISwapChain* sc); void D12HudReport(char* buf, size_t size);
void D12BridgeWaitPending();
void D12DepthOnSetRT(void* cl, UINT n, const D3D12_CPU_DESCRIPTOR_HANDLE* ds); void D12DepthOnDraw(void* cl); void D12DepthOnReset(void* cl); void D12DepthOnClose(void* cl); void D12DepthOnExecute(void* cl); void D12DepthPick(ID3D12Device* d12); void D12DepthReport(); extern int g_aerWanted;
void D12TexDumpArm();
void D12CopyNote(ID3D12Resource* d, ID3D12Resource* s); void D12CopyLogFrame();
void D12ViewSnapshot(); void D12ViewWantSnapshots(bool on);
extern int g_afr;
unsigned g_bbW = 0, g_bbH = 0; void D12RenderSize(unsigned* w, unsigned* h);
bool D12RtvInfo(D3D12_CPU_DESCRIPTOR_HANDLE h, void** res, unsigned* fmt, UINT64* w, UINT* ht);
int g_grassFix = 1;   // config RightEyeGrassFix (grass map, below)
void D12VrsOnPresent(); void D12VrsOnSetRT(ID3D12GraphicsCommandList* cl, bool scene); void D12VrsOnReset(void* cl); void D12VrsReport(char* buf, size_t size); bool D12RtvSize(D3D12_CPU_DESCRIPTOR_HANDLE h, UINT64* w, UINT* ht);
bool AerMvMatrices(int eye, float toGame[16], float toEye[16]); int g_dlssPerEye = 1;   // config DlssPerEye
std::atomic<int> g_afrEyeNow{0}; int D12AfrEyeNow() { return g_afrEyeNow.load(std::memory_order_relaxed); }
void D12ShadowHookDevice(ID3D12Device* d); void D12ShadowOnSetRT(void* cl, UINT n, const D3D12_CPU_DESCRIPTOR_HANDLE* ds); bool D12ShadowSkip(void* cl); void D12ShadowOnClose(void* cl); void D12ShadowReport(char* buf, size_t size);
void D12WrapOnExecute(ID3D12CommandQueue* q, void* cl); void D12WrapAfterPresentQueueExecute(ID3D12CommandQueue* q); void D12WrapUpdate(); ID3D12CommandQueue* D12WrapGameQueue(); void D12WrapReport(char* buf, size_t size);   // dx12_bridge.cpp
void D12ViewOnExecute(void* cl); void D12ViewOnClose(void* cl); void D12ViewOnReset(void* cl); void D12ViewPickFrame(); void CameraInstallLate(); void HeadTrackReport(char* buf, size_t size);

void GpuSafetyNoteQueue(ID3D12CommandQueue* q); extern std::atomic<bool> g_gpuExiting;   // gpu_safety.cpp (0.10.54)
void GpuSafetyInstall(ID3D12Device* dev);
namespace {

ID3D12CommandQueue* g_queue = nullptr;          // the queue the game submits its frame on (swap chain's queue, or the wrapper-follow's game queue)
ID3D12CommandQueue* g_presentQueue = nullptr;   // the queue the presented swap chain was created on
ID3D12Device* g_dev = nullptr;

// ---- per-list recording statistics -------------------------------------------------------------------------
struct ListStat {
    uint32_t draws = 0, dispatches = 0, rtBinds = 0, copies = 0, barriers = 0, indirect = 0, ngx = 0;
    uint32_t vpW = 0, vpH = 0, vpN = 0;         // largest viewport set while recording
    uint32_t firstVpW = 0, firstVpH = 0;
    DWORD tid = 0; uint64_t closeSeq = 0;
};
std::mutex g_mu;
std::unordered_map<void*, ListStat> g_open;      // being recorded
std::unordered_map<void*, ListStat> g_closed;    // closed, waiting for ExecuteCommandLists
std::atomic<uint64_t> g_closeSeq{0};
thread_local void* t_list = nullptr; thread_local ListStat* t_stat = nullptr;

ListStat* Stat(void* cl) {
    if (t_list == cl && t_stat) return t_stat;
    std::lock_guard<std::mutex> l(g_mu);
    ListStat& s = g_open[cl]; if (!s.tid) s.tid = GetCurrentThreadId();
    t_list = cl; t_stat = &s; return &s;       // node addresses are stable in unordered_map
}

// ---- frame statistics --------------------------------------------------------------------------------------
std::atomic<uint64_t> s_ecl{0}, s_lists{0}, s_draws{0}, s_disp{0}, s_rt{0}, s_ngxEval{0}, s_unknownLists{0};
std::atomic<uint64_t> g_frameNo{0};
std::atomic<bool> g_trace{false};
std::mutex g_tidMu; std::unordered_map<DWORD, uint64_t> g_recTid, g_eclTid;

typedef void(STDMETHODCALLTYPE* PFN_ECL)(ID3D12CommandQueue*, UINT, ID3D12CommandList* const*);
PFN_ECL o_ECL = nullptr;
typedef HRESULT(STDMETHODCALLTYPE* PFN_Close)(ID3D12GraphicsCommandList*);
typedef HRESULT(STDMETHODCALLTYPE* PFN_Reset)(ID3D12GraphicsCommandList*, ID3D12CommandAllocator*, ID3D12PipelineState*);
typedef void(STDMETHODCALLTYPE* PFN_DrawI)(ID3D12GraphicsCommandList*, UINT, UINT, UINT, UINT);
typedef void(STDMETHODCALLTYPE* PFN_DrawII)(ID3D12GraphicsCommandList*, UINT, UINT, UINT, INT, UINT);
typedef void(STDMETHODCALLTYPE* PFN_Dispatch)(ID3D12GraphicsCommandList*, UINT, UINT, UINT);
typedef void(STDMETHODCALLTYPE* PFN_Viewports)(ID3D12GraphicsCommandList*, UINT, const D3D12_VIEWPORT*);
typedef void(STDMETHODCALLTYPE* PFN_OMSetRT)(ID3D12GraphicsCommandList*, UINT, const D3D12_CPU_DESCRIPTOR_HANDLE*, BOOL, const D3D12_CPU_DESCRIPTOR_HANDLE*);
typedef void(STDMETHODCALLTYPE* PFN_CopyRes)(ID3D12GraphicsCommandList*, ID3D12Resource*, ID3D12Resource*);
typedef void(STDMETHODCALLTYPE* PFN_ExecInd)(ID3D12GraphicsCommandList*, ID3D12CommandSignature*, UINT, ID3D12Resource*, UINT64, ID3D12Resource*, UINT64);
PFN_Close o_Close = nullptr; PFN_Reset o_Reset = nullptr; PFN_DrawI o_DrawI = nullptr; PFN_DrawII o_DrawII = nullptr;
PFN_Dispatch o_Dispatch = nullptr; PFN_Viewports o_Viewports = nullptr; PFN_OMSetRT o_OMSetRT = nullptr;
PFN_CopyRes o_CopyRes = nullptr; PFN_ExecInd o_ExecInd = nullptr;
std::atomic<bool> g_listHooked{false};
// ---- Grass map: the game bends the grass round the player through a small picture it updates every frame - two
// 256 x 256 R16G16B16A16_FLOAT render targets, each drawn ~1.5x as often as a third one of that kind (which feeds the
// screen-space reflections and must stay per eye). The right eye's replay drew them a second time, so the grass round the
// character was bent twice: it shimmered and did not fuse, in native stereo only. The right eye now reuses the left eye's
// map: draws into those two targets are left out of the shadow lists. They are found from the draw counts of the last
// 10 s (GrassMapReport), so nothing depends on creation order. RightEyeGrassFix = 0 turns it off.
thread_local void* t_gmList = nullptr; thread_local int t_gmId = -1;
const int kGmMax = 64;
std::mutex g_gmMu; std::unordered_map<void*, int> g_gmIds; int g_gmNext = 0;
std::atomic<uint32_t> s_gmDraws[kGmMax]; std::atomic<bool> g_gmSkip[kGmMax]; std::atomic<uint64_t> s_gmLeftOut{0};
void GrassMapOnSetRT(void* c, UINT n, const D3D12_CPU_DESCRIPTOR_HANDLE* rt) {
    int id = -1; void* res = nullptr; unsigned fmt = 0; UINT64 w = 0; UINT h = 0;
    if (n >= 1 && rt && D12RtvInfo(rt[0], &res, &fmt, &w, &h) && w == 256 && h == 256 && fmt == DXGI_FORMAT_R16G16B16A16_FLOAT) {
        std::lock_guard<std::mutex> l(g_gmMu);
        auto it = g_gmIds.find(res);
        if (it == g_gmIds.end() && g_gmNext < kGmMax) it = g_gmIds.emplace(res, g_gmNext++).first;
        if (it != g_gmIds.end()) id = it->second;
    }
    t_gmList = c; t_gmId = id;
}
bool GrassMapSkip(void* c) {
    if (t_gmList != c || t_gmId < 0) return false;
    s_gmDraws[t_gmId]++;
    if (!g_grassFix || !g_gmSkip[t_gmId].load(std::memory_order_relaxed)) return false;
    s_gmLeftOut++; return true;
}
void GrassMapReport() {
    static DWORD t0 = 0; DWORD now = GetTickCount(); if (now - t0 < 10000) return; t0 = now;
    uint32_t d[kGmMax]; int n = 0; uint32_t mn = UINT32_MAX;
    { std::lock_guard<std::mutex> l(g_gmMu); n = g_gmNext; }
    int seen = 0;
    for (int i = 0; i < n; ++i) { d[i] = s_gmDraws[i].exchange(0); if (d[i]) { seen++; mn = std::min(mn, d[i]); } }
    int marked = 0;
    for (int i = 0; i < n; ++i) { const bool m = seen >= 2 && d[i] && d[i] * 10 >= mn * 12; g_gmSkip[i] = m; marked += m; }
    if (seen) LOGI("grass map: the right eye reuses %d of %d 256x256 targets (%llu draws left out in 10 s, RightEyeGrassFix %d)",
                   marked, seen, (unsigned long long)s_gmLeftOut.exchange(0), g_grassFix);
}
// This frame's submissions on the swapchain's queue, in order, for the second (right-eye) pass.
std::mutex g_callMu; std::vector<std::vector<ID3D12CommandList*>> g_frameCalls; std::vector<void*> g_frameLists; bool g_frameReset = false;
std::atomic<bool> g_newFrame{false};   // a Present has happened: the next submission starts a new frame

void STDMETHODCALLTYPE hk_DrawI(ID3D12GraphicsCommandList* c, UINT a, UINT b, UINT d, UINT e) { D12_PASS(o_DrawI(c, a, b, d, e)); Stat(c)->draws++; D12HudBeforeDraw(c, 0, d, 0); D12DepthOnDraw(c); o_DrawI(c, a, b, d, e); const bool skip_ = D12ShadowSkip(c) || GrassMapSkip(c); D12HudTraceDraw(c, 0, a, b, skip_, d, 0); if (!skip_) D12_MIRROR(c, DrawInstanced(a, b, d, e)); }
void STDMETHODCALLTYPE hk_DrawII(ID3D12GraphicsCommandList* c, UINT a, UINT b, UINT d, INT e, UINT f) { D12_PASS(o_DrawII(c, a, b, d, e, f)); Stat(c)->draws++; D12HudBeforeDraw(c, 1, d, e); D12DepthOnDraw(c); o_DrawII(c, a, b, d, e, f); const bool skip_ = D12ShadowSkip(c) || GrassMapSkip(c); D12HudTraceDraw(c, 1, a, b, skip_, d, e); if (!skip_) D12_MIRROR(c, DrawIndexedInstanced(a, b, d, e, f)); }
void STDMETHODCALLTYPE hk_Dispatch(ID3D12GraphicsCommandList* c, UINT x, UINT y, UINT z) { D12_PASS(o_Dispatch(c, x, y, z)); Stat(c)->dispatches++; o_Dispatch(c, x, y, z); D12_MIRROR(c, Dispatch(x, y, z)); }
void STDMETHODCALLTYPE hk_ExecInd(ID3D12GraphicsCommandList* c, ID3D12CommandSignature* s, UINT n, ID3D12Resource* a, UINT64 ao, ID3D12Resource* b, UINT64 bo) { D12_PASS(o_ExecInd(c, s, n, a, ao, b, bo)); Stat(c)->indirect++; D12HudBeforeDraw(c, 2, 0, 0); D12DepthOnDraw(c); o_ExecInd(c, s, n, a, ao, b, bo); const bool skip_ = D12ShadowSkip(c) || GrassMapSkip(c); D12HudTraceDraw(c, 2, n, 0, skip_, 0, 0); if (!skip_) D12_MIRROR(c, ExecuteIndirect(s, n, a, ao, b, bo)); }
void STDMETHODCALLTYPE hk_Viewports(ID3D12GraphicsCommandList* c, UINT n, const D3D12_VIEWPORT* v) {
    D12_PASS(o_Viewports(c, n, v));
    if (n && v) { ListStat* s = Stat(c); uint32_t w = (uint32_t)v[0].Width, h = (uint32_t)v[0].Height; s->vpN++;
        if (!s->firstVpW) { s->firstVpW = w; s->firstVpH = h; }
        if (uint64_t(w) * h > uint64_t(s->vpW) * s->vpH) { s->vpW = w; s->vpH = h; } }
    if (n && v) D12HudNoteViewport(v);
    o_Viewports(c, n, v);
    D12_MIRROR(c, RSSetViewports(n, v));
}
void STDMETHODCALLTYPE hk_OMSetRT(ID3D12GraphicsCommandList* c, UINT n, const D3D12_CPU_DESCRIPTOR_HANDLE* rt, BOOL single, const D3D12_CPU_DESCRIPTOR_HANDLE* ds) {
    D12_PASS(o_OMSetRT(c, n, rt, single, ds));
    Stat(c)->rtBinds++;
    D3D12_CPU_DESCRIPTOR_HANDLE sub{}; bool gameToo = false;
    const D3D12_CPU_DESCRIPTOR_HANDLE* rt2 = D12HudOnSetRT(c, n, rt, &sub, ds, &gameToo);   // UI layer: after the UI started, back-buffer binds go to the UI texture
    o_OMSetRT(c, n, gameToo ? rt2 : rt, single, ds);
    D12ShadowOnSetRT(c, n, ds); D12DepthOnSetRT(c, n, ds);
    GrassMapOnSetRT(c, n, rt);
    {   // foveated rendering: on for colour targets of the scene's render size, off for everything else
        bool scene = false;
        if (g_config.fovRender > 0 && n >= 1 && rt) { UINT64 w = 0; UINT h = 0; unsigned rw = 0, rh = 0; if (D12RtvSize(rt[0], &w, &h)) { D12RenderSize(&rw, &rh); scene = rw && w == rw && h == rh && !(w == g_bbW && h == g_bbH); } }
        D12VrsOnSetRT(c, scene);
    }
    D12_MIRROR(c, OMSetRenderTargets(n, rt2, single, (rt2 != rt && !g_hudDepth) ? nullptr : ds));
}
void STDMETHODCALLTYPE hk_CopyRes(ID3D12GraphicsCommandList* c, ID3D12Resource* d, ID3D12Resource* s) { D12_PASS(o_CopyRes(c, d, s)); Stat(c)->copies++; o_CopyRes(c, d, s); D12CopyNote(d, s); D12_MIRROR(c, CopyResource(d, s)); }
HRESULT STDMETHODCALLTYPE hk_Close(ID3D12GraphicsCommandList* c) {
    if (t_d12Mirror) return o_Close(c);
    D12ViewOnClose(c); D12HudOnClose(c); D12ShadowOnClose(c); D12DepthOnClose(c);
    HRESULT hr = o_Close(c);
    D12MirrorOnClose(c);
    {   std::lock_guard<std::mutex> l(g_mu);
        auto it = g_open.find(c);
        if (it != g_open.end()) { ListStat s = it->second; s.closeSeq = ++g_closeSeq; if (!s.tid) s.tid = GetCurrentThreadId(); g_closed[c] = s; g_open.erase(it); }
    }
    if (t_list == c) { t_list = nullptr; t_stat = nullptr; }
    { std::lock_guard<std::mutex> l(g_tidMu); g_recTid[GetCurrentThreadId()]++; }
    return hr;
}
HRESULT STDMETHODCALLTYPE hk_Reset(ID3D12GraphicsCommandList* c, ID3D12CommandAllocator* a, ID3D12PipelineState* p) {
    if (t_d12Mirror) return o_Reset(c, a, p);
    if (t_list == c) { t_list = nullptr; t_stat = nullptr; }
    { std::lock_guard<std::mutex> l(g_mu); g_open.erase(c); }
    { std::lock_guard<std::mutex> l(g_callMu); for (void* x : g_frameLists) if (x == c) { g_frameReset = true; break; } }
    D12ViewOnReset(c); D12HudOnReset(c); D12VrsOnReset(c); D12HistOnReset(c); D12DepthOnReset(c);
    HRESULT hr = o_Reset(c, a, p);
    if (SUCCEEDED(hr)) D12MirrorOnReset(c, p);
    return hr;
}

void HookListVtable(ID3D12CommandList* any) {
    if (g_listHooked.exchange(true)) return;
    ID3D12GraphicsCommandList* gl = nullptr;
    if (FAILED(any->QueryInterface(__uuidof(ID3D12GraphicsCommandList), (void**)&gl)) || !gl) { g_listHooked = false; return; }
    Hook(VtableEntry(gl, 9), (void*)hk_Close, (void**)&o_Close, "ID3D12GraphicsCommandList::Close");
    Hook(VtableEntry(gl, 10), (void*)hk_Reset, (void**)&o_Reset, "ID3D12GraphicsCommandList::Reset");
    Hook(VtableEntry(gl, 12), (void*)hk_DrawI, (void**)&o_DrawI, "ID3D12GraphicsCommandList::DrawInstanced");
    Hook(VtableEntry(gl, 13), (void*)hk_DrawII, (void**)&o_DrawII, "ID3D12GraphicsCommandList::DrawIndexedInstanced");
    Hook(VtableEntry(gl, 14), (void*)hk_Dispatch, (void**)&o_Dispatch, "ID3D12GraphicsCommandList::Dispatch");
    Hook(VtableEntry(gl, 17), (void*)hk_CopyRes, (void**)&o_CopyRes, "ID3D12GraphicsCommandList::CopyResource");
    Hook(VtableEntry(gl, 21), (void*)hk_Viewports, (void**)&o_Viewports, "ID3D12GraphicsCommandList::RSSetViewports");
    Hook(VtableEntry(gl, 46), (void*)hk_OMSetRT, (void**)&o_OMSetRT, "ID3D12GraphicsCommandList::OMSetRenderTargets");
    Hook(VtableEntry(gl, 59), (void*)hk_ExecInd, (void**)&o_ExecInd, "ID3D12GraphicsCommandList::ExecuteIndirect");
    D12ViewHookList(gl);
    D12MirrorHookRest(gl);
    gl->Release();
}

void STDMETHODCALLTYPE hk_ECL(ID3D12CommandQueue* q, UINT n, ID3D12CommandList* const* lists) {
    GpuSafetyNoteQueue(q);
    if (g_gpuExiting.load(std::memory_order_relaxed)) { o_ECL(q, n, lists); return; }   // 0.10.54: process exit - the game's lists only
    if (!t_d12Mirror) D12BridgeWaitPending();
    if (n && lists && lists[0] && !g_listHooked.load()) HookListVtable(lists[0]);
    s_ecl++; s_lists += n;
    D12MirrorOnExecute(q, n, lists, q == g_queue);
    if (q == g_queue && n && lists) { std::lock_guard<std::mutex> l(g_callMu); if (g_newFrame.exchange(false)) { g_frameCalls.clear(); g_frameLists.clear(); g_frameReset = false; } if (g_frameCalls.size() < 64) { g_frameCalls.emplace_back(lists, lists + n); for (UINT i = 0; i < n; ++i) g_frameLists.push_back(lists[i]); } }
    const bool tr = g_trace.load();
    { std::lock_guard<std::mutex> l(g_tidMu); g_eclTid[GetCurrentThreadId()]++; }
    if (tr) LOGI("d12 trace: ExecuteCommandLists queue %p%s, %u lists, thread %lu", q, q == g_queue ? " (swapchain queue)" : "", n, GetCurrentThreadId());
    for (UINT i = 0; i < n; ++i) {
        D12WrapOnExecute(q, lists[i]);
        D12ViewOnExecute(lists[i]); D12HudOnExecute(lists[i]); D12HistOnExecute(lists[i]); D12DepthOnExecute(lists[i]);
        ListStat s; bool known = false;
        {   std::lock_guard<std::mutex> l(g_mu);
            auto it = g_closed.find(lists[i]);
            if (it != g_closed.end()) { s = it->second; known = true; g_closed.erase(it); }
        }
        if (!known) { s_unknownLists++; if (tr) LOGI("d12 trace:   list %p: (not seen recording)", lists[i]); continue; }
        s_draws += s.draws + s.indirect; s_disp += s.dispatches; s_rt += s.rtBinds;
        if (tr) LOGI("d12 trace:   list %p: recorded on thread %lu (close #%llu): %u draws, %u indirect, %u dispatches, %u RT binds, %u copies, %u viewport sets (first %ux%u, largest %ux%u)%s",
                     lists[i], s.tid, (unsigned long long)s.closeSeq, s.draws, s.indirect, s.dispatches, s.rtBinds, s.copies, s.vpN, s.firstVpW, s.firstVpH, s.vpW, s.vpH, s.ngx ? " [NGX evaluate recorded here]" : "");
    }
    D12ViewSnapshot();   // copies of the constants these lists bound, before the game can reuse the memory
    o_ECL(q, n, lists);
    if (q == g_presentQueue && q != g_queue) D12WrapAfterPresentQueueExecute(q);   // wrapped: mark the wrapper's copy for the game's queue to wait on
}

// ---- NGX (DLSS) ----------------------------------------------------------------------------------------------
// NVSDK_NGX_Parameter (DLSS SDK nvsdk_ngx_params.h, public). Same declaration -> same vtable as the SDK's.
struct NgxParam {
    virtual void Set(const char*, unsigned long long) = 0;
    virtual void Set(const char*, float) = 0;
    virtual void Set(const char*, double) = 0;
    virtual void Set(const char*, unsigned int) = 0;
    virtual void Set(const char*, int) = 0;
    virtual void Set(const char*, ID3D11Resource*) = 0;
    virtual void Set(const char*, ID3D12Resource*) = 0;
    virtual void Set(const char*, void*) = 0;
    virtual unsigned Get(const char*, unsigned long long*) const = 0;
    virtual unsigned Get(const char*, float*) const = 0;
    virtual unsigned Get(const char*, double*) const = 0;
    virtual unsigned Get(const char*, unsigned int*) const = 0;
    virtual unsigned Get(const char*, int*) const = 0;
    virtual unsigned Get(const char*, ID3D11Resource**) const = 0;
    virtual unsigned Get(const char*, ID3D12Resource**) const = 0;
    virtual unsigned Get(const char*, void**) const = 0;
    virtual void Reset() = 0;
};
struct NgxHandle { unsigned id; };
bool NOk(unsigned r) { return (r & 0xFFF00000u) != 0xBAD00000u; }
unsigned GetUI(const NgxParam* p, const char* n, unsigned def = 0) {
    unsigned v = 0; if (p && NOk(p->Get(n, &v))) return v;
    int i = 0; if (p && NOk(p->Get(n, &i))) return (unsigned)i;
    return def;
}
float GetF(const NgxParam* p, const char* n) { float v = 0; if (p && NOk(p->Get(n, &v))) return v; return 0; }
void ResDesc(const NgxParam* p, const char* n, char* out, size_t size) {
    ID3D12Resource* r = nullptr; out[0] = 0;
    if (!p || !NOk(p->Get(n, &r)) || !r) { snprintf(out, size, "-"); return; }
    D3D12_RESOURCE_DESC d = r->GetDesc();
    snprintf(out, size, "%p %llux%u fmt %d", (void*)r, (unsigned long long)d.Width, d.Height, (int)d.Format);
}
typedef unsigned(__cdecl* PFN_Create)(ID3D12GraphicsCommandList*, unsigned, NgxParam*, NgxHandle**);
typedef unsigned(__cdecl* PFN_Eval)(ID3D12GraphicsCommandList*, const NgxHandle*, NgxParam*, void*);
PFN_Create o_Create = nullptr; PFN_Eval o_Eval = nullptr, o_EvalC = nullptr;
std::unordered_map<unsigned, unsigned> g_featOf;   // handle id -> feature id
std::atomic<uint64_t> s_evalLogs{0};
std::unordered_map<const NgxHandle*, NgxHandle*> g_eyeFeat;   // the game's DLSS feature -> the mod's second one (right eye)
std::atomic<uint64_t> s_eyeEval{0}, s_eyeEvalFail{0};

unsigned __cdecl Hk_Create(ID3D12GraphicsCommandList* cl, unsigned feature, NgxParam* p, NgxHandle** out) {
    if (feature == 1 && p && g_config.dlssPreset > 0) {   // DLSS model preset chosen in the mod's panel: for every quality mode
        static const char* k[] = {"DLSS.Hint.Render.Preset.DLAA", "DLSS.Hint.Render.Preset.Quality", "DLSS.Hint.Render.Preset.Balanced", "DLSS.Hint.Render.Preset.Performance", "DLSS.Hint.Render.Preset.UltraPerformance", "DLSS.Hint.Render.Preset.UltraQuality"};
        unsigned was = GetUI(p, "DLSS.Hint.Render.Preset.Quality");
        for (auto* key : k) { unsigned o = GetUI(p, key); p->Set(key, (o & 0xFFFFFF00u) | (unsigned)g_config.dlssPreset); }   // (the game's values carry a flag in the top bit: kept)
        LOGI("d12 NGX: DLSS preset forced to %c (%d) for this feature (the game asked for %u under Quality)", 'A' + g_config.dlssPreset - 1, g_config.dlssPreset, was);
    }
    ++t_d12Mirror; unsigned r = o_Create(cl, feature, p, out); --t_d12Mirror;   // (creation commands belong to the game's list only)
    unsigned id = (out && *out) ? (*out)->id : 0xffffffffu;
    { std::lock_guard<std::mutex> l(g_mu); g_featOf[id] = feature; }
    if (NOk(r) && out && *out) { static bool init = false; if (!init) { init = true; HMODULE m = GetModuleHandleW(L"_nvngx.dll"); fovdlss::HostInit((void*)o_Create, m ? (void*)GetProcAddress(m, "NVSDK_NGX_D3D12_ReleaseFeature") : nullptr); } fovdlss::HostCreated(feature, p, *out); }
    // Two-pass stereo: the right eye needs its own upscaler instance (its own history). DLSS runs through driver
    // calls that the command-list mirror cannot see, so the mod evaluates this second feature itself into the
    // shadow list (Eval below). Same parameters, same creation list.
    if (feature == 1 && NOk(r) && out && *out) {
        NgxHandle* h2 = nullptr; ++t_d12Mirror; unsigned r2 = o_Create(cl, feature, p, &h2); --t_d12Mirror;
        if (NOk(r2) && h2) { fovdlss::HostCreated(feature, p, h2); std::lock_guard<std::mutex> l(g_mu); g_eyeFeat[*out] = h2; }
        LOGI("d12 NGX: second DLSS feature for the right eye -> 0x%x handle %u", r2, h2 ? h2->id : 0xffffffffu);
    }
    LOGI("d12 NGX: CreateFeature %u (1 = DLSS super resolution, 11 = frame generation, 13 = ray reconstruction) -> 0x%x handle %u | in %ux%u out %ux%u quality %u flags 0x%x preset(quality) %u | thread %lu",
         feature, r, id, GetUI(p, "Width"), GetUI(p, "Height"), GetUI(p, "OutWidth"), GetUI(p, "OutHeight"), GetUI(p, "PerfQualityValue"),
         GetUI(p, "DLSS.Feature.Create.Flags"), GetUI(p, "DLSS.Hint.Render.Preset.Quality"), GetCurrentThreadId());
    return r;
}
std::atomic<unsigned> g_ngxW{0}, g_ngxH{0}; std::atomic<uint64_t> g_ngxTick{0};
unsigned Eval(PFN_Eval o, const char* which, ID3D12GraphicsCommandList* cl, const NgxHandle* h, NgxParam* p, void* cb) {
    s_ngxEval++;
    { unsigned w = GetUI(p, "DLSS.Render.Subrect.Dimensions.Width"), hh = GetUI(p, "DLSS.Render.Subrect.Dimensions.Height"); if (w && hh) { g_ngxW = w; g_ngxH = hh; g_ngxTick = GetTickCount64(); } }
    if (cl) Stat(cl)->ngx++;
    uint64_t k = s_evalLogs++;
    if (k < 6 || g_trace.load() || (k % 3000) == 0) {
        unsigned feat = 0; { std::lock_guard<std::mutex> l(g_mu); auto it = g_featOf.find(h ? h->id : 0xffffffffu); if (it != g_featOf.end()) feat = it->second; }
        char c[96], d[96], m[96], o2[96]; ResDesc(p, "Color", c, sizeof(c)); ResDesc(p, "Depth", d, sizeof(d)); ResDesc(p, "MotionVectors", m, sizeof(m)); ResDesc(p, "Output", o2, sizeof(o2));
        LOGI("d12 NGX: %s #%llu handle %u (feature %u) list %p thread %lu frame %llu | render subrect %ux%u, in %ux%u, out %ux%u | jitter %.3f %.3f, mv scale %.2f %.2f, reset %u, sharpness %.2f | colour %s | depth %s | mv %s | output %s",
             which, (unsigned long long)k, h ? h->id : 0, feat, (void*)cl, GetCurrentThreadId(), (unsigned long long)g_frameNo.load(),
             GetUI(p, "DLSS.Render.Subrect.Dimensions.Width"), GetUI(p, "DLSS.Render.Subrect.Dimensions.Height"), GetUI(p, "Width"), GetUI(p, "Height"), GetUI(p, "OutWidth"), GetUI(p, "OutHeight"),
             GetF(p, "Jitter.Offset.X"), GetF(p, "Jitter.Offset.Y"), GetF(p, "MV.Scale.X"), GetF(p, "MV.Scale.Y"), GetUI(p, "Reset"), GetF(p, "Sharpness"), c, d, m, o2);
    }
    // The game's evaluate goes into the game's list only (the mirror would copy just the plain D3D12 part of it);
    // the shadow list gets a complete evaluate of the right eye's own feature, with the same resources.
    ID3D12GraphicsCommandList5* sh = cl ? D12Shadow(cl) : nullptr;
    NgxHandle* h2 = nullptr;
    if (sh || g_afr) { std::lock_guard<std::mutex> l(g_mu); auto it = g_eyeFeat.find(h); if (it != g_eyeFeat.end()) h2 = it->second; }
    ++t_d12Mirror;
    // Both evaluates go through the foveated-DLSS module (dx12_fovdlss.cpp; passes straight through when it is off):
    // left eye = the game's feature on the game's list, right eye = the mod's feature on the shadow list.
    int eyeL = 0; if (g_afr) eyeL = D12AfrEyeNow();
    fovdlss::SetThreadEye(eyeL); fovdlss::SetThreadTwoPass(sh != nullptr);
    // Alternate-eye modes (AFR, Fast AER): the upscaler keeps a history, so each eye gets its own instance (the
    // second feature made above), and its motion vectors are moved to that eye's own previous camera - the game's
    // point into the other eye's frame (dx12_fovdlss.cpp). Config DlssPerEye = 0: one instance, the game's vectors.
    const NgxHandle* use = h;
    if (g_afr && g_dlssPerEye && !sh && h2 && cl) {
        if (eyeL == 1) use = h2;
        float tg[16], te[16];
        // (test values: 2 = instance per eye with the game's vectors, 3 = the correction reversed)
        if (AerMvMatrices(eyeL, tg, te) && g_dlssPerEye != 2) { if (g_dlssPerEye == 3) fovdlss::SetThreadMvEye(te, tg); else fovdlss::SetThreadMvEye(tg, te); }
        static int said = 0; if (said < 1) { said++; LOGI("d12 NGX: alternate-eye frames - an upscaler instance per eye (right eye: handle %u), motion vectors per eye", h2->id); }
    }
    unsigned r = fovdlss::HostEvaluate((void*)o, cl, use, p, cb);
    fovdlss::SetThreadMvEye(nullptr, nullptr);
    if (sh && h2) { fovdlss::SetThreadEye(1); unsigned r2 = fovdlss::HostEvaluate((void*)o, sh, h2, p, cb); if (NOk(r2)) s_eyeEval++; else { if (s_eyeEvalFail++ < 5) LOGW("d12 NGX: right-eye evaluate failed (0x%x)", r2); } }
    --t_d12Mirror;
    return r;
}
unsigned __cdecl Hk_Eval(ID3D12GraphicsCommandList* cl, const NgxHandle* h, NgxParam* p, void* cb) { return Eval(o_Eval, "EvaluateFeature", cl, h, p, cb); }
unsigned __cdecl Hk_EvalC(ID3D12GraphicsCommandList* cl, const NgxHandle* h, NgxParam* p, void* cb) { return Eval(o_EvalC, "EvaluateFeature_C", cl, h, p, cb); }

DWORD WINAPI NgxThread(void*) {
    HMODULE m = nullptr;
    for (int i = 0; i < 30000 && !(m = GetModuleHandleW(L"_nvngx.dll")); i++) Sleep(20);
    if (!m) { LOGW("d12 NGX: _nvngx.dll not loaded within 10 minutes (DLSS is off in the game's settings?)"); return 0; }
    wchar_t path[MAX_PATH] = {}; GetModuleFileNameW(m, path, MAX_PATH);
    LOGI("d12 NGX: _nvngx.dll loaded from %ls", path);
    struct H { const char* n; void* d; void** o; } hs[] = {
        {"NVSDK_NGX_D3D12_CreateFeature", (void*)Hk_Create, (void**)&o_Create},
        {"NVSDK_NGX_D3D12_EvaluateFeature", (void*)Hk_Eval, (void**)&o_Eval},
        {"NVSDK_NGX_D3D12_EvaluateFeature_C", (void*)Hk_EvalC, (void**)&o_EvalC},
    };
    for (auto& x : hs) Hook((void*)GetProcAddress(m, x.n), x.d, x.o, x.n);
    return 0;
}

void LogModules() {
    static const wchar_t* names[] = { L"d3d12.dll", L"D3D12Core.dll", L"sl.interposer.dll", L"sl.common.dll", L"sl.dlss.dll", L"sl.dlss_g.dll", L"sl.dlss_d.dll", L"sl.reflex.dll", L"_nvngx.dll",
        L"nvngx_dlss.dll", L"nvngx_dlssg.dll", L"nvngx_dlssd.dll", L"nvngx_dlssnr.dll", L"libxess.dll", L"amd_fidelityfx_dx12.dll", L"d3d11.dll", L"NRD.dll", L"GFSDK_Aftermath_Lib.x64.dll", L"nvapi64.dll" };
    char line[1024] = {}; size_t n = 0;
    for (auto* nm : names) if (GetModuleHandleW(nm)) n += snprintf(line + n, sizeof(line) - n, " %ls", nm);
    LOGI("d12: loaded modules:%s", n ? line : " (none of the watched ones)");
}

} // namespace

bool D12QueueAndDevice(ID3D12CommandQueue** q, ID3D12Device** dev) {
    if (!g_queue || !g_dev) return false;
    g_queue->AddRef(); g_dev->AddRef(); *q = g_queue; *dev = g_dev; return true;
}
// Render thread at Present: the frame's submissions (and whether one of its lists has been reset since - then it
// cannot be executed again). Starts the collection for the next frame.
bool D12TakeFrameCalls(std::vector<std::vector<ID3D12CommandList*>>& out) {
    std::lock_guard<std::mutex> l(g_callMu);
    out = g_frameCalls;
    return !g_frameReset && !out.empty();
}
void D12ExecuteCalls(ID3D12CommandQueue* q, const std::vector<std::vector<ID3D12CommandList*>>& calls) {
    for (auto& c : calls) { if (o_ECL) o_ECL(q, (UINT)c.size(), c.data()); else q->ExecuteCommandLists((UINT)c.size(), c.data()); }
}
// Execute one of the mod's own lists without it showing up in the probe's statistics.
void D12ExecuteRaw(ID3D12CommandQueue* q, ID3D12CommandList* cl) { ID3D12CommandList* l[1] = { cl }; if (o_ECL) o_ECL(q, 1, l); else q->ExecuteCommandLists(1, l); }

// The size the scene is rendered at: the DLSS input size while DLSS is evaluated, else the back buffer.
void D12RenderSize(unsigned* w, unsigned* h) {
    if (GetTickCount64() - g_ngxTick.load() < 1000 && g_ngxW.load()) { *w = g_ngxW.load(); *h = g_ngxH.load(); return; }
    *w = g_bbW; *h = g_bbH;
}

// Called from the swapchain creation hooks with the "device" the game passed (a command queue in D3D12).
void D12OnSwapChain(IUnknown* dev, IDXGISwapChain* sc) {
    if (!dev) return;
    ID3D12CommandQueue* q = nullptr;
    if (FAILED(dev->QueryInterface(__uuidof(ID3D12CommandQueue), (void**)&q)) || !q) return;
    bool first = !g_d12.exchange(true);
    if (g_queue) g_queue->Release();
    g_queue = q;
    if (g_presentQueue) g_presentQueue->Release();
    g_presentQueue = q; q->AddRef();
    if (g_dev) { g_dev->Release(); g_dev = nullptr; }
    q->GetDevice(__uuidof(ID3D12Device), (void**)&g_dev);
    GpuSafetyInstall(g_dev);   // 0.10.54: 0x139 rule (gpu_safety.cpp), before the mod creates textures
    D12HudHookDevice(g_dev); D12ShadowHookDevice(g_dev); D12HudBackBuffers(sc);
    D3D12_COMMAND_QUEUE_DESC qd = q->GetDesc();
    LOGI("d12: the game runs on Direct3D 12 - swapchain %p on command queue %p (type %d), device %p. The D3D11 scene hooks stay off; frames go to the headset through the bridge (dx12_bridge.cpp).", (void*)sc, (void*)q, (int)qd.Type, (void*)g_dev);
    if (first) {
        Hook(VtableEntry(q, 10), (void*)hk_ECL, (void**)&o_ECL, "ID3D12CommandQueue::ExecuteCommandLists");
        CreateThread(nullptr, 0, NgxThread, nullptr, 0, nullptr);
        LogModules();
    }
}

void D12OnPresent(IDXGISwapChain* sc) {
    static uint64_t lastTick = 0, lastFrame = 0; static int n = 0;
    uint64_t f = ++g_frameNo;
    g_newFrame = true;
    D12MirrorNewFrame();
    { const bool twoPass = g_config.activeMode == Config::Native && !g_afr; D12MirrorEnable(twoPass); extern int g_d12Snap; D12ViewWantSnapshots(twoPass && g_d12Snap); }
    D12ViewPickFrame();            // this frame's camera, for the head-pose match in XrOnPresent
    {   // off-screen wrapper (dx12_bridge.cpp): the game's queue is the one that executes its frame, not the swap chain's
        D12WrapUpdate();
        ID3D12CommandQueue* want = D12WrapGameQueue(); if (!want) want = g_presentQueue;
        if (want && want != g_queue) { void D12MirrorDiscardFrame(); D12MirrorDiscardFrame(); { std::lock_guard<std::mutex> l(g_callMu); g_frameReset = true; } want->AddRef(); ID3D12CommandQueue* old = g_queue; g_queue = want; if (old) old->Release(); LOGI("d12: the game's frame queue is now %p (%s)", (void*)want, want == g_presentQueue ? "the swap chain's own queue" : "followed: another queue than the swap chain's"); }
    }
    { void D12SceneScan(); D12SceneScan(); }   // does another camera than the head-tracked one draw the scene? (dx12_scene.cpp)
    D12HistFrameEnd(g_dev, g_config.activeMode == Config::Native && !g_afr);
    g_aerWanted = (g_config.activeMode == Config::Native && g_afr == 2) ? 1 : 0; D12DepthPick(g_dev);   // Fast AER: the frame's scene depth (dx12_depth.cpp)
    if (f == 1) CameraInstallLate();   // the engine's camera functions (same exe in both graphics modes)
    if ((f % 30) == 3) { D12HudBackBuffers(sc); D12TexDumpArm(); }
    D12VrsOnPresent();
    D12CopyLogFrame();
    if ((f % 15) == 7) {   // foveated DLSS settings from the panel / config
        fovdlss::Config fc = fovdlss::GetConfig();
        fc.enabled = g_config.fovDlss && HeadTrackedMode(); fc.width = fc.height = g_config.fovDlssSize; fc.debugBorder = g_config.fovDlssBorder; fc.periphDlss = false; fc.centrePreset = (unsigned)g_config.dlssPreset; fc.periphTaa = true;
        fovdlss::SetConfig(fc);
    }
    GrassMapReport();
    if ((f % 30) == 15) {   // test hook: "live.txt" in the mod folder = config keys applied now (as in DX11 mode)
        std::wstring p = ModDir() + L"\\live.txt";
        if (GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES) { if (LoadConfigPath(p, false)) LOGI("live.txt applied"); DeleteFileW(p.c_str()); }
    }
    const bool wasTrace = g_trace.exchange(false);
    if (wasTrace) LOGI("d12 trace: ---- Present (end of traced frame %llu) ----", (unsigned long long)(f - 1));
    { static uint64_t vt = 0, vf = 0; uint64_t t = GetTickCount64(); if (!vt) { vt = t; vf = f; } bool iv = t - vt >= 5000; D12ViewEndFrame(wasTrace, double(f - vf), iv); if (iv) { vt = t; vf = f; } }
    if ((f % 20) == 5) {
        std::wstring p = ModDir() + L"\\d12trace.now";
        if (GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES) { DeleteFileW(p.c_str()); g_trace = true; LOGI("d12 trace: ---- frame %llu ----", (unsigned long long)f); }
    }
    if ((f % 30) == 2) { DXGI_SWAP_CHAIN_DESC d2{}; if (SUCCEEDED(sc->GetDesc(&d2))) { g_bbW = d2.BufferDesc.Width; g_bbH = d2.BufferDesc.Height; } }
    if (f == 3) {
        DXGI_SWAP_CHAIN_DESC d{}; sc->GetDesc(&d);
        IDXGISwapChain3* s3 = nullptr; UINT idx = 0; if (SUCCEEDED(sc->QueryInterface(__uuidof(IDXGISwapChain3), (void**)&s3)) && s3) { idx = s3->GetCurrentBackBufferIndex(); s3->Release(); }
        LOGI("d12: presenting %ux%u format %d, %u buffers, swap effect %d, flags 0x%x, back buffer index %u", d.BufferDesc.Width, d.BufferDesc.Height, (int)d.BufferDesc.Format, d.BufferCount, (int)d.SwapEffect, d.Flags, idx);
    }
    uint64_t now = GetTickCount64();
    if (!lastTick) { lastTick = now; lastFrame = f; return; }
    if (now - lastTick >= 5000) {
        double fr = double(f - lastFrame); if (fr < 1) fr = 1;
        uint64_t ecl = s_ecl.exchange(0), ls = s_lists.exchange(0), dr = s_draws.exchange(0), di = s_disp.exchange(0), rt = s_rt.exchange(0), ng = s_ngxEval.exchange(0), un = s_unknownLists.exchange(0);
        char tids[512] = {}; size_t tn = 0;
        {   std::lock_guard<std::mutex> l(g_tidMu);
            tn += snprintf(tids + tn, sizeof(tids) - tn, "recording threads %zu [", g_recTid.size());
            int k = 0; for (auto& t : g_recTid) { if (k++ < 12 && tn < sizeof(tids) - 40) tn += snprintf(tids + tn, sizeof(tids) - tn, " %lu:%.1f", t.first, double(t.second) / fr); }
            tn += snprintf(tids + tn, sizeof(tids) - tn, " ], submitting threads %zu [", g_eclTid.size());
            k = 0; for (auto& t : g_eclTid) { if (k++ < 6 && tn < sizeof(tids) - 40) tn += snprintf(tids + tn, sizeof(tids) - tn, " %lu:%.1f", t.first, double(t.second) / fr); }
            tn += snprintf(tids + tn, sizeof(tids) - tn, " ]");
            g_recTid.clear(); g_eclTid.clear();
        }
        size_t open = 0, closed = 0; { std::lock_guard<std::mutex> l(g_mu); open = g_open.size(); closed = g_closed.size(); if (closed > 4000) g_closed.clear(); }
        { char br[700]; void D12BridgeReport(char*, size_t); void XrReport(char*, size_t); D12BridgeReport(br, 160); size_t l = strlen(br); snprintf(br + l, sizeof(br) - l, " | "); l = strlen(br); XrReport(br + l, sizeof(br) - l); LOGI("%s", br); }
        LOGI("d12 stats: %.1f fps | per frame: %.1f ExecuteCommandLists, %.1f lists (%.1f not seen recording), %.0f draws, %.1f dispatches, %.1f RT binds, %.2f NGX evaluates | %s | lists open %zu, closed-not-executed %zu",
             fr * 1000.0 / double(now - lastTick), ecl / fr, ls / fr, un / fr, dr / fr, di / fr, rt / fr, ng / fr, tids, open, closed);
        { char hr2[400]; D12HudReport(hr2, sizeof(hr2)); LOGI("%s", hr2); D12WrapReport(hr2, sizeof(hr2)); LOGI("%s", hr2); D12HudTraceReport(hr2, sizeof(hr2)); LOGI("%s", hr2); }
        { char sr[200]; D12ShadowReport(sr, sizeof(sr)); LOGI("%s", sr); }
        { void FastAerReport(); D12DepthReport(); FastAerReport(); }
        { char vr[240]; D12VrsReport(vr, sizeof(vr)); LOGI("%s", vr); } fovdlss::Report();
        LOGI("d12 NGX: right-eye evaluates %.2f per frame (%llu failed)", s_eyeEval.exchange(0) / (fr > 0 ? fr : 1.0), (unsigned long long)s_eyeEvalFail.load());
        { char ht[2048]; HeadTrackReport(ht, sizeof(ht)); LOGI("  %s", ht); D12MirrorReport(ht, sizeof(ht)); LOGI("  %s", ht); }
        if (++n == 2 || n == 12) LogModules();
        lastTick = now; lastFrame = f;
    }
}

} // namespace so6vr
