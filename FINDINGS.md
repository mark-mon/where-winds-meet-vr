# Where Winds Meet VR - findings

## Install / launch (test PC)
- Official NetEase launcher install, not Steam: `D:\wwm`. Launcher `D:\wwm\Win32\deploy\launcher.exe` (Qt).
  Game `D:\wwm\wwm_standard\Engine\Binaries\Win64r\wwm.exe` (Win64rh holds an identical copy).
- Build 2026-11-14 r65319, version 1.15.5.65319. Launcher setting.ini: `DX12=false` -> game runs D3D11.
- Both launcher.exe and wwm.exe have `requireAdministrator` manifests.
- Launcher starts the game as `wwm.exe --launch-type=launcher`; starting it that way directly (no launcher click) works.
- Login: NetEase "mpay" window (class MPAY_SWITCH_ACCOUNT, 360x380) remembers the account; one click on Log In.
- Flow: login -> title (Start at 1667,471 in window coords) -> "Loading Data" -> keyboard tutorial prompt (Esc) ->
  character menu "Resume <name>" (1692,471) -> world. Main window title "Where Winds Meet", class name is random
  per run. Window 1936x1119 incl. border at -8,-19 (1920x1080 client).
- NVIDIA driver warning box may appear: close only that one; leave all other dialogs alone.

## Protection
- wwm.exe is packed: .text/.rdata/.data have raw size 0 on disk, a 58 MB encrypted section (.BZA, entropy 8.0),
  random section names, one import per DLL, TLS callbacks. Analyse a memory dump, not the file.
- No kernel anti-cheat driver or service installed. In-process: detect.dll, NtUniSdkDetect.dll, libenvsdk.dll,
  CrashHunter (crash reporter: UniCrashReporter.exe child process).
- Loaded graphics modules (DX11 mode): d3d11, dxgi, d3d9, nvwgf2umx, libxess_dx11, NRD, GFSDK_Aftermath. DLSS via
  Streamline is available in the folder.

## Loader / proxy
- `d3d11.dll` proxy in Win64r IS loaded (static import of wwm.exe) and the game runs with it; two
  D3D11CreateDevice calls at startup: #1 from wwm.exe+0x4100f1 (type HARDWARE, null adapter - probably a probe
  device), #2 from wwm.exe+0x488d28 (explicit adapter, FL 11_1 = 0xb100) - the real device.
- BUT a d3d11.dll in the game folder triggers a "Download Notification - Downloading resources, please be wait..."
  Yes/No dialog ~4-10 s after start, before the login window; "No" closes the game (test 011).
- A dummy unknown file (txt) in Win64r does NOT trigger it, and a **dxgi.dll proxy does not either**: it is loaded
  (as a dependency of d3d11.dll), logs, and the game reaches the login window. => The loader is dxgi.dll.
- Mod files (config, logs, later the core) live in %LOCALAPPDATA%\WWMVR\, not in the game folder.
- Test 012: dxgi.dll proxy (loader 0.1.1) through login -> world, 6 min in the world, no dialog, no kick, clean
  stop. Factory calls: CreateDXGIFactory2 from d3d11.dll (device creation), CreateDXGIFactory1 from
  wwm.exe+0x40fefa and +0x41e396, CreateDXGIFactory from the CC video player (launcher-style video SDK, ignore).
  Memory ~4.6 GB in world, ~195 threads.

## Session 2 findings (mod 0.2 - 0.4)
### Code base
- Mod = Star Ocean The Divine Force VR code (github mark-mon/Star_Ocean_The_Divine_Force_VR, namespace so6vr) on the
  dxgi.dll proxy entry (src/mod/dllmain.cpp, gen/dxgi_thunks.cpp). Build: scripts/build_mod.sh (env from
  so6/scripts/setup_env.sh: LLVM 22, MinHook, OpenXR 1.1.65). Files in %LOCALAPPDATA%\WWMVR (config.txt, wwmvr.log,
  openxr_loader.dll loaded by full path). Game-specific SO6 parts (camera_probe, native_stereo, render_res,
  head_tracking offsets) are inactive (exeMatches = false).
- Deadlock found: SO6 logged the window title with GetWindowTextW inside CreateSwapChain -> WM_GETTEXT to the
  game's window thread, which waits for that call. Use InternalGetWindowText.
- Theater (stage 3) works: builds\theater (0.2.1): 1920x1080 quad at 60 headset fps on the null HMD.
### Engine: NetEase Messiah (RTTI available: 12.5k classes; rtti.py / wdis.py / xref.py in the RE folder)
- Memory dump: DumpExeAfterSec = N writes the unpacked image (211 MB) to wwm_dump.bin.
- Messiah::PerspectiveCamera (0x480 bytes, vtable RVA 0x5609878):
  vfunc 8 = SetTransform(cam, const float m[12]) RVA 0xa845d0 -> +0x10 (12 floats), inverse at +0x40, +0x1e0..
  BuildProjection(cam, int w, int h, float left, right, down, up (radians, positive), near, far) RVA 0xa85f50:
  stores angles at +0x3e0..0x3ec, near/far +0x3f0/+0x3f4, off-centre projection at +0x3f8 (64 bytes),
  viewport +0xe8/+0xec. Getters: vfunc 26 near, 27 far, 9 returns the +0x3f8 matrix.
- In the world: camera 0x...8840 gets SetTransform every frame; another camera object gets BuildProjection every
  frame with L/R 36.37 deg, D/U 22.5 deg (vfov 45), 1920x1080, near 0.25 far 2000/20000.
### Render structure (D3D11, frame trace TraceFrameAtSec, wwm_probe.cpp)
- Immediate context per frame: CopyResource(back buffer <- composite of the previous frame), a few texture
  updates, ~23 ExecuteCommandList, Present. Everything else is in deferred command lists recorded on ~12 worker
  threads (shadow cascades into a 4096x4096x4 depth array, G-buffer 1920x1080 x7 RTs, compute, post, UI).
- Constants: D3D11.1 constant-buffer offsetting. ~20 dynamic 64 KB CB rings are MAPPED ON THE IMMEDIATE CONTEXT
  (WRITE_DISCARD) by a game thread at frame start, workers write into the mapped memory while recording and bind
  windows with *SetConstantBuffers1 (slot 0 per-object 1280 B, slot 1 material, slot 2 per-view 1536 B), the
  rings are unmapped before the lists execute. => constants are NOT baked into the lists: replaying the lists
  after re-uploading the rings renders the frame again with other constants.
- Per-view block (slot 2, 1536 B): c0-c3 VP (rows, reverse-Z, near 0.1), c18 camera position, c19 (near, far,
  ?, vfov rad), c20 (W, H, 1/W, 1/H), c54-c57 screen-UV VP (= 0.5*row0 + 0.5*row3 ...), c74-c77 camera-relative
  VP (VP = VPrel * T(-cam)), c4-c15 world-space affine transforms (not camera dependent). No inverse VP stored.
  Per-object blocks (slot 0) hold World (rows 0-2) and precomputed World*ViewProj matrices - see session 3.
- Stereo patch (wwm_stereo.cpp): right eye = replace every float4 in the rings that matches this frame's x-rows
  (VP, VPrel, UV, UVrel) with the eye-shifted rows (dw = -P00 * ipd on the w component).
### Start-up notes
- "Account already online. Continue login?" appears after a killed session: Space = continue, Esc = back.
- "Download Notification" dialog = PATCH LOCK, not the mod: LocalData\patch_log\patch_log_*.txt of the failed
  starts end with "Patcher:patch_lock res=false ... terminate game with msg: win patch lock!". The NetEase
  launcher runs a background patch check every 10 minutes and holds the lock; a game started meanwhile (or right
  after a killed one) fails. Stop the launcher and any old wwm.exe, wait 5 s, then start
  `wwm.exe --launch-type=launcher` directly (works without the launcher running).

## Session 3 (mod 0.5.3 - 0.6.0)
### Head tracking (stage 4)
- Verified in 028 (0.5.2, Mono): the game camera follows the head (fake yaw), the XR thread submits head-tracked
  frames, game frames are matched to head records by camera position (per-view c18).
### Native stereo (stage 5) - wwm_stereo.cpp
- Left eye = the game's own pass (head_tracking gives it the LEFT eye pose and FOV); right eye = all of the
  frame's command lists executed again on the immediate context at Present after re-uploading the CB rings with
  the camera rows patched (row' = A*row + B*W + C*e4 from both eyes' frustum tangents and the eye offset).
- 0.5.4: test 030 died 3 s after the first replay at the TITLE screen: FindView accepted an all-zero per-view
  block (P00 = 0) -> inf/NaN coefficients written into 35k zero rows. Guards: P00/P11 in (0.05, 50), |W row| ~ 1,
  zero rows never matched, coefficients must be finite (counter "bad xf").
### HUD (stage 6) - wwm_hud.cpp
- The last command list (frame trace 019, list #22) draws the scene into the composite F once (first draw into F
  of that recording, with a D32S8 depth/stencil) and then every UI element into F (same DS, stencil masking;
  some UI VS read the per-view block = world-anchored UI such as name plates).
- 0.6.0: while recording (deferred context hooks OMSetRenderTargets[AndUAVs] / Draw* / FinishCommandList), every
  bind of F as RT0 AFTER the first draw into F is replaced by our UI target, cleared to transparent at the first
  such bind (the clear is recorded too). F = clean scene for both eyes; the UI target (premultiplied: UI blends
  over 0) is copied at Present before the replay and published as the HUD quad layer (SO6 XR HUD plumbing,
  HudDistance/HudWidth/HudOffsetY). Dump: hud_color.bmp / hud_alpha.bmp with coverage/alpha statistics.
- Desktop (0.6.1+): the UI target is composited back over F at Present (premultiplied blit, HudOnDesktop=1).
### Black game window (tests 031-038) - SOLVED in 0.6.5
- Symptom: black window from the title on, later ~1000 fps with almost nothing rendered, never reaches the world;
  in every mode (Mono/Native, replay on/off). Without the mod (036) the same start renders normally.
- Cause: the game creates its 1334x750 swapchain, then a new 1920x1080 FLIP_DISCARD one on the same window. Since
  0.5.3 the mod AddRef'd the detected "composite" copy source, which at that point can be a swapchain buffer -> the
  old swapchain stays alive -> the new flip swapchain fails with E_ACCESSDENIED (0x80070005) -> the game falls back
  to flags 0x2 / SEQUENTIAL and shows nothing. 028 (0.5.2, no AddRef) reused the same swapchain address.
- F (the target scene + UI are drawn into, list #22) IS the swapchain back buffer (D3D11 flip model: buffer 0 is
  always the current one); the immediate CopyResource at frame start saves the PREVIOUS frame into a texture.
  Rejecting back buffers (0.6.4) therefore disabled stereo/HUD completely (039: 0 replays, but no black window).
- Fix (0.6.5): keep F = back buffer, but release every reference to it (StereoReleaseRefs, WwmHudReleaseRefs)
  before ResizeBuffers / CreateSwapChain*. Rule: never hold a swapchain reference across a swapchain change.
- Also seen: started with --launch-type=launcher, the game runs without the launcher (036). Tools 16 still start
  a fresh launcher 45 s before the game (its patch check runs at its start, then every 10 min).
### Replay crash (032, 0.6.0)
- First in-world replay killed the game. g_rings kept raw ring pointers and every exec recorded EVERY ring ever
  seen -> the replay Mapped rings the game had released (world load). 0.6.2: only rings written in this or the
  previous frame, AddRef'd by the exec until Present; whole replay skipped if a needed ring is mapped right now.
- 0.6.1+: crash_log.cpp logs fatal exceptions (module+offset, unwound stack) to wwmvr.log; 0.6.3+: "present:"
  stats line (non-S_OK Present results, test presents, device-removed reason).
### Stereo + HUD in the world (tests 040-042)
- 040 (0.6.5): HUD redirect works: ~10 redirected binds and ~50 UI draws per frame; hud_color/hud_alpha dumps show
  minimap, quest text, markers, name plates, stamina bar with a clean premultiplied alpha (no colour without
  alpha); the left eye is a clean scene; the desktop gets the UI back by the composite (premultiplied blit).
- View detection failed on ~99% of frames: the UV-row consistency check (c54 = 0.5 (c0 + c3)) needs a loose
  tolerance because TAA jitter enters the VP and UV rows differently (0.7.1: 3e-3 relative). The view search
  also re-scanned the same ring snapshot ~1000 times per frame (now each snapshot once).
- 040's right eye (wrong block: P00 1.414 / P11 1.732, a shadow/other camera) showed doubled, re-lit geometry; 041
  (right block: P00 = P11 = 1 = the null HMD's 90 deg FOV, head-tracked, eye offset 0.063) gave a right eye
  identical to the left (best horizontal shift 0, mean |L-R| 0.67). Most likely TAA: the right eye's frame is
  blended with the LEFT eye's history at high weight.
- 0.7.0: wwm_history.cpp = per-eye temporal state. On sampled frames (3 of every 300, first complete one skipped)
  every deferred recording logs first accesses of large 2D textures (SRV/UAV bind = read; RT/DSV bind, clear,
  copy destination = write); executed lists give the frame order; textures read before written ("carried") get
  two copies: Present = save L, restore R, replay, save R, restore L. The game's previous-frame texture (dst of the
  frame-start copy of F) gets the previous right eye during the replay. F and the UI target are excluded.
