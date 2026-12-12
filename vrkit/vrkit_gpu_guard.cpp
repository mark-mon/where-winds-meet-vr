// vrkit GPU guard - see vrkit_gpu_guard.h.
#include "vrkit_gpu_guard.h"
#include "vrkit_options.h"   // vrkit::Log
#include <windows.h>
#include <d3d12.h>
#include <intrin.h>
#include <atomic>
#include <mutex>
#include <vector>
#include <cstdio>
#include <cstdint>

namespace vrkit {
namespace gpu_guard {
namespace {

constexpr ULONGLONG kMinMs = 5000;
constexpr uint64_t kMinPresents = 30;

struct Dead { IUnknown* obj; ULONGLONG t; uint64_t present; };
struct Guarded { IUnknown* obj; ULONGLONG since; uint64_t present; uint64_t bytes; };
std::mutex g_mu;
std::vector<Dead> g_dead;
std::vector<Guarded> g_guarded;
std::atomic<uint64_t> g_presents{0}, g_tracked{0}, g_held{0}, g_freed{0}, g_heldBytes{0};
std::atomic<long> g_deferred{0};
std::atomic<bool> g_on{false};
uintptr_t g_modLo = 0, g_modHi = 0;

typedef HRESULT(STDMETHODCALLTYPE* PFN_CCR)(ID3D12Device*, const D3D12_HEAP_PROPERTIES*, D3D12_HEAP_FLAGS, const D3D12_RESOURCE_DESC*, D3D12_RESOURCE_STATES, const D3D12_CLEAR_VALUE*, REFIID, void**);
typedef HRESULT(STDMETHODCALLTYPE* PFN_CH)(ID3D12Device*, const D3D12_HEAP_DESC*, REFIID, void**);
typedef HRESULT(STDMETHODCALLTYPE* PFN_CPR)(ID3D12Device*, ID3D12Heap*, UINT64, const D3D12_RESOURCE_DESC*, D3D12_RESOURCE_STATES, const D3D12_CLEAR_VALUE*, REFIID, void**);
PFN_CCR o_CCR = nullptr; PFN_CH o_CH = nullptr; PFN_CPR o_CPR = nullptr;

bool FromMod(void* ret) { uintptr_t a = (uintptr_t)ret; return a >= g_modLo && a < g_modHi; }
void Track(void** ppv, uint64_t bytes) {
    if (!ppv || !*ppv) return;
    IUnknown* u = static_cast<IUnknown*>(*ppv); u->AddRef();
    std::lock_guard<std::mutex> l(g_mu);
    g_guarded.push_back({u, 0, 0, bytes}); g_tracked.fetch_add(1);
}
uint64_t SizeOf(ID3D12Device* d, const D3D12_RESOURCE_DESC* desc) {
    if (!desc) return 0;
    D3D12_RESOURCE_ALLOCATION_INFO ai = d->GetResourceAllocationInfo(0, 1, desc);
    return ai.SizeInBytes == UINT64_MAX ? 0 : ai.SizeInBytes;
}
HRESULT STDMETHODCALLTYPE Hk_CCR(ID3D12Device* s, const D3D12_HEAP_PROPERTIES* hp, D3D12_HEAP_FLAGS hf, const D3D12_RESOURCE_DESC* d, D3D12_RESOURCE_STATES st, const D3D12_CLEAR_VALUE* cv, REFIID riid, void** ppv) {
    void* ret = _ReturnAddress();
    HRESULT hr = o_CCR(s, hp, hf, d, st, cv, riid, ppv);
    if (SUCCEEDED(hr) && FromMod(ret)) Track(ppv, SizeOf(s, d));
    return hr;
}
HRESULT STDMETHODCALLTYPE Hk_CH(ID3D12Device* s, const D3D12_HEAP_DESC* d, REFIID riid, void** ppv) {
    void* ret = _ReturnAddress();
    HRESULT hr = o_CH(s, d, riid, ppv);
    if (SUCCEEDED(hr) && FromMod(ret)) Track(ppv, d ? d->SizeInBytes : 0);
    return hr;
}
HRESULT STDMETHODCALLTYPE Hk_CPR(ID3D12Device* s, ID3D12Heap* h, UINT64 off, const D3D12_RESOURCE_DESC* d, D3D12_RESOURCE_STATES st, const D3D12_CLEAR_VALUE* cv, REFIID riid, void** ppv) {
    void* ret = _ReturnAddress();
    HRESULT hr = o_CPR(s, h, off, d, st, cv, riid, ppv);
    if (SUCCEEDED(hr) && FromMod(ret)) Track(ppv, 0);
    return hr;
}
// ---- the rest of what the Starfield shim covers: shader-visible descriptor heaps, reserved resources and the newer
// variants of the create calls (ID3D12Device4 / 8 / 10). Their arguments are all pointer- or integer-sized, so one
// forwarder per argument count is enough; the last argument is always the returned object.
extern "C" {
extern const int vrkit_gg_CreateDescriptorHeap, vrkit_gg_CreateCommittedResource, vrkit_gg_CreateHeap, vrkit_gg_CreatePlacedResource,
    vrkit_gg_CreateReservedResource, vrkit_gg_CreateCommittedResource1, vrkit_gg_CreateHeap1, vrkit_gg_CreateReservedResource1,
    vrkit_gg_CreateCommittedResource2, vrkit_gg_CreatePlacedResource1, vrkit_gg_CreateCommittedResource3, vrkit_gg_CreatePlacedResource2,
    vrkit_gg_CreateReservedResource2;
}
typedef uintptr_t A;
#define VRKIT_GG_FWD(NAME, DECL, CALL, PPV, BYTES)                                             \
    HRESULT(STDMETHODCALLTYPE* o_##NAME) DECL = nullptr;                                       \
    HRESULT STDMETHODCALLTYPE Hk_##NAME DECL {                                                 \
        void* ret = _ReturnAddress();                                                          \
        HRESULT hr = o_##NAME CALL;                                                            \
        if (SUCCEEDED(hr) && FromMod(ret)) Track((void**)(PPV), (uint64_t)(BYTES));            \
        return hr;                                                                             \
    }
VRKIT_GG_FWD(Reserved,   (void* s, A a1, A a2, A a3, A a4, A a5),                               (s, a1, a2, a3, a4, a5), a5, 0)
VRKIT_GG_FWD(Committed1, (void* s, A a1, A a2, A a3, A a4, A a5, A a6, A a7, A a8),             (s, a1, a2, a3, a4, a5, a6, a7, a8), a8, 0)
VRKIT_GG_FWD(Heap1,      (void* s, const D3D12_HEAP_DESC* d, A a2, A a3, A a4),                 (s, d, a2, a3, a4), a4, d ? d->SizeInBytes : 0)
VRKIT_GG_FWD(Reserved1,  (void* s, A a1, A a2, A a3, A a4, A a5, A a6),                         (s, a1, a2, a3, a4, a5, a6), a6, 0)
VRKIT_GG_FWD(Committed2, (void* s, A a1, A a2, A a3, A a4, A a5, A a6, A a7, A a8),             (s, a1, a2, a3, a4, a5, a6, a7, a8), a8, 0)
VRKIT_GG_FWD(Placed1,    (void* s, A a1, A a2, A a3, A a4, A a5, A a6, A a7),                   (s, a1, a2, a3, a4, a5, a6, a7), a7, 0)
VRKIT_GG_FWD(Committed3, (void* s, A a1, A a2, A a3, A a4, A a5, A a6, A a7, A a8, A a9, A a10), (s, a1, a2, a3, a4, a5, a6, a7, a8, a9, a10), a10, 0)
VRKIT_GG_FWD(Placed2,    (void* s, A a1, A a2, A a3, A a4, A a5, A a6, A a7, A a8, A a9),       (s, a1, a2, a3, a4, a5, a6, a7, a8, a9), a9, 0)
VRKIT_GG_FWD(Reserved2,  (void* s, A a1, A a2, A a3, A a4, A a5, A a6, A a7, A a8),             (s, a1, a2, a3, a4, a5, a6, a7, a8), a8, 0)
HRESULT(STDMETHODCALLTYPE* o_DescHeap)(ID3D12Device*, const D3D12_DESCRIPTOR_HEAP_DESC*, REFIID, void**) = nullptr;
HRESULT STDMETHODCALLTYPE Hk_DescHeap(ID3D12Device* s, const D3D12_DESCRIPTOR_HEAP_DESC* d, REFIID riid, void** ppv) {
    void* ret = _ReturnAddress();
    HRESULT hr = o_DescHeap(s, d, riid, ppv);
    // only shader-visible heaps are GPU objects a recorded command list refers to
    if (SUCCEEDED(hr) && d && (d->Flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE) && FromMod(ret)) Track(ppv, 0);
    return hr;
}
struct Call { void (*fn)(void*); void* arg; ULONGLONG t; uint64_t present; };
std::vector<Call> g_calls;

bool Patch(void** vtbl, int slot, void* hook, void** orig) {
    if (vtbl[slot] == hook) return true;
    DWORD old = 0;
    if (!VirtualProtect(&vtbl[slot], sizeof(void*), PAGE_READWRITE, &old)) return false;
    *orig = vtbl[slot]; vtbl[slot] = hook;
    VirtualProtect(&vtbl[slot], sizeof(void*), old, &old);
    return true;
}

void Sweep(uint64_t p) {
    const ULONGLONG now = GetTickCount64();
    std::vector<IUnknown*> go; uint64_t goBytes = 0, newBytes = 0; int newN = 0;
    {
        std::lock_guard<std::mutex> l(g_mu);
        for (size_t i = 0; i < g_guarded.size();) {
            Guarded& g = g_guarded[i];
            g.obj->AddRef(); const ULONG c = g.obj->Release();
            if (c <= 1) {                       // only our reference is left: the mod released it
                if (!g.since) { g.since = now; g.present = p; g_held.fetch_add(1); newN++; newBytes += g.bytes; g_heldBytes.fetch_add(g.bytes); }
                else if (now - g.since >= kMinMs && p - g.present >= kMinPresents) {
                    go.push_back(g.obj); goBytes += g.bytes; g_heldBytes.fetch_sub(g.bytes);
                    g = g_guarded.back(); g_guarded.pop_back(); continue;
                }
            } else if (g.since) { g_heldBytes.fetch_sub(g.bytes); g.since = 0; }
            ++i;
        }
        for (size_t i = 0; i < g_dead.size();) {
            if (now - g_dead[i].t >= kMinMs && p - g_dead[i].present >= kMinPresents) { go.push_back(g_dead[i].obj); g_dead[i] = g_dead.back(); g_dead.pop_back(); }
            else ++i;
        }
        g_deferred = (long)(g_dead.size() + g_calls.size());
    }
    std::vector<Call> run;
    {
        std::lock_guard<std::mutex> l(g_mu);
        for (size_t i = 0; i < g_calls.size();) {
            if (now - g_calls[i].t >= kMinMs && p - g_calls[i].present >= kMinPresents) { run.push_back(g_calls[i]); g_calls[i] = g_calls.back(); g_calls.pop_back(); }
            else ++i;
        }
    }
    for (Call& c : run) c.fn(c.arg);
    for (IUnknown* o : go) o->Release();
    g_freed.fetch_add(go.size());
    if (newBytes >= (16ull << 20)) Log("GPU guard: %d object(s), %.0f MB released by the mod - held 5 s / 30 frames before they are freed (held now %.0f MB)", newN, newBytes / 1048576.0, g_heldBytes.load() / 1048576.0);
    if (goBytes >= (16ull << 20)) Log("GPU guard: freed %zu held object(s), %.0f MB", go.size(), goBytes / 1048576.0);
    static ULONGLONG lastLog = 0;
    if (now - lastLog > 60000) { lastLog = now; Log("%s", Status()); }
}

} // namespace

bool Install(ID3D12Device* device) {
    if (!device) return false;
    if (g_on.load()) return true;
    HMODULE self = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, reinterpret_cast<LPCWSTR>(&Install), &self) || !self) return false;
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(self);
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(reinterpret_cast<const uint8_t*>(self) + dos->e_lfanew);
    g_modLo = (uintptr_t)self; g_modHi = g_modLo + nt->OptionalHeader.SizeOfImage;
    void** v = *reinterpret_cast<void***>(device);
    bool ok = Patch(v, vrkit_gg_CreateCommittedResource, (void*)Hk_CCR, (void**)&o_CCR) && Patch(v, vrkit_gg_CreateHeap, (void*)Hk_CH, (void**)&o_CH) &&
              Patch(v, vrkit_gg_CreatePlacedResource, (void*)Hk_CPR, (void**)&o_CPR);
    int extra = 0;
    if (ok) {
        extra += Patch(v, vrkit_gg_CreateReservedResource, (void*)Hk_Reserved, (void**)&o_Reserved);
        extra += Patch(v, vrkit_gg_CreateDescriptorHeap, (void*)Hk_DescHeap, (void**)&o_DescHeap);
        // The newer interfaces share the object's one vtable; their slots exist only if the device implements them.
        IUnknown* q = nullptr;
        if (SUCCEEDED(device->QueryInterface(__uuidof(ID3D12Device4), (void**)&q)) && q) {
            q->Release();
            extra += Patch(v, vrkit_gg_CreateCommittedResource1, (void*)Hk_Committed1, (void**)&o_Committed1);
            extra += Patch(v, vrkit_gg_CreateHeap1, (void*)Hk_Heap1, (void**)&o_Heap1);
            extra += Patch(v, vrkit_gg_CreateReservedResource1, (void*)Hk_Reserved1, (void**)&o_Reserved1);
        }
        q = nullptr;
        if (SUCCEEDED(device->QueryInterface(__uuidof(ID3D12Device8), (void**)&q)) && q) {
            q->Release();
            extra += Patch(v, vrkit_gg_CreateCommittedResource2, (void*)Hk_Committed2, (void**)&o_Committed2);
            extra += Patch(v, vrkit_gg_CreatePlacedResource1, (void*)Hk_Placed1, (void**)&o_Placed1);
        }
        q = nullptr;
        if (SUCCEEDED(device->QueryInterface(__uuidof(ID3D12Device10), (void**)&q)) && q) {
            q->Release();
            extra += Patch(v, vrkit_gg_CreateCommittedResource3, (void*)Hk_Committed3, (void**)&o_Committed3);
            extra += Patch(v, vrkit_gg_CreatePlacedResource2, (void*)Hk_Placed2, (void**)&o_Placed2);
            extra += Patch(v, vrkit_gg_CreateReservedResource2, (void*)Hk_Reserved2, (void**)&o_Reserved2);
        }
        Log("GPU guard: also covering %d of 10 further create calls (descriptor heaps, reserved resources, Device4 / 8 / 10 variants)", extra);
    }
    g_on = ok;
    Log(ok ? "GPU guard: the mod's textures, buffers and heaps are held 5 s / 30 frames after the mod releases them (0x139 bluescreen rule)"
           : "GPU guard: could not patch the device - NOT active");
    return ok;
}

