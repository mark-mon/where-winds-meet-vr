// GPU safety (0.10.54): the 0x139 bluescreen rule from sharedtools\gpu_bluescreens.txt and nvidia_0x139_report\REPORT.md.
// Bugcheck 0x139 / 3 (corrupt LIST_ENTRY, nvlddmkm.sys in a DPC) follows when a D3D12 object is released while work the GPU
// has queued still uses it - typically on a resize - and, on RTX 50 cards, when the process exits with the mod's work in
// flight. The user hit it in WWM on 2026-12-12 sizing the game window up and down until the VRAM was full.
//
// Three layers:
//  1. vrkit::gpu_guard on the game's ID3D12Device: every committed / placed / reserved resource, heap and shader-visible
//     descriptor heap created FROM THIS DLL keeps one extra reference and is freed only 5 s AND 30 presents after the mod
//     dropped it, whatever code path dropped it.
//  2. GpuRetire(obj): the release sites that replace D3D12 objects at run time hand them to the guard's deferred queue
//     instead of Release(). Belt and braces: covers objects created through a device the guard is not installed on
//     (a Streamline proxy has its own vtable).
//  3. Orderly exit (config SafeExit, default 1): ExitProcess / RtlExitUserProcess / TerminateProcess(self) first stop the
//     mod's GPU work (Present and ExecuteCommandLists pass straight through, the XR thread ends its session), then wait
//     until every command queue the game submitted to is idle, settle 300 ms, wait again, and only then let the process go.
#include <windows.h>
#include <d3d12.h>
#include <atomic>
#include <mutex>
#include <vector>
#include "hook_util.h"
#include "log.h"
#include "vrkit_gpu_guard.h"
#include "vrkit_options.h"

