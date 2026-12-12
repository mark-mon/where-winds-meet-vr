#include <atomic>
#include <algorithm>
#include <intrin.h>
#include <cmath>
#include <windows.h>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <unordered_map>
#include <vector>
#include <string>
#include "wwm_camera.h"
#include "MinHook.h"
#include "hook_util.h"
#include "config.h"
#include "log.h"
#include "config.h"

#include "safe_mem.h"
#include "render_res.h"
namespace so6vr {
int g_matchAspect = 1;   // config MatchWindowAspect
extern int g_win3d;   // wwm_head.cpp: big 3D screen (0.10.52: the field-of-view filter only runs with it)
HWND g_gameWnd = nullptr; // the window of the game's swapchain (d3d_hooks.cpp)
bool HeadPeekPositions(const float* in, float g[3], float h[3]);
extern int g_posDiag;
extern float g_lastGameM[12], g_lastHeadM[12];
int g_cameraLog = 0;   // config CameraLog: 1 = log camera calls (first few + periodic summary)

bool HeadApplyTransform(const float* in, float* out);
bool HeadApplyProjection(float& l, float& r, float& d, float& u);
bool HeadTitleNow();

std::atomic<float> g_gameVFovDeg{0.0f};   // the game's own vertical field of view for the main camera, degrees
float GameVFovDeg() { return g_gameVFovDeg.load(std::memory_order_relaxed); }
// config CameraKeepSize (0.10.48, default 1): the culling camera gets the headset's frustum and the projection camera's
// near / far, but keeps its OWN picture size. Until 0.10.47 it also got the projection camera's size - the DLSS INPUT
// size. The game reads this camera back (every frame for its own projection call; on a zoom, a crouch, wind sense it
// took the size from it), and from then on the enemy level marks and health bars were gone for the session: drawn
// on the flat screen, never in VR. Found with the user in tests 0.10.43 - 0.10.47 (docs/ENEMY_MARKS.md). 0 = as before.
int g_camKeepSize = 1;
int g_mirrorProjCam = 0;    // config MirrorProjectionCamera: also give the projection camera object the head view (test)
int g_camPosField = 1;      // config CameraPositionField: write the head-tracked position into the camera object
float g_cullMargin = 1.0f;   // must stay 1: the engine builds the foliage batches' CURRENT screen matrix from this camera's projection (test 129)   // config CullFovMargin (0 = off)
namespace {
// (build of 2026-11-14: SetTransform rva 0xa845d0, BuildProjection 0xa85f50, vtable 0x5609878 - found at run time now, see CameraInstallLate)
const uint8_t kSigSetTransform[16] = {0x48,0x8b,0xc4,0x48,0x81,0xec,0xf8,0x00,0x00,0x00,0xc5,0xfc,0x10,0x02,0xc5,0xfc};
const uint8_t kSigBuildProj[16]    = {0x48,0x8b,0xc4,0x53,0x48,0x81,0xec,0xc0,0x00,0x00,0x00,0xc5,0xfa,0x10,0x84,0x24};

using PFN_SetTransform = void(__fastcall*)(void* cam, const float* m);
using PFN_BuildProj = void(__fastcall*)(void* cam, int w, int h, float l, float r, float d, float u, float n, float f);
PFN_SetTransform o_SetTransform = nullptr;
PFN_BuildProj o_BuildProj = nullptr;
uintptr_t g_base = 0;
uint64_t s_cullSets = 0;

struct CamStat { uint64_t sets = 0, projs = 0; int w = 0, h = 0; float ang[4] = {}; float nf[2] = {}; float m[12] = {}; uintptr_t vt = 0; };
std::mutex g_m;
std::unordered_map<uintptr_t, CamStat> g_cams;
uintptr_t g_main = 0;
int g_logged = 0;

// main cameras: the one with the most SetTransform calls / the most full-size BuildProjection calls
uintptr_t g_mainT = 0, g_mainP = 0;
// The game's lighting rebuilds positions from depth with "horizontal tangent = vertical tangent * width / height"
// (CameraInfo.w = vertical FOV, ScreenInfo = size): it assumes square pixels, so the picture must have the
// headset frustum's shape (tests 114-116). render_res.cpp sees to that, for the window and for the render size.
struct PProj { int w = 0, h = 0; float a[4] = {}; float n = 0, f = 0; bool ok = false; } g_pProj;   // what the projection camera last got
uint64_t g_cntT = 0, g_cntP = 0;
std::unordered_map<uintptr_t, uint64_t> g_nT, g_nP;
std::mutex g_selM;
int g_renderW = 0, g_renderH = 0;

void __fastcall hk_SetTransform(void* cam, const float* m) {
    uintptr_t c = (uintptr_t)cam;
    {
        std::lock_guard<std::mutex> lk(g_selM);
        // the main camera renders at the composite size (viewport +0xe8/+0xec); probes/reflections are smaller
        int vp[2] = {0, 0}; memcpy(vp, (const uint8_t*)cam + 0xe8, 8);
        if (vp[0] >= 480 && vp[1] >= 270 && vp[0] != vp[1] && (!g_renderW || (vp[0] == g_renderW && vp[1] == g_renderH) || (vp[0] >= 1280 && vp[1] >= 720))) {
            // The main camera stays the main camera for as long as the game keeps setting it. (Until 0.10.21 the camera
            // with the most calls since the start won: the character creator's portrait camera, set every frame
            // beside the world's, would have taken over after as many frames as the game had run before - and the
            // world's camera would have needed as long again to get head tracking back.)
            static uint64_t sinceMain = 0;
            uint64_t n = ++g_nT[c];
            if (c == g_mainT) { g_cntT = n; sinceMain = 0; }
            else if (!g_mainT ? n > 30 : (++sinceMain > 120 && n > 30)) { g_mainT = c; g_cntT = n; sinceMain = 0; g_nT.clear(); LOGI("camera: main transform camera %p (viewport %dx%d)", cam, vp[0], vp[1]); }
        }
    }
    if (g_cameraLog) {
        std::lock_guard<std::mutex> lk(g_m);
        CamStat& s = g_cams[c];
        s.sets++; memcpy(s.m, m, 48); s.vt = *(uintptr_t*)cam;
        if (g_logged < 12) { g_logged++;
            LOGI("cam SetTransform %p (vt rva %llx): [%.3f %.3f %.3f %.3f | %.3f %.3f %.3f %.3f | %.3f %.3f %.3f %.3f]", cam, (unsigned long long)(s.vt - g_base),
                 m[0], m[1], m[2], m[3], m[4], m[5], m[6], m[7], m[8], m[9], m[10], m[11]); }
    }
    if (c == g_mainT && g_posDiag) {   // diagnostic: the sequence of calls on the main camera (position, caller, thread)
        static uint64_t ncall = 0; ++ncall;
        if (ncall >= 4000 && ncall < 4040) {
            float px = -(m[0] * m[9] + m[1] * m[10] + m[2] * m[11]), py = -(m[3] * m[9] + m[4] * m[10] + m[5] * m[11]), pz = -(m[6] * m[9] + m[7] * m[10] + m[8] * m[11]);
            LOGI("posdiag: SetTransform call %llu thread %lu caller wwm.exe+%llx position (%.3f %.3f %.3f) t (%.3f %.3f %.3f) tick %llu", (unsigned long long)ncall, GetCurrentThreadId(),
                 (unsigned long long)((uintptr_t)_ReturnAddress() - g_base), px, py, pz, m[9], m[10], m[11], (unsigned long long)GetTickCount64());
        }
    }
    if (c == g_mainT && HeadTrackedMode()) {
        float out[12];
        // diagnostic (StereoPosDiag): which fields of the two camera objects still hold the game's position from the
        // last frame (state after everything the game did with them), and which the head-tracked one
        { static float lastG[3], lastH[3]; static bool have = false; static int nlog = 0; static uint64_t nf = 0;
          if (g_posDiag && have && (++nf % 120 == 100) && nlog < 12) {
              float dx = lastH[0] - lastG[0], dy = lastH[1] - lastG[1], dz = lastH[2] - lastG[2];
              if (dx * dx + dy * dy + dz * dz > 0.0025f) {
                  nlog++;
                  for (int which = 0; which < 2; ++which) {
                      uintptr_t obj = which ? g_mainP : g_mainT; if (!obj) continue;
                      float buf[0x900 / 4]; if (!SafeRead(buf, (void*)obj, sizeof(buf))) continue;
                      std::string sg, sh; char t[32];
                      for (size_t j = 0; j + 3 <= sizeof(buf) / 4; ++j) {
                          if (fabsf(buf[j] - lastG[0]) < 0.01f && fabsf(buf[j + 1] - lastG[1]) < 0.01f && fabsf(buf[j + 2] - lastG[2]) < 0.01f) { snprintf(t, sizeof(t), " +0x%zx", j * 4); sg += t; }
                          if (fabsf(buf[j] - lastH[0]) < 0.01f && fabsf(buf[j + 1] - lastH[1]) < 0.01f && fabsf(buf[j + 2] - lastH[2]) < 0.01f) { snprintf(t, sizeof(t), " +0x%zx", j * 4); sh += t; }
                          // column layout: x at j, y at j+4, z at j+8 (3x4 matrix, translation in the last column)
                          if (j + 9 <= sizeof(buf) / 4) {
                              if (fabsf(buf[j] - lastG[0]) < 0.01f && fabsf(buf[j + 4] - lastG[1]) < 0.01f && fabsf(buf[j + 8] - lastG[2]) < 0.01f) { snprintf(t, sizeof(t), " col+0x%zx", j * 4); sg += t; }
                              if (fabsf(buf[j] - lastH[0]) < 0.01f && fabsf(buf[j + 4] - lastH[1]) < 0.01f && fabsf(buf[j + 8] - lastH[2]) < 0.01f) { snprintf(t, sizeof(t), " col+0x%zx", j * 4); sh += t; }
                          }
                      }
                      if (sg.size() > 300) sg.resize(300); if (sh.size() > 300) sh.resize(300);
                      LOGI("posdiag: %s camera %p: GAME position (%.3f %.3f %.3f) head position (%.3f %.3f %.3f); game at [%s ], head at [%s ]", which ? "projection" : "transform", (void*)obj,
                           lastG[0], lastG[1], lastG[2], lastH[0], lastH[1], lastH[2], sg.c_str(), sh.c_str());
                  }
              }
          }
          float tmp[12];
          if (g_posDiag && HeadPeekPositions(m, lastG, lastH)) have = true; (void)tmp;
        }
        if (HeadApplyTransform(m, out)) {
            o_SetTransform(cam, out);
            memcpy(g_lastGameM, m, 48); memcpy(g_lastHeadM, out, 48);
            // The caller (wwm.exe+0xa8bdc0: SetViewAndPosition(cam, view, pos)) stores the camera's world POSITION
            // separately at cam+0x70 (3 floats) before it calls this function, and the renderer builds its camera
            // position constant AND every per-object World*ViewProj from that field, not from the view matrix.
            // Left alone, most of the scene (terrain, buildings, the player) ignored head translation and the eye
            // offset of the game's own pass: "the ground moves with the headset" (ground-truth test 095).
            if (g_camPosField) {
                float gp[3], hp[3];
                if (HeadPeekPositions(m, gp, hp)) memcpy((uint8_t*)cam + 0x70, hp, 12);
            }
            // The other camera object (the one that gets BuildProjection every frame): what view does IT hold?
            if (g_mainP && g_mainP != c) {
                static uint64_t n = 0; static int logs = 0;
                float pv[12], pp[3];
                if ((++n % 300 == 200) && logs < 8 && SafeRead(pv, (void*)(g_mainP + 0x10), 48) && SafeRead(pp, (void*)(g_mainP + 0x70), 12)) {
                    float dg = 0, dh = 0; for (int i = 0; i < 12; ++i) { dg = std::max(dg, fabsf(pv[i] - m[i])); dh = std::max(dh, fabsf(pv[i] - out[i])); }
                    logs++;
                    LOGI("camera: projection camera view vs transform camera: max diff to GAME matrix %.4f, to HEAD matrix %.4f; its position field (%.3f %.3f %.3f); view row0 (%.3f %.3f %.3f) t (%.2f %.2f %.2f)",
                         dg, dh, pp[0], pp[1], pp[2], pv[0], pv[1], pv[2], pv[9], pv[10], pv[11]);
                }
                if (g_mirrorProjCam) {
                    o_SetTransform((void*)g_mainP, out);
                    float gp[3], hp[3];
                    if (g_camPosField && HeadPeekPositions(m, gp, hp)) memcpy((uint8_t*)g_mainP + 0x70, hp, 12);
                }
            }
            // This camera keeps the GAME's frustum (BuildProjection goes to another camera object every frame) and
            // the game culls with it: areas outside the flat game view were missing at fixed places in the headset
            // view (tests 075, first headset test). Give it the headset frustum, a little wider (CullFovMargin).
            if (g_cullMargin > 0.0f && o_BuildProj) {
                float cur[4], nf[2]; int vp[2];
                memcpy(cur, (const uint8_t*)cam + 0x3e0, 16); memcpy(nf, (const uint8_t*)cam + 0x3f0, 8); memcpy(vp, (const uint8_t*)cam + 0xe8, 8);
                float l = cur[0], r = cur[1], d = cur[2], u = cur[3];
                if (HeadApplyProjection(l, r, d, u) && nf[0] > 0.0f && nf[1] > nf[0] && vp[0] > 0 && vp[1] > 0) {
                    // The volumetric fog / light shafts are built with THIS camera's projection and applied with the
                    // other one's: any difference shows as translucent slabs (shadows of near trunks, magnified and
                    // displaced) that slide when the head turns - the "shadows attached to the HMD" of every headset
                    // test (user's video, tests 099-103: slabs change with CullFovMargin 1.0 / 1.1 / 1.6).
                    // So at margin 1 this camera gets exactly what the projection camera got, near/far included.
                    float want[4] = { atanf(tanf(l) * g_cullMargin), atanf(tanf(r) * g_cullMargin), atanf(tanf(d) * g_cullMargin), atanf(tanf(u) * g_cullMargin) };
                    if (fabsf(g_cullMargin - 1.0f) < 0.005f && g_pProj.ok) { memcpy(want, g_pProj.a, 16); nf[0] = g_pProj.n; nf[1] = g_pProj.f; if (!g_camKeepSize) { vp[0] = g_pProj.w; vp[1] = g_pProj.h; } }
                    float curNf[2]; memcpy(curNf, (const uint8_t*)cam + 0x3f0, 8);
                    bool diff = fabsf(curNf[0] - nf[0]) > 1e-6f || fabsf(curNf[1] - nf[1]) > 1e-3f;
                    for (int i = 0; i < 4; ++i) if (fabsf(want[i] - cur[i]) > 1e-6f) diff = true;
                    if (diff) {
                        o_BuildProj(cam, vp[0], vp[1], want[0], want[1], want[2], want[3], nf[0], nf[1]);
                        static int logs = 0; if (logs++ < 3) LOGI("camera: culling camera %p frustum %.1f %.1f %.1f %.1f deg -> %.1f %.1f %.1f %.1f deg", cam,
                            cur[0] * 57.2958f, cur[1] * 57.2958f, cur[2] * 57.2958f, cur[3] * 57.2958f, want[0] * 57.2958f, want[1] * 57.2958f, want[2] * 57.2958f, want[3] * 57.2958f);
                        s_cullSets++;
                    }
                }
            }
            return;
        }
    }
    o_SetTransform(cam, m);
}

void __fastcall hk_BuildProj(void* cam, int w, int h, float l, float r, float d, float u, float n, float f) {
    uintptr_t c = (uintptr_t)cam;
    {
        std::lock_guard<std::mutex> lk(g_selM);
        if (w >= 480 && h >= 270 && w != h) {   // (with an upscaler the main picture is far smaller than the window: 960x540 for DLSS Performance at 1080p)
            g_renderW = w; g_renderH = h;
            uint64_t k = ++g_nP[c];
            if (c == g_mainP) g_cntP = k;
            else if (k > g_cntP + 30) { g_mainP = c; g_cntP = k; LOGI("camera: main projection camera %p (%dx%d)", cam, w, h); }
        }
    }
    if (g_cameraLog) {
        std::lock_guard<std::mutex> lk(g_m);
        CamStat& s = g_cams[c];
        s.projs++; s.w = w; s.h = h; s.ang[0] = l; s.ang[1] = r; s.ang[2] = d; s.ang[3] = u; s.nf[0] = n; s.nf[1] = f; s.vt = *(uintptr_t*)cam;
        if (s.projs <= 3) LOGI("cam BuildProj %p (vt rva %llx) %dx%d angles L %.2f R %.2f D %.2f U %.2f deg near %.3f far %.1f", cam, (unsigned long long)(s.vt - g_base),
                               w, h, l * 57.2958f, r * 57.2958f, d * 57.2958f, u * 57.2958f, n, f);
    }
    if (c == g_mainP && !g_win3d && HeadTrackedMode()) {   // 0.10.52: without the big 3D screen exactly as 0.10.51
        g_gameVFovDeg.store((d + u) * 57.29578f, std::memory_order_relaxed);   // what the game asked for (zoom while aiming?), before the headset's frustum replaces it
        HeadApplyProjection(l, r, d, u);
        if (!HeadTitleNow()) { const float ang[4] = { l, r, d, u }; RenderResOnProjection(w, h, ang); }   // (title: keep the size, its frustum is the game's own)
        g_pProj.w = w; g_pProj.h = h; g_pProj.a[0] = l; g_pProj.a[1] = r; g_pProj.a[2] = d; g_pProj.a[3] = u; g_pProj.n = n; g_pProj.f = f; g_pProj.ok = true;
    } else if (c == g_mainP && g_win3d) {   // big 3D screen only (PR #3)
        // GAMEFOVLATCH (hags16): the game passes the camera's STORED frustum back in on the frames it does not set a new
        // one, i.e. our last headset frustum (hags15 log: 65 -> 78 -> 93 -> 111 -> 132 deg, the 3D screen zoomed in a loop).
        // The game's own angle is an input that is NOT our last output; keep the last such one.
        // hags17: the stored frustum comes back from SEVERAL frames earlier (hags16 log: 60 -> 101 -> 77 -> 132 -> 100 ...),
        // so an input is the game's own only if it matches NONE of our last 64 outputs (vertical span, 0.01 deg).
        static float s_out[64] = {}; static int s_outN = 0, s_outI = 0;
        const float inV = (d + u) * 57.29578f;
        bool ours = false; for (int i = 0; i < s_outN; ++i) if (fabsf(s_out[i] - inV) < 0.01f) { ours = true; break; }
        if (!ours) {
            const float was = g_gameVFovDeg.exchange(inV, std::memory_order_relaxed);
            static int said = 0; if (fabsf(was - inV) > 0.5f && said < 200) { ++said;
                LOGI("camera: the game's own field of view %.2f deg vertical x %.2f horizontal at %dx%d (was %.2f vertical; %s, %s)", inV, (l + r) * 57.29578f, w, h, was,
                     HeadTrackedMode() ? "head-tracked mode" : "flat mode", HeadTitleNow() ? "title / login camera" : "world camera"); }
        }
        if (!HeadTrackedMode()) { o_BuildProj(cam, w, h, l, r, d, u, n, f); return; }   // flat mode: only measured (FOVMEASURE, hags18)
        const bool applied = HeadApplyProjection(l, r, d, u);
        if (applied) { const float outV = (d + u) * 57.29578f; if (fabsf(outV - inV) > 0.005f) { s_out[s_outI] = outV; s_outI = (s_outI + 1) & 63; if (s_outN < 64) ++s_outN; } }
        if (!HeadTitleNow()) { const float ang[4] = { l, r, d, u }; RenderResOnProjection(w, h, ang); }   // (title: keep the size, its frustum is the game's own)
        g_pProj.w = w; g_pProj.h = h; g_pProj.a[0] = l; g_pProj.a[1] = r; g_pProj.a[2] = d; g_pProj.a[3] = u; g_pProj.n = n; g_pProj.f = f; g_pProj.ok = true;
    }
    o_BuildProj(cam, w, h, l, r, d, u, n, f);
}

// ---- finding the engine's camera functions (0.10.51) ----------------------------------------------------------------
// No fixed addresses: the game is updated often and every build moves its code (0.10.50 on the update of 2026-12-10:
// "unexpected bytes ... not hooked", no head tracking, no stereo). Found at run time instead:
//  - SetTransform: virtual function 8 of Messiah::PerspectiveCamera. The class is found by its RTTI name, from there
//    its vtable (type descriptor -> complete object locator -> the pointer in front of the vtable).
//  - BuildProjection is not virtual: found by the bytes of its first instructions, among several hits the one closest
//    to SetTransform (same source file of the engine, 0x1980 bytes apart in the build of 2026-11-14).
// The first 16 bytes of both are also checked, and a search for them is the fallback for the other way to find each.
struct Reg { uintptr_t a; size_t n; bool exec; };
std::vector<Reg> ImageRegions() {
    std::vector<Reg> out;
    IMAGE_DOS_HEADER dos{}; IMAGE_NT_HEADERS64 nt{}; SIZE_T got = 0; size_t size = 0x10000000;
    if (ReadProcessMemory(GetCurrentProcess(), (void*)g_base, &dos, sizeof(dos), &got) && got == sizeof(dos) && dos.e_magic == IMAGE_DOS_SIGNATURE && dos.e_lfanew > 0 && dos.e_lfanew < 0x1000 &&
        ReadProcessMemory(GetCurrentProcess(), (void*)(g_base + dos.e_lfanew), &nt, sizeof(nt), &got) && got == sizeof(nt) && nt.Signature == IMAGE_NT_SIGNATURE && nt.OptionalHeader.SizeOfImage >= 0x10000)
        size = nt.OptionalHeader.SizeOfImage;
    for (uintptr_t a = g_base; a < g_base + size;) {
        MEMORY_BASIC_INFORMATION mbi{};
        if (!VirtualQuery((void*)a, &mbi, sizeof(mbi)) || !mbi.RegionSize) break;
        const uintptr_t ra = (uintptr_t)mbi.BaseAddress; size_t rn = mbi.RegionSize;
        if (ra + rn > g_base + size) rn = g_base + size - ra;
        if (mbi.State == MEM_COMMIT && !(mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)) && (mbi.Protect & 0xff)) {
            const bool exec = (mbi.Protect & (PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY)) != 0;
            if (!out.empty() && out.back().a + out.back().n == ra && out.back().exec == exec) out.back().n += rn; else out.push_back(Reg{ ra, rn, exec });
        }
        a = ra + mbi.RegionSize;
    }
    return out;
}
// f(buf, bytes, address of buf[0]) over the image's memory in pieces (copies: a page that goes away cannot fault us).
// exec: 1 = code only, 0 = data only, -1 = all. Pieces overlap by 64 bytes; their start stays 8-aligned.
template <class F> void ForImage(const std::vector<Reg>& regs, int exec, F f) {
    const size_t kChunk = 4u << 20, kOver = 64;
    std::vector<uint8_t> buf(kChunk + kOver);
    for (const Reg& r : regs) {
        if (exec >= 0 && (int)r.exec != exec) continue;
        for (size_t off = 0; off < r.n; off += kChunk) {
            const size_t want = (std::min)(kChunk + kOver, r.n - off); SIZE_T got = 0;
            if (!ReadProcessMemory(GetCurrentProcess(), (void*)(r.a + off), buf.data(), want, &got) || got < 16) {
                // (a piece with an unreadable page in it: page by page)
                for (size_t p = 0; p < want; p += 4096) { const size_t w = (std::min)((size_t)4096, want - p); if (ReadProcessMemory(GetCurrentProcess(), (void*)(r.a + off + p), buf.data(), w, &got) && got >= 16) f(buf.data(), (size_t)got, r.a + off + p); }
                continue;
            }
            f(buf.data(), (size_t)got, r.a + off);
        }
    }
}
// Addresses in the code where the bytes sig (mask 0 = any byte; sig[0] must be fixed) stand.
std::vector<uintptr_t> FindCode(const std::vector<Reg>& regs, const uint8_t* sig, const uint8_t* mask, size_t n) {
    std::vector<uintptr_t> out;
    ForImage(regs, 1, [&](const uint8_t* b, size_t len, uintptr_t addr) {
        if (len < n) return;
        const uint8_t* end = b + (len - n) + 1;
        for (const uint8_t* p = b; p < end && out.size() < 64;) {
            p = (const uint8_t*)memchr(p, sig[0], (size_t)(end - p)); if (!p) break;
            size_t i = 1; for (; i < n; ++i) if ((!mask || mask[i]) && p[i] != sig[i]) break;
            if (i == n) { const uintptr_t a = addr + (size_t)(p - b); if (std::find(out.begin(), out.end(), a) == out.end()) out.push_back(a); }
            ++p;
        }
    });
    return out;
}
bool InCode(const std::vector<Reg>& regs, uintptr_t a) { for (const Reg& r : regs) if (r.exec && a >= r.a && a + 32 <= r.a + r.n) return true; return false; }
// The vtables of the class with this RTTI name (".?AVName@Namespace@@"), main vtable (offset 0) only.
std::vector<uintptr_t> RttiVtables(const std::vector<Reg>& regs, const char* mangled) {
    std::vector<uintptr_t> tds, cols, vts; const size_t nl = strlen(mangled) + 1;   // (with the terminating 0)
    ForImage(regs, -1, [&](const uint8_t* b, size_t len, uintptr_t addr) {
        if (len < nl) return;
        const uint8_t* end = b + (len - nl) + 1;
        for (const uint8_t* p = b; p < end;) {
            p = (const uint8_t*)memchr(p, mangled[0], (size_t)(end - p)); if (!p) break;
            if (!memcmp(p, mangled, nl)) { const uintptr_t td = addr + (size_t)(p - b) - 16; if (std::find(tds.begin(), tds.end(), td) == tds.end()) tds.push_back(td); }
            ++p;
        }
    });
    if (tds.empty()) return vts;
    ForImage(regs, -1, [&](const uint8_t* b, size_t len, uintptr_t addr) {   // complete object locators: signature 1, offset 0, type descriptor, own address
        for (size_t o = (4 - (addr & 3)) & 3; o + 24 <= len; o += 4) {
            uint32_t v[6]; memcpy(v, b + o, 24);
            if (v[0] != 1 || v[1] != 0 || v[5] != (uint32_t)(addr + o - g_base)) continue;
            for (uintptr_t td : tds) if (v[3] == (uint32_t)(td - g_base)) { if (std::find(cols.begin(), cols.end(), addr + o) == cols.end()) cols.push_back(addr + o); }
        }
    });
    if (cols.empty()) return vts;
    ForImage(regs, -1, [&](const uint8_t* b, size_t len, uintptr_t addr) {   // the pointer to the locator stands in front of the vtable
        for (size_t o = (8 - (addr & 7)) & 7; o + 8 <= len; o += 8) {
            uint64_t v; memcpy(&v, b + o, 8);
            for (uintptr_t c : cols) if (v == (uint64_t)c) { const uintptr_t vt = addr + o + 8; if (std::find(vts.begin(), vts.end(), vt) == vts.end()) vts.push_back(vt); }
        }
    });
    return vts;
}
std::string Hex(uintptr_t a, size_t n) {
    uint8_t b[64]; SIZE_T got = 0; std::string s; if (n > sizeof(b)) n = sizeof(b);
    if (!ReadProcessMemory(GetCurrentProcess(), (void*)a, b, n, &got)) return "unreadable";
    char t[4]; for (size_t i = 0; i < (size_t)got; ++i) { snprintf(t, sizeof(t), "%02x ", b[i]); s += t; }
    return s;
}
bool BytesAt(uintptr_t a, const uint8_t* sig, size_t n) { uint8_t b[32]; SIZE_T got = 0; return n <= sizeof(b) && ReadProcessMemory(GetCurrentProcess(), (void*)a, b, n, &got) && got == n && !memcmp(b, sig, n); }
uintptr_t Nearest(const std::vector<uintptr_t>& v, uintptr_t to) { uintptr_t best = 0; for (uintptr_t a : v) if (!best || (a > to ? a - to : to - a) < (best > to ? best - to : to - best)) best = a; return best; }
} // namespace