### Right eye = left eye geometry (tests 041-055) - what it really was
(Several wrong theories on the way; kept short so nobody repeats them.)
- NOT the per-view block choice: the head-position block (|c0.xyz| = |c1.xyz| = 1) is right - a 90 deg frustum
  (null HMD) has P00 = P11 = 1. (040's 1.414/1.732 block was another camera.)
- No upscaler DLL is loaded (only Aftermath). (A "30 right-eye passes change nothing" test, 053, ran with the
  matrix patch accidentally off and proved nothing: the game's own temporal state DID matter - see below.)
- NOT depth: the lists clear depth themselves (~5 ClearDepthStencilView per frame on deferred contexts, none on
  the immediate context).
- NOT delivery: zero-filled rings in the replay make the presented frame black (054), and
  Map(WRITE_NO_OVERWRITE) returns the memory the game filled (20869 of 21126 rings identical).
  NOTE: the window shows the back buffer AFTER the replay = the RIGHT eye (+ UI composite).
- THE CAUSE: most objects are NOT drawn with the per-view rows. Per-object blocks (slot 0, 1280 B) carry
  World (rows 0-2) AND precomputed World*ViewProj at rows 40-43 and the previous frame's at 44-47 (other layouts:
  29/33, 8/12, 56/60, 76). Offline check on dump 049: rows 40/44 are VP*W in 223/225 of 400 blocks. Exact-row
  matching against the per-view rows never touches them (rotated objects have different xyz; unrotated ones a
  different w). The 052 bisect (same patch applied in place at the game's own Unmap, StereoTestShift) moved only
  a few objects (stepping stones, fence, bamboo = instanced scatter that uses the per-view rows).
- Fix (0.8.4, StereoPatchGroups=1 default): for every 4-register group G test G = VP*W without inverting the
  reverse-Z projection: solve R, t from the x/y/w rows (A = [vp0.xyz; vp1.xyz; vp3.xyz] is well conditioned),
  then the depth row must agree (g2.xyz = vp2.xyz*R, g2.w = vp2.xyz.t + vp2.w); also tested against last frame's VP
  (previous-frame matrices for motion vectors). 0.7.4's version used the inverse of VP (ill conditioned: missed
  real matrices, accepted garbage) and hung the GPU after ~90 s.
- Instanced scatter (bamboo, fence, stones) is drawn with the per-view rows (exact-row patch) - it was the only
  thing that moved in bisect 052. ("Displaced in both eyes" at x40 was a misreading: see next point.)
- SECOND CAUSE, found with bisect 057 (full patch applied to the game's own pass before its first list: the whole
  scene moves cleanly -> patch content is complete) and 056/059: after the replay F (the back buffer) holds the
  RIGHT eye, and the game copies F into its previous-frame texture at the start of the next frame (input of its
  temporal pass). The LEFT eye therefore converged onto the right eye's image: both eyes showed the same view.
  Fix (0.8.6): after copying F -> right eye, copy the left eye back into F (also what the monitor shows), and
  again right before the game's frame-start copy (removes the UI the desktop composite drew on F). During the
  replay the previous-frame texture holds the previous RIGHT eye.
- Result 059 (x8 eye offset for visibility): left eye = clean game view, right eye = whole scene displaced with
  correct parallax (near objects more), mean |L-R| 56.
- Bisect tools kept in the code (config.txt): StereoTestShift = clip-space x shift of the game's own pass in
  alternating 10 s periods; StereoTestZero = replay with zero-filled rings; StereoDumpRepeat = N right-eye passes
  at the dump frame; StereoUploadMode 1 = NO_OVERWRITE after a GPU wait (default, required), 0 = DISCARD (broken);
  DebugDumpEyesAtSec writes eye_left/right.bmp + hud_color/alpha.bmp.
- Ring pool is double buffered: at frame start the render thread does, per ring pair, Unmap(this frame's ring) +
  Map(DISCARD) of the partner for the next frame's recording.
### Normal eye separation (tests 060-068)
- 060 (0.9.0, x1, yaw sweep, HUD on, 7 min): stable; 100% of frames replayed + head-matched + published as stereo
  with the HUD layer; 43 fps (mode 0) - but NO parallax in the eye dump.
- StereoUploadMode 0 (Map DISCARD) does NOT deliver vertex constants to the second execution (062: x8, no shift):
  the lists keep using the memory that was current at their first execution. Mode 1 (Map NO_OVERWRITE = same
  memory, after an event-query wait so the left eye is finished) is required. Cost: GPU wait ~13 ms, 34-36 fps
  vs 43 (test PC, 1920x1080 per eye, "high"). Idea to try: Flush without waiting.
- With mode 1: x8 has parallax (059), x1 has none (061 with yaw, 065 static): the right eye shows the LEFT view
  with rough edges. Size dependence = the game's temporal blend: a big mismatch against its history is rejected, a
  small one is blended back. The history it uses comes from the frame-start copy of F, and that copy ALTERNATES
  between two textures (log: "previous-frame texture" changes every frame). 0.9.0 replaced only the newest one for
  the replay.
- 0.9.2: both previous-frame textures get the right eye's last two frames during the replay (g_eye[1], g_eyeR2)
  and the left eye's content back afterwards (g_savePrev). They are excluded from the generic texture swap (they
  are written by the immediate-context copy, not by the lists, so "state after the last right-eye pass" is wrong
  for them).
- 067 (0.9.2, texture swap OFF, both previous-frame textures per eye): characters have the right parallax
  (woman -31 px at ~2 m, player -15 px at ~4 m), static geometry none: moving pixels reject history, stable ones
  keep it. 43.5 fps.
- 068 (swap ON, cap 48): static objects correct too (stool -7, fence -9, house -3), terrain not.
- 069 (0.9.3, cap 160 -> 53 textures, 593 MB per copy set): EVERYTHING correct at normal separation: woman -30,
  player -15, near ground -25, fence -9, stool -8, house -4, far trees -2 px. 35.7 fps on the test PC.
  => all carried textures must be swapped per eye; an arbitrary subset is not enough.
  The set includes 2 textures of 1728x972 (a 90% internal resolution target -> the game upscales temporally),
  3D textures 160x90x80 and 32x16x32 (volumetric fog), 1024x1024 and 512x512 targets.
- Defaults since 0.9.4: StereoUploadMode=1, StereoPatchGroups=1, StereoHistory=1, StereoHistoryMax=160.
- To check on a real headset: in 069 the player's robe is darker in the right eye (shadowing differs).

- 070 (0.9.4, full configuration, yaw sweep, 6 min): no errors, every frame replayed / matched / published as
  stereo with the HUD panel, parallax correct while the head turns. The set had grown to 60 textures / 2.1 GB:
  three 8192x8192 compressed SRV-only atlases (terrain virtual-texture cache, copy destinations in the lists).
- 0.9.5: only textures with render-target / depth / UAV binding qualify -> 56 textures, 602 MB per copy set,
  35 fps (071). Mono mode with the same DLL: 71 fps, all frames matched (072).
- Stage builds saved: builds\head_tracking_mono and builds\native_stereo_hud (same dxgi.dll 0.9.5, different
  config.txt).

## How the stereo frame works (0.9.5) - summary for whoever continues
Present hook (render thread), per frame:
1. The game has executed its ~23 command lists: F (back buffer) = left eye (head tracking gave the game camera the
   LEFT eye pose and the left eye's frustum). UI binds of F were redirected while recording -> UI is in its own
   target, F is clean.
2. Find the main per-view block in this frame's ring snapshots (c20 = F size, c18 = a camera position the head
   tracking produced, row scale = the frustum we set). Take the matching head record.
3. Copy F -> eye[0]; copy the UI target -> UI snapshot.
4. Wait for the GPU (event query), then write the patched data into every ring IN PLACE (Map NO_OVERWRITE):
   per-view x/y rows (VP, camera-relative VP, screen-UV variants) and every World*ViewProj 4x4 in the per-object
   blocks (current and previous frame), all with row' = A*row + B*wrow + C*e4.
5. Per-eye state: both previous-frame textures := right eye's last two frames; all carried textures := their
   state after the last right-eye pass (saving the left state).
6. Execute all lists again -> F = right eye. Copy F -> eye[1]. Restore the left state of 5. Copy eye[0] -> F.
7. Publish eye[0], eye[1], UI snapshot + the head record to the XR thread (projection layer + HUD quad layer).
8. Composite the UI over F for the monitor; before the game's next frame-start copy of F, F := eye[0] again.

## First real-headset test (user's VR PC, 0.9.5) and 0.9.6
- VR PC had DX12 on (launcher setting.ini DX12=true): log shows factories from D3D12Core.dll / sl.interposer.dll and
  "could not get the game's D3D11 device"; nothing starts. Set DX12=false.
- Headset: lighthouse-tracked, off-centre eye frusta L(-47.8 42.2) R(-42.2 47.8) x +-42.5 deg, IPD 72 mm,
  recommended 3980x3424 per eye; game window 3840x2141.
- With DX11: stereo + HUD ran, user saw ground shadows "attached to the HMD", then DXGI_ERROR_DEVICE_HUNG after ~20 s.
- Reproduced on the test PC with DebugPimaxEyes=1 (same frusta on the null headset): device hung at world entry
  (073). Same settings with SymmetricFov=1: stable, all frames stereo (074). => off-centre eye frusta are the
  trigger (the null headset's frusta are centred, which hid it). Not yet known which patched data hangs the GPU.
- 0.9.6 SymmetricFov=1 (default): both eyes render one centred frustum covering both real ones (here +-47.8 x
  +-42.5) and the layer is submitted with that FOV; the eye difference is then a pure translation (B terms = 0).
  Expected to fix the sliding shadows too (deferred passes rebuilding position from depth as if centred) - NOT
  verified: needs the user's eyes. Cost: ~6% of the width per eye is rendered outside the lens's view.
- At 3840x2141 the per-eye texture copies were 1.9 GB per set: test at 1920x1080 first.

## Second headset test (0.9.6) and 0.9.8
- User: "shadows still attached to the HMD", and a crash when opening the game menu (gamepad Start).
- NOT shadows: CULLING. Reproduced with a simulated head PITCH (DebugFakeHeadPitchDeg=25, test 075; yaw alone never
  showed it): dark wedges at the screen edges and missing ground, at fixed places in the view.
- Cause: the mod set the head TRANSFORM on camera object T (SetTransform every frame) and the headset FRUSTUM on
  camera object P (BuildProjection every frame). T keeps the game's own frustum (about 73 x 45 deg; its
  BuildProjection runs only at a resize) and the game culls with T -> everything outside the flat game view,
  head-aimed, was culled while the headset view is 96 x 85 deg.
- Fix (0.9.8): in the SetTransform hook of T, after the head transform, call the original BuildProjection on T
  with the headset frustum x CullFovMargin (default 1.1 on the tangents; 0 = off) whenever it differs. Test 077:
  same pitch sweep, no wedges, no missing ground. T's frustum is evidently not used for the rendered matrices
  (it differed from P's all along). Not checked yet: LOD / "too small to draw" pop-in, mouse picking (see
  sharedtools\culling.txt for what widening can break).
- Menu crash: access violation in our own memcpy into a ring mapped with WRITE_NO_OVERWRITE
  (StereoPresentInner; resolved with dxgi.pdb): the mapping ended before 64 KB. 0.9.7+: VirtualQuery check before
  the copy, replay skipped for that frame ("bad ring maps" counter). Root cause unknown, not reproduced here.
- Earlier guess withdrawn: SymmetricFov did not fix the "shadows"; it did fix the GPU hang with off-centre frusta.
- New debug keys: DebugFakeHeadPitchDeg, DebugFakeHeadMoveM (sideways sway), DebugPimaxEyes (user's eye frusta).
  ALWAYS test head tracking with pitch, not only yaw.

## Third headset test (0.9.8) and 0.9.9 - the shadows, the menus, the settings-menu crash
User: game menu no longer crashes but is unreadable (not on the HUD layer); the mod's settings menu (L3+R3)
crashed the game; "every ground shadow is attached to the HMD, moving the HMD left and right moves it".

### Shadows attached to the headset = stale CAMERA POSITION constant (SOLVED, tests 076-086)
- Reproduced with a sideways head sway (DebugFakeHeadMoveM=0.4): the ground and objects move, the bamboo leaf
  shadows stay at fixed screen places (076, pre-fix 082). Yaw/pitch never show it: it is a TRANSLATION error.
- Test 080: the per-view block's camera position (c18) is the GAME's own camera position in every frame, although
  the view-projection (c0-c3) in the same block carries the head-tracked one. SetTransform on camera T sets the
  view matrix; the engine takes the position for its constants from somewhere else (not found; not a field of T
  or P). Deferred lighting does world = camera position + view ray * depth -> all shadow lookups happen as if
  from the un-tracked position: displaced by exactly the head offset, i.e. "attached to the headset". It also
  meant the right eye had NO shadow parallax (shadow pattern at the left eye's place, tests 069/070: ground
  disparity -25 px, shadow disparity -10 px).
- Fix (FixCameraPosition=1, FixCamPosOwnPass in wwm_stereo.cpp): at every ExecuteCommandList of the game's own
  pass, for rings of this frame not yet done: find the view block, solve the real camera position from the VP
  rows (x = y = w = 0), replace every float triple equal (1e-3) to the stale position - current and previous
  frame's - by the real one, write back with Map(WRITE_NO_OVERWRITE) (the GPU has not consumed them yet) and
  update the snapshot the replay uses. ~300 values in ~19 rings per frame. Skipped for a camera near the
  origin (title/login screens): there the "position" is 0,0,0 and replacing zero triples everywhere HUNG THE GPU
  (test 084, DXGI_ERROR_DEVICE_HUNG at the title screen).
- Right eye: StereoPatchPosition=1 moves everything that carries the camera position by the eye offset D (world
  units): the position triples, camera->world matrices, view matrices (t -= R*D).
- Result (086, sway 0.4 m, user's frusta): shadows move with the ground; both eyes: ground disparity = shadow
  disparity (-14 px fine texture, -14 px shadow pattern). With StereoPatchPosition=0 (087) they differ again
  (-23 vs -7 px). The player character's different shading in the right eye is NOT from this patch (same in 087).
- Related bug found on the way: the head record of a frame was matched "within 0.5 m of the head-tracked
  position" against that stale constant. So (a) whenever the head was > 0.5 m from the recentred position NO
  view was found = no stereo for that frame (56% of the frames in the sway tests) and (b) the pose sent to the
  compositor was simply the newest one, not the one the frame was rendered with. Now FindRec (wwm_head.cpp):
  nearest record by head-tracked position (2 cm), else newest by game position.

### Game menus on the HUD layer (SOLVED for menu and map, tests 083/085)
- Old rule: "binds of F after the first draw into F in the same list" - fits only the in-world frame. With the
  game menu (Esc) the HUD and the menu icons are recorded in lists of their own and landed in the eye images;
  the full-screen map went completely into the eyes (identical in both = at infinity, unreadable).
- New rule (0.9.9), per DRAW: while F is RT0 in a deferred context, a draw with real alpha blending (BlendEnable
  and not ONE/ZERO) goes to the UI target, an opaque one to F; the mod rebinds inside the recorded list just
  before the draw (WwmHudBeforeDraw, blend state tracked in the OMSetBlendState hook). The UI target is cleared
  once per frame on the immediate context after Present (several lists draw UI now).
- 085: world: eyes clean, HUD as before. Menu: eyes = clean scene, UI image = minimap + whole menu panel. Map:
  UI image = the whole map (100% alpha), eyes black (the game renders no scene behind the map).

### Settings menu crash (L3+R3) - Star Ocean leftover
- Stack (0.9.8 pdb): MenuOnPresent -> RenderResCurrent -> SafeRead -> memmove. RenderResCurrent read a Star
  Ocean structure through an RVA that means something else in wwm.exe. SafeRead is SEH-guarded, but the log ends
  at the first-chance exception: this game does not survive even a handled access violation in our code
  (presumably its own vectored handler). => SafeRead/SafeWrite now ask VirtualQuery first and never fault;
  RenderResCurrent returns the back-buffer size. RULE: no first-chance access violations, ever.
  Other Star Ocean paths (camera probe, image quality, render-resolution hook) are not installed in this game.
  Test 088 (0.9.9): Insert opens the menu in stereo (XR menu swapchain 1280x960), game keeps running, no
  exception logged. The menu's pages still list Star Ocean options; most do nothing here - to be pruned.

### Test rig notes
- A GPU hang leaves SteamVR's compositor running but unpaced (thousands of "headset frames" per 10 s, the
  predicted display time stands still, fake head motion freezes): kill vrmonitor/vrserver/vrcompositor and
  start SteamVR again before the next test (script 086).
- device_commit_files right after writing a file to outputs can deliver the PREVIOUS content: wait ~20 s.
- dump.now: an empty file with that name in the mod folder makes the mod write both eyes + the UI image once
  (script 083 uses it for world / menu / map captures). StereoPosDiag=1 logs position diagnostics.
- The stereo report's format string and arguments were out of step in 0.9.7/0.9.8 (numbers after "deferred"
  shifted by one): fixed.

## Fourth headset test (0.9.9) and 0.9.10 - NOT reproduced yet
- User (VR PC, 3840x2141): mod settings menu works. Game crashed inside the GAME's settings menu. The ground
  problem is still there and stereo is now wrong as well: looking down at the character he seems partly sunk into
  the ground, parts of the ground lie deeper than others; ground and shadows move with the HMD; looking forward,
  trees have shadow-like duplicates that move AGAINST the head.
- Crash: dxgi.dll StereoOnUnmap -> memcpy of 64 KB from the mapped ring, read fault at a page boundary: the
  mapping is shorter than the buffer's ByteWidth (same root as the 0.9.7 "bad ring maps"). 0.9.10: VirtualQuery
  check before the snapshot copy, ring skipped for that frame.
- Test PC with the user's frusta: slow sway (086) and FAST combined motion (090: 0.8 Hz, yaw 10, pitch 8 deg,
  sway 0.15 m): both eye images clean, no duplicates, grass/stones/dirt/shadows all follow with the right
  parallax order. So the user's artifacts depend on something this PC does not have (graphics settings? 4K?).