namespace so6vr {

std::atomic<bool> g_gpuExiting{false};   // set once at process exit: the mod stops recording and submitting GPU work
std::atomic<bool> g_xrStopped{false};    // the XR thread has ended its session (xr_runtime.cpp)
std::atomic<bool> g_xrAlive{false};      // the XR thread is running (it may never start: no headset runtime)
int g_safeExit = 1;                      // config SafeExit

namespace {
std::atomic<bool> g_installed{false};
ID3D12Device* g_dev = nullptr;
std::mutex g_qMu; std::vector<ID3D12CommandQueue*> g_queues;   // every queue the game submitted to (AddRef'd, never released)
void GuardLog(const char* m) { LOGI("%s", m); }

typedef VOID(NTAPI* PFN_RtlExitUserProcess)(LONG);   // (NTSTATUS)
typedef BOOL(WINAPI* PFN_TerminateProcess)(HANDLE, UINT);
PFN_RtlExitUserProcess o_RtlExit = nullptr;
PFN_TerminateProcess o_Terminate = nullptr;
std::atomic<bool> g_exitDone{false};

void OrderlyExit(const char* how) {
    if (g_exitDone.exchange(true)) return;
    if (!g_safeExit || !g_installed.load()) { LOGI("exit (%s): no D3D12 work of the mod to stop", how); return; }
    const ULONGLONG t0 = GetTickCount64();
    g_gpuExiting = true;   // from here Present / ExecuteCommandLists of the mod pass straight through
    // The XR thread sees the flag at its next loop (at most one headset frame) and ends the session, so the compositor
    // lets go of the shared textures.
    while (g_xrAlive.load() && !g_xrStopped.load() && GetTickCount64() - t0 < 1000) Sleep(5);
    const bool xrOff = !g_xrAlive.load() || g_xrStopped.load();
    std::vector<ID3D12CommandQueue*> qs; { std::lock_guard<std::mutex> l(g_qMu); qs = g_queues; }
    int idle1 = vrkit::gpu_guard::WaitIdle(g_dev, qs.data(), (int)qs.size(), 1000);
    Sleep(300);   // let anything still on its way (the game's own last frame, the driver's present work) settle
    int idle2 = vrkit::gpu_guard::WaitIdle(g_dev, qs.data(), (int)qs.size(), 1000);
    LOGI("exit (%s): mod GPU work stopped, XR session %s, %d / %d queues idle, then %d / %d after 300 ms (%llu ms) | %s", how,
         xrOff ? "ended" : "NOT ended in 1 s", idle1, (int)qs.size(), idle2, (int)qs.size(), (unsigned long long)(GetTickCount64() - t0),
         vrkit::gpu_guard::Status());   // (every log line is flushed as it is written)
}

VOID NTAPI Hk_RtlExitUserProcess(LONG code) { OrderlyExit("ExitProcess"); o_RtlExit(code); }
BOOL WINAPI Hk_TerminateProcess(HANDLE h, UINT code) {
    if (h == GetCurrentProcess() || GetProcessId(h) == GetCurrentProcessId()) OrderlyExit("TerminateProcess");
    return o_Terminate(h, code);
}
} // namespace

// dx12_probe.cpp, D12OnSwapChain: the game's device, as early as the mod sees it and before it creates textures.
void GpuSafetyInstall(ID3D12Device* dev) {
    if (!dev || g_installed.exchange(true)) return;
    dev->AddRef(); g_dev = dev;   // kept for the exit fences
    vrkit::SetLog(&GuardLog);
    vrkit::gpu_guard::Install(dev);
    if (g_safeExit) {
        HMODULE nt = GetModuleHandleW(L"ntdll.dll"), kb = GetModuleHandleW(L"kernelbase.dll");
        void* rtl = nt ? (void*)GetProcAddress(nt, "RtlExitUserProcess") : nullptr;
        void* term = kb ? (void*)GetProcAddress(kb, "TerminateProcess") : nullptr;
        if (rtl) Hook(rtl, (void*)Hk_RtlExitUserProcess, (void**)&o_RtlExit, "ntdll!RtlExitUserProcess (orderly exit)");
        if (term) Hook(term, (void*)Hk_TerminateProcess, (void**)&o_Terminate, "kernelbase!TerminateProcess (orderly exit)");
    } else LOGI("exit: SafeExit = 0 - the mod does not wait for the GPU when the game quits");
}

// Diagnostic: the guard patches one vtable. A device reached another way (resource->GetDevice under a Streamline proxy)
// can have a different one; its creations are then covered only by GpuRetire at the release sites. Logged once each.
void GpuSafetyCheckDevice(ID3D12Device* d, const char* who) {
    if (!d || !g_installed.load() || !g_dev) return;
    static std::atomic<int> said{0};
    if (*reinterpret_cast<void**>(d) == *reinterpret_cast<void**>(g_dev)) return;
    if (said.fetch_add(1) < 4) LOGW("GPU guard: %s creates on device %p (vtable %p), the guard is on %p (vtable %p) - its objects are covered by the deferred releases only",
                                    who, (void*)d, *reinterpret_cast<void**>(d), (void*)g_dev, *reinterpret_cast<void**>(g_dev));
}

// Once per game Present (d3d_hooks.cpp).
void GpuSafetyOnPresent() { if (g_installed.load()) vrkit::gpu_guard::OnPresent(); }

// ExecuteCommandLists hook: remember the queue for the exit wait.
void GpuSafetyNoteQueue(ID3D12CommandQueue* q) {
    if (!q) return;
    static thread_local ID3D12CommandQueue* last = nullptr;
    if (q == last) return;
    last = q;
    std::lock_guard<std::mutex> l(g_qMu);
    for (auto* x : g_queues) if (x == q) return;
    if (g_queues.size() >= 16) return;
    q->AddRef(); g_queues.push_back(q);
    LOGI("gpu safety: command queue %p (type %d) noted for the exit wait", (void*)q, (int)q->GetDesc().Type);
}

// Instead of Release() for any D3D12 object the mod replaces at run time: freed 5 s + 30 presents later. Takes over the
// caller's reference; sets the pointer to null. Before the guard is installed (cannot happen for D3D12 objects, which need
// the device) it falls back to Release().
void GpuRetire(IUnknown* obj) {
    if (!obj) return;
    if (g_installed.load()) vrkit::gpu_guard::Defer(obj); else obj->Release();
}

} // namespace so6vr