void Defer(IUnknown* obj) {
    if (!obj) return;
    std::lock_guard<std::mutex> l(g_mu);
    g_dead.push_back({obj, GetTickCount64(), g_presents.load()}); g_deferred = (long)(g_dead.size() + g_calls.size());
}

void DeferCall(void (*fn)(void*), void* arg) {
    if (!fn) return;
    std::lock_guard<std::mutex> l(g_mu);
    g_calls.push_back({fn, arg, GetTickCount64(), g_presents.load()}); g_deferred = (long)(g_dead.size() + g_calls.size());
}

void OnPresent() {
    const uint64_t p = g_presents.fetch_add(1) + 1;
    if ((p & 3) == 0) Sweep(p);
}

int WaitIdle(ID3D12Device* device, ID3D12CommandQueue* const* queues, int count, unsigned timeoutMs) {
    if (!device || !queues || count <= 0) return 0;
    ID3D12Fence* f = nullptr;
    if (FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence), (void**)&f)) || !f) return 0;
    HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    int idle = 0; UINT64 v = 0;
    for (int i = 0; i < count && ev; i++) {
        if (!queues[i]) continue;
        ++v;
        if (FAILED(queues[i]->Signal(f, v))) continue;
        if (f->GetCompletedValue() >= v) { idle++; continue; }
        if (SUCCEEDED(f->SetEventOnCompletion(v, ev)) && WaitForSingleObject(ev, timeoutMs) == WAIT_OBJECT_0) idle++;
    }
    if (ev) CloseHandle(ev);
    f->Release();
    return idle;
}

const char* Status() {
    static char b[160];
    snprintf(b, sizeof(b), "GPU guard: %llu objects, %llu held (%.0f MB now), %llu freed, %ld deferred", (unsigned long long)g_tracked.load(),
             (unsigned long long)g_held.load(), g_heldBytes.load() / 1048576.0, (unsigned long long)g_freed.load(), g_deferred.load());
    return b;
}

} // namespace gpu_guard
} // namespace vrkit