- Differences visible in the user's log: ~116 "camera->world" position patches per frame (0 here, same place
  in the world), ~57 UI draws per frame (48 here; 49 on the user's PC with the 0.9.8 rule) - i.e. about 8 more
  alpha-blended draws into F per frame land on the UI target with the per-draw rule there.
- Open hypotheses: (1) scene draws that blend into F (decals / ground shadows / impostors at their settings) are
  taken for UI and shown on the HUD quad = head-locked at 1.5 m; would explain "attached to the HMD" since the
  first headset test and the new depth errors. Check: F10 hides the HUD quad - do the artifacts vanish with it?
  (2) the right-eye position patch moves matrices it should not (the 116 camera->world ones).
  (3) temporal ghosting under real head motion.
- 0.9.10: F11 writes numbered, reduced dumps (dumpNN_eye_left/right.bmp, dumpNN_hud_color/alpha.bmp, every 3rd
  pixel at 4K) into the mod folder: ask the user for these - they show directly which image the garbage is in.
- 0.9.11 (user: "no quitting and editing config.txt"): settings menu page "Test" with LIVE, unsaved switches
  (FixCameraPosition, StereoPatchPosition, StereoPatchGroups, StereoHistory, eye separation scale, CullFovMargin,
  dump action); HudLayer is live (WwmHudConfigure on change). Star Ocean pages (Display, Image, Foveation,
  reticle) removed. The menu saved to config.txt NEXT TO THE EXE (game folder, never read back): now the mod
  folder. vrkit writes bools as true/false - keys parsed with atoi must not be given a menu key. Test 091.

## Fifth/sixth headset test (0.9.11) and 0.9.13 - THE camera position field, and a ground-truth rig
User (0.9.11, dumps dump01-03 at the project root): ground still moves with the HMD; green moss "floats 4 feet
in the air"; turning the head 45 deg "the whole screen moves a moment later to catch up, the border shows";
"if you can't reproduce it, devise a way to".

### What the user's dumps showed
- dump01/02 (defaults): the eye images are seen from ~2.5 m above the game camera (cam y -6.7 against -9.3): the
  recentre reference had been taken at the title screen before the headset was on (pos 0,0,0 = floor).
- Block-matching left against right (the user's dump01): neighbouring ground cells -20 px and -7 px: two classes
  of geometry with different stereo offsets. Same in our own captures (086: grass -41, terrain -12): it had
  been reproducible here all along - the test only measured terrain and shadows, never grass.
- dump03 was taken with StereoPatchGroups / StereoHistory switched off in the Test menu (not a default picture).

### Ground-truth rig (use it for every change to the right-eye patch)
- DebugGameEye = 1: the GAME's own pass renders the right eye's view. Its image (eye_left.bmp) is what the
  replay has to produce as eye_right.bmp. live.txt (config keys applied while running) switches between two
  dumps of the same static scene; dump.now writes the images. Scripts 095-097; /tmp-style tools: NCC block
  matching on a band-passed image (blur 2.5 minus blur 12) - a plain high-pass locks onto the game's
  screen-fixed dither noise and reports 0 shift everywhere in shadow.
- Limits: the two dumps are seconds apart; wind moves leaves AND their shadows on the ground, so vegetation and
  shadow patterns do not correlate (150 of 300 cells without a match). Rigid things do. Next: freeze time
  (photo mode?) or compare many frames.

### Result 1 (095, 0.9.12): the engine does not use the view matrix's translation for most of the scene
- With the camera moved by the eye distance (7.2 cm) the engine's own image moved stones and an NPC (-8, -5 px)
  but NOT the player (+1 px where -16 is right), bench, table, house (0 to -1 px).
- wwm.exe+0xa8bdc0 = SetViewAndPosition(cam, view[12], pos[3]): stores pos at cam+0x70..0x78, then calls
  vfunc 8 (SetTransform, our hook), then sets cam+0x7c = 1. The renderer takes the camera position for the c18
  constant AND for every per-object World*ViewProj from cam+0x70. Our head pose only reached the per-view VP
  rows (instanced scatter, some skinned meshes). => terrain, buildings and the player ignored head TRANSLATION
  (and the left eye's offset): this is "the ground moves with the HMD" since the first headset test. The 0.9.9
  "camera position fix" repaired only the c18 constant (shadow lookups), not the object matrices.
- Fix (0.9.13, CameraPositionField=1): in the SetTransform hook, after the head transform, write the head-tracked
  position to cam+0x70 (3 floats). FixCameraPosition then finds nothing to do (kept as a guard).
- 096: the engine's own right-eye image now moves everything (player -14 px; replay -15 px).

### Result 2: camera-relative geometry was moved twice in the right eye (the floating moss)
- Grass / clover / stones: engine -21 px, replay -43 px. Not the single camera-relative rows (C term, switch
  StereoRelRowsPure) but the 4x4 camera-relative VP block c74-c77: it passes the World*ViewProj group test as
  "VP * translate(camera)" and got the eye shift there, while the position patch moved the camera constant
  too. With symmetric frusta both eyes share ONE camera-relative VP; the eye lives in the camera position.
  0.9.13: that block is recognised (x/y/w rows = VP rows with w = 0) and left alone ("camera-relative VP kept").

### Frame-to-head-record matching (the picture "catching up")
- 0.9.9-0.9.11 matched the presented frame to a head record by the camera position solved from float32 matrices
  (noise ~1 cm at coordinates of 2700). A head turning on the spot moves the eye by millimetres per frame: the
  nearest record could be many frames off and the frame was shown with that pose. 0.9.13: orientation (unit
  rows of the VP) decides, position only gates, never stepping back behind the last presented record.
  Not verified on a headset; the log has "record lag avg / max" now.
- Recentre: also when the headset becomes active (session FOCUSED) and when the world camera appears.
- Test 098 (0.9.13, sideways sway 0.4 m, user's frusta, window shots): everything moves with correct parallax -
  player -100 px, NPC -45, bench -25, stones -70. Same run with CameraPositionField=0 (live.txt): player 0,
  bench 0, house 0 while stones and the NPC move = the user's complaint, reproduced and switched off.
  (In 086 the "player 0 px" had been dismissed as the HUD bar disturbing the measurement. It was the bug.)
- LESSON: when a measurement disagrees with the expectation, look at the picture before explaining it away;
  and measure every class of object (terrain, props, characters, scatter, shadows), not the convenient ones.


## 0.9.14: the "shadows that move with the headset" are the game's see-through fade (tests 099-108)

User, 0.9.13 + desktop-mirror video: stereo now right, but "shadows and rock textures on the ground move with the
HMD, tree shadows in the background move the opposite way".

### What it is
- Messiah fades every object between the third-person camera and the player, and objects next to the camera,
  with a stipple. All world pixel shaders (about 1400 of the 11000 the game creates on the way into the world)
  end the fade the same way:
      noise = frac(52.9829189 * frac(dot(SV_Position.xy, (0.06711056, 0.00583715))))    (interleaved gradient noise)
      if (cParameter2.x - noise * sign(cParameter2.x) < 0) discard;
  cParameter2 = per-object "Batch" constant buffer (slot 0), offset 240 (register cb0[15]). Positive values =
  visible fraction; negative = the inverse pattern (level-of-detail cross-fade partner); 0 and 1 = solid.
- Test 106, NO MOD INSTALLED, camera turned with the mouse inside the bamboo: the same wide translucent slabs.
  On a monitor: harmless. In the headset: half-drawn trunks 0.3-1 m from the eyes, sliding over the ground and
  against the distant trees with every centimetre of head movement. The user's video shows exactly this (the
  camera sits in the thicket).
- So tests 099-105 chased the wrong thing: the slabs are not volumetric fog and do not depend on the culling
  camera's projection (CullFovMargin; the differences between shots were wind and time), per-eye history, the
  replay, the camera position field or the HUD (105: present with each of them switched off, and in mono).
  An "exact projection for camera T" path exists in wwm_camera.cpp at CullFovMargin = 1.0; the default stays 1.1.

### Fix (wwm_shaders.cpp, HideFadedObjects = 1, FadeCutoff = 0.9)
- Hook ID3D11Device::CreatePixelShader (vtable 15). Candidates = byte code containing the two noise constants.
  The listing (D3DDisassemble) must show "dp2 r, v0.xyxx, l(0.067111, 0.005837, ..)" followed within 16
  instructions by a discard whose only constant-buffer operand is cParameter2.x (offset from the reflection
  data). Shaders where the same noise is mixed with a material alpha (hair, effects: ~220) are left alone.
- Byte-code patch: zero the dot product's two constants, turn "mul r, r, l(52.98)" (opcode 0x38, 7 tokens) into
  "add r, r, l(FadeCutoff)" (opcode 0). noise becomes the constant: drawn solid while the fade value >= cutoff,
  not at all below; the negative partner is drawn while -value <= cutoff (no hole during a LOD change at 0.9).
- The DXBC container checksum has to be recomputed or the driver refuses the shader: MD5 over everything after
  byte 20 with a non-standard last block (bit count first, (bits >> 2) | 1 last; two blocks when 56 or more
  bytes are left). The routine is checked against the first original shader before anything is patched
  ("container checksum routine verified" in the log; otherwise the feature switches itself off).
- 108: 1200+ shaders patched, 0 refused; head held at 25 / 40 / -25 degrees in the bamboo: no slabs.
- ShaderDump = 1 writes the listing of every pixel shader with a discard to %LOCALAPPDATA%\WWMVR\shaders\
  (3700 files, 210 MB; names in the listings: cbuffers Global / Batch / Shader with full member names - useful
  for everything else: CameraPos, PlayerPos, ScreenInfo, VolumetricFogParam, ShadowViewProjTexs0-2 ...).
- StereoPosDiag = 3: scan for constants that still hold the game's camera axes (logged nothing in 105; not
  proven to work).

### LESSON
- Run the unmodified game as the first control, not the sixth. One no-mod test (106) answered what six tests
  with switches could not.
- The user said "there is no way this does not happen on the test PC" three times and was right each time: the
  test position (camera in the open) simply had almost no faded geometry in view at yaw 0.


## 0.9.15: settings panel in the game's style (test 109)
- User request: make the mod's ImGui panel look like part of the game.
- The game's interface (menu shot 085): charcoal panels with a brushed texture, ivory text, grey secondary text,
  muted gold for the highlighted entry, square dark tiles, small grey key boxes, thin dividers with a bright
  brushed stretch, numbers in italics. Its font is, or is indistinguishable from, Alegreya Sans (SIL OFL).
- vrkit/vrkit_menu_skin.{h,cpp}: the whole panel is painted on the ImGui draw list from a small model (title,
  status, pages, rows, help, key) - no Windows or game dependencies. vrkit_menu_core fills the model when
  Settings.skin == 1 and loads the three faces from memory (Settings.fontBody / fontItalic / fontTitle).
  src/mod/wwm_font_data.cpp = Regular, Italic, Medium subset to Latin-1 with pyftsubset (37 KB each).
  Config MenuSkin (1 default, 0 = the old plain panel).
- Offline preview: the skin + ImGui + a 60-line software triangle rasteriser compile on Linux and write a
  picture in a second (see the tgz: tools/menu_preview.cpp) - design there, then one test on the PC.
- Test hook: a file "menu.now" in the mod folder while the panel is open writes menu_rgb.bmp / menu_alpha.bmp
  (half size). Keyboard for scripts: Insert opens, PageUp/PageDown pages, arrows, Return.
- 0.9.16: colours / marker shape / streaks moved into vrkit::menu::Theme (vrkit_menu_theme.h, defaults = this
  game's "ink" look) so the next game only fills a theme; skin, theme, preview tool and embed_font.py copied to
  sharedtools\vrkit, recipe in sharedtools\getting_started_readme.txt section 7. Test 113.
- BUILD TRAP (tests 110/111: Insert no longer opened the panel, everything else fine): scripts/build_mod.sh
  rebuilt a .cpp only when it or a header in src/mod was newer. vrkit_menu_core.h had gained a member in the
  middle of Settings, menu_options.cpp was not recompiled, and the two files disagreed about where
  Settings.input (the Insert key code) lives. Fixed: vrkit/*.h count too. Found by running the previous build
  with the same script (112) instead of blaming the key press.


## 0.9.17: THE sliding shadows = picture aspect != frustum aspect (tests 114-120) - SOLVED, CONFIRMED BY THE USER IN THE HEADSET
User, second desktop video (0.9.16): "the shadows are exactly the same... the main character's shadow moves back
and forth off the character when I move my head; when I turn with the stick instead it stays with him".

### Reproduction (finally)
- Held head turn + character off-centre: at yaw -25 deg with the head 1.5 m to the side the character's shadow
  starts 265 px away from his feet (114 s4); at yaw +25 without any offset it is on the wrong side (114 s1).
  Earlier tests looked at ground textures and parallax, never at "is this shadow attached to its caster".
- Displacement is toward the picture's centre and proportional to the distance from it: shadow features appear
  at ~0.68 x their true horizontal offset; vertical is right. Not CullFovMargin (115: 1.0 / 1.1 / 1.6 same).

### Cause
- Global constants: CameraInfo (c19) = (near, far, 1/far, VERTICAL fov in rad), ScreenInfo (c20) = (W, H, 1/W, 1/H).
  The deferred lighting rebuilds the view-space position from depth with
  tan_h = tan(vfov / 2) * W / H, i.e. it assumes square pixels. Headset frustum (user's, symmetric mode):
  tan_h 1.103, tan_v 0.916 on a 1920x1080 picture -> the shader uses 0.916 * 1.778 = 1.629: factor 1.48.
  (Null headset 90 x 90 deg: factor 1.78 - it was wrong here all along.) World position of every off-centre
  pixel is wrong sideways -> shadow-map lookups hit the wrong place, growing with distance from the centre.
  Stick rotation keeps the character centred: looks right. Head rotation moves him off-centre: shadow leaves.
- This is "shadows attached to the HMD" from the FIRST headset test on. The earlier fixes (c18 position, culling
  frustum, cam+0x70, camera-relative VP, record matching) were real bugs, but not this one; the 0.9.14 stipple
  fade was not it either.

### Fix (MatchWindowAspect = 1, wwm_camera.cpp MatchWindowAspect)
- The picture must have the frustum's shape: W / H = (tanL + tanR) / (tanD + tanU). The game renders at its
  window's client size and follows WM_SIZE (ResizeBuffers) -> in the BuildProjection hook of the projection
  camera, when the shapes differ by more than 0.4%: SetWindowPos(SWP_ASYNCWINDOWPOS - never synchronous, the
  window thread may be waiting for us) to client (H * aspect) x H; a maximised window is restored first; at most
  6 tries, every 2.5 s. 1920x1080 -> 1300x1080 here; user: 3840x2141 -> ~2578x2141.
- 116 (window resized by the script, mod unchanged) and 120 (mod does it): shadow attached at yaw -30..+30,
  pitch -30, head offset 0.8-1.5 m; eyes, HUD image and replay fine at 1300x1080; no errors.
- The game REMEMBERS the window size. The test scripts put it back to 1936x1119 before
  clicks / pixel fingerprints; tests start with MatchWindowAspect = 0 and switch it on by live.txt in the world.
- Not done: with SymmetricFov = 0 (off-centre eye frusta) the "centred" assumption breaks as well - keep 1.
  Per-eye resolution now = window height x 1.2; headset-resolution work should grow the height.

### LESSONS
- A shadow must stay attached to its caster: check exactly that, with the caster OFF-CENTRE, head turned AND
  displaced. One picture shows it.
- When the user says three times that it must be reproducible, stop adding switches and re-create THEIR motion.
- Test-script trap: a search-and-replace had put MatchWindowAspect = 1 into the start-up config line (119).


## 0.9.18: the "vortex" in the grass = CullFovMargin (tests 121-130)
User (0.9.17, third video): shadows solved. Left: a vortex / starburst in the vegetation at the centre of the
view that moves with the headset, "pixels sucked into the centre", tree silhouettes dragging along.

### Cause
- Per-object "Batch" blocks of foliage hold at rows 40-43 ViewRotationProjTex (camera-relative VP in UV space,
  x' = 0.5 (x + w), y' = 0.5 (-y + w)) and at rows 44-47 LastViewRotationProjTex; the vertex shader writes the
  motion vector from them (o7 = lastUV - curUV; with LastCameraPos c63, FoliageCenter rows 49/50).
- One frame's ring data with a static head (129, rings.bin): 1063 foliage batches where the CURRENT matrix has
  x/y scale 0.8245 / 0.992 and the LAST one 0.9069 / 1.0913 = the picture's. Ratio exactly 1.1 = CullFovMargin:
  the engine builds the current one from the TRANSFORM camera T's projection (the one the mod widened for
  culling in 0.9.8) and the last one from the projection camera's. Every blade reports a radial motion of 10%
  of its distance from the picture centre -> the temporal blend drags vegetation towards the centre.
- With CullFovMargin = 1.0 (T gets exactly the projection P got: same w, h, angles, near, far): 936 of 936
  batches identical (130). Default is now 1.0; a tolerance instead of == 1.0f selects the exact path.
- The 0.9.8 culling fix itself stays (T needs the headset frustum); only the extra 10% was wrong. If edge
  pop-in shows up, widen BOTH cameras' projection and crop, never T alone.

### Things learned on the way
- wwm_stereo.cpp DiagScan was only called in the StereoUploadMode 0 branch: with the default mode 1 the
  position / orientation diagnostics of StereoPosDiag 1 and 3 NEVER RAN (their "found nothing" results in
  tests 080-105 meant nothing). Fixed: called from the mode 1 branch too.
- StereoPosDiag = 5 writes every constant ring of one frame (head away from the game camera) to rings.bin with
  a header (VP, camera, game position, game / head matrices). Analysing that offline in Python answered in one
  run what four blind five-minute tests had not. Do this FIRST next time constants are in question.
- ShaderDump = 2 writes vertex-shader listings (those naming WindParam / PlayerPos) to vshaders\. Grass =
  the 8 shaders with cGrassSize: clumps yaw to face the camera POSITION (CameraPos.xz), scale with distance /
  tan(vfov / 2) (CameraInfo.w), bend by wind and the player's SDF. With the headset's 85 deg vertical FOV the
  distance scaling ramps 2.2 x faster than in the flat game (grass gets wider sooner) - cosmetic, not fixed.
- Vanilla control (122): no starburst without the mod.
- Stills are a poor detector for this (dark scene, broad leaves): numbers from the constants were decisive.


## 0.9.19: headset recorder (vrkit_record) and pose replay wired in (tests 131-135)
User: "add the video recording to a debug tab at the end of the imgui"; "h264 is fine".
- vrkit_record* / vrkit_pose_replay copied from sharedtools\vrkit (see vrkit\RECORD.md). Build: *d3d12* excluded,
  libs dxgi mfplat mfuuid mfreadwrite ole32 oleaut32 added.
- xr_runtime.cpp: Init at the start of the XR thread (folder + trigger folder = %LOCALAPPDATA%\WWMVR, never the
  game folder; RecordCodec default h264); SAMPLED usage on the eye / HUD / menu swapchains; SubmitEyesD3D11 in
  SubmitOneFrame before xrReleaseSwapchainImage (stereo: the two halves; mono / flat: the whole image twice);
  FrameInfo: head = LocateHead(display time) (the pose "now"), rendered = meta.hf.pose, eye poses / FOVs as
  submitted, tag stereo / mono / mono-reprojected / flat. RecordHud = 1: the slot's shared HUD texture as an
  overlay (keyed mutex held around the submit), placed with QuadToEyeRect.
- Pose replay: ApplyPoseReplay at the top of ApplyFakeHead (both places that read head poses share it).
  DebugPoseReplay = <csv>. Poses only, not the recorded FOV (use DebugPimaxEyes) and not the pad yet.
- Menu: page "Debug" registered last (vrkit::record::RegisterMenuPage + "Write pictures"); status line shows
  record::StatusText(). Ctrl+F11 no longer also triggers the F11 picture dump. live.txt applies Record* keys.
- Log every 900 headset frames: "record: submit x ms avg ... encoded / skipped".

### Three recorder bugs found by running it in a game (fixed in vrkit_record.cpp, copied back to sharedtools)
1. The video size was fixed at the first frame. WWM starts in a 1334x750 window: everything was recorded at
   2656x744, stretched. Now: when not recording and the eye size has been different for 0.7 s, the encoder
   restarts at the new size (instant replay starts over); during a recording the size stays.
2. After such a restart nothing was encoded ever again ("queue full" for every frame, "save replay: nothing
   buffered"): a frame drawn at the old size was taken off the queue for the encoder's input request and then
   skipped - the request was counted as used, the encoder waited for input for ever. FeedFrame now reports
   whether the encoder got its input; if not, the request stays open. (133 / 134 broken, 135 fixed.)
3. EventCb::Invoke took "the current encoder's" event generator: a late callback of a destroyed encoder could
   call EndGetEvent on the new one. The generator now travels in the async state. (Not the cause of 2, but wrong.)

### Results (135, defaults, recorder on from the start)
- Encoder follows 1334x750 -> 1920x1080 -> 1300x1080 (video 2592x1080). 18 s recording: 1080 frames = the null
  headset's 60 Hz, 3 of 11783 headset frames skipped, .csv rows = frames. Instant replay 30.5 s, 1831 frames.
- Cost: submit 0.09-0.10 ms per headset frame; game fps the same with and without (30 / 34.6 at the cap).
- Pose replay of 131's recording (fake sway 0.3 Hz, yaw +-20 deg, 0.3 m): the new recording's .csv shows the same
  40 deg swing, 0.6 m travel and 3.3 s period (re-anchored on the start pose; a jump at the 10.4 s loop seam).
- NOT EXPLAINED: in 131 (first run; RecordHud = 1 from the start, old size logic) the game dropped to one frame
  per 38 s for two minutes shortly after entering the world and then recovered. Not seen again in 132-135
  (three runs, recorder on, RecordHud on for 50 s in 132). If a user reports a long freeze: RecordEnable = 0 first.
- The recordings show the known "player darker in the right eye" difference clearly (open item).


## 0.9.20: the recorder becomes a DEBUG CAPTURE (tests 136-141)
User: the videos are reproductions for the developer, not for the public: "when the video start is hit, maximal
debug logging"; one "Record video" row with Run, the panel closes and reopens when done; the only option is the
length (30 / 60 / 90 / 120 s); plus "Open the log folder and quit the game" ("users are dumb").
- vrkit_record: Capture() / CaptureReplay() (Ctrl+F12 / Ctrl+F11, trigger files capture.start / capture.replay).
  A capture records RecordCaptureSec seconds into recordings\capture_<time>\ and calls Settings.onCapture
  (phase 0 before, phase 1 when the video files are complete) on the recorder's control thread.
  vrkit_record_menu.cpp: Record video / Video length / Stop now (while recording) / Save the last N seconds /
  Open the log folder and quit the game (ShellExecute "open" on the folder, 1.5 s, TerminateProcess; a watchdog
  thread ends the process after 6 s whatever happens). Codec / bitrate / size are no longer in the menu.
- WWM (menu_options.cpp CaptureHook + CaptureOnPresent, xr_runtime.cpp): fixed H.264, 40 Mbit/s, 1600 px.
  Phase 0: banner + settings + live Test switches + headset line in the log, VerboseLog on, statistics every
  second, one "frame N: ms, published game frame S" line per presented frame (S = game_frame in the .csv).
  Phase 1 (flag only; the work is on the render thread): F11-style dump of both eyes + HUD and one frame of all
  constant rings (rings.bin; g_ringsReq re-arms the StereoPosDiag 5 writer, no head-offset condition) into the
  capture folder (g_dumpDir), logging back to normal, the log from the start banner on copied to
  wwmvr_capture.log (Log::Tell / Log::CopyFrom), config.txt copied, panel reopened (menu::core::SetOpen(true)).
  A replay capture gets the last 768 KB of the normal log instead.
- 136: panel closes, 30 s later it is open again; folder has mp4 62 MB, csv, json, 4 pictures, rings.bin 3.1 MB,
  capture log 181 KB (1014 frame lines, 30 statistics blocks), config. Replay capture likewise.
  140 / 141: quit button: game gone after 3.0 s, Explorer window on %LOCALAPPDATA%\WWMVR found.
- TEST RIG TRAP (137 hung for 1000 s, runner had to be ended with Stop-ScheduledTask, script 139):
  Remove-Item "$rec\*" WITHOUT -Recurse on a folder that now contains folders asks for confirmation, and the
  elevated runner waits for an answer for ever. Always -Recurse -Force -Confirm:$false in test scripts.


## 0.9.21: render resolution independent of the window (stage 7; tests 142-150)
- The game renders at its window's client size. It can simply be TOLD another client size (render_res.cpp):
  the window procedure is subclassed (SetWindowLongPtr from the render thread works): WM_SIZE carries the wanted
  size, mouse messages are scaled; user32!GetClientRect is hooked and answers with it for the game's window; a
  posted WM_SIZE makes the game look. It calls ResizeBuffers(W, H) at once; the real window keeps its size and
  DXGI stretches the back buffer into it. No window larger than the desktop needed.
- RenderResolution = Game (default) | Auto (headset's recommended height) | WxH; RenderScale 0.3-1.5. Width
  always = height x frustum aspect (the 0.9.17 rule). Chosen in the projection camera's BuildProjection hook
  (RenderResOnProjection, debounce 0.7 s / 1.5 s); MatchWindowAspect moved there and shapes the REAL window.
  Menu: View page "Render resolution" (Game window / Headset) + "Resolution scale"; key RenderResolutionMode.
- 143 / 150 (null headset recommends 1832x1920 -> 2312x1920 per eye on the 1920x1080 monitor): eye images and
  HUD image 2312x1920, shadow at the character's feet, parallax right, window unchanged, XR textures and the
  recorder follow; x0.6 = 1386x1152; back to Game = 1300x1080. 34 -> 30 fps, GPU memory 5.3 -> 6.2 GB.
- LIMIT: told 2312x1920, the game's camera viewport (BuildProjection w, h) is 1920x1594 and it upscales into
  the 2312x1920 back buffer. The width limit is not a screen query at resize time (no call then), and telling
  the game's own code a 3840x2160 desktop at start-up (GetSystemMetrics, EnumDisplaySettings, GetMonitorInfo;
  tests 146-148) did not lift it. LocalData\win_config = {"winw","winh" = desktop, "w","h" = the game's
  resolution setting = 1920x1080 here}: the limit is most likely "w". On the user's PC (setting 3840x2160) the
  picture was 2576 wide in Game mode, so the limit there is at least 3840. Not solved; ResProbe = 1 logs who
  asks Windows for screen sizes (wwm.exe+0x500f7e/88 GetSystemMetrics, +0x5017a6 EnumDisplaySettingsW,
  +0x3196db / +0x4835f5 GetMonitorInfoW).
- DO NOT lie to the game about the desktop size: it rewrote win_config (winw 3840) and the next normal start
  showed "Hardware change detected. Reset the display settings to the recommended values?" at the title (Esc =
  Cancel) - test 149 sat on that prompt at 580 fps and proved nothing. The lie code has no config key any more.
- Bug on the way: RenderResSetHmdRecommended used "a.exchange(w) != w || b.exchange(h) != h" - the second
  exchange is skipped when the first is true, so the height stayed 0 and "Auto" did nothing (142).
- Test-script trap again: a replace of "the first occurrence" hit the start-up config line instead of the
  clean-up line and switched the probe off before the game started (144).

## 0.9.22: crash black box, LumaSharpen, capture visibility (tests 151-153; user report on 0.9.21)
User report (Pimax Dream Air, RTX 5090, game 3840 wide, Headset mode x1.2): (1) flashing in the right eye only,
(2) a 30 s capture he could not find, (3) hard crash + SteamVR freeze "when entering the game main menu",
(4) stereo looks soft / "moving left and right a couple of pixels really fast", mono is much sharper.
- (3) His log: Present returned DXGI_ERROR_DEVICE_REMOVED, reason DEVICE_HUNG (0x887a0006), ~5 s after SteamVR
  dropped to 45 Hz, while told 4946x4110 (renders 3840x3191, shared textures 9892x4110). The game's own crash
  (write to 0 at wwm.exe+3e2bda1) is only the consequence. NOT reproduced on the test PC (151: Headset x1.2,
  Esc menu 35 s, map: fine). Cause unknown. New for next time: "black box" (d3d_hooks.cpp DumpBlackBox) -
  on device lost the log gets GPU memory (IDXGIAdapter3 budget/usage), the counters since the last statistics
  and the last 240 frame times with the told size; "gpu memory:" is also in every statistics block; the logs
  of the two previous sessions are kept as wwmvr_prev.log / wwmvr_prev2.log.
- (2) His log has the recorder running (NVENC H.264 3840x1600) but no capture in that session -> the capture
  was made in an earlier session (the log is rewritten at each start) or never started. Captures are in
  %LOCALAPPDATA%\WWMVR\recordings\capture_<time>\. Every capture request is now logged ("capture requested").
  NOTE: RecordCaptureSec via live.txt does not change the length of the next capture (153) - open.
- (1) REPRODUCED on the test PC with the recorder (152, 153): a few times per 30 s the RIGHT eye alone shows
  one game frame with brighter fog / haze over the whole distance (geometry and shadows unchanged), then back.
  Left eye never. Still there with StereoHistory=0 (153, 2 in 7 s) -> not the per-eye history swap. Suspects:
  frame constants overwritten by the game's next frame while the replay runs (his log: "bad ring maps 15"),
  or a small carried texture below the 256x128 limit (exposure / fog). Detector: /tmp-style script - video
  scaled to 480x200, 12x10 tiles per eye, a tile that differs >7 levels from both neighbours 3 video frames
  away while those agree within 3.
- (4) Lead, unproven: on HIS PC in capped mode the only carried format-10 (RGBA16F) textures are 1920x1595 =
  half of the 3840x3191 render size, and no full-size format-10 history is carried; in Game mode (2576x2141)
  there are three full-size ones, and on the test PC (capped at 1920x1595) also three. So his game seems to
  render at half size and upscale temporally when the size is large (DLSS / XeSS / FSR?) - an upscaler keeps
  its history inside its own library where the per-eye swap cannot reach it; both eyes would then share one
  history = shimmer and softness in stereo only. The log now always says which upscaler libraries are loaded
  ("upscaler / helper libraries loaded by the game: ..."; test PC: libxess_dx11.dll NRD.dll Aftermath).
  To test: in-game anti-aliasing / super resolution set to TAA or off, frame generation off.
- LumaSharpen (sharedtools\vrkit\lumasharpen.md) replaces the CAS pass in image_quality.cpp: config
  LumaSharpen (0..2, old key Sharpen still read), panel View > Sharpening, live. The four half-texel bilinear
  taps are written as texel loads (3x3 tent). Runs on the eye images before they are shared (HUD untouched).
  "sharpen: active" confirmed in the log; the eye dumps (dump.now) are taken BEFORE sharpening, so they do not
  show it - not yet compared in pictures.

## 0.9.23: title-screen GPU hang, right-eye softness (UV matrices), camera choice; flash narrowed (tests 154-166)
Method that worked: debug captures on the test PC (capture.start trigger, 60 s, fake head sweep 20 deg / 0.12 Hz),
analysed offline with ffmpeg + numpy: (a) flash detector (video 480x200, 12x10 tiles per eye; tile differs > 7 from
both frames 3 video frames away while those agree within 3), (b) sharpness = mean |gradient| right / left eye
(every 20th frame at 1920x800). The csv maps a video frame to the game frame, the capture log has one "replay:"
line per game frame. Scripts were /tmp/flash2.py, sharp.py (rewrite from this description).
- CRASH (user's #3) REPRODUCED once (156): DXGI_ERROR_DEVICE_HUNG + the game's write-0 at wwm.exe+3e2bda1 after
  37 s on the TITLE screen: camera at the origin, 240 fps, replay running with ~1000 falsely matched rows per
  frame. Fix: StereoOriginMono=1 (default): |cam| sum < 2 -> no replay, the game's picture goes to both eyes
  (statistics: "origin camera (no replay, mono): N frames"). Not seen again in 8 starts; the user's menu may or
  may not be this case - the black box prints the camera position next time.
- RIGHT-EYE SOFTNESS (user's #4), FOUND: 350-360 of the ~600 matrix groups patched per frame are not clip-space
  matrices but world->screen-UV matrices (rows 0.5 (x + w), 0.5 (w - y), depth, w; c54.. of every per-view block
  in the rings, also the blocks of other frames). They pass IsWorldViewProj because the depth row of the
  reverse-Z projection carries almost no information (any 4 rows with row 2 = (~0, ~0, ~0, near) pass). Patched
  as a group they got x' = Ax u + Bx w + Cx instead of the UV form Ax u + (0.5 Bx + 0.5 - 0.5 Ax) w + 0.5 Cx
  (y: Ay u + (0.5 - 0.5 Ay - 0.5 By) w - 0.5 Cy): double parallax in everything the game looks up through
  them in the right eye (temporal reprojection, screen-space passes). The single-row "family" code had the
  right formulas but never ran - the group pass (0.9.4) takes the rows first ("uvx 0 uvy 0" in every frame).
  Fix (StereoUvGroups=1): IsUvMatrix = with the UV packing undone the rows are a camera turned rigidly against
  ours (A^-1 [2u0 - w; w - 2u1; w] orthonormal) -> UV formula with the group's own w row.
  Measured: sharpness right/left 0.967 -> 0.996 (0.968 again with StereoUvGroups=0 in the same run; 1.000 at
  eye separation 0). OPEN: per-object UV-form matrices of SCALED objects would fail the rigid test and still
  get the clip formula - a "which form has the less skewed W" test would cover them (not built).
- Camera choice: FindView took the first camera-like block; a few times a minute that was a camera at the
  origin (the game presents an extra short frame, 14-22 ms) -> the right eye was built against the wrong camera
  for that frame. Now: first pass over all rings for the block at the head-tracking position, general search
  only as fallback ("camera not at the head position: N frames").
- FLASH (user's #1) NOT FIXED, narrowed: in the flash frame most TREE SHADOWS are missing / displaced in the
  right eye (the "haze" of 0.9.22 was the ground getting brighter), the player's shadow stays, left eye fine.
  2-5 per minute on the test PC. Flashes per 60 s: baseline 4.5 average (8 runs); StereoPatchGroups=0: 0 and 0
  (two runs); eye separation 0: 0; StereoHistory=0, FixCameraPosition=0, StereoPatchPosition=0,
  CameraPositionField=0, StereoUvGroups 0/1: still there; StereoRelRowsPure=0: 10. Not related to: ring memory
  mismatch, skipped / aborted replays, history sampling, the extra-origin-camera frames (withholding them:
  StereoExtraCamSkip, default 0), head angle (random yaw), re-running the shadow-map lists (StereoSkipShadowLists
  = 1 skips lists that only draw into square / power-of-two depth targets: 3 x 4096x4096 per frame, replay
  25.8 -> 24.8 ms, shadows still correct, flashes unchanged; default 0). So: a group patch that is wrong in
  single frames, in something the deferred shadow lookup uses. Next idea: StereoGroupDiag=1 logs per frame the
  object matrices that are new / gone - too noisy as is (40 new per frame from other frames' camera blocks);
  filter those out, or dump rings.bin automatically in a frame whose right-eye shadows differ.
- List tags: every recorded command list is tagged with colour binds / depth-only binds / depth size (capture
  log "replay lists"). Typical frame: 24 entries, 3 shadow lists (c0/d1@4096x4096), main depth 1920x1595.
- Recorder: live.txt recorder keys restarted the encoder with the bitrate from config (25) instead of the fixed
  40 and that restart crashed once inside nvEncMFTH264x.dll (157) -> live keys now only restart when enable /
  HUD / replay length change; RecordCaptureSec applies live. A stop request within 2 s of the start is ignored.
  Panel test with real key codes (Insert, PageUp, Enter; 159): closes, records 30 s, reopens - works on the
  test PC. User reported "the panel didn't close at all" on his PC with the pad: not explained; 0.9.22+ logs
  "capture requested".
- Test tool trap: Send-WWMKey sends scan codes without the extended flag: Insert / PageUp arrive as numpad keys.
  Use keybd_event(vk, 0, 1 | (up ? 2 : 0)) for extended keys. A leftover capture.start in the mod folder starts
  a capture at the next game start - delete it in the script's set-up.

## 0.9.24: buildings, people and furniture had NO parallax in the right eye (tests 167-173; user's pictures)
User on 0.9.23 (Pimax, own pictures dump02 + rings.bin): "leaves and moss on the roof are several feet apart in
depth; far bigger problem than the flashes". Disparity map of his two eye pictures (block matching, /tmp-style
script dmap.py: 20x20 patches, normalised correlation, shifts -40..+5): ground, grass, ivy, trees have the right
parallax; the house, both characters, table, bench, lantern have exactly 0 = behind the far trees. Same on the
test PC, before and after the UV fix - an old bug, not noticed because the checks looked at ground and grass.
- CAUSE: IsWorldViewProj had a shortcut "depth row w within 50 % of the camera's (v2.w)". The depth row of an
  object's matrix is v2.xyz . t + v2.w, and with the finite far plane v2.xyz is ~1e-4: times world coordinates
  of thousands that is as large as v2.w (his frame: v2.w 0.69, objects 0.25). So most per-object World*ViewProj
  matrices were thrown out, depending on where the camera stood and looked. (096 once measured the player at
  -15 px - other place, other numbers.) The shortcut only ever "worked" as an accidental filter for two other
  things, which now have their own rules:
  1. camera-relative matrices (x, y, w rows without translation; c74-c77 and its UV form, of any frame's
     camera): not groups, their rows are handled one by one (eye = camera position);
  2. other cameras' projections and chance row combinations: an object matrix must be rotation x scale (rows
     or columns perpendicular within 0.02), the only skewed matrices accepted are the world->UV ones.
  Without 1 and 2 (168-170) the right eye went soft (0.82), flashed 30-47 times a minute and the GPU hung twice
  IN THE WORLD - wrongly patched matrices can hang the GPU, not only on the title screen.
- Result (173, same run, switch StereoOldShortcut): new - player, NPC, bench at the parallax of the ground under
  them, ground / trees unchanged, sharpness right/left 0.996, flashes 2-3 per minute (some of them in both eyes
  = the game's own); old - player, NPC, bench at 0. Typical frame: 466 object groups (before 250), 475 UV
  matrices, 1440 camera-relative windows left alone.
- The flashes are probably the same bug: objects whose depth-row w sat near the 50 % line were patched in one
  frame and not in the next. Not proven; 2-3 per minute remain to be looked at.
- DEAD END: StereoBlockRel (camera position kept in the per-view block + shifted camera-relative rows): takes
  the ground's parallax away entirely. Key retired (StereoBlockRelTest exists for experiments only).
- TEST TRAP that cost five runs: the clean-up part of script 167 wrote StereoBlockRel = 1 into config.txt, and
  168-172 measured that instead of the build. The capture folder's config.txt showed it. Check the copied
  config before believing a surprising result; never write test keys in a script's clean-up.
- Also: OpenXR application name was still "Star Ocean The Divine Force VR" (SteamVR showed that) -> "Where Winds
  Meet VR"; "Write pictures (F11)" moved from the Test page to the Debug page (vrkit RegisterMenuPage has a
  4th argument extraRows(page) for host rows above "quit").

## 0.9.25: render-size limit shown in the panel; frame-rate reading (tests 174-175; user's DSR log)
- User confirmed: the game never renders wider than the WIDTH of its own resolution setting; with NVIDIA DSR a
  larger desktop size becomes selectable in the game and the limit moves with it (told 5358x4452: no "asked for"
  warning any more). No way found yet to lift it without the game setting.
- Panel: View page has a read-only row "Actually rendered" ("3840x3191 - game limit (asked 4946x4110)" or just
  the size); the status line says "(game limit)". A long status line is unreadable (small, runs under the title)
  - keep it short. Read-only row = AddChoice with an empty key and one empty choice, its string refreshed each
  frame (RenderResLimited in render_res.cpp: limited = renders less than told for more than 5 s).
- LumaSharpen range 0..10 (was 2).
- "Stuck at 30 fps?": no. His log: frame rate follows the scale (0.90: 48 fps, 1.00: 37-40, 1.10: 33, 1.20-1.30:
  25, later 1.10 in a busier place: 27-30). The game's frame is the left eye plus the replayed right eye, one
  after the other on the GPU ("replay 30 ms, GPU wait 24 ms" of a 33 ms frame): the GPU is the limit, the CPU
  waits. fpsVR shows 90 because the mod's own thread hands a (reprojected) frame to SteamVR at every refresh;
  its CPU/GPU times are that thread's, not the game's. The panel's fps and the log's "stats:" line are the
  game's real rate.

## 0.9.26-0.9.27: foveated rendering is a dead end here; shadow-map switch in the panel (tests 176-182)
- DEAD END: NVIDIA VRS (NvAPI_D3D11_RSSetShadingRateResourceView / RSSetViewportsPixelShadingRates) with this
  engine. The scene is recorded on deferred contexts and executed as command lists.
  - FoveationPath=2 (calls on the recording contexts, at their SetRenderTargets / before FinishCommandList):
    the game dies at once when foveation is switched on, no exception in the log - user's RTX 5090 (0.9.26)
    and the test PC (180).
  - FoveationPath=1 (default; pattern bound on the immediate context before each ExecuteCommandList, game's and
    replayed): stable, 8400 scene binds logged, but no effect: 32.2 fps off / high / medium, eye pictures
    unchanged (178). VRS state does not carry into a command list (lists start from default state).
  - The four foveation rows are removed from the View page; the code stays (vrs.cpp) for experiments only.
  - Other routes not tried: lower-resolution periphery by changing the game's viewports (would need the
    engine's own buffers to follow), or a second lower-resolution pass. Both are large jobs.
- Config key FoveationPath written with Set-WWMConfig at install did not take effect (179), cause not found;
  live.txt did (180).
- Test page: "Right eye: reuse the shadow maps" (StereoSkipShadowLists, default 0). 182, same place, 3 samples
  each: off 31.3/31.6/31.4 fps, replay 25.0 ms, GPU wait 16.4 ms; on 32.6/32.6/32.6 fps, replay 24.0 ms, GPU
  wait 15.5 ms. Shadows the same in both eye pictures. About 1 ms of a 31 ms frame.
- Test 181 was spoilt by the machine (frame times of seconds, one 86 s stall, eye dump 1920x1080 black, game
  kept running); 182 repeated it cleanly. A run with "worst" frame times in the seconds is not a measurement.
- Where the time goes on the test PC (182): 31 ms frame = replay 25 ms, of which 16 ms is the mod busy-waiting
  for the GPU to finish the left eye before it may rewrite the constant rings. Removing that wait (own copies
  of the constant buffers for the right eye, so both eyes can queue) is the next performance step.

## 0.9.28: right-eye constants computed during the GPU wait (+25 % fps); pictures of all menu pages (tests 183-185)
- Measured first (new log part "right eye CPU: patch / upload / lists"): of the right-eye pass on the test PC,
  Patch() of ~44 rings took 5.8 ms on the CPU AFTER the 16.8 ms GPU wait - the GPU sat idle for that time every
  frame. Upload (Map + memcpy) 0.7 ms, ExecuteCommandList calls 0.05 ms.
- StereoPatchEarly (default 1, Test page "Right eye: prepare during the left eye"): End(event query) + Flush,
  then Patch all rings into memory, THEN poll the query, then Map(NO_OVERWRITE) + memcpy + execute. Same data,
  same order of GPU commands. 183/184/185, A/B/A/B in one run each: off 30.7-31.4 fps (frame 32.2 ms, replay
  25.9), on 38.5-39.2 fps (frame 25.6 ms, replay 19.5; wait 16.2 now contains the patch). With
  StereoSkipShadowLists = 1 as well: 40.0-40.4 fps. Eye pictures fine, 0 stale skips, 0 wait timeouts.
- Where it stands now: frame 25.6 ms = ~6 ms game CPU (GPU draws the right eye meanwhile) + 16 ms wait (rest of
  right eye + left eye) + ~3 ms. The GPU is busy nearly all the time: two full renders per frame is the limit.
  Removing the wait altogether would gain little more. Further speed = less GPU work (render size, shadow
  reuse, alternate-eye rendering).
- Patch on the CPU is slower when run during the wait (5.8 -> 7.7 ms; the wait loop no longer spins alone) -
  irrelevant while it is shorter than the wait. If a fast GPU makes the wait shorter than the patch, split
  Patch over threads.
- Debug page "Write pictures of all menu pages" (also file menus.now while the panel is open): walks the cursor
  through all pages (vrkit menu core: PageCount / PageRows / GetCursor / SetCursor, new), writes the panel
  texture 4 frames after each move to recordings\menus_<time>\NN_Page[_b].bmp + config.txt. Pages with more
  than 8 rows get a second picture with the cursor at the end (a duplicate view when all rows fit - harmless).

## 0.9.29: alternate-eye rendering (RenderMode = AFR); what the "previous-frame textures" really are (tests 186-190)
- AFR = the game's own pass renders the left eye in one game frame, the right eye in the next. wwm_head.cpp:
  HeadApplyTransform gives the camera views[seq & 1] (g_afr) and stores HeadFrame.afrEye1 (1 left, 2 right) in the
  frame's record; at Present the record found through the camera position says which eye the picture is. No
  replay: F -> g_eye[E]; the other eye keeps its picture and is submitted with ITS OWN eyePose/eyeFov (kept from
  its frame) - the runtime reprojects each eye from its own pose. activeMode stays Native (HUD layer etc.), g_afr
  is the sub-mode; config value AFR (AER accepted), menu choice "Alternate eye (AFR)", live.
- Worked at the first try: 186 still head: parallax as Native (ground -30 px vs -32, player -23 vs -23, far -2),
  equal left/right frame counts, record lag 0. Test PC: Native 38.7 fps, AFR 85-87 fps (frame 11.6 ms).
- AFR picture ~7 % softer than Native (mean |gradient| 4.45-4.50 vs 4.81-4.85, still head): the game's TAA history
  is the other eye's frame. Putting the just-rendered eye (not always the left) back into F at frame start
  (g_cleanEye) did not change that. Ideas not tried: per-eye history swap around each game frame (wwm_history
  has the per-eye copies; would need the swap at frame start instead of around a replay).
- BUG FOUND ON THE WAY (cost four runs): after AFR -> Native the right eye was FROZEN (identical picture in dumps
  10 s apart, head moving). Cause: StereoOnCopy takes EVERY immediate-context CopyResource out of F (src ==
  g_final, not t_replay) for "the game's frame-start copy of the previous frame" and registers the destination
  as g_prevTex / g_prevTexB. The AFR copies F -> g_eye[E] registered both eye textures; the two-pass mode then
  did "save g_prevTexB (= g_eye[1]) ... replay ... g_eye[1] = F ... restore g_prevTexB" = the right eye restored
  from its own saved copy every frame. Fix: AFR's copies run with t_replay set. Native after AFR verified (190:
  n3/n4/n7/n8/n9 parallax normal, left/right sharpness 0.96-1.00).
- OPEN, IMPORTANT, NOT TOUCHED: the same hook also sees the two-pass mode's own first copy "g_eye[0] <- F" (it
  runs before t_replay is set) and the origin-camera branch's copies. Probe (dump.now now logs "probe:" with
  checksums): in normal Native "prev A" has the content of F (left, this frame) and "prev B" the content of the
  right eye before the replay - so g_prevTex is most likely g_eye[0] itself and g_prevTexB some texture holding
  the right eye's last picture; "the game alternates between two textures" (0.9.x notes) may never have been
  true. The per-eye exchange of the previous-frame textures (prevSwapA/B, test key StereoPrevSwap = 0 switches it
  off) therefore does something other than its comments say. Native looks right as it is (user-confirmed), so
  it was left alone; sort out which texture the game really copies F to (log the pointers) before changing it.
  Possibly related to the remaining right-eye flashes / the right eye's softness in motion.
- Test notes: a dump taken with a MOVING fake head shows a frozen or lagging eye at once (disparity far off in
  all regions; /tmp/cmp.py: sharpness + block disparity in three regions) - still-head dumps hide it. Mode
  round trips belong in every test of a new mode.

## DX12 version - stage 1: recon and probe (tests 191-194, mod 0.10.0-dx12probe, 2026-11-30)
Why: DLSS (super resolution, frame generation, DLSS 5) exists only in the game's DX12 mode; the mod so far is D3D11.
- Switch: launcher `D:\wwm\Win32\deploy\setting.ini` `DX12=true|false` AND `LocalData\launcher_dx12_control.tag`
  (`1` / `0`); the game writes `LocalData\last_graphics_api.tag` (`dx11` / `dx12`). wwm.exe's command line is the
  same in both modes (`--launch-type=launcher`), so the tag decides: a DIRECT start honours it (194). Test scripts
  must set both (helper Set-Api in cmd194) and set them back - the tag stays at 1 otherwise and D3D11 tests would
  silently run on DX12.
- First DX12 start compiles shaders ("Preparing shaders", ~3 min, 1.4 GB cache in LocalData\Cache\LocalShaders\dx12).
  After a switch the title shows "DirectX version change detected. Reset the display settings?" (Esc = keep).
- Test PC: RTX 3080 Ti, driver 526.98 -> DLSS super resolution can be tested there; DLSS 5 / multi frame
  generation need the user's RTX 5090.
- DX12 modules: d3d12.dll + the game's own D3D12Core.dll (Agility SDK), sl.interposer / sl.common / sl.dlss /
  sl.reflex / sl.pcl (Streamline), _nvngx.dll + nvngx_dlss.dll, libxess.dll, amd_fidelityfx_dx12.dll, NRD.dll.
  Also shipped: sl.dlss_g, sl.dlss_d, sl.dlss_nr, nvngx_dlssg / dlssd / dlssnr (266 MB), sl.directsr.
- The dxgi.dll proxy loads in DX12 mode as before. Swapchain: IDXGIFactory::CreateSwapChain with the D3D12 command
  queue as "device" (QueryInterface ID3D12CommandQueue works on what the game passes, also behind Streamline),
  1334x750 first, FLIP_DISCARD, 3 buffers, R8G8B8A8.
- dx12_probe.cpp (probe only, D3D11 parts off when the swapchain is on a D3D12 queue): hooks
  ID3D12CommandQueue::ExecuteCommandLists, ID3D12GraphicsCommandList Close / Reset / Draw* / Dispatch /
  ExecuteIndirect / CopyResource / RSSetViewports / OMSetRenderTargets (vtable slots 9, 10, 12, 13, 14, 59, 17,
  21, 46) and NVSDK_NGX_D3D12_CreateFeature / EvaluateFeature in _nvngx.dll (EvaluateFeature_C is not exported
  by this driver). File d12trace.now = one frame in full. All hooks installed, game stable, 107 fps in the world
  at 1920x1080 without DLSS (D3D11 mono on the same PC: 71 fps).
- FRAME STRUCTURE IN DX12 (world, 1920x1080): ~14 command lists per frame, recorded on 10 worker threads + the
  render thread, ALL executed from one thread on the swapchain's queue in ~4 ExecuteCommandLists calls:
  [1 list, not recorded through our hooks] [1 unseen + shadow lists 4096x4096 + 6-7 scene lists with 110-120
  draws each, mostly ExecuteIndirect] [2 lists with 110 draws / 40 RT binds each = post + UI]. ~1250 draws, ~29
  dispatches, ~117 RT binds per frame. Same shape as D3D11 (23 lists) - the engine's renderer is the same.
  "Not seen recording" lists (2 per frame): recorded through another interface (bundle / different vtable) or
  before the hooks - to look at.
- NGX: 0 evaluates - DLSS is not switched on in the test PC's game settings. Next: switch it on, read the
  CreateFeature / EvaluateFeature lines (sizes, which list, which thread, resources).
- Reuse plan: keep the OpenXR side as it is (own D3D11 device + shared textures); D3D12 textures created with
  D3D12_HEAP_FLAG_SHARED + CreateSharedHandle open on it through ID3D11Device1::OpenSharedResource1, sync with a
  shared fence. Head tracking hooks are engine functions (same exe) - to verify in DX12. Frame-to-pose matching
  through the constant rings (D3D11 Map hooks) has no DX12 equivalent yet. sharedtools: dlss_ghosting_fix.txt
  (FF16: per-eye DLSS through Streamline viewports, seven pieces), foveated_dlss (NGX hooks, own DLSS features).

## DX12 version - stage 2: flat screen + settings panel in the headset (test 195, mod 0.10.1-dx12, 2026-11-30)
- dx12_bridge.cpp: the mod makes its own D3D11 device on the game's GPU (the "bridge device"). Present hook: the
  back buffer is copied on the game's queue (own allocator ring + list, executed through the un-hooked
  ExecuteCommandLists) into one of 3 D3D12 textures created with D3D12_HEAP_FLAG_SHARED + ALLOW_RENDER_TARGET |
  ALLOW_SIMULTANEOUS_ACCESS (state COMMON, promoted to COPY_DEST, no barriers needed); the back buffer gets explicit
  PRESENT <-> COPY_SOURCE barriers. Queue->Signal(shared fence); bridge context ID3D11DeviceContext4::Wait(fence,
  value); the same texture opened with ID3D11Device1::OpenSharedResource1 is then "this frame" for all D3D11 code.
  Seen from D3D11: same format, bind 0x28 (RT | SRV), misc 0x802. No CPU wait, 0 allocator waits at 100+ fps.
- xr_runtime.cpp: StartXr takes the bridge device as "game device" in DX12 mode; XrOnPresent uses the bridge frame
  instead of the swapchain buffer. Everything behind it is unchanged: XR thread with its own device, shared
  keyed-mutex ring, flat quad layer, settings panel (rendered on the bridge device, Insert / L3+R3), recorder.
- 195: null headset, 1920x1080: every game frame published (300 headset frames / 5 s, up to 300 new game frames
  shown), frame dump from the D3D11 side = the game picture, panel picture fine, game 100+ fps, clean stop.
- One DLL does both: the D3D11 path is untouched (D12Active() only when the swapchain's device is a D3D12 queue).
- The test PC stays on DX12 from now on (user's decision); D3D11 tests must call Set-Api $false themselves.
- FF16 mod (D:\vrconversions\ff16, connected): pure D3D12 OpenXR session on the render thread; its Streamline
  hooks redirect the game's GetProcAddress import to wrap slSetConstants / slSetTag / slEvaluateFeature /
  slDLSSSetOptions / slGetNewFrameToken (sl_hooks.cpp) - the model for per-eye DLSS here.
- Not done in DX12 yet: head tracking, stereo, HUD layer, DLSS handling. DLSS is still off in the test PC's game
  settings (no NGX calls seen).

## DX12 version - stage 3: head tracking + alternate-eye stereo with DLSS (tests 196-199, mod 0.10.3-dx12, 2026-11-30)
- User's log (0.10.1, RTX 5090, real headset): flat screen works; 165-175 fps in the world at 3840x2141 with DLSS
  Performance; DLSS = NGX feature 1 (super resolution), ONE evaluate per frame, recorded on a worker thread (a
  different one each frame) into one of the frame's lists: 1920x1071 -> 3840x2141, create flags 0x6a (low-res
  motion vectors, inverted depth, sharpening, auto exposure), colour R8G8B8A8 (DLSS runs AFTER tone mapping),
  depth R32F, motion vectors R16G16F with scale = render size, jitter set, sharpness 0.35.
  Test PC (3080 Ti, DLSS Performance set by the user in the game's own menu - it cannot be set from outside):
  960x540 -> 1920x1080.
- dx12_view.cpp - the frame's camera without D3D11 Map hooks:
  1. D3D12CreateDevice (d3d12.dll export) is hooked when the first DXGI factory is asked for - before the game
     creates its device. On the new device ID3D12Resource::Map (slot 8) and Release (slot 2) are hooked through
     a temporary buffer's vtable.
  2. Every mapped BUFFER is noted: GPU address range -> CPU pointer (~1900 buffers; 1 MB, 64 K and 8 MB ones).
     Its range is removed when the last reference is released.
  3. SetGraphicsRootConstantBufferView (slot 38): the bound address is looked up (100 % of ~1550 binds per frame
     resolve) and row 20 is tested for the size marker (W, H, 1/W, 1/H). THE PER-VIEW BLOCK HAS THE SAME LAYOUT
     AS IN D3D11: c0-c3 view-projection, c18 camera position, c20 marker (= DLSS render size, 960x540). ~45-55
     distinct per-view blocks per frame, root index 1 or 2.
  4. Blocks are kept per command list while it records and moved to "this frame" when the list is executed; at
     Present the camera most blocks with a real perspective matrix agree on is the frame's camera
     (StereoFrameView() returns it in DX12 mode -> the existing head-record match works unchanged).
- TRAP (cost one run): guarded reads. SafeRead = VirtualQuery + memcpy; at 1550 binds per frame that is 13 ms
  (test 196: 42 fps instead of 97). And this game's crash handler closes the game on ANY first-chance access
  violation, so SEH is no alternative. Fix: no guard at all, but keep the buffer table exact (Release hook) and
  read only at bind time, when the game itself guarantees the buffer is alive. 199: 100 fps, as without it.
- Head tracking: wwm_camera.cpp's hooks (PerspectiveCamera::SetTransform / BuildProjection, fixed offsets with
  signature check) are engine code and work unchanged in DX12 mode; installed at the first DX12 Present.
- Stereo in DX12 = alternate-eye for now: HeadApplyTransform alternates the eye whenever the game runs on D3D12
  (RenderMode Native or AFR); XrOnPresent copies the bridge frame into that eye's texture on the bridge device
  and publishes both with each eye's own pose (same scheme as 0.9.29).
- 199 (test PC, fake head 20 deg yaw / 8 deg pitch / 0.15 m, DLSS Performance): 100 game fps = each eye 50 times
  a second, 493/493 frames matched to their head record (lag 0), all published as stereo, four frame dumps show
  the camera following the head. No errors.
- Test script lesson: set MatchWindowAspect = 0 (and the other window keys) in DX12 tests too - otherwise the mod
  reshapes the window and Enter-WWMWorld's clicks miss (198 sat at the title screen for the whole run).
- NOT YET in DX12: HUD layer (the UI is in the eye pictures), render size independent of the window, the D3D11
  right-eye switches (not applicable), per-eye temporal history: DLSS and the game's other temporal effects see
  the other eye's frame as "last frame" (sharedtools\dlss_ghosting_fix.txt) - expect softness / ghosting around
  moving things until the per-eye DLSS work is done. Main-view pick should prefer the render-size blocks (it
  sometimes names a 1024x1024 block with the same camera; harmless for matching).

## DX12 version - stage 4, first attempt at two-pass stereo: re-executing the game's lists does NOT work (test 203, 0.10.4)
- User, headset test of 0.10.3: depth OK, ghosting "typical of AFR". AFR is an afterthought for him; wanted now:
  native two-pass rendering, HUD layer, render-resolution options - all in DX12.
- Attempt (0.10.4): at Present wait for the GPU (fence), rewrite the frame's constants in place for the right eye
  (StereoD12Begin / StereoD12Patch = FindView + MakeXf + Patch of the D3D11 path on regions of live upload
  memory), call ExecuteCommandLists again with the frame's lists, copy the back buffer as the right eye.
- RESULT: 0 right-eye passes; every frame "a list was reset". The engine Resets its command lists before the
  Present (right after executing them), so they cannot be executed a second time. Dead end in this form.
- Useful facts from the same run:
  - The constants ARE rings: ~1.45 MB bound per frame in ~30 buffers (span lowest..highest bind per buffer), 0 KB
    of it bound again in the next frame. Rewriting them in place would have been safe.
  - Set-up, matching and the mono fallback work: 105 fps, all frames matched, published as left-eye mono.

### Plan B (to build): mirror the recording into the mod's own command lists
- For every command list the game records, the mod records the same calls into a list of its own (hooks on all
  ID3D12GraphicsCommandList methods: original call, then the same call on the shadow list). The shadow lists are
  separate objects from a pool, so the game's Reset does not touch them; they are executed at Present, in the
  order and grouping of the game's ExecuteCommandLists calls (lists that were never recorded through the hooks -
  2 static ones per frame - are executed again as they are).
- Constants: in the shadow list every SetGraphics/ComputeRootConstantBufferView address is redirected into a
  shadow upload buffer of the mod (same offset in a twin of the game's buffer). At Present the bound regions are
  copied there through Patch() (right-eye constants). No in-place write, hence NO GPU WAIT at all (the biggest
  cost of the D3D11 version) and the left eye's data stays untouched.
- DLSS: NGX records its dispatches into the game's list through the same hooked methods, so they are mirrored
  too (shared history at first). Per-eye DLSS then becomes simple: in the NGX evaluate hook, evaluate the game's
  feature into the game's list with mirroring suspended, and a second feature of the mod into the shadow list.
- Open risks: resource-state barriers are executed twice per frame (the second pass starts from end-of-frame
  states); methods beyond slot 59 (render passes, ray tracing, shading rate) must be mirrored if the engine uses
  them; constants bound through descriptor tables instead of root views would be missed.
- HUD layer in the same machinery: OMSetRenderTargets in the last list - binds of the back buffer after the first
  draw into it go to a UI target of the mod (CreateRenderTargetView hook maps descriptor -> resource).

## DX12 version - stage 4: native two-pass stereo with per-eye DLSS, HUD layer, render size (tests 204-218, mod 0.10.12-dx12, 2026-11-30)
Plan B (mirrored "shadow" command lists) works. What it took, in the order it was found:

### The mirror itself (tests 204-208)
- Every list the game records is recorded a second time into a list of the mod (dx12_mirror.cpp: all
  ID3D12GraphicsCommandList slots 9-59 plus 62, 64, 66, 68, 69, 77, 78). At Present the shadow lists are executed
  in the game's order and grouping = the right eye. Running the frame twice is stable (test 206, D12Test = 2).
- Constants: every root constant-buffer address in the shadow list points into a "twin" upload buffer of the mod
  (same offset). At Present the regions the frame bound (1.0-1.7 MB in ~30 buffers) go through the D3D11 Patch()
  into the twins. No GPU wait, the left eye's data is never touched.
- HANG (tests 204/205, render thread stuck ~9 s, then the game's watchdog crash at wwm.exe+3e2bda1): compute-side
  root CBVs were redirected to twins too, but only the graphics-side binds were noted as "regions to fill", so
  compute shaders read stale twin memory. Fix: the slot-37 hook notes its binds as well (D12ViewNoteBind).
- One-off lists (never Reset through the hooks, no shadow) are left out of the second pass.
- Several per-view blocks share the camera position (one is 1024x1024): the set-up prefers blocks whose size marker
  equals the scene's render size (DLSS input size) and tries the candidates in order.

### Why the view was rejected in the world, and render size in DX12 (tests 208-211)
- Symptom: in the world the right-eye set-up failed on almost every frame ("frustum scale": block p00 0.614 vs
  expected 0.907), while it worked in menus and loading screens.
- Cause: with DLSS the main camera's BuildProjection is called with the DLSS INPUT size (960x540 for Performance
  at 1080p). The mod only accepted cameras >= 1280x720 as "main", so in the world it never gave the projection
  camera the headset frustum and the render-size logic (RenderResOnProjection) never ran either. Only the
  vertical FOV arrived (through the culling camera path), the horizontal one came from the 16:9 picture.
- Fix (wwm_camera.cpp): accept >= 480x270 and not square. With that the view matches on every frame, and
  RenderResolution = Auto / RenderScale work in DX12 exactly as in DX11 (the game is told a client size, the
  swapchain is resized, DLSS gets a new feature for the new size).
- With an upscaler the game renders less than it is told (693x576 for a told 1386x1152): that is no longer
  reported as "the game's resolution limit" (render_res.cpp: same shape and >= 1/4 of the width = upscaled).

### DLSS is invisible to the mirror: the right eye needs its own evaluate (tests 210-212)
- Symptom: every frame had a right-eye pass, the twins held the patched matrices, yet the right picture was the
  left picture (disparity 0 even with a 20x eye distance; zero-filled twins gave a black picture, so the twins
  WERE read).
- Cause: DLSS runs through driver calls that do not go through the hooked ID3D12GraphicsCommandList methods.
  The shadow list rendered the right eye at render size, but the upscale was missing, so post-processing and UI
  ran again on the left eye's DLSS output.
- Fix (dx12_probe.cpp): at NVSDK_NGX_D3D12_CreateFeature (DLSS super resolution) the mod creates a second feature
  with the same parameters. At EvaluateFeature the game's evaluate goes into the game's list with mirroring
  suspended, and the mod evaluates its second feature into the shadow list with the same parameter object. Result:
  the right eye is upscaled by its own DLSS instance with its own history = per-eye DLSS, no eye mixing.
- Test 212: disparity ground / player / far = -6 / -4 / -1 px at half size (right order), both eyes sharp.

### HUD layer (tests 213-215)
- ID3D12Device::CreateRenderTargetView is hooked (descriptor -> resource); the swapchain's buffers are known. In
  the list that draws into the back buffer, the first draw is the finished scene and everything after it is UI.
  Just before the second draw: the game's list gets a copy "back buffer -> left scene texture", the shadow list
  the same copy into the right scene texture, and from there the shadow list draws into the mod's UI texture
  (also on later re-binds of the back buffer in that list). The monitor keeps the game's own picture with UI.
  The UI texture is cleared in the mod's own list before each right-eye pass. Scene textures and UI texture are
  shared with the bridge's D3D11 device like the frame ring (simultaneous-access, implicit state promotion).
- TRAP (test 213: 0.1 fps in the world, then DEVICE_HUNG): the UI is drawn with the game's depth-stencil bound
  (masks). Binding the UI target without it made the GPU stall. The shadow bind passes the game's DSV on.
- Test 214: copies only / redirect only / both: 60 / 63 / 60 fps against 59 without (no measurable cost).
- Rule is per list, not per draw (the D3D11 mod decides per draw by blend state; D3D12 hides the blend state in
  the pipeline object). To do if menus need it: note the blend state per pipeline at creation.

### The right-eye pass must be finished before the game goes on (tests 215-218)
- Symptoms with the GPU 1-3 frames behind (large render sizes, GPU at 97-99 %): monitor picture white or nearly
  black while the eye copies were fine (215, 217), game crash 15 s after a size change (216), DEVICE_REMOVED
  0x887a0005 (217). "Shadow lists on the GPU 27-41" in the mirror line = 2-3 frames queued.
- Cause: the game regards a frame as done when ITS lists are done, then reuses or frees what they used (ring
  memory, descriptors, temporary targets). The right-eye pass runs after them with the same things.
- Fix (dx12_bridge.cpp D12StereoRight): after submitting the pass the render thread waits on the fence until the
  GPU has finished it (D12Test = 7 switches the wait off). Test 218: five size changes (1.0, Game, 0.7, 1.2,
  Game), game menu, no wrong picture, no device error.
- Cost: the wait is 8-14 ms per frame on the render thread; 62 -> 43 fps at 960x540 -> 1920x1080, 51 -> 37 at
  Auto 1.0. To do: wait at the next frame's first ExecuteCommandLists instead (the game records meanwhile).
- Also done on the way: twins are checked against the game's CURRENT buffer at that address (base, size, CPU
  pointer; a re-created buffer gets a new twin); the back-buffer list is dropped before ResizeBuffers and read
  again after it; NGX CreateFeature runs with mirroring suspended.
- Seen once (218): access violation in nvEncMFTH264x.dll (the test recorder) right after the resize to
  2774x2304 per eye = 5548 wide side-by-side, beyond what H.264 takes; the game exited a minute later. The
  recorder must refuse sizes above 4096 wide. Not part of the stereo path.

### Numbers (test PC, RTX 3080 Ti, DLSS Performance, null headset with simulated head motion)
- 960x540 -> 1920x1080: 88 fps with the mirror recording only, 62 fps with the right-eye pass, 43 fps with the
  wait for the GPU (the shipped state).
- Auto 1.0 (1156x960 -> 2312x1920 per eye): 51 fps without the wait, 37 with it.
- The right-eye pass costs ~9.5 ms of CPU per frame on the render thread, nearly all of it Patch() over
  1.7 MB of constants. That is the next thing to make faster (on worker threads, or while the left eye is
  still being recorded).

### Open
- Fog / volumetric light differs slightly between the eyes (temporal effects other than DLSS still share one
  history; the D3D11 history swap is not ported).
- Twin buffers and old HUD texture sets are never freed (resize / long sessions).
- Region rule "lowest to highest bind + 8192 bytes" per buffer may miss larger blocks.

## DX12 stage 4b: user's first headset test of 0.10.12 and the fixes in 0.10.13 (test 219, 2026-11-30)
User (RTX 5090, Pimax, 4120x3424 to 4946x4110 per eye, DLSS): native stereo "looks great" but 15 fps at 40 % GPU
and 17 % CPU; AFR "fantastic" at 90 fps but no HUD layer; title screen text not visible.
- 15 fps in native: his log shows "constants 48-58 ms" per right-eye pass for 2.2-2.6 MB (test PC: 9.4 ms for
  1.7 MB). The game's constant buffers are upload memory (write-combined); reading it with ordinary loads is
  very slow and CPU dependent. Fix (dx12_bridge.cpp PatchRegions): each region is copied out once with
  streaming loads (_mm_stream_load_si128), patched in ordinary memory (PatchRows, in place) and written to its
  twin; regions are spread over up to 8 threads (D12PatchThreads, default half the logical CPUs). Test PC:
  9.4 -> 1.05 ms on the render thread (0.8 ms copy + 4.8 ms patch summed over 6 threads).
  PatchRows is thread-safe only while g_oddOn is off (then one thread is used).
- What is left per frame in native is the wait for the GPU after the right eye (test PC 13-18 ms = the GPU is
  the limit there; his log: 6-10 ms).
- HUD layer in AFR: there is no shadow pass, so the UI is redirected in the game's OWN list (the hook calls the
  original OMSetRenderTargets with the UI texture; first redirect injected before the second draw into the
  back buffer). The back buffer then holds the picture without UI = the eye picture. At Present the mod's
  copy list copies the UI texture to a shared snapshot texture and clears it. Only while alternate-eye frames
  were handed to the headset in the last 0.5 s. Consequence: the monitor shows no UI in AFR mode.
  Test 219: 92 fps, UI layer in every frame, game menu on the panel, switch AFR -> native -> AFR live, no errors.
- Title screen: not looked at separately; in AFR the title's UI should now be on the panel (unverified).

## DX12 stage 4c: 0.10.14 (tests 220-221, 2026-11-30) - title flat, scale unlocked, wait moved, shadow maps once
User's second headset log (0.10.13, 5090): native 44 fps at scale 1.2 and 33 fps at 1.5 (6180x5136 per eye, DLSS
input 3090x2568); per frame "constants 1.2-1.6 ms, wait for the GPU 19-27 ms". The CPU side is gone; what is
left is the GPU drawing the scene a second time. AFR 90 fps.
- Title / login screens on the flat screen: the camera sits at the world's origin there. HeadApplyTransform
  now leaves such frames alone (TitleFlat = 1): no head pose, the game's own field of view, no head record,
  so the headset shows the flat screen. The render-size logic keeps its size meanwhile. Test 220: 0
  head-tracked frames at the title, head tracking from the first world frame.
- Resolution scale: slider and config now go to 3.0. The real ceiling is the side-by-side texture handed to the
  headset: 16384 wide = 8192 per eye; the wanted size is clamped to that and the panel's "really rendered" line
  says so. It also shows "WxH, upscaled to WxH" with DLSS. (User's PC: 8192 / 4120 = scale 1.99, DLSS
  Performance input 4096 wide.) No stored "last width" needed: the game's own limit is already detected by
  comparing what it was told with what it renders.
- Wait for the GPU moved from Present to the game's next ExecuteCommandLists / ResizeBuffers (D12Wait = 2,
  1 = in Present as before, 0 = never). The game records its next frame meanwhile. Test PC (GPU at 98 %):
  52.6 vs 51.4 fps and 41.6 vs 41.0 at Auto 1.0 - nearly nothing there; five size changes and the game menu
  without an error.
- Shadow maps only once (D12SkipShadows = 1): in the shadow lists, clears and draws into depth-only targets
  that are neither the scene's size nor the output size are left out (CreateDepthStencilView hooked for the
  sizes). About 5400 draws and 100 clears per frame. Shadows in the right eye unchanged in the dumps; both
  eyes now sample the very same shadow maps. Gain on the test PC only 2 % (49.5 vs 48.4 fps).
- Conclusion: native costs about twice the GPU time of an AFR frame (test PC 50 vs 91 fps), and that is now
  where the time goes. More speed has to come from drawing fewer pixels: foveated rendering / foveated DLSS
  (user's request, next), or from finding more view-independent work to leave out of the second pass.
- User reports small "shadow in one eye" differences in native (before 0.10.14). Not looked at yet; the
  shared shadow maps may or may not be the cause.

## DX12 stage 4d: 0.10.15 (tests 222-225, 2026-11-30) - menu copy in the left eye; right-eye flash not solved
User's headset test of 0.10.14 (native, scale 1.4, 42.6 fps, wait for the GPU 18.8 ms): (1) right eye flashes
every few seconds, (2) in game menus a copy of the menu fixed in the left eye far to the right and the
portrait flickering, (3) some shadows differ between the eyes, (4) picture softer than "6500x5500" suggests.
- (2) Cause: with a menu open the UI comes in more than one command list. Every list's first draw into the
  back buffer was taken for "the finished scene": the second list's first draw (the portrait) stayed in the
  eye pictures, and the left scene copy was made again with the first list's UI already in the back buffer.
  Fix: the list that takes the back buffer out of PRESENT (ResourceBarrier hook) is the scene list; any other
  list drawing into the back buffer is UI from its first draw and makes no scene copy (only while such an
  "opener" was seen in the last 0.5 s). Same in AFR. Test 222: eyes clean in the game menu in both modes,
  "179 lists with UI only" per 5 s.
- (1) The user's recording shows it: single frames in which the right eye's ground is replaced by a
  water-like reflecting surface (the terrain is not drawn or drawn with wrong data), and single frames with
  displaced tree shadows. tools: /tmp/rec/scan3.py compares the ground colour of both eyes per video frame.
  Reproduced on the test PC in test 222: 5-8 events per 30 s, the same with D12Wait 1 or 2 and with
  D12SkipShadows 0 or 1 - so neither of the 0.10.14 changes. NOT reproduced in tests 223, 224, 225 (0 events
  in four 30 s recordings, with 1 thread and with 6): it comes and goes with the session. The thread count
  (D12PatchThreads, now changeable live) made no difference in 224. Cause unknown. Suspects, untested:
  the game's worker threads recording a later frame overwrite dynamic data (not constants: those are in the
  twins) that the right-eye pass still reads; one-time transitions / uploads in a list being run twice.
  Tried and taken out again: copying whole constant pages instead of "lowest to highest bind + 8 KB" (no
  evidence it helps; the one run with it had 75 s at 1 fps after entering the world, cause unknown, the game
  held 11 GB that run).
- (4) Not a mod limit: at scale 1.6 the game is told 6592x5478 per eye and DLSS Performance renders 3296x2739
  and upscales. DLSS replaces the game's TAA; the softness is the upscale. Sharper = DLSS Quality / DLAA in
  the game's settings at a lower scale.
- Recorder note: 30 s captures at 2312x1920 per eye cost fps on the test PC (41 -> 32).

## DX12 stage 5: 0.10.18 (tests 226-235, 2026-12-01) - foveated DLSS, foveated rendering, right-eye flash found
### Foveated DLSS (sharedtools\foveated_dlss, host mode)
- The module (dx12_fovdlss.cpp, from the Veilguard mod) is used without its own NGX hooks: the mod's hooks call
  fovdlss::HostCreated for both DLSS features (the game's = left eye, the mod's = right eye) and
  fovdlss::HostEvaluate in place of the original evaluate, once on the game's list and once on the shadow list.
  Each feature gets its own centre feature, output texture and periphery history, so the eyes stay separate.
  Off = straight pass-through. In AFR the single feature serves both eyes as before.
- d3d12.lib is not linked: D3D12SerializeRootSignature is taken from the loaded d3d12.dll.
- Panel (View page, DX12 only): "Foveated DLSS", "sharp centre" 0.30-1.00 (default 0.60), "show its border".
  Config: FoveatedDlss, FoveatedDlssSize, FoveatedDlssBorder.
- Test 228 (3080 Ti, native, Auto 1.3 = 1502x1248 -> 3004x2496 per eye): 33.7 fps -> 39.8 (centre 0.6, +18 %)
  -> 41.7 (centre 0.45, +24 %); wait for the GPU 19.3 -> 14.5 -> 13.4 ms. AFR 72.8 -> 89 fps with both features.
  Picture: centre as before, outside it visibly softer (the game's half-size picture, upscaled with a TAA).
### Foveated rendering = D3D12 variable rate shading (dx12_vrs.cpp)
- Tier 2 shading-rate image (R8_UINT, 16 px tiles, state SHADING_RATE_SOURCE), built at Present for the scene's
  render size. While a list is recorded every bind of a colour target of render size switches it on
  (RSSetShadingRate 1x1 with combiners passthrough / override + RSSetShadingRateImage), any other bind off; the
  calls go through the hooked methods so the shadow lists get them. Levels: Mild = 2x2 only in the outer part,
  Medium = 2x2 outside the centre, Strong = Medium + 4x4 at the very edge (4x4 early showed as blocks in
  foliage, test 226). Centre radius FoveatedRenderingCentre (0.5).
- RESULT: no gain in this game. Test 228: 33.2 fps (Medium) and 33.1 (Strong) against 33.7 without. The image is
  applied (blocks visible at Strong), the GPU time is simply not in pixel shading at render size. The rows stay
  in the panel; they may behave differently on other GPUs / settings, but do not expect anything.
### Right-eye flash: cause found and fixed
- Proven by A/B in a session that shows it (test 231): with the right eye getting the game's own constants
  (D12Test = 2) 0 events in two recordings, with the patched constants 2 and 3 events. So: the constants, not
  running the frame twice. (Constants copied at submit instead of at Present - D12Snapshot, default on now -
  did not change it, test 229; kept because it reads memory that cannot have been reused yet.)
- Per-frame signature (d12sig.now -> d12sig.csv: how many rows each patch rule changed): about 1 frame in 330
  had 1 camera-position row instead of ~490 and 0 inverse-view matrices instead of ~135. Their times match the
  flashes in the recording (test 233).
- Log of those frames (test 234): the block taken as "the per-view block" had the right view-projection but
  (0.4, 0.15, 700) where the camera position belongs. Other blocks of render size share the view-projection;
  the real per-view block was not among the blocks recognised at bind time in those frames. With no camera
  position the eye shift was applied to no position at all for that frame.
- Fix (dx12_bridge.cpp D12StereoRight): a candidate block must carry the frame's camera position (the majority
  view of the frame, which was right in every odd frame); if no render-size candidate does, the frame's
  constants (the submit-time copies) are scanned for the block: size marker at row 20 = render size and camera
  position at row 18. Test 235, same session: new rule 0 odd frames in 130 s (the scan finds the block in
  nearly every frame: ~180 of 200 per 5 s), old rule (D12Test = 8) 25 odd frames in 105 s.
- D12Test = 8 switches back to the old selection for comparison.
### Survey: what the game copies into textures every frame (D12CopyLog = N frames)
- No texture-to-texture copies at all: no copy-based "previous frame" textures; temporal effects ping-pong.
- Every frame from mapped upload buffers (three rotating): one 768x2048 RGBA32F, two 256x73 RGBA32F, one
  8x104 RGBA8 upload. These are data textures the right eye shares unpatched. Their content is not looked at
  yet (d12texdump.now writes the next 8 uploads to texdump_*.bin; the one test for it did not get into the world).
### Test notes
- Test PC has 16 GB RAM; the game alone takes 8-12 GB. Twice the world ran at ~1 fps for minutes after entering
  (paging). Tests now wait for 30 fps before measuring (WaitFps). One test never left the title (232).
- Glitch detector for recordings: per video frame, difference of the mean ground colour between the two eye
  halves; and the signature CSV (frames with posCam < 50) is the direct measure.
### Plan: shadows that differ between the eyes (not done)
1. Re-test first: the displaced-shadow frames in the user's recording were the same odd frames as the flash.
2. If steady differences remain: dump the data textures (d12texdump.now) and look for the camera position /
   view rows in them; if present, upload a patched copy in the shadow lists (the CopyTextureRegion hook can
   point at a twin of the upload buffer, same mechanism as the constant twins).
3. Per-eye history for the non-DLSS temporal effects (shadow / AO / fog accumulation): they ping-pong, so the
   D3D11 content-swap trick does not apply directly; needs the descriptor -> resource map (hooks on
   CreateShaderResourceView / UnorderedAccessView) to find targets written in one frame and read in the next.

## DX12 stage 6: 0.10.19 (tests 237-244, 2026-12-01) - jitter, the real flash, per-eye history, DLSS preset
User's headset test of 0.10.18: foveated DLSS +15 %; right-eye flash NOT gone; new: heavy jitter while moving the head.
### Jitter while the head moves = every frame labelled with the NEXT frame's pose (fixed, user confirmed)
- Measured in the user's recording (tools: motion.py = phase correlation of each eye between video frames,
  lag2.py = correlate picture motion with the yaw step of the pose in the CSV): picture motion of frame i matches
  the pose step of frame i-1 with correlation 0.9999 (0.95 at lag 0). In the 0.10.14 recording: lag 0.
- Cause: wwm_head.cpp FindRec scored orientation as 1 - cos (blind below ~3e-4 rad), took the NEWEST record on a
  tie and never went back behind the last record taken. Since 0.10.17 (GPU wait moved to the game's next submit)
  the game has frame N+1's camera set up before frame N is presented on the user's PC ("record lag 1.00" now);
  with a still head the newer record won once, after that every frame got the pose of the frame after it.
- Fix: compare the view direction vectors themselves (the game copies the mod's view matrix unchanged: error
  ~1e-7, score 0.005-0.02; the neighbouring frame scores 1e5-1e6 on a real headset); among equal scores the
  oldest record newer than the last one taken. Log: "pose match: error .., next best record ..".
- The test PC did NOT reproduce the fault (old code also lag 0 there). D12Test = 9 = old matching.
- jitter.txt point 2. Lesson: the recording CSV + video is enough to measure this; do it after every change to
  frame timing.
- Test-PC trap found on the way: SteamVR's null driver had stopped advancing its display time (+1 ns per frame,
  2500 "headset frames" per second). The fake head (DebugFakeHead*) used that time and stood still in every
  DX12 test so far. It now runs on the wall clock.
### Right-eye flash, the real cause (fixed, user confirmed): last frame's view block
- New detector for recordings (disp.py): phase correlation left eye against right eye per frame = overall
  disparity; a flash frame has the disparity collapse towards 0. It showed the flash on the test PC as well
  (2-7 events per 30 s) - the "0 odd frames" check of 0.10.18 only counted one kind of bad frame.
- The user's clue: it never flashes while the game camera moves. The game binds LAST frame's per-view block too
  (same layout, same size marker; for motion vectors). With the camera standing it has the same camera position
  as this frame's block and passed the 0.10.18 test; when it came first the right eye was set up from last
  frame's view, this frame's rows did not match (a head is never still) and were not shifted.
- Fix (dx12_bridge.cpp D12StereoRight, dirIs): a block must also carry exactly the frame's view (w row and x row
  of the frame's majority view-projection, 2e-6). Fallback to the old rule is counted in the log ("frames set up
  without an exact view block": 0 in all runs). D12Test = 11 = without this test.
- Two real faults found before that and fixed, neither was the flash:
  1. dx12_view.cpp: the submit-time copy of a constant page was not refreshed when a later submit of the same
     frame bound more of the same page and the span no longer grew (it stops growing in the last 8 KB). Now every
     page touched by the lists of a submit is copied again (25-60 pages per frame, ~+1 ms at submit on the user's
     PC: "copies at submit 7 ms / 6 MB"). Pages up to 256 KB are taken to their end (a bind names only the start
     of its block). D12Test = 10 = old rule.
  2. What a list bound was collected per recording THREAD and handed over at Close on that thread: a list
     recorded in two parts, or closed on another thread, lost binds. Now kept with the list (by address).
- After all three: test 242, 30 s with fake head motion: 0 events.
### Shadows that differ between the eyes: per-eye temporal history (new, dx12_hist.cpp; not yet judged on a headset)
- Constants were checked first (test 239: d12const.now writes a frame's constants; four dumps: left, the game
  itself rendering the right eye (DebugGameEye = 1), camera moved 0.6 m, left again; tools cdump.py / align.py).
  Everything the game changes for the other eye is something the mod already patches (camera position, VP rows,
  object matrices). Shadow cascade data (six planes per cascade, light matrices) is in world space: nothing to
  patch. So not a constants problem.
- What is left: the game's frame-to-frame pictures. They ping-pong (frame N reads A, writes B; N+1 the other way).
  The right eye is the same frame again: reads A, writes B over the left eye's B. So both eyes continued from
  the RIGHT eye's last result; near characters (large parallax) the accumulated shadow of one eye is the other
  eye's, displaced.
- Found from the resource barriers alone: a texture that enters a writable state only every other frame. In the
  world: three pairs at render size - format 41 (R32F), 49 (RG8), 28 (RGBA8) - plus a 160x90x80 RGBA16F volume
  pair (fog) and 256x15 RGBA16F; at the title also 1920x1080 RGBA16F (the game's own TAA when DLSS is off) and
  1024x1024 R16F. Back buffers (PRESENT state), textures with per-subresource barriers, mip chains and square
  depth maps are left alone.
- Per texture two copies L and R; in D12StereoRight: before the right eye's lists: written this frame -> save as
  L, not written -> load R; after them: written -> save as R, load L back. ~100 MB, ~350 copies per second,
  no measurable fps change on the test PC (32.7 -> 32.5).
- Config PerEyeHistory = true/false (panel, View page: "Own shadow / lighting history per eye"); D12History = 0 /
  1 (report only) / 2.
- The test PC's pictures are too small and the wind moves every shadow: the effect itself could not be judged
  there. To be confirmed on the headset.
### Smaller things
- DLSS model preset (panel, View page; config DlssPreset = Game / E / F / J / K / L / M): set on the game's
  NGX parameters for every quality mode before the feature is created (the game asks for K = 0x8000000B under
  Quality; the top bits are kept). Applies when the game creates DLSS (quality change in its menu, restart,
  resolution change); with foveated DLSS on, the centre feature is the mod's own and follows at once.
  Checked: log "DLSS preset forced to M (13)", feature created with 13. Picture difference not checked here.
- F11 / "Write pictures" / the capture's pictures did nothing in DX12 (only the D3D11 path read the key). Now
  dumpNN_eye_left/right.bmp, dumpNN_hud_color/alpha.bmp, half size, mod folder (test 239).
- World scale slider had no effect in WWM (the SO6 variable was not connected): now scales head movement and
  the eye separation together (user confirmed).
### Open
- Recorder: the game died once in nvEncMFTH264x.dll when the render scale was changed live while the recorder
  was running (test 243; same change passed in 236). Not touched.
- AFR ghosting around characters: same family as dlss_ghosting_fix.txt (own DLSS feature per eye + motion
  vectors rebuilt against the same eye's previous frame). Parked: the user prefers native if its shadows hold.
- Test 240 ran at 0.1 fps after entering the world with a washed-out picture; 241-243 with the same code path
  did not. Probably the known paging stall of the 16 GB test PC, not proven.

## DX12 stage 7: 0.10.20 (tests 246-249, 2026-12-01) - the shadow beside characters in the right eye: camera-relative light matrices
User on 0.10.19: shadow difference unchanged - and rightly asked why it was "not reproducible": the camera had never
been turned to his view. Lesson: reproduce the user's VIEW before theorising. The per-eye history of stage 6 was a
guess that could not be checked on the pictures then, and it was wrong for this symptom.
### Reproduced (test 246)
- Camera turned with relative mouse moves ([WWMWin]::mouse_event(1, dx, 0..), 10 x 30 px per step = about 30 degrees;
  4 steps from the load position give the user's view: character facing left, house behind, girl to the right).
- Full-size picture dumps: DumpDiv = 1 (default 2 = half size).
- Right eye only: dark band on the back of the white shirt, a shadow on the ground beside his feet; the girl's foot
  shadow sits on the other side of her feet.
### Narrowed down in one run (test 247, same view, one switch at a time)
| variant | extra shadow in the right eye |
|---|---|
| base (0.10.19) | yes |
| D12SkipShadows = 0 (shadow maps drawn for the right eye too) | yes |
| PerEyeHistory = false | yes |
| D12Test = 2 (right eye with the left eye's constants) | no |
| DebugGameEye = 1 (the game itself renders the right eye's view) | no (ground truth) |
| AFR | no |
So: something in the PATCHED constants; not the shadow maps, not the history.
### Cause and fix (wwm_stereo.cpp PatchRows, first rule; test 248)
- The game has light (shadow) matrices that take positions RELATIVE TO THE CAMERA: 3 rows, mutually orthogonal, small
  scale (orthographic: 1/extent, e.g. 0.0375 / 0.0437 / 0.0008), small translation, followed by (0, 0, 0, 1). About
  460 per frame (in per-view buffers directly before the VP rows, and in per-draw blocks of characters).
- In this mod the eye lives in the camera position constant; camera-relative positions of the right eye are smaller
  by D (the eye shift). Those matrices were not touched, so every lookup landed D = one eye separation (7 cm)
  beside the right place: invisible for tree shadows on the ground, obvious for a character's own shadow.
- Fix: translation += n . D for each row. Not for world-space light matrices (translation = -n.camera + 0..1: the
  cascades in world space, the 1 km one) - told apart by |n.cam + w| <= 4.
- Result, same view: right eye = left eye = game's own right-eye render (shirt white, no shadow beside the feet,
  girl's shadow on the correct side). With the sign reversed (D12Test = 13) the error doubles; D12Test = 12 = rule off.
- Log: "camera-relative light matrices moved N" (about 85000 per 5 s).
### Per-eye history
Now OFF by default (D12History = 1: report only; panel switch still there, marked experimental). It made no visible
difference in any comparison.

## DX12 stage 9: Fast AER, 0.10.35 (tests 270-274, 2026-12-05)
Stereo reconstruction on alternate-eye rendering as a third render mode ("Fast AER"): see docs/FAST_AER.md for the
method, the depth capture, the measurements and what went wrong on the way. Also in 0.10.24 - 0.10.34 (no stage note
of their own): wardrobe flat-screen release rule, aim HUD distance (LT + RT), head aim (stick / mouse), login notice in
the headset, HAGS detection and banner (docs/HAGS.md), flat-toggle combo choice, Advanced page folded into Debug.

## 0.10.52 (2026-12-12): PR #3 (junglejuz) merged with every behaviour change opt-in
PR #3 (commit 9fe4d10, on 0.10.51) brings the redesigned settings panel, the big 3D screen (`Window3D`, default off),
the loading-screen flow (`LoadingAsScreen`, `LoadingKeepWindow`, `LoadingStartFlat`, `LoadingBand`, `LoadingExit*`),
the title / menus drawn into the eyes, new-frames-only headset submission and a Windows build script
(scripts/build_mod_vs.sh) plus an offline panel preview (tools/panel_preview). Tested by its author on a Quest 3 through
Virtual Desktop only. The user's rule for merging: the panel redesign and the loading-screen flow may change behaviour
by default; everything else must be switchable and default to the 0.10.51 behaviour.
Changed on top of the PR (all switches on the panel's Tests page, config.txt and live.txt):
| key | default | what |
|---|---|---|
| `XrNewFramesOnly` | 0 (PR: 1) | 1 = the XR thread waits (max 100 ms) for a new game picture before each headset frame (VD overlay shows the real rate) |
| `ScreenInEyes` | 0 (PR: 1) | 1 = title / menu / flat screen drawn into each eye instead of the quad layer |
| `WindowFillScreen` | 0 (new) | 1 = a reshaped game window fills the monitor's work-area height and is moved onto it (PR "WINBIG"); always on while `Window3D` is on |
| `FlatWindowRestore` | 0 (new) | 1 = Flat mode puts the window back to 16:9 and the game's own size (PR "FLAT169") |
| `AfrEyesWithoutReplay` | 1 (new; 0 in 0.10.52) | 1 = AFR / Stereo Rebuild pose the camera per eye without `StereoReplay = 1` (PR's `HeadEyesActive`) |
- Game field-of-view filter (PR "GAMEFOVLATCH": an input counts as the game's own only if it matches none of the last 64
  values the mod set): no switch; it runs only while `Window3D` is on. Without the 3D screen `hk_BuildProj` is
  0.10.51's code.
- The quad layer (`ScreenInEyes` 0) now honours the loading band (rows v0..v1), so the loading screens keep their 16:9
  middle without the screen-in-eyes path; with no band (title, menus) it is the 0.10.51 quad.
- Found while merging: in 0.10.51, AFR and Stereo Rebuild only get an eye label when config.txt has the old DX11 key
  `StereoReplay = 1`; a fresh config does not, and those modes then fall back to the flat screen. The PR fixes that;
  here it is `AfrEyesWithoutReplay`. 0.10.53: default ON - the user: nothing may default to the flat screen in a VR mod.
- Not done: the PR's code refers to docs/RECON.md and test runs ("hags9c", "hags16" ...) that are not in this repository.

## 0.10.54 (2026-12-12): GPU safety - the 0x139 bluescreen rule (sharedtools\gpu_bluescreens.txt)
The user's RTX 5090 bugchecked 0x139 after sizing the game window up and down until the VRAM was full (0.10.53, no dump
collected yet; crash #6 in sharedtools\nvidia_0x139_report\REPORT.md). Same pattern as FF16VR / CDVR / FSPVR: D3D12
objects released while queued work used them, plus VRAM pressure. Audit of every D3D12 object the mod creates:
| what | before | 0.10.54 |
|---|---|---|
| bridge ring (6 shared back-buffer copies) | released at once on every back-buffer resize, copies still queued | D3D12 side via the guard (5 s + 30 presents) |
| bridge HUD sets (4 back-buffer-sized shared textures + RTV heap each) | **never released: leaked on every resize** | retired 5 s + 30 presents after replacement, references dropped, then the guard |
| mirror twins (copies of the game's upload buffers for the right eye) | **never released when the game re-creates its buffers: leak** | via the guard |
| Fast AER depth sets | released 3 s after replacement (no frame count) | D3D12 side via the guard |
| scene depth reference (the game's own depth buffer, AddRef'd) | released at once on a change | via the guard (may be the last reference) |
| per-eye history copies | released at once after 30 frames unused | via the guard |
| VRS rate images / uploads | kept forever (tiny) | via the guard |
| Foveated DLSS textures + NGX features | own deferred queue (5 s + 30 evaluates) | unchanged |
The guard (vrkit\vrkit_gpu_guard, shared module, src/mod/gpu_safety.cpp) is installed on the game's device in
D12OnSwapChain: every committed / placed / reserved resource, heap and shader-visible descriptor heap created from this DLL
keeps one extra reference and is freed only 5 s AND 30 presents after the mod dropped it. The explicit GpuRetire calls at the
release sites are the second layer (they also cover a device the guard is not on: a log line "GPU guard: ... creates on
device ... covered by the deferred releases only" says when that happens).
Orderly exit (config `SafeExit`, default 1): hooks on ntdll!RtlExitUserProcess (ExitProcess) and TerminateProcess(self):
Present / ExecuteCommandLists pass straight through, the XR thread ends its session (max 1 s), WaitIdle on every queue the
game submitted to, 300 ms, WaitIdle again, one log line, then the process goes. (FSPVR crash #5 was at quit.)
D3D11 objects (bridge device, XR shared sets) are left to the D3D11 runtime, which defers destruction itself.
Not tested on the test PC yet; a pass there proves the guard and the exit run, not that the bluescreen is gone (it never
reproduced on a test PC). The user's VR PC with the same resize stress is the real test.

## 0.10.55 (2026-12-12): portrait scenes are not loading screens
User (0.10.53, log of 06:36-06:55): "develop your character" (and other portrait-camera menus) cut off top and bottom in
native stereo, completely black in AER / Stereo Rebuild / Fast AER; the main menu fine. Log: on every opening, the PR #3
loading detector fired first ("UI covers 100 % of the picture -> flat 16:9 screen (window shape held)") and 0.2 s later the
portrait rule ("another camera draws the scene (character creator / wardrobe): flat screen"). The detector's state then
stayed LOADING until the menu closed: the window held 16:9, the flat picture forced and cropped to its 16:9 band
(LoadingBand); in the alternate-eye modes the forced flat picture is the frame without its UI (the UI is on the HUD texture
there) and the game draws no scene behind that menu -> black. Fix (xr_runtime.cpp PortraitSceneNow): while
D12SceneOtherCamera() (CameraLockedFlat) is true the loading state is cancelled, the detector does not run, the frame is not
forced and not cropped - the 0.10.51 behaviour for these scenes. Loading screens keep the PR's flow. No switch: it restores
the old behaviour. Not yet tried in the headset.

## 0.10.56 (2026-12-12): loading screens only detected when 3D starts (LoadingDetectInPlay, default 0)
User: "the loading detector should only fire once, when loading the game". The same log as 0.10.55: besides the game-start
load (06:37:10-21, entered by LoadingStartFlat when 3D started, not by the UI-cover detector) the detector started a
"loading screen" 8 times during play (06:37:23, 06:38:28, 06:40:39, 06:40:57, 06:43:17, 06:50:20 + the 'develop your
character' ones). None was a load: the player's position stayed the same before and after, and the world kept being drawn
(scene check: 460-620 matrices of the tracked camera). They were game menus. The world is drawn during the real load too
(212-475 matrices), so "world drawn" does not separate them. Each false start also re-made the 5150x4280 shared frame
textures (generations 6, 8, 10 ... in the log) - needless VRAM churn. Now the UI-cover reading only ENDS a loading
screen; it starts one during play only with LoadingDetectInPlay = 1 (Tests page; the PR #3 behaviour). The game-start load
keeps the PR's flow (LoadingStartFlat + LoadingKeepWindow). A load later in play (fast travel) shows as in 0.10.51 unless
the switch is on. Not yet tried in the headset.

## 0.10.57 (2026-12-12): the loading flow runs for the first load only
User: "fine if the loading was clean on initial load, then never turned on that feature again once the game started" (and:
rather odd-looking loading than any risk during play). After the first load is over (LoadingStartFlat saw gameplay, or no UI
readings for 3 s, and the window has the eye shape) g_loadDone is set and, for the rest of the session: LoadingFlatNow
returns at once (no UI-cover measurement), LoadingHoldsWindow never holds the window, and no flat picture is cropped to its
16:9 band. Log line: "loading screen: first load over - the loading flow is off for the rest of this session". Later loads
(fast travel) look as in 0.10.51. LoadingDetectInPlay = 1 keeps the whole flow on all session (PR #3 behaviour).

## 0.10.58 (2026-12-12): constant-copy test switches (25 fps with an idle GPU)
User (0.10.57 log 07:06-07:12): 25 fps with GPU ~50 % and CPU ~25 %. The log: "frame time on the render thread 42 ms =
31 game + 3.5 mod's Present + 7.5 system Present", and in "game" 26.7 ms per frame of "copies at submit" (D12Snapshot):
~20 MB per frame copied out of the game's upload memory (write-combined, ~0.8 GB/s even with streaming loads on the
user's CPU) on the render thread before each ExecuteCommandLists - while the lists bind only ~7.6 MB per frame. FPS
followed the copy time: ~26 ms -> 23-24 fps, ~18 ms -> 30, ~14 ms -> 34; the amount depends on the scene (95-205 buffers
copied again per frame). Three live switches (Tests page, config / live.txt), all default to the old behaviour:
- `D12Snapshot` is now read at every submit (was only at swap-chain creation): 0 = the right eye copies out at Present on
  the patch threads, as before 0.10.19 (risk: the game may already be reusing that memory -> right-eye flashes).
- `D12SnapIncremental` 1: a buffer bound again by a later submit of the frame is copied again only from the lowest newly
  bound offset (BufUse.nlo) to the end, not from its lowest bound offset. Rule: the game fills its constant pages front to
  back, so what was before the new binds was already written when the earlier copy was taken. Host test (20000 random
  frames): equal to a full copy for every bound byte.
- `D12SnapThreads` N >= 2: the copies are cut into 256 KB pieces and done by the render thread + N-1 helper threads
  (created once, kept; the render thread waits for them, so the copy still finishes before the lists are submitted).
New log line every 5 s: "d12 snapshot: D12Snapshot 1, D12SnapIncremental 1, D12SnapThreads 4 | copies at submit X ms /
Y KB per frame, Z KB per frame not copied again". Not yet tried on the user's PC.