std::atomic<int> g_cameraHooks{0};   // 3 = both camera functions found and hooked (1 SetTransform, 2 BuildProjection); 0 before the search
int CameraHooksState() { return g_cameraHooks.load(std::memory_order_relaxed); }
void CameraInstallLate() {
    static bool done = false;
    if (done) return;
    done = true;
    g_base = (uintptr_t)GetModuleHandleW(nullptr);
    LARGE_INTEGER t0, t1, fq; QueryPerformanceCounter(&t0); QueryPerformanceFrequency(&fq);
    const std::vector<Reg> regs = ImageRegions();
    size_t codeBytes = 0, dataBytes = 0; for (const Reg& r : regs) (r.exec ? codeBytes : dataBytes) += r.n;

    // SetTransform: by class
    uintptr_t setT = 0; const char* how = "";
    const std::vector<uintptr_t> vts = RttiVtables(regs, ".?AVPerspectiveCamera@Messiah@@");
    for (uintptr_t vt : vts) {
        uintptr_t fn = 0; SIZE_T got = 0;
        if (!ReadProcessMemory(GetCurrentProcess(), (void*)(vt + 8 * 8), &fn, 8, &got) || !InCode(regs, fn)) continue;
        if (BytesAt(fn, kSigSetTransform, 16)) { setT = fn; how = "virtual function 8 of Messiah::PerspectiveCamera, known first bytes"; break; }
        LOGW("camera: Messiah::PerspectiveCamera vtable %p (rva %llx): function 8 at rva %llx starts with other bytes than known: %s", (void*)vt, (unsigned long long)(vt - g_base), (unsigned long long)(fn - g_base), Hex(fn, 32).c_str());
    }
    const std::vector<uintptr_t> sigT = FindCode(regs, kSigSetTransform, nullptr, 16);
    if (!setT && sigT.size() == 1) { setT = sigT[0]; how = "its first bytes (one place in the code)"; }
    if (!setT) {   // (the vtable's function with other bytes: taken only if it still starts like a function that reads 32 bytes from its second argument)
        for (uintptr_t vt : vts) {
            uintptr_t fn = 0; SIZE_T got = 0; uint8_t b[32];
            if (!ReadProcessMemory(GetCurrentProcess(), (void*)(vt + 8 * 8), &fn, 8, &got) || !InCode(regs, fn) || !ReadProcessMemory(GetCurrentProcess(), (void*)fn, b, 32, &got)) continue;
            bool loads = false; for (int i = 0; i + 4 <= 32; ++i) if (b[i] == 0xc5 && b[i + 1] == 0xfc && b[i + 2] == 0x10 && b[i + 3] == 0x02) loads = true;   // vmovups ymm0, [rdx]
            if (loads) { setT = fn; how = "virtual function 8 of Messiah::PerspectiveCamera (first bytes changed, still reads the matrix from its second argument)"; break; }
        }
    }
    // BuildProjection: by its first bytes, the place closest to SetTransform
    uintptr_t proj = 0; const char* howP = "";
    std::vector<uintptr_t> sigP = FindCode(regs, kSigBuildProj, nullptr, 16);
    if (sigP.size() == 1) { proj = sigP[0]; howP = "its first bytes (one place in the code)"; }
    else if (sigP.size() > 1 && setT) { const uintptr_t n = Nearest(sigP, setT); if ((n > setT ? n - setT : setT - n) < 0x20000) { proj = n; howP = "its first bytes (several places, the one next to SetTransform)"; } }
    if (!proj && setT) {   // (other stack size after a rebuild: the same instructions with any size, next to SetTransform only)
        static const uint8_t mask[16] = { 1,1,1,1,1,1,1,0,0,1,1,1,1,1,1,1 };
        std::vector<uintptr_t> loose = FindCode(regs, kSigBuildProj, mask, 16), nearBy;
        for (uintptr_t a : loose) if ((a > setT ? a - setT : setT - a) < 0x8000) nearBy.push_back(a);
        if (nearBy.size() == 1) { proj = nearBy[0]; howP = "its first instructions with another stack size (one place next to SetTransform)"; }
        else LOGW("camera: BuildProjection: %zu places with the known first bytes, %zu with another stack size (%zu next to SetTransform)", sigP.size(), loose.size(), nearBy.size());
    }
    QueryPerformanceCounter(&t1);
    LOGI("camera: searched the game's code (%zu MB code, %zu MB data in %zu regions) in %.0f ms | class vtables found %zu, places with SetTransform's first bytes %zu, with BuildProjection's %zu",
         codeBytes >> 20, dataBytes >> 20, regs.size(), (double)(t1.QuadPart - t0.QuadPart) * 1000.0 / (double)fq.QuadPart, vts.size(), sigT.size(), sigP.size());
    int state = 0;
    if (setT) { LOGI("camera: PerspectiveCamera::SetTransform at rva %llx, found by %s | %s", (unsigned long long)(setT - g_base), how, Hex(setT, 48).c_str());
                if (Hook((void*)setT, (void*)hk_SetTransform, (void**)&o_SetTransform, "PerspectiveCamera::SetTransform")) state |= 1; }
    else LOGE("camera: PerspectiveCamera::SetTransform NOT FOUND in this build of the game (or the exe is still packed) - no head tracking, no stereo. The mod needs an update.");
    if (proj) { LOGI("camera: PerspectiveCamera::BuildProjection at rva %llx (SetTransform %+lld), found by %s | %s", (unsigned long long)(proj - g_base), setT ? (long long)(proj - setT) : 0LL, howP, Hex(proj, 48).c_str());
                if (Hook((void*)proj, (void*)hk_BuildProj, (void**)&o_BuildProj, "PerspectiveCamera::BuildProjection")) state |= 2; }
    else LOGE("camera: PerspectiveCamera::BuildProjection NOT FOUND in this build of the game (or the exe is still packed) - the headset's field of view is not applied. The mod needs an update.");
    g_cameraHooks.store(state ? state : -1, std::memory_order_relaxed);
}

