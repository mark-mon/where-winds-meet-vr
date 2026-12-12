// vrkit - reusable pieces for VR game mods.
// GPU guard (D3D12): nothing the GPU may still use is freed at once, and nothing of the mod is in flight at exit.
// Background: sharedtools\gpu_bluescreens.txt and sharedtools\nvidia_0x139_report\REPORT.md - bugcheck 0x139
// (corrupt LIST_ENTRY, nvlddmkm.sys in a DPC) after a mod released D3D12 objects that queued work still referenced.
// Same scheme as the Starfield VR shim, FF16VR gpu_retire and CDVR 1.4.3, without project dependencies.
//
//   vrkit::gpu_guard::Install(device);      once, as early as the mod sees the game's ID3D12Device
//   vrkit::gpu_guard::OnPresent();          once per game Present
//   vrkit::gpu_guard::Defer(obj);           for anything else replaced at run time (takes over the reference)
//   vrkit::gpu_guard::WaitIdle(device, queues, n, 1000);   at process exit, after the mod stopped its own GPU work
//
// Install patches the device's create calls in its vtable: CreateCommittedResource / CreatePlacedResource / CreateHeap,
// and (as in the Starfield shim) CreateReservedResource, shader-visible CreateDescriptorHeap and the ID3D12Device4 / 8 /
// 10 variants (CreateCommittedResource1-3, CreateHeap1, CreatePlacedResource1-2, CreateReservedResource1-2).
// Objects created by code inside THIS module (the mod's DLL, by return address) get one extra reference; when the mod
// has released its own references, the object is held 5 s AND 30 presents and only then released - whatever code path
// dropped it. The game's own objects are not touched. At exit held objects are simply never released.
#pragma once
#include <cstddef>

struct IUnknown;
struct ID3D12Device;
struct ID3D12CommandQueue;

namespace vrkit {
namespace gpu_guard {

bool Install(ID3D12Device* device);
void OnPresent();
void Defer(IUnknown* obj);
// Run fn(arg) after the same 5 s + 30 presents, on the Present thread. For releases that are not a COM Release:
// an NGX / DLSS feature (NVSDK_NGX_D3D12_ReleaseFeature), a Streamline resource, an upscaler context. Never run at
// process exit (whatever is still queued then is dropped).
void DeferCall(void (*fn)(void*), void* arg);
// Signals a fence on each queue and waits (timeoutMs per queue) until the GPU has finished everything submitted so far.
// Returns the number of queues that went idle in time.
int WaitIdle(ID3D12Device* device, ID3D12CommandQueue* const* queues, int count, unsigned timeoutMs);
// "GPU guard: 123 objects, 4 held (512 MB now), 60 freed, 2 deferred"
const char* Status();

} // namespace gpu_guard
} // namespace vrkit
