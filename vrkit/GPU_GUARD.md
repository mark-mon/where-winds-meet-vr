# vrkit GPU guard (D3D12) - the 0x139 bluescreen rule as one shared module

Files: `vrkit_gpu_guard.h`, `vrkit_gpu_guard.cpp`, `vrkit_gpu_guard_vt.c` (needs only `vrkit_options.*` for `vrkit::Log`).
The `.c` file must be compiled as C (it reads the vtable slot numbers from the C layout in d3d12.h); add it to the build next to the `.cpp`.
Call `vrkit::SetLog(...)` BEFORE `Install` or the two install lines never reach the log.
Background: `..\gpu_bluescreens.txt`, `..\nvidia_0x139_report\REPORT.md`. First used in FORSPOKEN VR stage 21 (2026-12-08);
same scheme as the Starfield VR shim, FF16VR `gpu_retire` and CDVR 1.4.3 `InstallGuard`, without project dependencies.

## What it does

1. **During play.** `Install(device)` patches `ID3D12Device::CreateCommittedResource`, `CreateHeap` and
   `CreatePlacedResource` in the device's vtable. Objects created by code inside the mod's own DLL (by return address)
   get one extra reference. When the mod has dropped all of its own references, the object is held **5 s and 30
   presents** and only then released - whatever code path dropped it. The game's objects are not touched.
   `Defer(obj)` puts anything else (descriptor heaps, pipeline objects that were recorded, NGX wrappers ...) in the same
   queue.
2. **At exit.** `WaitIdle(device, queues, n, ms)` signals a fence on each command queue and waits until the GPU has
   finished everything submitted. Call it from the mod's ExitProcess / TerminateProcess(self) / RtlExitUserProcess hook
   AFTER the mod has stopped its own GPU work (no more copies recorded into the game's lists, no more submissions, the
   XR session ended so the compositor lets go of shared textures). Release nothing afterwards.

## Adding it to a mod

```cpp
#include "vrkit/vrkit_gpu_guard.h"
vrkit::gpu_guard::Install(gameDevice);          // as soon as the mod has the game's ID3D12Device, before it creates textures
vrkit::gpu_guard::OnPresent();                  // once per game Present
vrkit::gpu_guard::Defer(obj);                   // instead of obj->Release() for non-resource objects replaced at run time
// exit hook:
StopMyGpuWork(); EndXrSession();                // the mod's own code, bounded waits
vrkit::gpu_guard::WaitIdle(dev, queues, n, 1000);
```

- Log lines: `GPU guard: N object(s), X MB released by the mod - held ...`, `GPU guard: freed ...`, and a status line
  once a minute (`vrkit::gpu_guard::Status()`); put the status in the exit line too.
- The vtable patch is per device class: a Streamline / proxy device has its own vtable - install on the object the
  mod actually calls.
- D3D11 objects need none of this (the D3D11 runtime defers destruction itself).
- NGX features and anything handed to an upscaler SDK still need their own deferred release (see gpu_bluescreens.txt).
- A pass on a test PC proves nothing about the bluescreen (it never reproduced there); it proves the guard and the
  exit sequence run. FORSPOKEN test 473: 12 objects / 108 MB held and freed after a mode switch; exit: XR session
  ended, 4 of 4 queues idle in 62 ms.

## Update 2026-12-09: wider coverage and DeferCall

Ported from the Starfield `version.dll` shim (starfieldvrfix), so that every mod gets it without a second DLL:

- Besides CreateCommittedResource / CreateHeap / CreatePlacedResource the guard now also patches CreateReservedResource,
  CreateDescriptorHeap (shader-visible heaps only - those are the ones the GPU reads) and, when the device implements
  them, the Device4 / Device8 / Device10 variants (CreateCommittedResource1/2/3, CreateHeap1, CreateReservedResource1/2,
  CreatePlacedResource1/2). As before only objects created FROM THE MOD'S OWN MODULE are held; the game's are untouched.
  The log says `GPU guard: also covering N of 10 further create calls`.
- `DeferCall(fn, arg)` runs `fn(arg)` after the same 5 s + 30 presents. Use it for releases that are not a COM Release:
  NGX / DLSS feature handles (`NVSDK_NGX_D3D12_ReleaseFeature`), Streamline resources, an OpenXR swapchain destroy.
- What it still does NOT cover: objects the game itself frees (that needs the whole-process shim), and anything the
  driver does on its own at process exit. For exit, stop the mod's GPU work, `WaitIdle`, sleep ~300 ms, `WaitIdle` again
  (FSPVR `FspOnExit`, config `exit_settle_ms`).