uintptr_t MainCamera() { return g_mainT; }

void CameraReport(char* buf, size_t size) {
    if (!g_cameraLog) { snprintf(buf, size, "camera: off"); return; }
    std::lock_guard<std::mutex> lk(g_m);
    // the camera with the most SetTransform calls and the one with the most BuildProj calls
    uintptr_t bestT = 0, bestP = 0; uint64_t nT = 0, nP = 0;
    for (auto& kv : g_cams) { if (kv.second.sets > nT) { nT = kv.second.sets; bestT = kv.first; } if (kv.second.projs > nP) { nP = kv.second.projs; bestP = kv.first; } }
    std::string s = "camera:";
    auto dumpObj = [&](uintptr_t cam, const char* tag) {
        float f[16]; SIZE_T got = 0; char b[700];
        const CamStat& c = g_cams[cam];
        snprintf(b, sizeof(b), " | %s %p sets %llu projs %llu last SetTransform [%.4f %.4f %.4f %.4f | %.4f %.4f %.4f %.4f | %.4f %.4f %.4f %.4f]", tag, (void*)cam,
                 (unsigned long long)c.sets, (unsigned long long)c.projs, c.m[0], c.m[1], c.m[2], c.m[3], c.m[4], c.m[5], c.m[6], c.m[7], c.m[8], c.m[9], c.m[10], c.m[11]);
        s += b;
        if (ReadProcessMemory(GetCurrentProcess(), (void*)(cam + 0x40), f, 48, &got)) {
            snprintf(b, sizeof(b), " +0x40 [%.4f %.4f %.4f %.4f | %.4f %.4f %.4f %.4f | %.4f %.4f %.4f %.4f]", f[0], f[1], f[2], f[3], f[4], f[5], f[6], f[7], f[8], f[9], f[10], f[11]); s += b; }
        if (ReadProcessMemory(GetCurrentProcess(), (void*)(cam + 0x1e0), f, 36, &got)) {
            snprintf(b, sizeof(b), " +0x1e0 [%.4f %.4f %.4f | %.4f %.4f %.4f | %.4f %.4f %.4f]", f[0], f[1], f[2], f[3], f[4], f[5], f[6], f[7], f[8]); s += b; }
        if (ReadProcessMemory(GetCurrentProcess(), (void*)(cam + 0x3e0), f, 24, &got)) {
            snprintf(b, sizeof(b), " ang/nf [%.3f %.3f %.3f %.3f %.3f %.1f]", f[0], f[1], f[2], f[3], f[4], f[5]); s += b; }
        int vp[2]; if (ReadProcessMemory(GetCurrentProcess(), (void*)(cam + 0xe8), vp, 8, &got)) { snprintf(b, sizeof(b), " vp %dx%d", vp[0], vp[1]); s += b; }
    };
    if (bestT) dumpObj(bestT, "transform-cam");
    if (bestP && bestP != bestT) dumpObj(bestP, "proj-cam");
    snprintf(buf, size, "%s", s.c_str());
}
} // namespace so6vr
